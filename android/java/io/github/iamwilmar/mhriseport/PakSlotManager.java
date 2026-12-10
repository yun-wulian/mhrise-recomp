package io.github.iamwilmar.mhriseport;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.*;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

// Decoupled PAK slot management & one-shot onboarding:
// 1. One-shot onboarding (ensureManaged): inspects any unmanaged enabled PAK mod folder ONCE,
//    converts PC PAKs in-place (overwriting, no backup bloat), and writes .rise-pak-managed so
//    subsequent launches skip conversion in O(1).
// 2. Delta-only slot sorting (syncSlots): checks mods/.rise-slot-state snapshot against current
//    enabled PAK folders; returns immediately with zero renames unless mods were added, removed,
//    toggled, or externally modified.
final class PakSlotManager {
    static final String MANAGED_MARKER = ".rise-pak-managed";
    static final String STATE_FILE = ".rise-slot-state";
    static final Pattern PATCH =
            Pattern.compile("re_chunk_000\\.pak\\.patch_([0-9]{3})\\.pak", Pattern.CASE_INSENSITIVE);

    static boolean isManaged(File modDir) {
        return new File(modDir, MANAGED_MARKER).isFile() || new File(modDir, PcLooseMod.MARKER).isFile();
    }

    static long readOrder(File modDir) {
        File managed = new File(modDir, MANAGED_MARKER);
        if (managed.isFile()) {
            try {
                for (String line : Files.readAllLines(managed.toPath(), StandardCharsets.UTF_8)) {
                    if (line.startsWith("order=")) {
                        return Long.parseLong(line.substring("order=".length()).trim());
                    }
                }
            } catch (IOException | NumberFormatException ignored) {
                // Fall through to legacy markers.
            }
        }
        File legacy = new File(modDir, PcLooseMod.MARKER);
        if (!legacy.isFile())
            legacy = new File(modDir, PcLooseMod.LUA_ORDER);
        if (legacy.isFile()) {
            try {
                String v = new String(Files.readAllBytes(legacy.toPath()), StandardCharsets.UTF_8).trim();
                return Long.parseLong(v);
            } catch (IOException | NumberFormatException ignored) {
                return Long.MIN_VALUE;
            }
        }
        return Long.MIN_VALUE;
    }

    static void writeManaged(File modDir, String kind, long order) throws IOException {
        String body = "version=1\nkind=" + kind + "\norder=" + order + "\n";
        Files.write(new File(modDir, MANAGED_MARKER).toPath(), body.getBytes(StandardCharsets.UTF_8));
    }

    static long nextOrder(File data) {
        long latest = 0;
        for (ModFiles.Mod m : ModFiles.list(data)) {
            long o = readOrder(m.dir);
            if (o > latest) latest = o;
            int p = maxPatchIn(new File(m.dir, "romfs"));
            if (p > latest) latest = p;
        }
        return latest + 1;
    }

    static void markDirty(File data) {
        if (data == null) return;
        File state = new File(ModFiles.modsDir(data), STATE_FILE);
        if (state.isFile())
            state.delete();
    }

    static void cleanupStaleWorkDirs(File data) {
        File mods = ModFiles.modsDir(data);
        File[] kids = mods.listFiles();
        if (kids == null) return;
        for (File k : kids) {
            String n = k.getName();
            if (k.isDirectory() && (n.startsWith(".import-") || n.startsWith(".pak-work-") || n.startsWith(".pending-"))) {
                deleteTree(k);
            }
        }
    }

    // One-shot onboarding: only touches enabled PAK mod folders that don't yet have .rise-pak-managed.
    // Already-managed folders are skipped in O(1). Overwrites converted PC PAKs in-place (no backups).
    static boolean ensureManaged(File data) throws IOException {
        List<ModFiles.Mod> mods = ModFiles.list(data);
        List<ModFiles.Mod> needOnboarding = new ArrayList<>();
        List<ModFiles.Mod> legacyLoose = new ArrayList<>();
        int maxPatch = 0;
        for (ModFiles.Mod m : mods) {
            File romfs = new File(m.dir, "romfs");
            List<File> paks = listModPaks(romfs);
            if (paks.isEmpty()) continue;
            maxPatch = Math.max(maxPatch, maxPatchIn(romfs));
            if (new File(m.dir, MANAGED_MARKER).isFile())
                continue;
            if (new File(m.dir, PcLooseMod.MARKER).isFile())
                legacyLoose.add(m);
            else if (m.on)
                needOnboarding.add(m);
        }
        if (needOnboarding.isEmpty() && legacyLoose.isEmpty())
            return false;

        File gameRomfs = tryRomfs(data);
        boolean changed = false;
        long nextOrd = Math.max(nextOrder(data), maxPatch + 1L);

        // First onboard unmanaged enabled PAK folders once.
        for (ModFiles.Mod m : needOnboarding) {
            File romfs = new File(m.dir, "romfs");
            List<File> paks = listModPaks(romfs);
            int patchNo = minPatchIn(paks);
            long assignedOrder = patchNo > 0 ? patchNo : nextOrd++;
            String kind = "ns-pak";

            if (gameRomfs != null) {
                File work = Files.createTempDirectory(ModFiles.modsDir(data).toPath(), ".pak-work-").toFile();
                try {
                    for (File pak : paks) {
                        if (!RisePak.isPak(pak)) continue;
                        File converted = new File(work, "converted-" + pak.getName());
                        PcPakConverter.ConversionResult res =
                                PcPakConverter.inspectAndConvert(pak, gameRomfs, work, converted);
                        if (res.isPcPak) {
                            Files.move(converted.toPath(), pak.toPath(), StandardCopyOption.REPLACE_EXISTING);
                            kind = res.needsConfirmation ? "pc-pak-partial" : "pc-pak";
                        }
                    }
                } finally {
                    deleteTree(work);
                }
            }
            writeManaged(m.dir, kind, assignedOrder);
            changed = true;
        }

        // Upgrade legacy .rise-pc-loose markers once to .rise-pak-managed, preserving their current relative slot.
        for (ModFiles.Mod m : legacyLoose) {
            List<File> paks = listModPaks(new File(m.dir, "romfs"));
            int patchNo = minPatchIn(paks);
            long legacyOrd = readOrder(m.dir);
            long effective = patchNo > 0 ? Math.max(patchNo, legacyOrd) : (legacyOrd > 0 ? legacyOrd : nextOrd++);
            writeManaged(m.dir, "pc-loose", effective);
            changed = true;
        }

        return changed;
    }

    // Decoupled slot sorting: checks lightweight snapshot in mods/.rise-slot-state.
    // Returns false with zero file moves if nothing changed; returns true when re-sorted.
    static boolean syncSlots(File data) throws IOException {
        File gameRomfs = tryRomfs(data);
        if (gameRomfs == null)
            return false;

        int officialMax = maxPatchIn(gameRomfs);
        int firstSlot = Math.max(1, officialMax + 1);

        List<PakFolder> active = collectActiveFolders(data);
        String currentSignature = buildSignature(firstSlot, active);
        File stateFile = new File(ModFiles.modsDir(data), STATE_FILE);
        if (stateFile.isFile()) {
            try {
                String saved = new String(Files.readAllBytes(stateFile.toPath()), StandardCharsets.UTF_8);
                if (saved.equals(currentSignature))
                    return false;
            } catch (IOException ignored) {
                // Re-sort if state file cannot be read.
            }
        }

        // Sort enabled PAK folders stably by (order, folderName).
        active.sort((a, b) -> {
            int c = Long.compare(a.order, b.order);
            return c != 0 ? c : a.dir.getName().compareToIgnoreCase(b.dir.getName());
        });

        int slot = firstSlot;
        for (PakFolder folder : active) {
            List<File> targets = new ArrayList<>(folder.paks.size());
            boolean needsMove = false;
            for (File pak : folder.paks) {
                File dest = new File(folder.romfs, PcLooseMod.name(slot++));
                targets.add(dest);
                if (!pak.equals(dest))
                    needsMove = true;
            }
            if (!needsMove)
                continue;

            // Two-phase rename inside the same folder avoids collisions when shifting multiple PAKs.
            List<File> temps = new ArrayList<>(folder.paks.size());
            for (int i = 0; i < folder.paks.size(); i++) {
                File src = folder.paks.get(i);
                File tmp = new File(folder.romfs, ".slot-tmp-" + i + "-" + src.getName());
                Files.move(src.toPath(), tmp.toPath(), StandardCopyOption.REPLACE_EXISTING);
                temps.add(tmp);
            }
            for (int i = 0; i < temps.size(); i++) {
                Files.move(temps.get(i).toPath(), targets.get(i).toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
            folder.paks = targets;
        }

        File modsDir = ModFiles.modsDir(data);
        if (modsDir.isDirectory()) {
            String finalSignature = buildSignature(firstSlot, active);
            Files.write(stateFile.toPath(), finalSignature.getBytes(StandardCharsets.UTF_8));
        }
        return true;
    }

    // Full launch preparation: clean stale temp dirs -> one-shot onboard -> delta-only sort.
    static void prepareForLaunch(File data) throws IOException {
        cleanupStaleWorkDirs(data);
        boolean onboarded = ensureManaged(data);
        if (onboarded)
            markDirty(data);
        syncSlots(data);
    }

    static List<File> listModPaks(File romfsDir) {
        if (romfsDir == null || !romfsDir.isDirectory())
            return Collections.emptyList();
        File[] files = romfsDir.listFiles(f -> {
            if (!f.isFile()) return false;
            String n = f.getName().toLowerCase(Locale.ROOT);
            if (!n.endsWith(".pak") || n.equals("re_chunk_000.pak") || n.startsWith(".slot-tmp-"))
                return false;
            // Ignore explicitly disabled PAK names like re_chunk_000.pak.patch_017--.pak.
            if (n.contains("--"))
                return false;
            return PATCH.matcher(f.getName()).matches() || RisePak.isPak(f);
        });
        if (files == null || files.length == 0)
            return Collections.emptyList();
        List<File> list = new ArrayList<>(Arrays.asList(files));
        list.sort((a, b) -> {
            int pa = patchNumber(a.getName());
            int pb = patchNumber(b.getName());
            if (pa != pb) return Integer.compare(pa, pb);
            return a.getName().compareToIgnoreCase(b.getName());
        });
        return list;
    }

    private static final class PakFolder {
        final File dir;
        final File romfs;
        final long order;
        List<File> paks;

        PakFolder(File dir, File romfs, long order, List<File> paks) {
            this.dir = dir;
            this.romfs = romfs;
            this.order = order;
            this.paks = paks;
        }
    }

    private static List<PakFolder> collectActiveFolders(File data) {
        List<PakFolder> out = new ArrayList<>();
        long fallbackOrder = 1_000_000L;
        for (ModFiles.Mod m : ModFiles.list(data)) {
            if (!m.on) continue;
            File romfs = new File(m.dir, "romfs");
            List<File> paks = listModPaks(romfs);
            if (paks.isEmpty()) continue;
            long ord = readOrder(m.dir);
            if (ord == Long.MIN_VALUE) {
                int p = minPatchIn(paks);
                ord = p > 0 ? p : fallbackOrder++;
            }
            out.add(new PakFolder(m.dir, romfs, ord, paks));
        }
        return out;
    }

    private static String buildSignature(int firstSlot, List<PakFolder> folders) {
        List<PakFolder> sorted = new ArrayList<>(folders);
        sorted.sort((a, b) -> {
            int c = Long.compare(a.order, b.order);
            return c != 0 ? c : a.dir.getName().compareToIgnoreCase(b.dir.getName());
        });
        StringBuilder sb = new StringBuilder();
        sb.append("first=").append(firstSlot).append('\n');
        for (PakFolder f : sorted) {
            sb.append(f.dir.getName()).append('|').append(f.order).append('|');
            for (int i = 0; i < f.paks.size(); i++) {
                if (i > 0) sb.append(',');
                sb.append(f.paks.get(i).getName());
            }
            sb.append('\n');
        }
        return sb.toString();
    }

    private static File tryRomfs(File data) {
        try {
            return PcLooseMod.romfs(data);
        } catch (IOException e) {
            return null;
        }
    }

    private static int patchNumber(String name) {
        Matcher m = PATCH.matcher(name);
        return m.matches() ? Integer.parseInt(m.group(1)) : Integer.MAX_VALUE;
    }

    private static int minPatchIn(List<File> paks) {
        int min = Integer.MAX_VALUE;
        for (File f : paks) {
            int n = patchNumber(f.getName());
            if (n < min) min = n;
        }
        return min == Integer.MAX_VALUE ? 0 : min;
    }

    private static int maxPatchIn(File dir) {
        if (dir == null || !dir.isDirectory()) return 0;
        File[] files = dir.listFiles();
        if (files == null) return 0;
        int max = 0;
        for (File f : files) {
            Matcher m = PATCH.matcher(f.getName());
            if (m.matches())
                max = Math.max(max, Integer.parseInt(m.group(1)));
        }
        return max;
    }

    private static void deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null)
            for (File k : kids) deleteTree(k);
        f.delete();
    }
}
