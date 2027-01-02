package dev.nxnative.android;

import android.content.SharedPreferences;
import java.io.IOException;
import java.lang.reflect.Proxy;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.regex.Pattern;
import java.util.stream.Stream;

/**
 * EVOLVED: 273 — the 273 migration (an FSR 1 not picked by hand becomes SGSR 1; a hand-picked one and every other choice stay), the VRS coverage in a start's
 * environment, the new defaults, and the encoding: no launcher source or string resource holds text decoded as cp1252 (Ã, Â or ð followed by a C1 control or
 * a cp1252 punctuation byte: the "ðŸŽ®" and "Â·" of the 272 interface). Argument: the repository root (the encoding half reads android/app/src/main).
 */
public final class Evolved273Test {
    static int checks;
    static void check(boolean ok, String what) { checks++; if (!ok) throw new AssertionError(what); }
    static SharedPreferences prefs(Map<String, Object> data) {
        var loader = Evolved273Test.class.getClassLoader();
        var editor = Proxy.newProxyInstance(loader, new Class[]{SharedPreferences.Editor.class}, (self, m, a) -> switch (m.getName()) {
            case "commit" -> true; case "apply" -> null;
            case "remove" -> { data.remove((String) a[0]); yield self; }
            default -> { data.put((String) a[0], a[1]); yield self; } });
        return (SharedPreferences) Proxy.newProxyInstance(loader, new Class[]{SharedPreferences.class}, (self, m, a) -> switch (m.getName()) {
            case "getAll" -> Map.copyOf(data); case "contains" -> data.containsKey((String) a[0]);
            case "getString", "getBoolean", "getInt", "getFloat", "getLong" -> data.getOrDefault((String) a[0], a[1]);
            case "edit" -> editor; default -> throw new AssertionError(m); });
    }
    static final Pattern MOJIBAKE = Pattern.compile("[ÃÂðâï][\u0080-¿‘-›€Œ-Ÿˆ˜ŠšŽžƒ]");

    public static void main(String[] args) throws IOException {
        String id = "0400486024DEC000", s = "@" + id;
        // a 272 player: a profile's FSR 1 (no manual mark) and their own mode, factor, VRS and cap
        var d = new HashMap<String, Object>(); d.put("res_migrated" + s, true); d.put("upscaler" + s, "fsr1"); d.put("op_mode" + s, "dock"); d.put("res_factor" + s, "0.75");
        d.put("vrs_mode" + s, 2); d.put("fps_cap" + s, 60);
        SharedPreferences sp = prefs(d);
        check(GameDisplay.migrate(sp, id), "the 273 migration runs once on a 272 player");
        check(GameDisplay.upscaler(sp, id).equals("sgsr1"), "a profile's FSR 1 becomes SGSR 1");
        check(GameDisplay.mode(sp, id).equals("dock") && GameDisplay.factor(sp, id).equals("0.75") && GameDisplay.vrs(sp, id) == 2 && d.get("fps_cap" + s).equals(60), "every other choice kept");
        check(!GameDisplay.migrate(sp, id), "once");
        var m = new HashMap<String, Object>(); m.put("res_migrated" + s, true); m.put("upscaler" + s, "fsr1"); m.put("upscaler_manual" + s, true);
        SharedPreferences mp = prefs(m); GameDisplay.migrate(mp, id);
        check(GameDisplay.upscaler(mp, id).equals("fsr1"), "a hand-picked FSR 1 stays");
        var n = new HashMap<String, Object>(); n.put("res_migrated" + s, true); n.put("upscaler" + s, "native");
        SharedPreferences np = prefs(n); GameDisplay.migrate(np, id);
        check(GameDisplay.upscaler(np, id).equals("native"), "another choice stays");
        var f = new HashMap<String, Object>(); SharedPreferences fp = prefs(f); GameDisplay.migrate(fp, id);
        check(GameDisplay.upscaler(fp, id).equals("sgsr1") && GameDisplay.mode(fp, id).equals("handheld") && GameDisplay.factor(fp, id).equals("1"), "a new player: Fidelity 30 at Handheld 1.0x SGSR1");
        // the environment with the coverage
        Map<String, GameDisplay.Mode> ms = GameDisplay.modes("handheld=0/2/1280x720,dock=1/2/1920x1080");
        List<String> e = GameDisplay.plan(ms.get("handheld"), "0.5", "sgsr1", 2, "erick", "wide", true, true).env;
        check(e.contains("DM_VK_VRS=2") && e.contains("DM_VK_NDSR=4"), "Performance 60's lines: " + e);
        check(!GameDisplay.plan(ms.get("handheld"), "0.5", "sgsr1", 0, "erick", "wide", true, true).env.toString().contains("COVERAGE"), "VRS off: no coverage line");
        check(ms.get("dock").label().contains("heavy on Adreno 830") && !ms.get("handheld").label().contains("heavy"), "Dock warned as heavy");
        // Dock: its own overlays; labels from what the game drew; the requested-against-measured line
        GameDisplay.Plan dp = GameDisplay.plan(ms.get("dock"), "1", "sgsr1", 0, "erick", "light", true, true);
        check("fixed_100_dock".equals(dp.overlay) && dp.env.contains("DM_OPMODE=1") && dp.crop[0] == 1920 && dp.crop[1] == 1080, "Dock 1.0x: the _dock overlay, OPMODE 1, crop 1920x1080");
        check("fixed_050".equals(GameDisplay.plan(ms.get("handheld"), "0.5", "sgsr1", 0, "erick", "light", true, true).overlay), "handheld keeps its overlays");
        int[] bad = GameDisplay.parseStatus("crop 1706x960 scene 1138x640 out 1706x960 rs_denied 0");   // the 272 Dock on the phone
        check(bad != null && bad[0] == 1706 && bad[3] == 640 && bad[6] == 0, "the host's display line read");
        String cmp = GameDisplay.compare(GameDisplay.plan(ms.get("dock"), "0.67", "sgsr1", 0, "erick", "light", true, true), bad);
        check(cmp.startsWith("[RED]") && cmp.contains("1706x960") && cmp.contains("asked crop 1920x1080"), "asked and drawn differ: [RED]: " + cmp);
        int[] good = GameDisplay.parseStatus("crop 1920x1080 scene 1286x724 out 1920x1080 rs_denied 1");
        check(GameDisplay.compare(GameDisplay.plan(ms.get("dock"), "0.67", "sgsr1", 0, "erick", "light", true, true), good).startsWith("[nxlaunch] display: measured as asked") && good[6] == 1, "as asked within 2 pixels; rs_denied read");
        check(GameDisplay.label(ms.get("dock"), "0.67", null).endsWith("1286x723 (estimated)") || GameDisplay.label(ms.get("dock"), "0.67", null).endsWith("(estimated)"), "estimated before a run");
        check(GameDisplay.label(ms.get("dock"), "0.67", "crop 1706x960 scene 1138x640 out 1706x960 rs_denied 0").contains("1138x640 (measured, window 1706x960)"), "measured after a run");
        check(GameDisplay.parseStatus("crop 0x0 scene 0x0 out 0x0 rs_denied 0") == null && GameDisplay.parseStatus(null) == null, "nothing drawn yet: no measurement");
        // the thermal notice and the game mode line; the overlay's clocks
        check(!ThermalText.due(59, false) && ThermalText.due(60, false) && !ThermalText.due(60, true) && !ThermalText.due(61, false), "the notice after 30 s at SEVERE, once");
        check(ThermalText.gameModeLine(true, true, "").contains("setGameState") && ThermalText.gameModeLine(true, false, "denied").contains("not accepted"), "the game mode line says what happened");
        List<String> ml = MeasureText.lines("mesh off; driver Qualcomm 0x8037b00e; hold 1 vsyncs; GPU p50/p95 14.0/20.0 ms (300 frames); thermal 3; GPU MHz 680/1100; CPU MHz 2400/3200 2800/4320");
        check(ml.contains("GPU 680/1100 MHz") && ml.contains("CPU 2800/4320 MHz") && ml.contains("Therm 3"), "the overlay's clocks and thermal: " + ml);
        var pf = new HashMap<String, Object>(); SharedPreferences pfp = prefs(pf); GameDisplay.apply(pfp, id, GameDisplay.PERFORMANCE_60);
        check(GameDisplay.perf60(pfp, id), "Performance 60 recognised for the game mode request");
        GameDisplay.apply(pfp, id, GameDisplay.FIDELITY_30); check(!GameDisplay.perf60(pfp, id), "Fidelity 30 asks nothing");
        // Otimizações experimentais (ExperimentalOpts): every Erick switch has a row; defaults off but the proven dispatch order; a choice reaches the host; other games none
        var xo = new HashMap<String, Object>(); SharedPreferences xsp = prefs(xo);
        java.util.Set<String> envs = new java.util.HashSet<>(); for (ExperimentalOpts.Opt o : ExperimentalOpts.OPTS) envs.add(o.env);
        for (String sw : new String[]{"DM_VK_DISPATCH_ORDER", "DM_VK_OOT_CS_RETILE", "DM_VK_MEMU_DIRECT_PAYLOAD", "DM_VK_GMEM_PIDX", "DM_VK_UNUSED_COLOR",
                                     "DM_VK_ATTACHMENT_PARTS", "DM_VK_RETIRE_DEAD_IMAGES", "DM_VK_OOT_GSR2"}) check(envs.contains(sw), "a row for " + sw);
        check(ExperimentalOpts.env(xsp, id).equals(java.util.List.of("DM_VK_DISPATCH_ORDER=barrier")), "defaults: only the dispatch order, barrier (278: the plane LUT left): " + ExperimentalOpts.env(xsp, id));
        for (ExperimentalOpts.Opt o : ExperimentalOpts.OPTS) xo.put(ExperimentalOpts.gk(o.key, id), ExperimentalOpts.next(xsp, o, id));
        java.util.List<String> all = ExperimentalOpts.env(xsp, id);
        check(all.contains("DM_VK_DISPATCH_ORDER=erick") && all.contains("DM_VK_OOT_GSR2=1") && all.contains("DM_VK_MEMU_DIRECT_PAYLOAD=1") && all.size() == ExperimentalOpts.OPTS.length, "each row's next value reaches the host: " + all);
        check(ExperimentalOpts.env(xsp, "0100000000010000").isEmpty(), "another game: none");
        xo.put(ExperimentalOpts.gk("xo_gsr2", id), "7"); check(!ExperimentalOpts.env(xsp, id).contains("DM_VK_OOT_GSR2=7"), "a stored value it does not know reads as off");
        // the encoding
        Path root = Path.of(args.length > 0 ? args[0] : ".").resolve("android/app/src/main");
        int files = 0;
        try (Stream<Path> w = Files.walk(root)) {
            for (Path p : (Iterable<Path>) w.filter(x -> x.toString().endsWith(".java") || x.getFileName().toString().equals("strings.xml"))::iterator) {
                files++;
                String t = new String(Files.readAllBytes(p), StandardCharsets.UTF_8);
                var mm = MOJIBAKE.matcher(t);
                check(!mm.find(), p + ": text decoded as cp1252 at " + (mm.hitEnd() ? -1 : mm.start()) + ": " + (mm.hitEnd() ? "" : t.substring(mm.start(), Math.min(t.length(), mm.start() + 12))));
            }
        }
        check(files > 100, "the encoding check read " + files + " files");
        String disp = new String(Files.readAllBytes(root.resolve("java/dev/nxnative/android/GameDisplay.java")), StandardCharsets.UTF_8);
        check(disp.contains("🎮") && disp.contains("·"), "the row icons and the middle dot are themselves");
        System.out.println("273: " + checks + " checks passed (migration of the Upscaler, the coverage line, the defaults, " + files + " sources free of mojibake)");
    }
}
