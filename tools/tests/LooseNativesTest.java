package io.github.iamwilmar.mhriseport;

import java.io.File;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.FileTime;
import java.util.Arrays;
import java.util.List;

public final class LooseNativesTest {
    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    private static void sync(File data) throws Exception {
        String warning = ModFiles.prepareForLaunch(data, LooseNatives.source(data));
        if (warning != null) throw new AssertionError(warning);
    }

    private static Path write(Path path, String text) throws Exception {
        Files.createDirectories(path.getParent());
        return Files.writeString(path, text);
    }

    public static void main(String[] args) throws Exception {
        Path root = Files.createTempDirectory(Path.of(args[0]), "natives-");
        File data = root.toFile();
        Path source = root.resolve("NaTiVeS");
        Path mod = root.resolve("mods").resolve(LooseNatives.SWITCH_MOD);
        Path pc = root.resolve("mods").resolve(LooseNatives.PC_MOD);
        Path dest = mod.resolve("romfs/natives/NSW");
        Path game = write(root.resolve("romfs/re_chunk_000.pak"), "");
        RisePak.write(game.toFile(), java.util.Collections.emptyMap());
        Path sw = write(source.resolve("nsw/enemy/test.user.2"), "switch");
        Path legacy = write(source.resolve("gui/icon"), "icon");
        Path stm = write(source.resolve("StM/Player/Test.user.2"), "pc");
        write(source.resolve("StM/desktop.ini"), "ignore");
        sync(data);
        check(Files.readString(dest.resolve("enemy/test.user.2")).equals("switch"), "Switch path");
        check(Files.readString(dest.resolve("gui/icon")).equals("icon"), "unprefixed Switch path");
        check(!Files.exists(dest.resolve("StM")), "PC input leaked into Switch tree");
        Path pak = pc.resolve("romfs").resolve(PcLooseMod.name(1));
        List<RisePak.Entry> entries = RisePak.list(pak.toFile());
        check(entries.size() == 1 && entries.get(0).key == RisePak.hash("natives/NSW/player/test.user.2"), "PC path");
        long order = PakSlotManager.readOrder(pc.toFile());
        check(order > 0, "missing patch order");
        FileTime stamp = FileTime.fromMillis(1600000000000L);
        Files.setLastModifiedTime(pak, stamp);
        Files.setLastModifiedTime(dest.resolve("gui/icon"), stamp);
        sync(data);
        check(Files.getLastModifiedTime(pak).equals(stamp), "rebuilt unchanged PAK");
        check(Files.getLastModifiedTime(dest.resolve("gui/icon")).equals(stamp), "recopied unchanged file");

        ModFiles.Mod switchMod = ModFiles.list(data).stream().filter(m -> m.name.equals(LooseNatives.SWITCH_MOD))
                .findFirst().orElseThrow();
        check(ModFiles.setOn(switchMod, false), "disable");
        Files.delete(legacy);
        write(sw, "switch changed");
        write(stm, "pc changed");
        sync(data);
        check(!Files.exists(mod) && Files.exists(switchMod.dir.toPath().resolve("romfs/natives/NSW/gui/icon")),
                "disabled mirror was modified");
        check(PakSlotManager.readOrder(pc.toFile()) == order && RisePak.list(pak.toFile()).get(0).size == 10,
                "PC update changed order or left stale data");
        check(ModFiles.setOn(switchMod, true), "enable");
        sync(data);
        check(!Files.exists(dest.resolve("gui/icon")), "removed source still mirrored");
        check(Files.readString(dest.resolve("enemy/test.user.2")).equals("switch changed"), "stale mirror");

        byte[] previous = Files.readAllBytes(pak);
        Path bad = write(source.resolve("StM/broken.tex.28"), "broken");
        check(ModFiles.prepareForLaunch(data, source.toFile()) != null, "conversion failure hidden");
        check(Arrays.equals(previous, Files.readAllBytes(pak)), "failed conversion destroyed the installed patch");
        Files.delete(bad);
        check(Files.readString(stm).equals("pc changed"), "source modified");
        Files.move(source, root.resolve("saved"));
        sync(data);
        check(!Files.exists(mod) && !Files.exists(pc), "orphaned mirrors");

        Path original = write(mod.resolve("romfs/keep"), "own files");
        write(source.resolve("NSW/test"), "new");
        check(ModFiles.prepareForLaunch(data, source.toFile()) != null, "mod name collision ignored");
        check(Files.readString(original).equals("own files"), "unmanaged mod overwritten");
    }
}
