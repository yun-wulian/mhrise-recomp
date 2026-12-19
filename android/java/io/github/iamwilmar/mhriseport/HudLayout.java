package io.github.iamwilmar.mhriseport;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

// The HUD layout (Settings → Display → HUD layout): parts of the game's interface the player moved and sized, each one
// of the game's own GUI panels (runtime/src/loader/hud_layout.cpp says which). Kept in mhr.ini as
// hud_part.<id> = "dx,dy,width,height": canvas units, and percent of the game's size about the panel's own pivot.
// While the editor is open (hud_parts_editing = 1) the game writes the parts on the screen to hud_parts.txt: each one's
// box and pivot where the game places it, which is what the editor puts its frames on.
final class HudLayout {
    static final int MIN_SIZE = 30, MAX_SIZE = 300;

    // id, English, Chinese: in hud_layout.cpp's order
    static final String[][] PARTS = {
        {"hp", "HP and stamina", "体力与耐力"},
        {"name", "Name and status", "名字与状态"},
        {"party", "Party", "队伍"},
        {"clock", "Clock", "时钟"},
        {"sharpness", "Sharpness", "斩味"},
        {"minimap", "Minimap", "小地图"},
        {"items", "Item bar", "道具栏"},
        {"shortcuts", "Shortcuts", "快捷指令"},
        {"wirebugs", "Wirebugs", "翔虫"},
        {"target", "Quest target", "任务目标"},
        {"buffs", "Buffs", "增益效果"},
        {"ammo", "Ammo", "弹药"},
        {"switch_skills", "Switch skills", "替换技"},
        {"weapon_gauge", "Weapon gauge", "武器量表"},
        {"frost", "Frost gauge", "寒冷量表"},
        {"riding", "Wyvern riding", "操龙"},
        {"chat", "Chat", "聊天"},
        {"menu", "Menu", "菜单"},
        {"pouch", "Item pouch", "道具袋"},
        {"messages", "Messages", "系统消息"},
        {"quest_info", "Quest info", "任务信息"},
    };

    static final class Part {
        final String id;
        float x0, y0, x1, y1, px, py;  // where the game puts it, and the point it scales about
        int dx, dy, width = 100, height = 100;

        Part(String id) {
            this.id = id;
        }

        boolean isDefault() {
            return dx == 0 && dy == 0 && width == 100 && height == 100;
        }

        // Both sizes by the same factor, so the part keeps the shape it was given
        void resize(float factor, int startWidth, int startHeight) {
            width = Math.max(MIN_SIZE, Math.min(MAX_SIZE, Math.round(startWidth * factor)));
            height = Math.max(MIN_SIZE, Math.min(MAX_SIZE, Math.round(startHeight * factor)));
        }

        // Its box with the player's placement: x0, y0, x1, y1
        float[] placed() {
            float kx = width / 100f, ky = height / 100f, ox = px + dx, oy = py + dy;
            return new float[] {ox + (x0 - px) * kx, oy + (y0 - py) * ky, ox + (x1 - px) * kx, oy + (y1 - py) * ky};
        }

        String label(boolean chinese) {
            for (String[] p : PARTS) if (p[0].equals(id)) return chinese ? p[2] : p[1];
            return id;
        }
    }

    private final Ini ini;
    private final File folder;
    float canvasWidth = 1920, canvasHeight = 1080;  // the interface's canvas, as the game said last

    HudLayout(Ini ini, File folder) {
        this.ini = ini;
        this.folder = folder;
    }

    boolean enabled() {
        return ini.on("hud_layout");
    }

    void setEnabled(boolean on) {
        ini.setOn("hud_layout", on);
    }

    void setEditing(boolean on) {
        ini.setOn("hud_parts_editing", on);
        if (!on && folder != null) new File(folder, "hud_parts.txt").delete();
    }

    // The parts on the screen now, each with its saved placement
    List<Part> onScreen() {
        List<Part> out = new ArrayList<>();
        if (folder == null) return out;
        File list = new File(folder, "hud_parts.txt");
        if (!list.isFile()) return out;
        try (BufferedReader in = new BufferedReader(new InputStreamReader(new FileInputStream(list), StandardCharsets.UTF_8))) {
            for (String line; (line = in.readLine()) != null; ) {
                String[] f = line.trim().split("\\s+");
                try {
                    if (f.length == 3 && f[0].equals("canvas")) {
                        canvasWidth = Float.parseFloat(f[1]);
                        canvasHeight = Float.parseFloat(f[2]);
                    } else if (f.length == 8 && f[0].equals("part")) {
                        Part p = saved(f[1]);
                        p.x0 = Float.parseFloat(f[2]);
                        p.y0 = Float.parseFloat(f[3]);
                        p.x1 = Float.parseFloat(f[4]);
                        p.y1 = Float.parseFloat(f[5]);
                        p.px = Float.parseFloat(f[6]);
                        p.py = Float.parseFloat(f[7]);
                        if (p.x1 > p.x0 && p.y1 > p.y0) out.add(p);
                    }
                } catch (NumberFormatException ignored) {
                    // (a line cut short while it was written)
                }
            }
        } catch (IOException e) {
            System.err.println("[hud] couldn't read the parts: " + e);
        }
        return out;
    }

    // A part with its placement from mhr.ini (the default if it has none)
    Part saved(String id) {
        Part p = new Part(id);
        String text = ini.get("hud_part." + id);
        if (text == null) return p;
        String[] f = text.split(",");
        try {
            p.dx = Math.round(Float.parseFloat(f[0]));
            p.dy = Math.round(Float.parseFloat(f[1]));
            if (f.length > 3) {
                p.width = Math.max(MIN_SIZE, Math.min(MAX_SIZE, Math.round(Float.parseFloat(f[2]))));
                p.height = Math.max(MIN_SIZE, Math.min(MAX_SIZE, Math.round(Float.parseFloat(f[3]))));
            }
        } catch (NumberFormatException | ArrayIndexOutOfBoundsException e) {
            return new Part(id);
        }
        return p;
    }

    void save(Part p) {
        ini.set("hud_part." + p.id, p.isDefault() ? null
                : String.format(Locale.ROOT, "%d,%d,%d,%d", p.dx, p.dy, p.width, p.height));
    }

    void reset(Part p) {
        p.dx = p.dy = 0;
        p.width = p.height = 100;
        save(p);
    }

    void resetAll() {
        for (String[] p : PARTS) if (ini.get("hud_part." + p[0]) != null) ini.set("hud_part." + p[0], null);
    }
}
