package io.github.iamwilmar.mhriseport;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.TreeMap;
import java.util.function.Function;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

// PC prefabs in a PC mod, done the way MHR Port Tool does it (github.com/klark231/mhr-port-tool, core Porter: the same
// output as Silver KA's original). A PC prefab (player/prefab/.../*.pfb.17) doesn't work on the Switch: kept, even with
// its class CRCs brought to the Switch game's (RiseRsz), the game showed a black screen. So prefabs are dropped, and a
// model the mod put in a folder of its own (weapon/InsectGlaive/I_Glajgb/I_Gla078.mesh), which only its prefab pointed
// the game to, moves to the standard folder that prefab is named for (I_Gla078.pfb -> weapon/InsectGlaive/I_Gla078/
// I_Gla078.*, f_body302.pfb -> player/mod/f/pl302/f_body302.*), its material included. Materials get their PC path
// spellings fixed (spaces to "_", backslashes to "/", same length): the game doesn't find folders with spaces.
// Paths here are relative to natives/STM/ and lower case, as PcLooseMod.select gives them.
final class PcPrefabs {
    private PcPrefabs() {}


    private static final Pattern WEAPON_DIR = Pattern.compile("^([A-Za-z_]+)(\\d{3})$");
    private static final Pattern STRINGS = Pattern.compile("(?:[\\x20-\\x7e]\\x00){5,}");
    private static final Pattern TEXTURE_PATH = Pattern.compile("\\.(tex|mesh|mdf2|mmtr)$", Pattern.CASE_INSENSITIVE);
    private static final Pattern MDF2 = Pattern.compile("\\.mdf2\\.\\d+$");

    static boolean isPrefab(String rel) {
        String[] low = rel.toLowerCase(Locale.ROOT).split("/", -1);
        boolean under = false;
        for (int i = 0; i < Math.min(2, low.length); i++) under |= low[i].equals("prefab");
        return under && low[low.length - 1].contains(".pfb.");
    }

    // The mod's files without its prefabs, the models they pointed to moved to their standard folders
    static Map<String, File> apply(Map<String, File> selected) throws IOException {
        Map<String, byte[]> prefabs = new HashMap<>();
        for (Map.Entry<String, File> e : selected.entrySet())
            if (isPrefab(e.getKey())) prefabs.put(e.getKey(), Files.readAllBytes(e.getValue().toPath()));
        Map<String, String> redirect = prefabs.isEmpty() ? new HashMap<>()
                : redirects(prefabs, new ArrayList<>(selected.keySet()));
        Map<String, File> out = new TreeMap<>();
        for (Map.Entry<String, File> e : selected.entrySet()) {
            String rel = e.getKey();
            if (prefabs.containsKey(rel)) continue;
            String to = redirect.getOrDefault(rel, rel);
            to = to.replace(' ', '_');  // (the game doesn't find folders with spaces; the materials are fixed to match)
            if (out.put(to, e.getValue()) != null)
                throw new IOException("Two of the mod's files land on " + to + " once its prefab's model is moved");
        }
        return out;
    }

    // natives/STM-relative: the moves the prefabs ask for (from -> to)
    static Map<String, String> redirects(Map<String, byte[]> prefabs, List<String> rels) {
        Map<String, String> lowmap = new LinkedHashMap<>();
        for (String r : rels) lowmap.put(r.toLowerCase(Locale.ROOT), r);
        Map<String, String> mapping = new LinkedHashMap<>();
        List<String> keys = new ArrayList<>(prefabs.keySet());
        Collections.sort(keys);
        for (String rel : keys) {
            byte[] data = prefabs.get(rel);
            String[] parts = rel.split("/", -1);
            int k = -1;
            for (int i = 0; i < Math.min(2, parts.length); i++)
                if (parts[i].equalsIgnoreCase("prefab")) {
                    k = i;
                    break;
                }
            if (k < 0) continue;
            String[] after = java.util.Arrays.copyOfRange(parts, k + 1, parts.length);
            if (after.length < 2) continue;
            String stem = after[after.length - 1].split("\\.", -1)[0];
            String std;
            if (after[0].equalsIgnoreCase("weapon") && after.length >= 3) {
                std = "weapon/" + after[1] + "/" + stem;
            } else {
                List<String> s = new ArrayList<>(java.util.Arrays.asList(parts).subList(0, k));
                s.addAll(java.util.Arrays.asList(after).subList(0, after.length - 1));
                std = String.join("/", s);
            }
            String customDir = null, customName = null;
            Matcher m = STRINGS.matcher(new String(data, StandardCharsets.ISO_8859_1));
            while (m.find()) {
                String t = new String(data, m.start(), m.end() - m.start(), StandardCharsets.UTF_16LE);
                t = t.replace('\\', '/');
                if (!t.toLowerCase(Locale.ROOT).endsWith(".mesh") || !t.contains("/")) continue;
                int slash = t.lastIndexOf('/');
                String d = t.substring(0, slash), name = t.substring(slash + 1);
                String lastDir = d.substring(d.lastIndexOf('/') + 1);
                String base = name.substring(0, name.length() - 5);
                boolean standard = WEAPON_DIR.matcher(lastDir).matches() && lastDir.length() >= 3
                        && base.endsWith(lastDir.substring(lastDir.length() - 3));
                if (standard) continue;
                customDir = d + "/";
                customName = base;
                break;
            }
            if (customDir == null) continue;
            String prefix = (customDir + customName + ".").toLowerCase(Locale.ROOT);
            for (Map.Entry<String, String> e : lowmap.entrySet())
                if (e.getKey().startsWith(prefix)) {
                    String orig = e.getValue();
                    String ext = orig.substring(customDir.length() + customName.length());
                    mapping.put(orig, (std + "/" + stem + ext).toLowerCase(Locale.ROOT));
                }
        }
        return mapping;
    }

    static boolean isMaterial(String rel) {
        return MDF2.matcher(rel.toLowerCase(Locale.ROOT)).find();
    }

    // Spaces in material paths to "_", PC backslashes to "/" (same length)
    static byte[] fixMaterial(byte[] data) {
        return subUtf16(data, 4, t -> {
            if ((t.contains("/") || t.contains("\\")) && TEXTURE_PATH.matcher(t).find() && (t.contains(" ") || t.contains("\\")))
                return t.replace(' ', '_').replace('\\', '/').getBytes(StandardCharsets.UTF_16LE);
            return null;
        });
    }

    private static byte[] subUtf16(byte[] data, int minChars, Function<String, byte[]> fix) {
        String s = new String(data, StandardCharsets.ISO_8859_1);
        Matcher m = Pattern.compile("(?:[\\x20-\\x7e]\\x00){" + minChars + ",}").matcher(s);
        java.io.ByteArrayOutputStream out = null;
        int last = 0;
        while (m.find()) {
            byte[] old = java.util.Arrays.copyOfRange(data, m.start(), m.end());
            byte[] nw = fix.apply(new String(old, StandardCharsets.UTF_16LE));
            if (nw == null) continue;
            if (out == null) out = new java.io.ByteArrayOutputStream(data.length);
            out.write(data, last, m.start() - last);
            out.write(nw, 0, nw.length);
            last = m.end();
        }
        if (out == null) return data;
        out.write(data, last, data.length - last);
        return out.toByteArray();
    }
}
