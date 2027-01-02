package dev.nxnative.android;

import android.content.SharedPreferences;
import java.lang.reflect.Proxy;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/** EVOLVED: 272 — GameDisplay: Mode / Resolution factor / Upscaler / VRS labels, the environment of every combination, the preset migration and the one-tap profiles. */
public final class Evolved272Test {
    static int checks;
    static void check(boolean ok, String what) { checks++; if (!ok) throw new AssertionError(what); }

    static SharedPreferences prefs(Map<String, Object> data) {
        var loader = Evolved272Test.class.getClassLoader();
        var editor = Proxy.newProxyInstance(loader, new Class[]{SharedPreferences.Editor.class}, (self, m, a) -> switch (m.getName()) {
            case "commit" -> true;
            case "apply" -> null;
            case "remove" -> { data.remove((String) a[0]); yield self; }
            default -> { data.put((String) a[0], a[1]); yield self; }
        });
        return (SharedPreferences) Proxy.newProxyInstance(loader, new Class[]{SharedPreferences.class}, (self, m, a) -> switch (m.getName()) {
            case "getAll" -> Map.copyOf(data);
            case "contains" -> data.containsKey((String) a[0]);
            case "getString", "getBoolean", "getInt", "getFloat", "getLong" -> data.getOrDefault((String) a[0], a[1]);
            case "edit" -> editor;
            default -> throw new AssertionError(m);
        });
    }

    public static void main(String[] args) {
        String id = "0400486024DEC000", s = "@" + id;
        Map<String, GameDisplay.Mode> ms = GameDisplay.modes("handheld=0/2/1280x720,dock=1/2/1920x1080");
        GameDisplay.Mode hh = ms.get("handheld"), dk = ms.get("dock");
        check(hh.op == 0 && hh.scale == 2 && hh.w == 1280 && hh.h == 720 && dk.op == 1 && dk.scale == 2 && dk.w == 1920, "mode rows");
        check(GameDisplay.modes("").isEmpty() && GameDisplay.modes("handheld=x/2/1280x720").isEmpty(), "malformed rows are not offered");

        // labels: the real size of every factor in both modes
        // (280 item 4: 0.67x, two thirds: 853x480 handheld, 1280x720 Dock)
        String[] hl = {"320x180", "640x360", "853x480", "960x540", "1280x720", "1920x1080", "2560x1440"}, dl = {"480x270", "960x540", "1280x720", "1440x810", "1920x1080", "2880x1620", "3840x2160"};
        for (int i = 0; i < GameDisplay.FACTORS.length; i++) {
            check(GameDisplay.factorLabel(hh, GameDisplay.FACTORS[i]).endsWith(hl[i]), "handheld " + GameDisplay.FACTORS[i] + ": " + GameDisplay.factorLabel(hh, GameDisplay.FACTORS[i]));
            check(GameDisplay.factorLabel(dk, GameDisplay.FACTORS[i]).endsWith(dl[i]), "dock " + GameDisplay.FACTORS[i]);
        }
        check(GameDisplay.factorLabel(hh, "1").startsWith("1.0x (original)"), "1.0x is named the original");
        // (280 item 4: 0.67x is one of the factors now, offered once whatever the choice)
        check(!GameDisplay.factorChoices("0.5").contains("0.67") && GameDisplay.factorChoices("0.5").contains("1.25"), "324: no 0.67x; quarter steps");
        check(GameDisplay.overlayName("0.25").equals("fixed_025") && GameDisplay.overlayName("0.67").equals("fixed_067") && GameDisplay.overlayName("2").equals("fixed_100"), "overlay names");

        // the environment of every Mode x factor x Upscaler (palette game, above 1.0x allowed)
        int combos = 0;
        for (GameDisplay.Mode m : ms.values()) for (String f : GameDisplay.FACTORS) for (int u = 0; u < GameDisplay.UPSCALERS.length; u++) for (int v = 0; v <= 2; v++) {
            GameDisplay.Plan p = GameDisplay.plan(m, f, GameDisplay.UPSCALERS[u], v, "erick", true, true);
            List<String> e = p.env; combos++;
            check(e.contains("DM_OPMODE=" + m.op) && e.contains("DM_GRAPHICS_SCALE=2"), "mode lines");
            check(e.contains("DM_VK_NDSR=" + GameDisplay.NDSR[u]) && e.contains("DM_VK_FSR=0") && !e.contains("DM_VK_FSR=1"), "one upscaler, never a second FSR");
            check(p.overlay != null && p.overlay.equals(GameDisplay.overlayName(f) + (m.name.equals("dock") ? "_dock" : "")), "palette overlay " + f);   // (273: Dock has its own)
            check(e.contains("DM_RES_SCALE=" + f) == (GameDisplay.factorValue(f) > 1.0), "DM_RES_SCALE only above 1.0x on a palette game: " + f);
            check(e.contains("DM_VK_VRS=" + v) == (v > 0) && !e.toString().contains("HOTPASS"), "355: VRS is the engine's DM_VK_VRS");
            check(p.note.contains("DM_OPMODE=" + m.op) && p.note.contains("DM_VK_NDSR=" + GameDisplay.NDSR[u]), "log note");
        }
        check(combos == 2 * GameDisplay.FACTORS.length * GameDisplay.UPSCALERS.length * 3, "combinations");   // (280: 7 factors with 0.67x)
        GameDisplay.Plan p = GameDisplay.plan(hh, "0.5", "fsr1", 0, "erick", true, true);
        check(p.env.contains("DM_VK_NDSR=2") && p.overlay.equals("fixed_050") && p.note.contains("scene 640x360") && p.note.contains("window 1280x720"), "handheld 0.5x FSR1: 640x360 -> 1280x720");
        p = GameDisplay.plan(dk, "1", "sgsr1", 0, "erick", true, true);
        check(p.env.contains("DM_OPMODE=1") && p.note.contains("scene 1920x1080") && p.env.contains("DM_VK_NDSR=4"), "dock 1.0x SGSR1");
        p = GameDisplay.plan(hh, "2", "native", 2, "khr607", true, false);
        check(!p.env.contains("DM_RES_SCALE=2") && p.overlay.equals("fixed_100"), "above 1.0x refused: 1.0x");
        check(p.env.contains("DM_VK_VRS=2"), "VRS 2x2");
        check(GameDisplay.plan(hh, "0.5", "fsr1", 1, "khr607", true, true).env.contains("DM_VK_VRS=1"), "VRS 2x1");
        p = GameDisplay.plan(hh, "0.5", "bilinear", 0, "erick", false, true);
        check(p.overlay == null && !p.env.contains("DM_RES_SCALE=0.5") && p.env.contains("DM_VK_NDSR=1"), "326: a game without a palette: no host scale below 1x");
        check(!GameDisplay.plan(hh, "1", "fsr1", 0, "erick", false, true).env.toString().contains("DM_RES_SCALE"), "1.0x without a palette: no scale line");

        // migration of the old presets (the 272 table) and of the old Upscaler; nothing lost, done once
        String[][] table = {{"quality", "dock", "0.75"}, {"medium", "dock", "0.5"}, {"performance", "handheld", "0.75"}, {"fixed360", "handheld", "0.5"}, {"fixed480", "handheld", "0.5"},
                            {"fixed540", "handheld", "0.75"}, {"fixed1080", "dock", "1"}, {"direct720", "handheld", "1"}};
        for (String[] r : table) {
            var d = new HashMap<String, Object>(); d.put("res_preset" + s, r[0]); d.put("ndsr_choice2" + s, 4); d.put("fps_cap" + s, 30);
            SharedPreferences sp = prefs(d);
            check(GameDisplay.migrate(sp, id), "migrates " + r[0]);
            check(GameDisplay.mode(sp, id).equals(r[1]) && GameDisplay.factor(sp, id).equals(r[2]), r[0] + " -> " + GameDisplay.mode(sp, id) + " " + GameDisplay.factor(sp, id));
            check(GameDisplay.upscaler(sp, id).equals("sgsr1") && d.get("res_preset" + s).equals(r[0]) && d.get("fps_cap" + s).equals(30), "old keys kept, upscaler carried");
            check(!GameDisplay.migrate(sp, id), "once");
            check(GameDisplay.factorChoices(GameDisplay.factor(sp, id)).contains(GameDisplay.factor(sp, id)), "the migrated factor is offered");
        }
        var fresh = new HashMap<String, Object>(); SharedPreferences fp = prefs(fresh);
        GameDisplay.migrate(fp, id);
        check(GameDisplay.mode(fp, id).equals("handheld") && GameDisplay.factor(fp, id).equals("1") && GameDisplay.upscaler(fp, id).equals("sgsr1") && GameDisplay.vrs(fp, id) == 0, "never chose: Fidelity 30 (273: Handheld 1.0x SGSR1)");
        var chosen = new HashMap<String, Object>(); chosen.put("op_mode" + s, "handheld"); chosen.put("res_preset" + s, "quality"); SharedPreferences cp = prefs(chosen);
        GameDisplay.migrate(cp, id);
        check(GameDisplay.mode(cp, id).equals("handheld"), "an explicit new choice wins over the old preset");
        var nn = new HashMap<String, Object>(); nn.put("ndsr_choice2" + s, 3); SharedPreferences np = prefs(nn); GameDisplay.migrate(np, id);
        check(GameDisplay.upscaler(np, id).equals("native"), "Native carried");

        // one-tap profiles
        var pp = new HashMap<String, Object>(); SharedPreferences ps = prefs(pp);
        GameDisplay.apply(ps, id, GameDisplay.PERFORMANCE_60);
        check(GameDisplay.mode(ps, id).equals("handheld") && GameDisplay.factor(ps, id).equals("0.5") && GameDisplay.upscaler(ps, id).equals("sgsr1") && GameDisplay.vrs(ps, id) == 2 && GameDisplay.cover(ps, id).equals("wide"), "Performance 60 selectors (273: SGSR1, Wide)");
        check(pp.get("mesh_replay_policy" + s).equals(1) && pp.get("fps_cap" + s).equals(60) && pp.get("hold60" + s).equals(true) && pp.get("ram_saver" + s).equals(false), "Performance 60: mesh off, cap 60, Hold 60, RAM saver off");
        GameDisplay.apply(ps, id, GameDisplay.FIDELITY_30);
        check(GameDisplay.mode(ps, id).equals("handheld") && GameDisplay.factor(ps, id).equals("1") && GameDisplay.vrs(ps, id) == 0 && pp.get("mesh_replay_policy" + s).equals(0) && pp.get("ram_saver" + s).equals(false)
              && pp.get("fps_cap" + s).equals(30) && pp.get("full_vegetation" + s).equals(true), "Fidelity 30");
        System.out.println("272 GameDisplay: " + checks + " checks passed (labels, " + combos + " Mode x factor x Upscaler x VRS environments, preset migration, one-tap profiles)");
    }
}
