package io.github.iamwilmar.mhriseport;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.List;
import java.util.Map;
import java.util.Properties;
import java.util.TreeMap;

// Materialize the data folder's natives tree as two ordinary, independently switchable mods.
final class LooseNatives {
    static final String SWITCH_MOD = "00 Loose natives (Switch)";
    static final String PC_MOD = "00 Loose natives (PC)";
    private static final String MANIFEST = ".loose-natives.manifest";

    private LooseNatives() {}

    static File source(File data) {
        File root = new File(data, "natives");
        if (root.isDirectory()) return root;
        File[] matches = data.listFiles(f -> f.getName().equalsIgnoreCase("natives") && f.isDirectory());
        return matches == null || matches.length == 0 ? null : matches[0];
    }

    static boolean hasMirrors(File data) {
        File mods = ModFiles.modsDir(data);
        return new File(mods, SWITCH_MOD + "/" + MANIFEST).isFile()
                || new File(mods, PC_MOD + "/" + MANIFEST).isFile();
    }

    static void sync(File data, File source) throws IOException {
        File mods = ModFiles.modsDir(data);
        Map<String, File> nsw = new TreeMap<>(String.CASE_INSENSITIVE_ORDER);
        Map<String, File> pc = new TreeMap<>(String.CASE_INSENSITIVE_ORDER);
        if (source != null) {
            for (File child : children(source)) {
                String name = child.getName();
                if (child.isDirectory() && name.equalsIgnoreCase("STM")) {
                    collect(child, "natives/STM/", pc);
                } else if (child.isDirectory() && name.equalsIgnoreCase("NSW")) {
                    collect(child, "", nsw);
                } else {
                    collect(child, name, nsw);
                }
            }
        }
        syncMod(data, mods, SWITCH_MOD, nsw);
        syncMod(data, mods, PC_MOD, pc);
    }

    private static File[] children(File dir) throws IOException {
        File[] files = dir.listFiles(f -> !f.getName().startsWith(".") && !f.getName().equalsIgnoreCase("desktop.ini")
                && !f.getName().equalsIgnoreCase("Thumbs.db") && !Files.isSymbolicLink(f.toPath()));
        if (files == null) throw new IOException("Cannot read " + dir);
        return files;
    }

    private static void collect(File file, String path, Map<String, File> files) throws IOException {
        if (file.isDirectory()) {
            String prefix = path.isEmpty() || path.endsWith("/") ? path : path + "/";
            for (File child : children(file)) collect(child, prefix + child.getName(), files);
        } else if (file.isFile() && files.put(path, file) != null) {
            throw new IOException("Duplicate natives file: " + path);
        }
    }

    private static void syncMod(File data, File mods, String name, Map<String, File> files) throws IOException {
        if (new File(mods, "#" + name).isDirectory()) return;
        File mod = new File(mods, name);
        Path manifest = new File(mod, MANIFEST).toPath();
        boolean managed = Files.isRegularFile(manifest);
        if (files.isEmpty()) {
            if (managed && !ModFiles.deleteTree(mod)) throw new IOException("Cannot remove " + mod);
            return;
        }
        if (!managed && mod.exists()) throw new IOException("Mod name already in use: " + name);
        Properties before = new Properties(), now = new Properties();
        if (managed) {
            try (InputStream in = Files.newInputStream(manifest)) { before.load(in); }
        }
        for (Map.Entry<String, File> e : files.entrySet()) {
            File f = e.getValue();
            now.setProperty(e.getKey(), f.length() + ":" + f.lastModified());
        }
        Files.createDirectories(mods.toPath());
        File work = Files.createTempDirectory(mods.toPath(), ".pak-work-").toFile();
        try {
            File ready = managed ? mod : new File(work, "ready");
            File romfs = new File(ready, "romfs");
            Files.createDirectories(romfs.toPath());
            if (name.equals(PC_MOD)) {
                now.setProperty("conversion", "2");
                List<File> paks = PakSlotManager.listModPaks(romfs);
                if (paks.size() > 1) throw new IOException("Unexpected extra PAK in " + mod);
                if (paks.size() == 1 && now.equals(before)) return;
                File game = PcLooseMod.romfs(data);
                File target = paks.isEmpty() ? new File(romfs, PcLooseMod.name(PcLooseMod.nextSlot(data, game)))
                        : paks.get(0);
                File pak = new File(work, "converted.pak");
                PcLooseMod.convert(PcLooseMod.select(files), game, work, pak);
                if (!managed) PakSlotManager.writeManaged(ready, "pc-loose", PakSlotManager.nextOrder(data));
                replace(pak.toPath(), target.toPath());
            } else {
                Path root = new File(romfs, "natives/NSW").toPath();
                for (Map.Entry<String, File> e : files.entrySet()) {
                    String path = e.getKey();
                    Path dest = root.resolve(path);
                    if (now.get(path).equals(before.get(path)) && Files.isRegularFile(dest)
                            && Files.size(dest) == e.getValue().length()) continue;
                    Files.createDirectories(dest.getParent());
                    Path tmp = new File(work, "copy").toPath();
                    Files.copy(e.getValue().toPath(), tmp);
                    replace(tmp, dest);
                }
                for (String old : before.stringPropertyNames()) {
                    if (files.containsKey(old)) continue;
                    Path gone = root.resolve(old).normalize();
                    if (!gone.startsWith(root) || gone.equals(root)) throw new IOException("Invalid natives path: " + old);
                    Files.deleteIfExists(gone);
                }
                if (now.equals(before)) return;
            }
            Path tmp = new File(work, "manifest").toPath();
            try (OutputStream out = Files.newOutputStream(tmp)) { now.store(out, null); }
            replace(tmp, new File(ready, MANIFEST).toPath());
            if (!managed) Files.move(ready.toPath(), mod.toPath());
        } finally {
            ModFiles.deleteTree(work);
        }
    }

    private static void replace(Path tmp, Path target) throws IOException {
        Files.move(tmp, target, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
    }
}
