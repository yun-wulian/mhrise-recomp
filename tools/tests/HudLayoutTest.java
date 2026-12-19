package io.github.iamwilmar.mhriseport;

import java.io.File;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;

public final class HudLayoutTest {
    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    public static void main(String[] args) throws Exception {
        File dir = Files.createTempDirectory(Path.of(args[0]), "hud-layout-").toFile();
        Ini ini = new Ini(dir);
        HudLayout hud = new HudLayout(ini, dir);
        check(!hud.enabled());
        ini.setOn("sgsr", true);
        hud.setEnabled(true);
        hud.setEditing(true);
        Path parts = dir.toPath().resolve("hud_parts.txt");
        Files.writeString(parts, "canvas 1920 1200\npart hp 100 200 300 240 200 220\n");
        HudLayout.Part hp = hud.onScreen().get(0);
        check(hud.canvasWidth == 1920 && hud.canvasHeight == 1200);
        hp.dx = 30;
        hp.dy = -10;
        hp.width = 150;
        hp.height = 50;
        hud.save(hp);
        check(Arrays.equals(hud.onScreen().get(0).placed(), new float[] {80, 200, 380, 220}));
        hud.setEditing(false);
        check(!Files.exists(parts) && !ini.on("hud_parts_editing"));
        hud.setEnabled(false);
        HudLayout again = new HudLayout(new Ini(dir), dir);
        check(!again.enabled() && again.saved("hp").dx == 30);
        HudLayout.Part map = again.saved("minimap");
        map.resize(4, 100, 100);
        check(map.width == 300 && map.height == 300);
        again.save(map);
        again.reset(map);
        check(again.saved("minimap").isDefault() && !again.saved("hp").isDefault());
        again.resetAll();
        check(new Ini(dir).on("sgsr") && new Ini(dir).get("hud_part.hp") == null);
    }
}
