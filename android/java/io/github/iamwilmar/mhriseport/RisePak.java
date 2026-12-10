package io.github.iamwilmar.mhriseport;

import java.io.*;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.*;
import java.util.zip.Inflater;
import java.util.zip.InflaterInputStream;

final class RisePak {
    static final int MAGIC = 0x414b504b;
    static ByteBuffer le(byte[] b) {
        return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static int murmur(String s) {
        byte[] b = s.getBytes(StandardCharsets.UTF_16LE);
        ByteBuffer words = le(b);
        int h = -1;
        while (words.remaining() >= 4) {
            int k = words.getInt();
            h ^= Integer.rotateLeft(k * 0xcc9e2d51, 15) * 0x1b873593;
            h = Integer.rotateLeft(h, 13) * 5 + 0xe6546b64;
        }
        if (words.hasRemaining()) {
            int k = Short.toUnsignedInt(words.getShort());
            h ^= Integer.rotateLeft(k * 0xcc9e2d51, 15) * 0x1b873593;
        }
        h ^= b.length;
        h = (h ^ (h >>> 16)) * 0x85ebca6b;
        h = (h ^ (h >>> 13)) * 0xc2b2ae35;
        return h ^ (h >>> 16);
    }
    static long hash(String path) {
        return ((long) murmur(path.toUpperCase(Locale.ROOT)) << 32)
            | Integer.toUnsignedLong(murmur(path.toLowerCase(Locale.ROOT)));
    }

    static boolean isPak(File file) {
        if (file == null || !file.isFile() || file.length() < 16)
            return false;
        byte[] header = new byte[8];
        try (InputStream in = new FileInputStream(file)) {
            int n = 0;
            while (n < 8) {
                int k = in.read(header, n, 8 - n);
                if (k < 0)
                    return false;
                n += k;
            }
            ByteBuffer h = le(header);
            return h.getInt() == MAGIC && h.getInt() == 4;
        } catch (IOException e) {
            return false;
        }
    }

    static void write(File pak, Map<String, File> resources) throws IOException {
        write(pak, resources, Collections.emptyList());
    }

    static void write(File pak, Map<String, File> resources, List<Entry> passthrough) throws IOException {
        Set<Long> hashes = new HashSet<>();
        List<Map.Entry<Long, File>> converted = new ArrayList<>(resources.size());
        for (Map.Entry<String, File> entry : resources.entrySet()) {
            long key = hash(entry.getKey());
            if (!hashes.add(key))
                throw new IOException("Conflicting PAK path: " + entry.getKey());
            converted.add(new AbstractMap.SimpleImmutableEntry<>(key, entry.getValue()));
        }
        List<Entry> extras = new ArrayList<>();
        if (passthrough != null) {
            for (Entry e : passthrough) {
                if (hashes.add(e.key))
                    extras.add(e);
            }
        }
        int totalCount = converted.size() + extras.size();
        long offset = 16L + 48L * totalCount;
        try (OutputStream out = new BufferedOutputStream(new FileOutputStream(pak))) {
            ByteBuffer row = le(new byte[48]);
            row.putInt(MAGIC).putInt(4).putInt(totalCount).putInt(0);
            out.write(row.array(), 0, 16);
            for (Map.Entry<Long, File> entry : converted) {
                long size = entry.getValue().length();
                row.clear();
                row.putLong(entry.getKey()).putLong(offset).putLong(size).putLong(size).putLong(0).putLong(0);
                out.write(row.array());
                offset = Math.addExact(offset, size);
            }
            for (Entry e : extras) {
                row.clear();
                row.putLong(e.key).putLong(offset).putLong(e.packed).putLong(e.size).putLong(e.flags).putLong(0);
                out.write(row.array());
                offset = Math.addExact(offset, e.packed);
            }
            for (Map.Entry<Long, File> entry : converted)
                Files.copy(entry.getValue().toPath(), out);
            byte[] block = new byte[65536];
            for (Entry e : extras) {
                try (RandomAccessFile in = new RandomAccessFile(e.pak, "r")) {
                    in.seek(e.offset);
                    for (long left = e.packed; left > 0;) {
                        int k = (int) Math.min(left, block.length);
                        in.readFully(block, 0, k);
                        out.write(block, 0, k);
                        left -= k;
                    }
                }
            }
        }
        if (pak.length() != offset)
            throw new IOException("Incomplete PAK");
    }

    static final class Entry {
        File pak;
        long key, offset, packed, size, flags;
        byte[] prefix(int n, File temp) throws IOException {
            if (size < n || (flags & 0x00ff0070L) != 0)
                throw new IOException("Unsupported base texture entry in " + pak.getName());
            try (RandomAccessFile in = new RandomAccessFile(pak, "r")) {
                in.seek(offset);
                byte[] bytes = new byte[n];
                if ((flags & 15) == 0) {
                    in.readFully(bytes);
                    return bytes;
                }
                if ((flags & 15) != 1 && (flags & 15) != 2)
                    throw new IOException("Unknown base PAK compression");
                copyPacked(in, temp);
                if ((flags & 15) == 2)
                    return ModArchive.zstdPrefix(temp, n);
                Inflater inflater = new Inflater(true);
                try (DataInputStream stream =
                         new DataInputStream(new InflaterInputStream(new FileInputStream(temp), inflater))) {
                    stream.readFully(bytes);
                    return bytes;
                } finally {
                    inflater.end();
                }
            }
        }

        void extractTo(File dest, File temp) throws IOException {
            if ((flags & 0x00ff0070L) != 0)
                throw new IOException("Encrypted PAK entry in " + pak.getName());
            int comp = (int) (flags & 15);
            try (RandomAccessFile in = new RandomAccessFile(pak, "r")) {
                in.seek(offset);
                if (comp == 0) {
                    copyPacked(in, dest);
                    return;
                }
                if (comp != 1 && comp != 2)
                    throw new IOException("Unknown PAK compression " + comp);
                copyPacked(in, temp);
                if (comp == 2) {
                    ModArchive.zstdExtract(temp, dest);
                    return;
                }
                Inflater inflater = new Inflater(true);
                try (InputStream stream = new InflaterInputStream(new FileInputStream(temp), inflater);
                        OutputStream out = new BufferedOutputStream(new FileOutputStream(dest))) {
                    byte[] block = new byte[65536];
                    for (int k; (k = stream.read(block)) > 0;)
                        out.write(block, 0, k);
                } finally {
                    inflater.end();
                }
            }
        }

        private void copyPacked(RandomAccessFile in, File outFile) throws IOException {
            try (OutputStream out = new BufferedOutputStream(new FileOutputStream(outFile))) {
                byte[] block = new byte[65536];
                for (long left = packed; left > 0;) {
                    int k = (int) Math.min(left, block.length);
                    in.readFully(block, 0, k);
                    out.write(block, 0, k);
                    left -= k;
                }
            }
        }
    }

    static List<Entry> list(File pak) throws IOException {
        List<Entry> result = new ArrayList<>();
        try (DataInputStream in = new DataInputStream(new BufferedInputStream(new FileInputStream(pak)))) {
            byte[] header = new byte[16];
            in.readFully(header);
            ByteBuffer h = le(header);
            if (h.getInt() != MAGIC || h.getInt() != 4)
                throw new IOException("Unsupported Rise PAK index: " + pak.getName());
            int count = h.getInt();
            if (count < 0 || 16L + 48L * count > pak.length())
                throw new IOException("Invalid PAK index: " + pak.getName());
            byte[] block = new byte[48 * 1024];
            for (int i = 0; i < count;) {
                int n = Math.min(count - i, 1024);
                in.readFully(block, 0, 48 * n);
                ByteBuffer table = le(block);
                for (int j = 0; j < n; j++) {
                    int at = j * 48;
                    Entry e = new Entry();
                    e.pak = pak;
                    e.key = table.getLong(at);
                    e.offset = table.getLong(at + 8);
                    e.packed = table.getLong(at + 16);
                    e.size = table.getLong(at + 24);
                    e.flags = table.getLong(at + 32);
                    if (e.offset < 16L + 48L * count || e.packed < 0 || e.size < 0
                        || e.offset > pak.length() - e.packed)
                        throw new IOException("Invalid entry location in " + pak.getName());
                    result.add(e);
                }
                i += n;
            }
        }
        return result;
    }

    // Scan each official index sequentially once. Later patch rows replace older rows.
    static Map<Long, Entry> find(File romfs, Set<Long> wanted) throws IOException {
        Map<Long, Entry> result = new HashMap<>();
        File[] paks = romfs.listFiles(f
            -> f.isFile()
                && (f.getName().equals("re_chunk_000.pak")
                    || f.getName().matches("re_chunk_000\\.pak\\.patch_[0-9]{3}\\.pak")));
        if (paks == null || !new File(romfs, "re_chunk_000.pak").isFile())
            throw new IOException("Cannot locate the game's RomFS PAKs");
        Arrays.sort(paks);
        if (wanted.isEmpty())
            return result;
        for (File pak : paks)
            try (
                DataInputStream in = new DataInputStream(new BufferedInputStream(new FileInputStream(pak)))) {
                byte[] header = new byte[16];
                in.readFully(header);
                ByteBuffer h = le(header);
                if (h.getInt() != MAGIC || h.getInt() != 4)
                    throw new IOException("Unsupported Rise PAK index: " + pak.getName());
                int count = h.getInt();
                if (count < 0 || 16L + 48L * count > pak.length())
                    throw new IOException("Invalid PAK index: " + pak.getName());
                byte[] block = new byte[48 * 1024];
                for (int i = 0; i < count;) {
                    int n = Math.min(count - i, 1024);
                    in.readFully(block, 0, 48 * n);
                    ByteBuffer table = le(block);
                    for (int j = 0; j < n; j++) {
                        int at = j * 48;
                        long k = table.getLong(at);
                        if (!wanted.contains(k))
                            continue;
                        Entry e = new Entry();
                        e.pak = pak;
                        e.key = k;
                        e.offset = table.getLong(at + 8);
                        e.packed = table.getLong(at + 16);
                        e.size = table.getLong(at + 24);
                        e.flags = table.getLong(at + 32);
                        if (e.offset < 16L + 48L * count || e.packed < 0 || e.size < 0
                            || e.offset > pak.length() - e.packed)
                            throw new IOException("Invalid texture location in " + pak.getName());
                        result.put(k, e);
                    }
                    i += n;
                }
            }
        return result;
    }
}
