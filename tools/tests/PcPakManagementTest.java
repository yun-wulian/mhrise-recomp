package io.github.iamwilmar.mhriseport;

import java.io.*;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;

// Desktop JVM integration test exercising:
// 1. Single NS PAK import (no repacking, exact bytes preserved)
// 2. Real PC PAK imports (base dictionary + custom reference harvesting + PC->NS texture conversion)
// 3. Partial PC PAK confirmation flow (cancel cleans up, confirm installs cleanly)
// 4. One-shot onboarding (second launch skips conversion and sorting with zero writes)
// 5. Delta-only slot sorting on disable/enable/delete with zero leftover backup/temp files
public final class PcPakManagementTest {
    private static void assertTrue(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void assertNoStrayTempOrBackups(Path modsDir) throws IOException {
        boolean windows = System.getProperty("os.name", "").toLowerCase(Locale.ROOT).contains("win");
        if (windows) {
            System.gc();
            try { Thread.sleep(50); } catch (InterruptedException ignored) {}
            PakSlotManager.cleanupStaleWorkDirs(modsDir.getParent().toFile());
        }
        try (var stream = Files.walk(modsDir)) {
            stream.forEach(p -> {
                String n = p.getFileName().toString();
                if (n.endsWith(".bak") || n.startsWith(".pending-") || n.startsWith(".slot-tmp-")
                        || n.startsWith(".pak-work-") || (!windows && n.startsWith(".import-"))) {
                    throw new AssertionError("Stray temp/backup file left behind: " + p);
                }
            });
        }
    }

    private static String singlePakName(File modDir) {
        List<File> paks = PakSlotManager.listModPaks(new File(modDir, "romfs"));
        assertTrue(paks.size() == 1, "Expected 1 pak in " + modDir + ", got " + paks.size());
        return paks.get(0).getName();
    }

    public static void main(String[] args) throws Exception {
        File dictGz = new File(args[0]);
        File nsRomfs = new File(args[1]);
        File nsSamplePak = new File(args[2]);
        File pcBasePak = new File(args[3]);
        File pcCustomAppearPak = new File(args[4]);
        File pcPartialPak = new File(args[5]);

        PcPakConverter.setPathSource(() -> new FileInputStream(dictGz));

        Path root = Files.createTempDirectory("pc-pak-mgmt-test-");
        try {
            File data = root.toFile();
            // Point DumpScanner at real Switch romfs + exefs dump (read-only).
            File nsExefs = new File(nsRomfs.getParentFile(), "exefs");
            Files.writeString(new File(data, "rutas.txt").toPath(),
                    "romfs=" + nsRomfs.getAbsolutePath() + "\nexefs=" + nsExefs.getAbsolutePath() + "\n",
                    StandardCharsets.UTF_8);

            // 1. Import NS PAK directly -> must NOT repack (exact byte match), assigned slot 016.
            ModFiles.ImportResult nsRes;
            try (InputStream in = new FileInputStream(nsSamplePak)) {
                nsRes = ModFiles.importArchive(in, "SampleNsMod.pak", data);
            }
            System.out.println("[1] NS PAK: " + nsRes.description);
            assertTrue(!nsRes.needsConfirmation, "NS PAK should not ask confirmation");
            File nsDir = new File(ModFiles.modsDir(data), "SampleNsMod");
            assertTrue(new File(nsDir, PakSlotManager.MANAGED_MARKER).isFile(), "NS PAK missing managed marker");
            assertTrue(singlePakName(nsDir).equals("re_chunk_000.pak.patch_016.pak"),
                    "Expected slot 016, got " + singlePakName(nsDir));
            assertTrue(Arrays.equals(Files.readAllBytes(nsSamplePak.toPath()),
                    Files.readAllBytes(new File(nsDir, "romfs/re_chunk_000.pak.patch_016.pak").toPath())),
                    "NS PAK bytes were modified!");

            // 2. Import PC base PAK (patch_014) -> 100% resolved, slot 017.
            ModFiles.ImportResult pcBaseRes;
            try (InputStream in = new FileInputStream(pcBasePak)) {
                pcBaseRes = ModFiles.importArchive(in, "PcBaseTest.pak", data);
            }
            System.out.println("[2] PC Base PAK: " + pcBaseRes.description);
            assertTrue(!pcBaseRes.needsConfirmation, "PC base PAK should not need confirmation");
            File pcBaseDir = new File(ModFiles.modsDir(data), "PcBaseTest");
            assertTrue(singlePakName(pcBaseDir).equals("re_chunk_000.pak.patch_017.pak"),
                    "Expected slot 017, got " + singlePakName(pcBaseDir));

            // 3. Import PC custom appearance PAK (patch_022: 5 base + 23 custom refs) -> 100% recovered, slot 018.
            ModFiles.ImportResult pcCustomRes;
            try (InputStream in = new FileInputStream(pcCustomAppearPak)) {
                pcCustomRes = ModFiles.importArchive(in, "PcAppearanceCustom.pak", data);
            }
            System.out.println("[3] PC Custom Appearance PAK: " + pcCustomRes.description);
            assertTrue(!pcCustomRes.needsConfirmation, "patch_022 should resolve 100% without confirmation");
            File pcCustomDir = new File(ModFiles.modsDir(data), "PcAppearanceCustom");
            assertTrue(singlePakName(pcCustomDir).equals("re_chunk_000.pak.patch_018.pak"),
                    "Expected slot 018, got " + singlePakName(pcCustomDir));
            // Verify converted textures inside output PAK have Switch tile == 1.
            File outAppearPak = new File(pcCustomDir, "romfs/re_chunk_000.pak.patch_018.pak");
            int nsTexCount = 0;
            File scratch = new File(data, "scratch.tmp");
            for (RisePak.Entry e : RisePak.list(outAppearPak)) {
                if (e.size >= 24) {
                    byte[] h = e.prefix(24, scratch);
                    ByteBuffer b = RisePak.le(h);
                    if (b.getInt(0) == 0x00584554) {
                        assertTrue(b.getInt(20) == 1, "Converted texture is not Switch block-linear (tile!=1)");
                        nsTexCount++;
                    }
                }
            }
            scratch.delete();
            assertTrue(nsTexCount > 0, "Expected converted NS textures in appearance PAK");
            System.out.println("    Verified " + nsTexCount + " converted NS block-linear textures!");

            // 4. Import PC PAK with unresolved entries -> needsConfirmation=true, cancel cleans up, confirm installs!
            ModFiles.ImportResult partialRes;
            try (InputStream in = new FileInputStream(pcPartialPak)) {
                partialRes = ModFiles.importArchive(in, "PcPartialMod.pak", data);
            }
            System.out.println("[4a] PC Partial PAK (pending): " + partialRes.description
                    + " | needsConfirm=" + partialRes.needsConfirmation);
            assertTrue(partialRes.needsConfirmation, "Expected confirmation prompt for partial PC PAK");
            assertTrue(!new File(ModFiles.modsDir(data), "PcPartialMod").exists(),
                    "Pending mod must not appear in mods/ before confirmation");
            ModFiles.cancelPending(partialRes);
            assertNoStrayTempOrBackups(ModFiles.modsDir(data).toPath());

            try (InputStream in = new FileInputStream(pcPartialPak)) {
                partialRes = ModFiles.importArchive(in, "PcPartialMod.pak", data);
            }
            ModFiles.ImportResult confirmed = ModFiles.confirmPending(partialRes, data);
            System.out.println("[4b] PC Partial PAK (confirmed): " + confirmed.description);
            File pcPartialDir = new File(ModFiles.modsDir(data), "PcPartialMod");
            assertTrue(singlePakName(pcPartialDir).equals("re_chunk_000.pak.patch_019.pak"),
                    "Expected slot 019, got " + singlePakName(pcPartialDir));

            // 5. One-shot & delta-only verification: second launch must skip BOTH onboarding and sorting!
            assertTrue(!PakSlotManager.ensureManaged(data), "ensureManaged should skip already-managed mods");
            assertTrue(!PakSlotManager.syncSlots(data), "syncSlots should skip when nothing changed");
            System.out.println("[5] One-shot & delta-only no-op checks passed!");

            // 6. Toggle off slot 017 (PcBaseTest) -> remaining align tightly to 016, 017, 018; no-op after!
            ModFiles.Mod baseMod = ModFiles.list(data).stream()
                    .filter(m -> m.name.equals("PcBaseTest")).findFirst().orElseThrow();
            assertTrue(ModFiles.setOn(baseMod, false), "Disable PcBaseTest failed");
            assertTrue(singlePakName(nsDir).equals("re_chunk_000.pak.patch_016.pak"), "Expected 016");
            assertTrue(singlePakName(pcCustomDir).equals("re_chunk_000.pak.patch_017.pak"),
                    "Expected 017 after disabling 017, got " + singlePakName(pcCustomDir));
            assertTrue(singlePakName(pcPartialDir).equals("re_chunk_000.pak.patch_018.pak"),
                    "Expected 018 after disabling 017, got " + singlePakName(pcPartialDir));
            assertTrue(!PakSlotManager.syncSlots(data), "syncSlots should be no-op after setOn already synced");

            // Re-enable PcBaseTest -> returns to its original relative slot 017!
            assertTrue(ModFiles.setOn(baseMod, true), "Re-enable PcBaseTest failed");
            assertTrue(singlePakName(pcBaseDir).equals("re_chunk_000.pak.patch_017.pak"),
                    "Expected PcBaseTest back at 017, got " + singlePakName(pcBaseDir));
            assertTrue(singlePakName(pcCustomDir).equals("re_chunk_000.pak.patch_018.pak"), "Expected 018");
            assertTrue(singlePakName(pcPartialDir).equals("re_chunk_000.pak.patch_019.pak"), "Expected 019");

            // Delete PcCustomAppearance -> remaining align to 016, 017, 018 with zero residue!
            ModFiles.Mod customMod = ModFiles.list(data).stream()
                    .filter(m -> m.name.equals("PcAppearanceCustom")).findFirst().orElseThrow();
            assertTrue(ModFiles.delete(customMod), "Delete PcAppearanceCustom failed");
            assertTrue(singlePakName(pcPartialDir).equals("re_chunk_000.pak.patch_018.pak"),
                    "Expected 018 after delete, got " + singlePakName(pcPartialDir));
            assertNoStrayTempOrBackups(ModFiles.modsDir(data).toPath());
            System.out.println("[6] Toggle/re-enable/delete delta-only sorting & zero-backup checks passed!");
        } finally {
            try (var stream = Files.walk(root)) {
                stream.sorted(Comparator.reverseOrder()).map(Path::toFile).forEach(File::delete);
            }
        }
    }
}
