package io.github.iamwilmar.mhriseport;

import android.content.ContentResolver;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

// Custom quests for the built-in Quest Loader (Settings → Mods & cheats → Custom quests). Each import is a pack, a folder
// in <data>/quests: its quests (*.json) at the top and their spawns in spawn/stage, where the runtime's quest_loader.cpp
// reads them, as PC's Quest Loader reads reframework/quests. A .json goes where its contents say, wherever it was in the
// zip or folder: a quest has a QuestID and its QuestData or QuestText, a spawn its Map and Setters; any other .json is
// left out. A pack is off with a '#' before its folder's name (as mods are), a single quest with .off after its file's.
final class QuestPacks {
    private static final String OFF = ".off";
    private static final long MAX_JSON = 8 << 20;  // (quest files are a few dozen KB)

    static final class Quest {
        final File file;
        final long id;
        final String name;
        final boolean on;

        Quest(File file, long id, String name, boolean on) {
            this.file = file;
            this.id = id;
            this.name = name;
            this.on = on;
        }
    }

    static final class Pack {
        final File dir;
        final String name;
        final boolean on;
        final List<Quest> quests = new ArrayList<>();
        int spawns;

        Pack(File dir) {
            this.dir = dir;
            on = !dir.getName().startsWith("#");
            name = on ? dir.getName() : dir.getName().substring(1);
        }
    }

    static File dir(File data) {
        return new File(data, "quests");
    }

    private static boolean containsQuests(File root) {
        return new File(root, "quests").isDirectory() || new File(root, "data/quests").isDirectory()
                || new File(root, "data/quest_icon_mappings.json").isFile();
    }

    static boolean any(File data) {
        if (containsQuests(new File(data, "reframework"))) return true;
        for (ModFiles.Mod m : ModFiles.list(data))
            if (m.on && containsQuests(new File(m.dir, "reframework"))) return true;
        File[] dirs = dir(data).listFiles(f -> f.isDirectory() && !f.getName().startsWith(".") && !f.getName().startsWith("#"));
        return dirs != null && dirs.length > 0;
    }

    static List<Pack> list(File data) {
        List<Pack> out = new ArrayList<>();
        File[] dirs = dir(data).listFiles(File::isDirectory);
        if (dirs == null) return out;
        for (File d : dirs) {
            if (d.getName().startsWith(".")) continue;
            Pack p = new Pack(d);
            File[] files = d.listFiles(File::isFile);
            if (files != null)
                for (File f : files) {
                    String n = f.getName().toLowerCase(Locale.ROOT);
                    boolean on = n.endsWith(".json");
                    if (!on && !n.endsWith(".json" + OFF)) continue;
                    JSONObject j = read(f);
                    if (j == null || kind(j) != 1) continue;
                    p.quests.add(new Quest(f, j.optLong("QuestID"), questName(j), on));
                }
            p.quests.sort((a, b) -> Long.compare(a.id, b.id));
            File[] spawns = new File(d, "spawn/stage").listFiles(f -> f.getName().toLowerCase(Locale.ROOT).endsWith(".json"));
            p.spawns = spawns == null ? 0 : spawns.length;
            out.add(p);
        }
        out.sort((a, b) -> a.name.compareToIgnoreCase(b.name));
        return out;
    }

    static synchronized boolean setOn(Pack p, boolean on) {
        if (p.on == on) return true;
        File dest = new File(p.dir.getParentFile(), (on ? "" : "#") + p.name);
        return !dest.exists() && p.dir.renameTo(dest);
    }

    static synchronized boolean setOn(Quest q, boolean on) {
        if (q.on == on) return true;
        String n = q.file.getName();
        File dest = new File(q.file.getParentFile(), on ? n.substring(0, n.length() - OFF.length()) : n + OFF);
        return !dest.exists() && q.file.renameTo(dest);
    }

    static synchronized boolean delete(Pack p) {
        return ModFiles.deleteTree(p.dir);
    }

    // Quests in more than one pack that's on, by ID: only one of them can be at the counter
    static Map<Long, List<String>> clashes(List<Pack> packs) {
        Map<Long, List<String>> by = new LinkedHashMap<>();
        for (Pack p : packs) {
            if (!p.on) continue;
            for (Quest q : p.quests)
                if (q.on) by.computeIfAbsent(q.id, k -> new ArrayList<>()).add(p.name);
        }
        by.values().removeIf(l -> l.size() < 2);
        return by;
    }

    // ---- adding ---------------------------------------------------------------------------------------------------------

    // Picked files: .json quests and spawns, or archives (zip, 7z, rar, tar) holding them. All of them make one pack.
    static String importFiles(ContentResolver cr, List<Uri> uris, File data) throws IOException {
        File work = workDir(data);
        try {
            Map<String, File> files = new LinkedHashMap<>();
            String first = null;
            int n = 0;
            for (Uri uri : uris) {
                String name = ModFiles.displayName(cr, uri);
                if (first == null) first = name;
                File copy = new File(work, "in" + n++);
                try (InputStream in = cr.openInputStream(uri)) {
                    if (in == null) throw new IOException("can't open " + name);
                    Files.copy(in, copy.toPath());
                }
                if (name.toLowerCase(Locale.ROOT).endsWith(".json")) files.put(n + "/" + name, copy);
                else {
                    File unpacked = new File(work, "x" + n);
                    Files.createDirectory(unpacked.toPath());
                    for (Map.Entry<String, File> e : ModArchive.unpack(copy, unpacked).entrySet())
                        files.put(n + "/" + name + "/" + e.getKey(), e.getValue());
                }
            }
            String pack = bare(first == null ? "Quests" : first);
            if (uris.size() > 1 && first != null && first.toLowerCase(Locale.ROOT).endsWith(".json"))
                pack = pack + " +" + (uris.size() - 1);
            return install(files, pack, data);
        } finally {
            ModFiles.deleteTree(work);
        }
    }

    // A folder picked whole (its subfolders too)
    static String importFolder(ContentResolver cr, Uri tree, File data) throws IOException {
        File work = workDir(data);
        try {
            Map<String, File> files = new LinkedHashMap<>();
            String doc = DocumentsContract.getTreeDocumentId(tree);
            String name = doc.substring(doc.lastIndexOf(doc.contains("/") ? '/' : ':') + 1);
            walk(cr, tree, doc, "", 0, files, work);
            return install(files, bare(name), data);
        } finally {
            ModFiles.deleteTree(work);
        }
    }

    private static void walk(ContentResolver cr, Uri tree, String doc, String path, int depth, Map<String, File> out,
                             File work) throws IOException {
        List<String[]> found = new ArrayList<>();
        try (Cursor c = cr.query(DocumentsContract.buildChildDocumentsUriUsingTree(tree, doc),
                new String[] {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                        DocumentsContract.Document.COLUMN_MIME_TYPE}, null, null, null)) {
            while (c != null && c.moveToNext()) found.add(new String[] {c.getString(0), c.getString(1), c.getString(2)});
        } catch (RuntimeException e) {
            throw new IOException("can't read that folder");
        }
        for (String[] k : found) {
            if (DocumentsContract.Document.MIME_TYPE_DIR.equals(k[2])) {
                if (depth >= 64) throw new IOException("Quest folder nesting limit exceeded");
                walk(cr, tree, k[0], path + k[1] + "/", depth + 1, out, work);
            } else if (k[1].toLowerCase(Locale.ROOT).endsWith(".json")) {
                File copy = new File(work, "f" + out.size());
                try (InputStream s = cr.openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, k[0]))) {
                    if (s == null) throw new IOException("Cannot read " + k[1]);
                    Files.copy(s, copy.toPath());
                }
                out.put(path + k[1], copy);
            }
        }
    }

    static synchronized String install(Map<String, File> files, String name, File data) throws IOException {
        List<Map.Entry<String, File>> quests = new ArrayList<>(), spawns = new ArrayList<>();
        int other = 0;
        for (Map.Entry<String, File> e : files.entrySet()) {
            if (!e.getKey().toLowerCase(Locale.ROOT).endsWith(".json")) continue;
            JSONObject j = read(e.getValue());
            int k = j == null ? 0 : kind(j);
            if (k == 1) quests.add(e);
            else if (k == 2) spawns.add(e);
            else other++;
        }
        if (quests.isEmpty() && spawns.isEmpty())
            throw new IOException(other > 0 ? "its .json files aren't Quest Loader quests" : "no quest files (.json) in it");
        File packs = dir(data);
        Files.createDirectories(packs.toPath());
        File dest = new File(packs, name);
        for (int i = 2; dest.exists() || new File(packs, "#" + dest.getName()).exists(); i++)
            dest = new File(packs, name + " (" + i + ")");
        File staging = workDir(data);
        try {
            File stage = new File(staging, "spawn/stage");
            if (!spawns.isEmpty()) Files.createDirectories(stage.toPath());
            for (Map.Entry<String, File> e : quests) copy(e, staging);
            for (Map.Entry<String, File> e : spawns) copy(e, stage);
            Files.move(staging.toPath(), dest.toPath());
        } finally {
            if (staging.exists()) ModFiles.deleteTree(staging);
        }
        String done = dest.getName() + ", " + quests.size() + " quest(s)";
        if (!spawns.isEmpty()) done += ", " + spawns.size() + " spawn file(s)";
        if (other > 0) done += "; " + other + " other .json file(s) left out";
        return done;
    }

    private static void copy(Map.Entry<String, File> e, File into) throws IOException {
        String n = e.getKey().substring(e.getKey().lastIndexOf('/') + 1);
        if (n.startsWith("#") || n.startsWith(".")) n = bare(n) + ".json";
        File to = new File(into, n);
        for (int i = 2; to.exists(); i++) to = new File(into, bare(n) + " (" + i + ").json");
        Files.copy(e.getValue().toPath(), to.toPath());
    }

    // ---- reading --------------------------------------------------------------------------------------------------------

    private static JSONObject read(File f) {
        if (f.length() > MAX_JSON) return null;
        try {
            String text = new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8);
            if (text.startsWith("﻿")) text = text.substring(1);  // (editors on Windows save quests with one)
            return new JSONObject(text);
        } catch (IOException | JSONException e) {
            return null;
        }
    }

    // 1 a quest, 2 a spawn, 0 something else
    private static int kind(JSONObject j) {
        double id = j.optDouble("QuestID", Double.NaN);
        if (id == (int) id && (j.optJSONObject("QuestData") != null || j.optJSONObject("QuestText") != null)) return 1;
        if (j.has("Map") && j.optJSONArray("Setters") != null) return 2;
        return 0;
    }

    // Its name in English, or in the first language it has
    private static String questName(JSONObject j) {
        JSONObject text = j.optJSONObject("QuestText");
        JSONArray info = text == null ? null : text.optJSONArray("QuestInfo");
        String any = null;
        for (int i = 0; info != null && i < info.length(); i++) {
            JSONObject o = info.optJSONObject(i);
            if (o == null) continue;
            String n = o.optString("Name", "").trim();
            if (n.isEmpty()) continue;
            n = n.replaceAll("<[^>]*>", "").trim();  // (the game's text tags: <COLOR …>, <BOLD> and the like)
            if (n.isEmpty()) continue;
            if ("ENG".equalsIgnoreCase(o.optString("Language"))) return n;
            if (any == null) any = n;
        }
        return any != null ? any : "Quest " + j.optLong("QuestID");
    }

    private static String bare(String name) {
        int dot = name.lastIndexOf('.');
        String b = (dot > 0 ? name.substring(0, dot) : name).replaceAll("[\\\\/:*?\"<>|]", "_").trim();
        while (b.startsWith("#") || b.startsWith(".")) b = b.substring(1);
        return b.isEmpty() ? "Quests" : b;
    }

    private static File workDir(File data) throws IOException {
        File packs = dir(data);
        Files.createDirectories(packs.toPath());
        return Files.createTempDirectory(packs.toPath(), ".import-").toFile();
    }
}
