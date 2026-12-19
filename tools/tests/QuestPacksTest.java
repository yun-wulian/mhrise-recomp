package io.github.iamwilmar.mhriseport;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.LinkedHashMap;
import java.util.Map;

// Run using app_process with a scratch directory to exercise Android's org.json implementation.
public final class QuestPacksTest {
    private static File json(File root, String text) throws IOException {
        File f = File.createTempFile("src", ".json", root);
        Files.write(f.toPath(), text.getBytes(StandardCharsets.UTF_8));
        return f;
    }

    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    public static void main(String[] args) throws Exception {
        File data = Files.createTempDirectory(new File(args[0]).toPath(), "quests-").toFile();
        Map<String, File> files = new LinkedHashMap<>();
        files.put("metadata.json", json(data, "{}"));
        files.put("invalid.json", json(data, "{\"QuestID\":\"abc\",\"QuestData\":{}}"));
        files.put("fraction.json", json(data, "{\"QuestID\":12.5,\"QuestData\":{}}"));
        try {
            QuestPacks.install(files, "Invalid", data);
            throw new AssertionError("accepted invalid quests");
        } catch (IOException expected) {
            check(!QuestPacks.any(data), "invalid pack was installed");
        }
        files.put("one/test.JSON", json(data, "\uFEFF{\"QuestID\":12,\"QuestText\":{\"QuestInfo\":["
                + "{\"Language\":\"ENG\",\"Name\":\"<BOLD>Demo</BOLD>\"}]}}"));
        files.put("two/test.JSON", json(data, "{\"QuestID\":13,\"QuestData\":{}}"));
        files.put("locations.json", json(data, "{\"Map\":1,\"Setters\":[]}"));
        QuestPacks.install(files, "Pack", data);
        check(QuestPacks.any(data), "no quests");
        QuestPacks.Pack p = QuestPacks.list(data).get(0);
        check(p.on && p.spawns == 1 && p.quests.size() == 2, "classification");
        check(p.quests.get(0).id == 12 && "Demo".equals(p.quests.get(0).name), "BOM or text");
        check(p.quests.get(1).id == 13 && p.quests.get(1).on, "name collision");
        check(QuestPacks.setOn(p.quests.get(0), false), "disable quest");
        p = QuestPacks.list(data).get(0);
        check(!p.quests.get(0).on && QuestPacks.setOn(p, false), "disable pack");
        check(!QuestPacks.any(data), "disabled pack requested a Lua runtime");
        QuestPacks.install(files, "Pack", data);
        var packs = QuestPacks.list(data);
        check(packs.size() == 2 && !packs.get(0).on && "Pack (2)".equals(packs.get(1).name), "disabled pack overwritten");
        check(QuestPacks.clashes(packs).isEmpty(), "disabled pack clash");
        check(QuestPacks.setOn(packs.get(0), true), "enable pack");
        packs = QuestPacks.list(data);
        var clashes = QuestPacks.clashes(packs);
        check(clashes.size() == 1 && clashes.get(13L).size() == 2, "active ID clash");
        check(QuestPacks.setOn(packs.get(0).quests.get(0), true), "enable quest");
        check(QuestPacks.clashes(QuestPacks.list(data)).size() == 2, "enabled duplicate missing");
        for (QuestPacks.Pack pack : packs) check(QuestPacks.delete(pack), "delete pack");
        check(!QuestPacks.any(data) && files.get("locations.json").isFile(), "source changed");
        System.out.println("Quest import, spawns, pack toggles, collisions and removal passed");
    }
}
