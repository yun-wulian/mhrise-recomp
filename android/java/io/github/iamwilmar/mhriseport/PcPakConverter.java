package io.github.iamwilmar.mhriseport;

import android.content.Context;
import java.io.*;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.*;
import java.util.zip.GZIPInputStream;

// One-shot PC PAK -> NS PAK converter.
// Detects whether a PAK is already Switch (natives/NSW) or PC (natives/STM):
//  - NS PAK: accepted as-is without repacking.
//  - PC PAK: resolves base paths from bundled mhr_stm_paths.gz, recursively harvests custom
//    relative paths (meshes/mdf2/chain/textures) from unpacked files, converts PC formats to NS,
//    and writes an NS PAK. If real game entries remain unresolved/unsupported, flags the result
//    for explicit user confirmation before enabling.
final class PcPakConverter {
    interface PathSource {
        InputStream open() throws IOException;
    }

    static final String ASSET_NAME = "mhr_stm_paths.gz";
    private static volatile PathSource pathSource;

    private static final int MAX_SCAN_FILE_BYTES = 16 * 1024 * 1024;
    private static final Map<String, String> EXT_VERSIONS = new LinkedHashMap<>();
    static {
        EXT_VERSIONS.put(".tex", ".28");
        EXT_VERSIONS.put(".mdf2", ".23");
        EXT_VERSIONS.put(".mesh", ".2109148288");
        EXT_VERSIONS.put(".chain", ".48");
        EXT_VERSIONS.put(".pfb", ".17");
        EXT_VERSIONS.put(".user", ".2");
        EXT_VERSIONS.put(".rcol", ".20");
        EXT_VERSIONS.put(".motlist", ".528");
        EXT_VERSIONS.put(".efx", ".2818730");
        EXT_VERSIONS.put(".scn", ".20");
        EXT_VERSIONS.put(".clip", ".43");
        EXT_VERSIONS.put(".uvs", ".7");
        EXT_VERSIONS.put(".jcns", ".21");
        EXT_VERSIONS.put(".motfsm2", ".43");
        EXT_VERSIONS.put(".bnk", ".2.x64");
        EXT_VERSIONS.put(".fsmv2", ".41");
        EXT_VERSIONS.put(".cfil", ".7");
        EXT_VERSIONS.put(".mot", ".458");
        EXT_VERSIONS.put(".motbank", ".3");
        EXT_VERSIONS.put(".gui", ".270020");
        EXT_VERSIONS.put(".msg", ".17");
        EXT_VERSIONS.put(".fbxskel", ".3");
        EXT_VERSIONS.put(".cmat", ".3");
    }

    static void init(Context context) {
        if (context == null) return;
        final Context app = context.getApplicationContext();
        pathSource = () -> app.getAssets().open(ASSET_NAME);
    }

    static void setPathSource(PathSource source) {
        pathSource = source;
    }

    // Look up nearby Switch resources using the same relative paths as PC PAK classification.
    static Set<Long> nearbyRsz(Set<String> scopes) throws IOException {
        Set<Long> keys = new LinkedHashSet<>();
        PathSource source = pathSource;
        if (source == null) return keys;
        try (BufferedReader in = new BufferedReader(
                new InputStreamReader(new GZIPInputStream(source.open(), 65536), StandardCharsets.UTF_8), 65536)) {
            for (String rel; (rel = in.readLine()) != null;) {
                if (RiseRsz.supported(rel) && scopes.contains(RiseRsz.scope(rel)))
                    keys.add(RisePak.hash("natives/NSW/" + rel));
            }
        }
        return keys;
    }

    static final class ConversionResult {
        final boolean isPcPak;
        final boolean needsConfirmation;
        final int totalEntries;
        final int convertedCount;
        final int recoveredCustomCount;
        final int unresolvedCount;
        final int unsupportedCount;
        final int ignoredJunkCount;
        final String summary;

        ConversionResult(boolean isPcPak, boolean needsConfirmation, int totalEntries, int convertedCount,
                int recoveredCustomCount, int unresolvedCount, int unsupportedCount, int ignoredJunkCount,
                String summary) {
            this.isPcPak = isPcPak;
            this.needsConfirmation = needsConfirmation;
            this.totalEntries = totalEntries;
            this.convertedCount = convertedCount;
            this.recoveredCustomCount = recoveredCustomCount;
            this.unresolvedCount = unresolvedCount;
            this.unsupportedCount = unsupportedCount;
            this.ignoredJunkCount = ignoredJunkCount;
            this.summary = summary;
        }

        static ConversionResult nsPak(int totalEntries) {
            return new ConversionResult(false, false, totalEntries, totalEntries, 0, 0, 0, 0,
                    "NS PAK (" + totalEntries + " entries)");
        }
    }

    // Quick check without full conversion: returns true if pak is likely a PC (STM) PAK.
    static boolean isLikelyPcPak(File pak, File romfs, File work) throws IOException {
        List<RisePak.Entry> entries = RisePak.list(pak);
        if (entries.isEmpty())
            return false;
        Classification c = classify(entries, romfs, work);
        return c.isPc;
    }

    static ConversionResult inspectAndConvert(File srcPak, File romfs, File work, File outPak) throws IOException {
        List<RisePak.Entry> entries = RisePak.list(srcPak);
        if (entries.isEmpty()) {
            return ConversionResult.nsPak(0);
        }
        Classification cls = classify(entries, romfs, work);
        if (!cls.isPc) {
            return ConversionResult.nsPak(entries.size());
        }

        Map<Long, RisePak.Entry> byKey = new LinkedHashMap<>();
        for (RisePak.Entry e : entries)
            byKey.put(e.key, e);

        File extractDir = new File(work, "pak-extract");
        if (!extractDir.exists() && !extractDir.mkdirs())
            throw new IOException("Cannot create PAK extract directory");
        File scratch = new File(work, "pak-scratch");

        Map<Long, String> resolvedPaths = new LinkedHashMap<>(cls.stmMatched);
        Map<Long, File> extractedFiles = new LinkedHashMap<>();
        int index = 0;
        for (Map.Entry<Long, String> m : cls.stmMatched.entrySet()) {
            RisePak.Entry entry = byKey.get(m.getKey());
            if (entry == null) continue;
            File out = new File(extractDir, "e_" + (index++) + ".bin");
            entry.extractTo(out, scratch);
            extractedFiles.put(m.getKey(), out);
        }

        Map<Long, RisePak.Entry> remaining = new LinkedHashMap<>();
        for (RisePak.Entry e : entries) {
            if (!resolvedPaths.containsKey(e.key))
                remaining.put(e.key, e);
        }

        // Pass 2: recursively harvest UTF-16LE relative resource paths from unpacked files.
        int recoveredCustom = 0;
        if (!remaining.isEmpty()) {
            ArrayDeque<Long> queue = new ArrayDeque<>(resolvedPaths.keySet());
            Set<Long> scanned = new HashSet<>();
            while (!queue.isEmpty() && !remaining.isEmpty()) {
                long key = queue.poll();
                if (!scanned.add(key))
                    continue;
                String rel = resolvedPaths.get(key);
                File file = extractedFiles.get(key);
                if (rel == null || file == null || !shouldScanForReferences(rel, file))
                    continue;
                for (String cand : harvestCandidates(file)) {
                    long h = RisePak.hash("natives/stm/" + cand);
                    RisePak.Entry hit = remaining.remove(h);
                    if (hit != null) {
                        File out = new File(extractDir, "e_" + (index++) + ".bin");
                        hit.extractTo(out, scratch);
                        resolvedPaths.put(h, cand);
                        extractedFiles.put(h, out);
                        queue.add(h);
                        recoveredCustom++;
                        if (remaining.isEmpty())
                            break;
                    }
                }
            }
        }

        // Separate real unresolved game entries from non-game author junk (JPG previews, modinfo.ini, etc.).
        List<RisePak.Entry> passthrough = new ArrayList<>();
        int unresolvedGame = 0;
        int ignoredJunk = 0;
        for (RisePak.Entry rem : remaining.values()) {
            if (isIgnorableJunk(rem, scratch)) {
                ignoredJunk++;
            } else {
                unresolvedGame++;
                passthrough.add(rem);
            }
        }

        // Convert all resolved entries to NS format.
        Map<String, File> toConvert = new LinkedHashMap<>();
        Map<String, RisePak.Entry> relToEntry = new LinkedHashMap<>();
        int unsupported = 0;
        for (Map.Entry<Long, String> entry : resolvedPaths.entrySet()) {
            String rel = entry.getValue();
            File f = extractedFiles.get(entry.getKey());
            RisePak.Entry raw = byKey.get(entry.getKey());
            if (rel.endsWith(".txt") || rel.endsWith(".md") || rel.endsWith(".ini") || rel.endsWith(".jpg")
                    || rel.endsWith(".jpeg") || rel.endsWith(".png") || rel.endsWith(".dds")) {
                ignoredJunk++;
                continue;
            }
            if (!PcLooseMod.isConvertibleResource(rel)) {
                unsupported++;
                if (raw != null) passthrough.add(raw);
                continue;
            }
            toConvert.put(rel, f);
            if (raw != null) relToEntry.put(rel, raw);
        }

        List<String> failedRels = new ArrayList<>();
        Map<String, File> converted = PcLooseMod.convertEntries(toConvert, romfs, work, true, failedRels);
        for (String failed : failedRels) {
            unsupported++;
            // Never pass through raw linear/oversized PC textures into a Switch PAK.
            if (failed.toLowerCase(Locale.ROOT).endsWith(".tex.28"))
                continue;
            RisePak.Entry raw = relToEntry.get(failed);
            if (raw != null) passthrough.add(raw);
        }

        if (converted.isEmpty()) {
            throw new IOException("No convertible PC resources found in " + srcPak.getName()
                    + " (unresolved: " + unresolvedGame + ", unsupported: " + unsupported + ")");
        }

        boolean needsConfirm = unresolvedGame > 0 || unsupported > 0;
        RisePak.write(outPak, converted, needsConfirm ? passthrough : Collections.emptyList());

        StringBuilder summary = new StringBuilder();
        summary.append(converted.size()).append(" PC PAK resources converted");
        if (recoveredCustom > 0)
            summary.append(" (").append(recoveredCustom).append(" custom refs recovered)");
        if (unresolvedGame > 0)
            summary.append(", ").append(unresolvedGame).append(" unresolved");
        if (unsupported > 0)
            summary.append(", ").append(unsupported).append(" unsupported");
        if (ignoredJunk > 0)
            summary.append(", ").append(ignoredJunk).append(" non-game files skipped");

        return new ConversionResult(true, needsConfirm, entries.size(), converted.size(), recoveredCustom,
                unresolvedGame, unsupported, ignoredJunk, summary.toString());
    }

    private static final class Classification {
        final boolean isPc;
        final Map<Long, String> stmMatched;

        Classification(boolean isPc, Map<Long, String> stmMatched) {
            this.isPc = isPc;
            this.stmMatched = stmMatched;
        }
    }

    private static Classification classify(List<RisePak.Entry> entries, File romfs, File work) throws IOException {
        Set<Long> keys = new HashSet<>(entries.size() * 2);
        for (RisePak.Entry e : entries)
            keys.add(e.key);

        int nswRomfsHits = 0;
        if (romfs != null && new File(romfs, "re_chunk_000.pak").isFile()) {
            nswRomfsHits = RisePak.find(romfs, keys).size();
        }

        Map<Long, String> stmMatched = new LinkedHashMap<>();
        int nswDictHits = 0;
        PathSource source = pathSource;
        if (source != null) {
            try (BufferedReader reader = new BufferedReader(
                    new InputStreamReader(new GZIPInputStream(source.open(), 65536), StandardCharsets.UTF_8), 65536)) {
                String rel;
                while ((rel = reader.readLine()) != null) {
                    if (rel.isEmpty()) continue;
                    long stmHash = RisePak.hash("natives/stm/" + rel);
                    if (keys.contains(stmHash)) {
                        stmMatched.putIfAbsent(stmHash, rel);
                    }
                    long nswHash = RisePak.hash("natives/nsw/" + rel);
                    if (keys.contains(nswHash)) {
                        nswDictHits++;
                    }
                }
            }
        }

        int nswScore = Math.max(nswRomfsHits, nswDictHits);
        if (!stmMatched.isEmpty() && stmMatched.size() >= nswScore) {
            return new Classification(true, stmMatched);
        }
        if (nswScore > 0) {
            return new Classification(false, Collections.emptyMap());
        }

        // Tie-breaker for PAKs containing only custom paths: inspect TEX headers (tile=-1 PC linear, tile=1 NS).
        File scratch = new File(work, "classify-scratch");
        int pcTex = 0, nsTex = 0;
        int checked = 0;
        for (RisePak.Entry e : entries) {
            if (checked >= 24) break;
            if (e.size < 24 || (e.flags & 0x00ff0070L) != 0) continue;
            try {
                byte[] head = e.prefix(24, scratch);
                ByteBuffer b = RisePak.le(head);
                if (b.getInt(0) == 0x00584554) {
                    int tile = b.getInt(20);
                    if (tile == -1) pcTex++;
                    else if (tile == 1) nsTex++;
                    checked++;
                }
            } catch (IOException ignored) {
                // Skip unreadable entries during classification.
            }
        }
        return new Classification(pcTex > 0 && nsTex == 0, stmMatched);
    }

    private static boolean shouldScanForReferences(String rel, File file) {
        if (file.length() == 0 || file.length() > MAX_SCAN_FILE_BYTES)
            return false;
        return !rel.endsWith(".tex.28") && !rel.endsWith(".mesh.2109148288")
                && !rel.endsWith(".bnk.2.x64") && !rel.endsWith(".pck");
    }

    private static Set<String> harvestCandidates(File file) throws IOException {
        byte[] bytes = java.nio.file.Files.readAllBytes(file.toPath());
        Set<String> candidates = new LinkedHashSet<>();
        StringBuilder sb = new StringBuilder(128);
        int len = bytes.length & ~1;
        for (int i = 0; i < len; i += 2) {
            int ch = (bytes[i] & 0xFF) | ((bytes[i + 1] & 0xFF) << 8);
            if (isPathChar(ch)) {
                if (sb.length() < 260)
                    sb.append((char) ch);
            } else {
                if (sb.length() >= 5)
                    addCandidatesFromString(sb.toString(), candidates);
                sb.setLength(0);
            }
        }
        if (sb.length() >= 5)
            addCandidatesFromString(sb.toString(), candidates);
        return candidates;
    }

    private static boolean isPathChar(int ch) {
        if (ch < 0x20 || ch >= 0xFFFE) return false;
        return ch != '"' && ch != '<' && ch != '>' && ch != '|' && ch != '*' && ch != '?';
    }

    private static void addCandidatesFromString(String raw, Set<String> out) {
        int dot = raw.lastIndexOf('.');
        if (dot <= 0 || dot >= raw.length() - 1)
            return;
        String norm = raw.replace('\\', '/').trim();
        while (norm.startsWith("/")) norm = norm.substring(1);
        String lower = norm.toLowerCase(Locale.ROOT);
        if (lower.startsWith("natives/stm/"))
            lower = lower.substring("natives/stm/".length());
        else if (lower.startsWith("natives/nsw/"))
            lower = lower.substring("natives/nsw/".length());
        if (lower.length() < 5 || !lower.contains("/"))
            return;

        for (Map.Entry<String, String> ext : EXT_VERSIONS.entrySet()) {
            String base = ext.getKey();
            String ver = ext.getValue();
            if (lower.endsWith(base + ver)) {
                out.add(lower);
                if (base.equals(".tex") && !lower.startsWith("streaming/"))
                    out.add("streaming/" + lower);
                return;
            }
            if (lower.endsWith(base)) {
                String full = lower + ver;
                out.add(full);
                if (base.equals(".tex") && !full.startsWith("streaming/"))
                    out.add("streaming/" + full);
                return;
            }
        }
    }

    private static boolean isIgnorableJunk(RisePak.Entry entry, File scratch) {
        if (entry.size == 0)
            return true;
        int n = (int) Math.min(entry.size, 64);
        byte[] head;
        try {
            head = entry.prefix(n, scratch);
        } catch (IOException e) {
            return false;
        }
        if (n >= 3 && (head[0] & 0xFF) == 0xFF && (head[1] & 0xFF) == 0xD8 && (head[2] & 0xFF) == 0xFF)
            return true; // JPEG
        if (n >= 4 && (head[0] & 0xFF) == 0x89 && head[1] == 'P' && head[2] == 'N' && head[3] == 'G')
            return true; // PNG
        if (n >= 4 && head[0] == 'G' && head[1] == 'I' && head[2] == 'F' && head[3] == '8')
            return true; // GIF
        if (n >= 2 && head[0] == 'B' && head[1] == 'M')
            return true; // BMP
        if (n >= 4 && head[0] == 'P' && head[1] == 'K' && head[2] == 3 && head[3] == 4)
            return true; // ZIP
        if (n >= 4 && head[0] == 'R' && head[1] == 'a' && head[2] == 'r' && head[3] == '!')
            return true; // RAR
        // Known game binary headers must never be treated as text junk.
        if (n >= 4) {
            int magic = RisePak.le(head).getInt(0);
            if (magic == 0x00525355 || magic == 0x00424650 || magic == 0x0046444D || magic == 0x00584554
                    || magic == 0x4853454D || magic == 0x72786665 || magic == 0x44484B42 || magic == 0x005A5352
                    || magic == 0x414B504B || magic == 0x004E4353 || magic == 0x47534D47)
                return false;
        }
        // Plain UTF-8/ASCII text (modinfo.ini, readme.txt, etc.)
        int start = (n >= 3 && (head[0] & 0xFF) == 0xEF && (head[1] & 0xFF) == 0xBB && (head[2] & 0xFF) == 0xBF) ? 3 : 0;
        if (n <= start)
            return true;
        for (int i = start; i < n; i++) {
            int b = head[i] & 0xFF;
            if (b == 0 || (b < 0x20 && b != '\r' && b != '\n' && b != '\t') || b == 0x7F)
                return false;
        }
        // Trim incomplete trailing UTF-8 sequence when the 64-byte sample slices mid-character.
        int end = n;
        while (end > start && (head[end - 1] & 0xC0) == 0x80) end--;
        if (end > start && (head[end - 1] & 0x80) != 0 && end == n) end--;
        if (end <= start)
            return false;
        try {
            StandardCharsets.UTF_8.newDecoder()
                    .onMalformedInput(java.nio.charset.CodingErrorAction.REPORT)
                    .onUnmappableCharacter(java.nio.charset.CodingErrorAction.REPORT)
                    .decode(ByteBuffer.wrap(head, start, end - start));
            return true;
        } catch (IOException e) {
            return false;
        }
    }
}
