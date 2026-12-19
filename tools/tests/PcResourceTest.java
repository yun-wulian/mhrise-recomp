package io.github.iamwilmar.mhriseport;

import java.io.*;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;
import java.util.zip.GZIPOutputStream;

public final class PcResourceTest {
    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    private static byte[] object(int type, int crc) {
        ByteBuffer b = RisePak.le(new byte[70]);
        b.putInt(3, 0x005a5352).putInt(7, 16).putInt(15, 1).putLong(27, 48).putLong(35, 56);
        b.putInt(51, type).putInt(55, crc);
        return b.array();
    }

    public static void main(String[] args) throws Exception {
        Path dir = Files.createTempDirectory(Path.of(args[0]), "resources-");
        File game = Files.createDirectory(dir.resolve("game")).toFile();
        File original = Files.write(dir.resolve("original"), object(42, 88)).toFile();
        String nearby = "player/items/base.user.2", custom = "player/items/mod.user.2";
        RisePak.write(new File(game, "re_chunk_000.pak"), Map.of("natives/NSW/" + nearby, original));
        Map<String, File> input = new TreeMap<>();
        String prefab = "player/prefab/weapon/bow/bow001.pfb.17";
        input.put(prefab, Files.writeString(dir.resolve("pfb"), "weapon/bow/custom/alt.mesh", StandardCharsets.UTF_16LE).toFile());
        File model = Files.writeString(dir.resolve("mesh"), "model").toFile();
        input.put("weapon/bow/custom/alt.mesh.2109148288", model);
        input.put("weapon/bow/custom/alt.mdf2.23", Files.writeString(dir.resolve("material"),
                "player\\bow mod\\test.tex", StandardCharsets.UTF_16LE).toFile());
        input.put(custom, Files.write(dir.resolve("rsz"), object(42, 11)).toFile());
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (GZIPOutputStream out = new GZIPOutputStream(bytes)) {
            out.write((String.join("\n", input.keySet()) + "\n" + nearby + "\n").getBytes(StandardCharsets.UTF_8));
        }
        PcPakConverter.setPathSource(() -> new ByteArrayInputStream(bytes.toByteArray()));
        Map<String,File> output = PcLooseMod.convertEntries(input, game, dir.toFile(), false, null);
        String target = "natives/NSW/weapon/bow/bow001/bow001";
        check(output.size() == 3 && model.equals(output.get(target + ".mesh.2109148288")), "prefab redirect");
        check(Files.readString(output.get(target + ".mdf2.23").toPath(), StandardCharsets.UTF_16LE)
                .equals("player/bow_mod/test.tex"), "material path");
        check(RisePak.le(Files.readAllBytes(output.get("natives/NSW/" + custom).toPath())).getInt(55) == 88, "nearby CRC");
        check(RisePak.le(Files.readAllBytes(dir.resolve("rsz"))).getInt(55) == 11, "input was changed");
        byte[] invalid = object(42, 11);
        RisePak.le(invalid).putLong(27, Long.MAX_VALUE).putLong(35, Long.MAX_VALUE);
        check(RiseRsz.update(invalid, Map.of(42, 88)) == 0, "invalid RSZ table");
        Map<String,File> packed = new TreeMap<>();
        input.forEach((name, file) -> packed.put("natives/STM/" + name, file));
        File src = dir.resolve("pc.pak").toFile(), dst = dir.resolve("out.pak").toFile();
        RisePak.write(src, packed);
        PcPakConverter.inspectAndConvert(src, game, Files.createDirectory(dir.resolve("work")).toFile(), dst);
        List<RisePak.Entry> entries = RisePak.list(dst);
        check(entries.size() == 3, "PC PAK count");
        for (String name : output.keySet())
            check(entries.stream().anyMatch(entry -> entry.key == RisePak.hash(name)), "PC PAK missing " + name);
    }
}
