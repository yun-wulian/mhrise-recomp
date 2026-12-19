package io.github.iamwilmar.mhriseport;

import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;

// The RSZ data inside .pfb, .user, .scn and .rcol files names each object's class by a type hash and a CRC of the
// class layout. The game won't build an object whose CRC isn't its own: a weapon prefab from a PC mod with a stale CRC
// leaves the game waiting for the weapon forever (stuck when equipping it, or black after Continue on the title
// screen). When the layout is the same, taking the Switch game's CRC for that type is all the fix there is.
final class RiseRsz {
    static boolean supported(String path) {
        return path.endsWith(".pfb.17") || path.endsWith(".user.2") || path.endsWith(".scn.20") || path.endsWith(".rcol.20");
    }

    static String scope(String path) {
        int slash = path.lastIndexOf('/');
        int parent = path.lastIndexOf('/', slash - 1);
        return path.substring(0, (parent >= 0 ? parent : slash) + 1) + path.substring(path.indexOf('.', slash + 1));
    }

    static Map<Integer, Integer> switchLayouts(Map<String, File> input, Map<Long, RisePak.Entry> originals,
                                               File romfs, File work) throws IOException {
        Map<Integer, Integer> known = new HashMap<>();
        File raw = new File(work, "rsz-source"), scratch = new File(work, "rsz-packed");
        for (String rel : input.keySet()) {
            if (!supported(rel)) continue;
            RisePak.Entry original = originals.get(RisePak.hash("natives/NSW/" + rel));
            if (original == null) continue;
            original.extractTo(raw, scratch);
            collect(Files.readAllBytes(raw.toPath()), known);
        }
        Set<Integer> missing = new HashSet<>();
        Set<String> scopes = new HashSet<>();
        for (Map.Entry<String, File> entry : input.entrySet()) {
            if (!supported(entry.getKey())) continue;
            Set<Integer> used = new HashSet<>();
            types(Files.readAllBytes(entry.getValue().toPath()), used);
            used.removeAll(known.keySet());
            if (used.isEmpty()) continue;
            missing.addAll(used);
            scopes.add(scope(entry.getKey()));
        }
        if (missing.isEmpty()) return known;
        Set<Long> nearby = PcPakConverter.nearbyRsz(scopes);
        nearby.removeAll(originals.keySet());
        if (!nearby.isEmpty()) {
            for (RisePak.Entry candidate : RisePak.find(romfs, nearby).values()) {
                candidate.extractTo(raw, scratch);
                each(Files.readAllBytes(raw.toPath()), (bytes, at, type, crc) -> {
                    if (missing.remove(type)) known.put(type, crc);
                });
                if (missing.isEmpty()) break;
            }
        }
        return known;
    }

    private static final int MAGIC = 0x005a5352;  // "RSZ\0"

    private interface Visit {
        void instance(ByteBuffer b, int at, int type, int crc);
    }

    private static void each(byte[] data, Visit visit) {
        ByteBuffer b = RisePak.le(data);
        // Every byte: the data follows the file's tables, whose length (names, GUIDs) has no alignment, so a prefab can
        // have it at 386 and the left blade of a pair then kept its PC CRCs while the right one's (at 256) got fixed
        for (int i = 0; i + 48 <= data.length; i++) {
            if (b.getInt(i) != MAGIC)
                continue;
            int version = b.getInt(i + 4), count = b.getInt(i + 12);
            long instances = b.getLong(i + 24), payload = b.getLong(i + 32);
            if (version <= 0 || version > 64 || count <= 0 || instances < 48 || payload < instances
                || payload > data.length - i || 8L * count > payload - instances)
                continue;
            for (int k = 0; k < count; k++) {
                int at = (int) (i + instances + 8L * k);
                visit.instance(b, at, b.getInt(at), b.getInt(at + 4));
            }
        }
    }

    // The type -> CRC pairs a Switch file uses (ones already known are kept).
    static void collect(byte[] data, Map<Integer, Integer> crcs) {
        each(data, (b, at, type, crc) -> {
            if (type != 0)
                crcs.putIfAbsent(type, crc);
        });
    }

    // The types a file's objects have.
    static void types(byte[] data, java.util.Set<Integer> out) {
        each(data, (b, at, type, crc) -> {
            if (type != 0)
                out.add(type);
        });
    }

    // Puts the Switch CRC on every object of a known type that has another one. Returns how many it changed.
    static int update(byte[] data, Map<Integer, Integer> crcs) {
        int[] changed = {0};
        each(data, (b, at, type, crc) -> {
            Integer own = crcs.get(type);
            if (type != 0 && own != null && own != crc) {
                b.putInt(at + 4, own);
                changed[0]++;
            }
        });
        return changed[0];
    }
}
