package dev.nxnative.android;

import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;

import java.io.File;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * EVOLVED: 272 — three independent selectors in place of the Resolution presets, for a game whose profile has display_mode rows (Ocarina of Time):
 * <ul>
 * <li><b>Mode</b> (Handheld 720p / Dock 1080p): DM_OPMODE and DM_GRAPHICS_SCALE of the row, so the game picks that window (main+0x112c5e0's table on Ocarina of Time).
 *     From the next start: the host reads DM_OPMODE once.</li>
 * <li><b>Resolution</b> as a factor of the Mode's window (0.25x … 2x, as Peanuts Native and the emulators): up to 1.0x through the game's own palette (the pack's
 *     scene_res/fixed_&lt;factor&gt; overlay, DM_ROMFS_OVERLAY; a missing one says Prepare again), above 1.0x the host's render-target scale (DM_RES_SCALE) over the
 *     1.0x overlay. A game without a palette takes DM_RES_SCALE at every factor.</li>
 * <li><b>Upscaler</b> (FSR1 / SGSR1 / the game's own NDSR / Bilinear): DM_VK_NDSR, from the scene to the window. The window reaches the screen by a plain scale, never a
 *     second FSR (DM_VK_FSR=0): no double upscale (the guard of erickmendes22/Swap2-Native@dbdc11c GraphicsOptions.java, reimplemented).</li>
 * </ul>
 * And <b>VRS</b> (Off / 2x1 / 2x2) on the path DM_VK_VRS_PATH names (erick: DM_VK_OOT_HOTPASS_VRS; khr607: DM_VK_VRS of moceure/BananaNative#607), and the two one-tap
 * profiles that fill the selectors (Performance 60, Fidelity 30). Stored per game with a global default; the old res_preset is migrated once (migrate). The pure parts
 * (labels, environment, migration on a SharedPreferences) are what Evolved272Test checks.
 */
final class GameDisplay {
    private GameDisplay() {}

    static final String K_MODE = "op_mode", K_FACTOR = "res_factor", K_UPSCALER = "upscaler", K_VRS = "vrs_rate", K_MIGRATED = "res_migrated";
    // EVOLVED: 273 — the VRS coverage (light: the profiled hot shaders; wide: the profile's vrs_wide sources), whether the Upscaler was picked by hand (a profile's or a
    // default's FSR 1 becomes SGSR 1, a hand-picked one stays), and the 273 migration's mark
    static final String K_COVER = "vrs_cover", K_UPSCALER_MANUAL = "upscaler_manual", K_MIGRATED_273 = "res_migrated_273";
    static final String[] COVERS = {"light", "wide"};
    static final String[] COVER_NAMES = {"Light (profiled hot shaders)", "Wide (lighting, fog, particles, foliage, translucency)"};
    static final String TITLE_COVER = "VRS coverage";
    static final String K_PROFILE = "disp_profile";   // EVOLVED: 273 — the one-tap profile last applied (perf60 / fid30)
    static final String DOCK_HEAVY = "heavy on Adreno 830";
    static final String HANDHELD = "handheld", DOCK = "dock";
    /** A game's own key, as Prefs.gameKey (not called: Prefs' statics need the app's resources, and the JVM test has none) */
    static String gk(String key, String id) { return key + "@" + id; }
    static final String[] FACTORS = {"0.5", "0.67", "0.75", "1"};   // 341: the 3D scene overlays (scene_res fixed_050 .. fixed_100), 0.5x-1x; no DM_RES_SCALE in the Asterwake engine   // 324: the host's quarter steps (DM_RES_SCALE), as Switch 1; 0.67x is gone (a stored 0.67 reads as 0.5, factor())   // (280 item 4: 0.67x, the profile's fixed_067 / fixed_067_dock: 853x480 handheld, 1280x720 Dock)
    static final String MIGRATED_FACTOR = "0.67";   // offered only while a migrated choice holds it
    static final String[] UPSCALERS = {"fsr1", "sgsr1", "native", "bilinear"};
    static final int[] NDSR = {2, 4, 0, 1};   // DM_VK_NDSR of each (vka_draw.c: 2 FSR 1, 4 SGSR 1, 0 the network, 1 bilinear)
    static final String[] UPSCALER_NAMES = {"FSR1", "SGSR1", "Game's own (NDSR, heavy)", "Bilinear"};
    // EVOLVED: 275 item 7 — VRS is Off (the default) or Light: 2x2 on the hot passes only (DM_VK_OOT_HOTPASS_VRS, coverage light). Wide left the interface; a choice
    // stored with Wide coverage reads as Off, an old 2x1 as Light. The stored int stays the rate (0 / 2): vrsIdx and vrsStore map it to the two rows
    static final String[] VRS_NAMES = {"Off", "Light (2x2)"};
    // The fog's fragment shaders left out of VRS (DM_VK_VRS_EXCLUDE_FS): of the hot list (vka_vrs_hot.h) the one shader of the AGL technique archive
    // (ApplicationPackage AglShader.sharcb: agl_technique_pfx, the volumetric and scattering fog); the others are model and terrain materials (shader_map.tsv)
    static final String VRS_FOG_FS = "5ad65c0eefd09c7f";
    static int vrsIdx(int stored) { return stored > 0 ? 1 : 0; }
    static int vrsStore(int w) { return w == 1 ? 2 : 0; }
    // DEF-B B7: the four selectors' titles and the mode names from resources (Portuguese in values-pt-rBR)
    static String titleMode() { return Tx.s(R.string.defb_s2_mode); }
    static String titleRes() { return Tx.s(R.string.common_resolution); }
    static String titleUpscaler() { return Tx.s(R.string.common_upscaler); }
    static String titleVrs() { return Tx.s(R.string.defb_s2_vrs); }
    static final String NOTE_MODE = "Handheld 720p or Dock 1080p window. From the next start.";
    static final String NOTE_RES = "The 3D scene as a factor of the Mode's window. From the next start.";
    static final String NOTE_ABOVE = "above 1.0x unavailable in this game";
    static final String PERF60 = "Performance 60", FID30 = "Fidelity 30";
    static final String PERF60_WARN = "Performance 60 turns mesh off: grass and fog disappear.";

    /** A Mode row: DM_OPMODE, DM_GRAPHICS_SCALE and the window it gives */
    static final class Mode {
        final String name; final int op, scale, w, h;
        Mode(String name, int op, int scale, int w, int h) { this.name = name; this.op = op; this.scale = scale; this.w = w; this.h = h; }
        String label() { return (HANDHELD.equals(name) ? "Handheld" : "Dock") + " (" + h + "p)" + (HANDHELD.equals(name) ? "" : ", " + DOCK_HEAVY); }   // EVOLVED: 273 (Dock: heavy on Adreno 830)
    }

    /** Profile.displayModes ("handheld=0/2/1280x720,dock=1/2/1920x1080") as rows by name; empty when the profile has none */
    static Map<String, Mode> modes(String s) {
        Map<String, Mode> out = new LinkedHashMap<>();
        if (s == null) return out;
        for (String r : s.split(",")) {
            String[] kv = r.split("=", 2); if (kv.length != 2) continue;
            String[] f = kv[1].split("/"); if (f.length != 3) continue;
            String[] wh = f[2].split("x"); if (wh.length != 2) continue;
            try { out.put(kv[0].trim(), new Mode(kv[0].trim(), Integer.parseInt(f[0].trim()), Integer.parseInt(f[1].trim()), Integer.parseInt(wh[0].trim()), Integer.parseInt(wh[1].trim()))); }
            catch (NumberFormatException e) { /* a malformed row: not offered */ }
        }
        return out;
    }

    static boolean on(Profile p) { return p != null && !modes(p.displayModes).isEmpty(); }

    // ---- EVOLVED: 274 §4 — one set of selectors (Mode, Resolution, Upscaler, VRS) for both consoles, implemented per kind ----
    // Switch 2: a profile with display_mode / scene_scale rows (the window from the game's table, the factor on its palette and DM_RES_SCALE above 1.0x, the Upscaler
    // in place of the game's network: the rows below this section's). Switch 1, and a Switch 2 title without them: DM_OPMODE alone (the game picks 720p or 1080p), the
    // factor through DM_RES_SCALE, the Upscaler at the present (DM_VK_PRESENT_SCALE: the reduced picture back to the output size; at 1.0x a sharpening pass), VRS on the
    // generic per-pass path (#607: DM_VK_VRS with DM_VK_VRS_PASSES=light / wide chosen by the host), off by default
    static final int KIND_S1 = 1, KIND_S2 = 2;
    /** 350: Switch 2 games with a resolution or picture solution of their own (Ocarina of Time's scene overlays; the wide-picture gates of Donkey Kong Bananza, Mario Kart
     *  World and Mario Tennis Fever): the host render-target scale (DM_RES_SCALE) stays off for them */
    static final java.util.Set<String> OWN_RES = new java.util.HashSet<>(java.util.Arrays.asList("0400486024DEC000", "040074A01BF12000", "0400C3F00006E000", "0400D4201C6EA000"));
    static int kind(String id) { return on(Profile.of(id)) ? KIND_S2 : KIND_S1; }
    static final String[] S1_FACTORS = {"0.25", "0.5", "0.75", "1", "1.25", "1.5", "2"};   // ResScale.VALUES: the host's vkrs_parse
    static final String[] S1_UPSCALERS = {"sgsr1", "fsr1", "fxaa", "bilinear"}, S1_UPSCALER_NAMES = {"SGSR1", "FSR1", "FXAA", "Bilinear"};
    static final String[] S1_MODES = {HANDHELD, DOCK}, S1_MODE_NAMES_UNUSED = {};   // DEF-B B7: s1ModeNames()
    static String[] s1ModeNames() { return new String[] {Tx.s(R.string.game_handheld), Tx.s(R.string.defb_dock)}; }
    static String s1VrsWarn() { return Tx.s(R.string.defb_s1_vrs_warn); }   // DEF-B B7
    // A Switch 1 game's choice, else Settings › Switch 1's default (keys "s1_<key>"), else the app's; Switch 2's defaults are the plain keys (str)
    static final String S1 = "s1_";
    static String s1Str(SharedPreferences sp, String key, String id, String dflt) { return sp.getString(gk(key, id), sp.getString(S1 + key, dflt)); }
    static String s1Mode(SharedPreferences sp, String id) { if (EldenSettings.on(id)) return DOCK; /* 352: docked only (EldenSettings) */ String m = s1Str(sp, K_MODE, id, DOCK); return HANDHELD.equals(m) ? HANDHELD : DOCK; }   // 317: Docked by default, as Peanuts and the console in its dock
    static int s1Vrs(SharedPreferences sp, String id) {   // 0 or 2 (275 item 7); 316: always 0, the per-pass VRS broke the picture of every game (no VRS row for these games)
        if (id != null) return 0;
        if ("wide".equals(s1Str(sp, K_COVER, id, "light"))) return 0;
        return sp.getInt(gk(K_VRS, id), sp.getInt(S1 + K_VRS, 0)) > 0 ? 2 : 0;
    }
    static String s1Cover(SharedPreferences sp, String id) { return "light"; }
    static String s1Upscaler(SharedPreferences sp, String id) { String u = s1Str(sp, K_UPSCALER, id, "sgsr1"); for (String x : S1_UPSCALERS) if (x.equals(u)) return u; return "sgsr1"; }
    static String s1Factor(SharedPreferences sp, String id) { String f = s1Str(sp, K_FACTOR, id, "1"); for (String x : S1_FACTORS) if (x.equals(f)) return f; return "1"; }
    static String s1Label(SharedPreferences sp, String id, String mode, String f) { return f + "x"; }   // 317: the factor alone
    /** 318: Low RAM mode of a Switch 1 game: 0 Auto (MemTotal 6.5 GiB or less), 1 On, 2 Off */
    static int s1LowRam(SharedPreferences sp, String id) { return sp.getInt(gk("s1_low_ram", id), 0); }
    static boolean s1LowRamOn(SharedPreferences sp, String id) { int m = s1LowRam(sp, id); return m == 1 || (m == 0 && memTotalMib() > 0 && memTotalMib() <= 6656); }
    private static long sMemTotal = -1;
    /** MemTotal in MiB from /proc/meminfo (0 when it cannot be read) */
    static long memTotalMib() {
        if (sMemTotal >= 0) return sMemTotal;
        long v = 0;
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader("/proc/meminfo"))) {
            for (String l; (l = r.readLine()) != null; ) if (l.startsWith("MemTotal:")) { v = Long.parseLong(l.replaceAll("[^0-9]", "")) / 1024; break; }
        } catch (Exception ignored) { }
        return sMemTotal = v;
    }
    /** The start's lines of a Switch 1 game (GameActivity, through env): every line of Mode, Resolution, Upscaler and VRS from this one place */
    /** 327: whether a game offers the Resolution factor: every Switch 1 game; on Switch 2 only a game that really draws smaller by it (its window size: window_fn,
     *  Donkey Kong Bananza). Zelda (scene overlays) has Mode rows and its own rows (s2Rows); the others get Mode alone (the graphics scale follows it) */
    static boolean s2Factor(String id) { if (id == null || !id.startsWith("04")) return true; Profile p = Profile.of(id); return p != null && "window".equals(p.resolution); }
    static List<String> s1Env(SharedPreferences sp, String id) {
        List<String> out = new ArrayList<>();
        out.add("DM_OPMODE=" + (DOCK.equals(s1Mode(sp, id)) ? 1 : 0));
        String line = ResScale.line(s1Factor(sp, id)); if (line != null && !(id != null && id.startsWith("04"))) out.add(line);   // 327: no host scale on Switch 2 (it cost more than it saved below 1x; the factor is the window size there, env())   // 326: no host scale below 1x on Switch 2 (plan(): it cost more than it saved)
        // 317: each engine its own upscaler lines. Switch 1 (Peanuts' host) reads DM_VK_FSR / DM_VK_PRESENT_SGSR and never DM_VK_PRESENT_SCALE (its FSR choice was lost
        // and the picture only stretched); Switch 2 reads DM_VK_PRESENT_SCALE. Both: DM_VK_FSR_SHARP (the FSR sharpness row), and the game's own upscaler as FSR 1 (NDSR 2)
        String up = s1Upscaler(sp, id); float sh = GameUpscaler.presentSharp(sp, id);
        if (id != null && id.startsWith("01")) { out.add("DM_VK_FSR=" + ("fsr1".equals(up) ? 1 : 0)); out.add("DM_VK_PRESENT_SGSR=" + ("sgsr1".equals(up) ? 1 : 0)); out.add("DM_VK_PRESENT_FXAA=" + ("fxaa".equals(up) ? 1 : 0)); }   // 324: FXAA, the cheap present pass
        else out.add("DM_VK_PRESENT_SCALE=" + up);
        out.add("DM_VK_FSR_SHARP=" + sh); out.add("DM_VK_NDSR=2"); out.add("DM_VK_NDSR_SHARP=" + sh);
        if (id != null && id.startsWith("01") && s1LowRamOn(sp, id)) {   // 318: Low RAM mode (Switch 1 only): bilinear stretch, no FSR / SGSR pass, the texture cache held small
            out.removeIf(l -> l.startsWith("DM_VK_FSR=") || l.startsWith("DM_VK_PRESENT_SGSR=") || l.startsWith("DM_VK_NDSR="));   // 324: FXAA stays on in Low RAM mode (no extra image)
            out.add("DM_VK_FSR=0"); out.add("DM_VK_PRESENT_SGSR=0"); out.add("DM_VK_NDSR=1"); out.add("DM_VK_LOW_RAM=1"); out.add("DM_VK_IMG_LIMIT_MB=768");
        }
        int vr = s1Vrs(sp, id);
        if (vr > 0) { out.add("DM_VK_VRS=1"); out.add("DM_VK_VRS_RATE=" + (vr == 1 ? 21 : 2)); out.add("DM_VK_VRS_PASSES=" + s1Cover(sp, id)); }
        if ("mali".equals(BuildConfig.NX_FLAVOR) && id != null && id.startsWith("01")) out.addAll(maliDefaults(id));
        return out;
    }
    /** Mali flavor: the Switch 1 engine's (dm/gfx/vk_android_mali) settings measured on a Mali-G720 (driver r49p1), per game. They come before the player's Extra
     *  environment, which overrides any of them. EA SPORTS FC 27: 57.7 fps average and 0.12 % of frames over 100 ms with these, against 48.9 fps and 0.7 % without
     *  (BCn decoded on the CPU, 768 MiB image cache). BotW: 17-20 fps against 12-16 (the replay's CPU per frame 50 → 37 ms), and its G-buffer needs PASS_DUP_NULL */
    static List<String> maliDefaults(String id) {
        List<String> out = new ArrayList<>();
        String up = "DM_VK_MALI_UPLOAD_OPT=1 DM_VK_MALI_ARCH_OPT=1 DM_VK_MALI_HOST_CACHED=1";
        switch (id.toUpperCase(java.util.Locale.ROOT)) {
            case "0100C49025D3E000":   // EA SPORTS FC 27
                out.addAll(java.util.Arrays.asList((up + " DM_VK_MALI_BC_DECODE=1 DM_VK_MALI_BC_ALIAS=1 DM_VK_MALI_TEX_OUTPUT=1 DM_VK_TBUF_GW=0 DM_VK_IMG_LIMIT_MB=1024").split(" ")));
                break;
            case "01007EF00011E000":   // The Legend of Zelda: Breath of the Wild
                out.addAll(java.util.Arrays.asList((up + " DM_VK_MALI_PASS_DUP_NULL=1 DM_VK_TBUF_GW=0").split(" ")));
                break;
            // MaliPeanutGPT's validated profiles (Community Preview 1, Immortalis-G925), not yet measured here
            case "010075101EF84000":   // Stray: texel-buffer writeback off (its lighting flickers with it), ASTC
                out.addAll(java.util.Arrays.asList("DM_VK_TBUF_GW=0 DM_VK_CLASSIC_RP=1 DM_VK_MALI_TEX_OUTPUT=1".split(" ")));
                break;
            case "0100AD80208A8000":   // Demon Slayer 2: ClipDistance emulated (the stock driver's shader compiler crashes on it), writeback on (white flicker without)
                out.addAll(java.util.Arrays.asList("DM_VK_MALI_CLIP_EMU=1 DM_VK_TBUF_GW=1 DM_VK_CLASSIC_RP=1".split(" ")));
                break;
            case "0100F7E00C70E000":   // Hogwarts Legacy (Community Preview 3.1): dynamic rendering (it crashes with classic render passes), writeback on, buffer textures refreshed on the GPU
                out.addAll(java.util.Arrays.asList(("DM_VK_CLASSIC_RP=0 DM_VK_TBUF_GW=1 DM_VK_DISPATCH_ORDER=0 DM_VK_MALI_TBUF_GPU_SYNC=1 DM_VK_MALI_BC_DECODE=2 DM_VK_MALI_BC_ALIAS=1"
                        + " DM_VK_MALI_CLIP_EMU=0").split(" ")));
                break;
            case "010035F022078000":   // DRAGON BALL: Sparking! ZERO (Community Preview 3.1): writeback on (black slab and skin without), BCn on the GPU (the CPU's decode waits for a readback)
                out.addAll(java.util.Arrays.asList("DM_VK_TBUF_GW=1 DM_VK_MALI_BC_DECODE=1 DM_VK_MALI_BC_ALIAS=1 DM_VK_CLASSIC_RP=1 DM_VK_MALI_CLIP_EMU=0".split(" ")));
                break;
            default: break;
        }
        return out;
    }
    /** The game's palette (scene_scale_palette rows: Profile.scenes holds their overlays) */
    static boolean palette(Profile p) { return p != null && p.scenes != null && p.scenes.contains("fixed_100"); }

    // (280 item 4: "0.67" is two thirds, the profile's fixed_067 at 0.666667: 853x480 handheld, 1280x720 Dock)
    static double factorValue(String f) { if ("0.67".equals(f)) return 2.0 / 3.0; try { return Double.parseDouble(f); } catch (RuntimeException e) { return 1.0; } }
    /** The overlay name of a factor up to 1.0x (scene_scale rows fixed_025 … fixed_100) */
    static String overlayName(String f) {
        double v = Math.min(1.0, factorValue(f));
        return String.format(Locale.ROOT, "fixed_%03d", (int) Math.round(v * 100));
    }
    static int[] scene(Mode m, String f) { double v = factorValue(f); return new int[]{(int) Math.round(m.w * v), (int) Math.round(m.h * v)}; }
    /** "0.5x · 640x360" */
    static String factorLabel(Mode m, String f) {
        int[] s = scene(m, f); String n = "1".equals(f) ? "1.0x (original)" : f + "x";
        return n + " · " + s[0] + "x" + s[1];
    }
    // ---- EVOLVED: 273 — what the game really drew (Native.displayStatus) ----
    /** "crop 1280x720 scene 640x360 out 1280x720 rs_denied 0" → {cropW, cropH, sceneW, sceneH, outW, outH, denied}; null when malformed or nothing drawn yet */
    static int[] parseStatus(String st) {
        if (st == null) return null;
        java.util.regex.Matcher x = java.util.regex.Pattern.compile("crop (\\d+)x(\\d+) scene (\\d+)x(\\d+) out (\\d+)x(\\d+) rs_denied (\\d)").matcher(st);
        if (!x.find()) return null;
        int[] v = new int[7]; for (int i = 0; i < 7; i++) v[i] = Integer.parseInt(x.group(i + 1));
        return v[0] > 0 && v[2] > 0 ? v : null;
    }
    static String measureKey(String id, String mode, String factor) { return "disp_meas@" + id + ":" + mode + ":" + factor; }
    /** The label: the measured crop and scene after a run in this mode and factor ("0.5x · 640x360 (measured, window 1280x720)"), else the computed one, "(estimated)" */
    static String label(Mode m, String f, String measured) {
        String n = f + "x"; if (n.length() > 0) return n;   // 317: the factor alone
        int[] v = measured == null ? null : parseStatus(measured);
        if (v != null) return n + " \u00b7 " + v[2] + "x" + v[3] + " (measured, window " + v[0] + "x" + v[1] + ")";
        int[] s = scene(m, f); return n + " \u00b7 " + s[0] + "x" + s[1] + " (estimated)";
    }
    /** The log line comparing what was asked with what the game drew: [RED] when the crop or the scene differ by more than 2 pixels a side */
    static String compare(Plan p, int[] v) {
        boolean ok = Math.abs(p.crop[0] - v[0]) <= 2 && Math.abs(p.crop[1] - v[1]) <= 2 && Math.abs(p.scene[0] - v[2]) <= 2 && Math.abs(p.scene[1] - v[3]) <= 2;
        return (ok ? "[nxlaunch] display: measured as asked: " : "[RED] [nxlaunch] display: asked ") + "crop " + p.crop[0] + "x" + p.crop[1] + " scene " + p.scene[0] + "x" + p.scene[1]
                + (ok ? "" : ", the game drew crop " + v[0] + "x" + v[1] + " scene " + v[2] + "x" + v[3]);
    }
    /** The factors offered: FACTORS, and 0.67x while the stored choice is the migrated one */
    static List<String> factorChoices(String current) {
        List<String> l = new ArrayList<>(Arrays.asList(FACTORS));
        // 324: no 0.67x (factor() reads a stored one as 0.5)
        return l;
    }
    static int upscalerIndex(String u) { for (int i = 0; i < UPSCALERS.length; i++) if (UPSCALERS[i].equals(u)) return i; return 0; }

    /** What a start passes to the host for one choice: [env lines], the overlay name it needs (null: none), the log note, and the crop and scene it asks for */
    static final class Plan { final List<String> env = new ArrayList<>(); String overlay; String note; int[] crop, scene; }

    static Plan plan(Mode m, String factor, String upscaler, int vrs, String vrsPath, boolean palette, boolean above1Ok) { return plan(m, factor, upscaler, vrs, vrsPath, "light", palette, above1Ok); }
    static Plan plan(Mode m, String factor, String upscaler, int vrs, String vrsPath, String cover, boolean palette, boolean above1Ok) {
        Plan p = new Plan();
        p.env.add("DM_OPMODE=" + m.op); p.env.add("DM_GRAPHICS_SCALE=" + m.scale);
        double v = factorValue(factor);
        if (v > 1.0 && !above1Ok) { factor = "1"; v = 1.0; }
        String rs = ResScale.line(factor);   // (null at 1x and at 0.67x, which the host's scale does not take: only a palette game offers it)
        // 324: a palette game takes the host's render-target scale at every factor it accepts (0.25x to 2x, as every other game, HUD included once the window scales),
        // over its 1.0x overlay; the overlay alone stays only for 0.67x, which the host's quarter steps do not take
        // 326: below 1x the host's render-target scale is not used on Switch 2: it scaled a handful of passes per frame and left ~90 at 1x, and its per-draw checks
        // raised recording time (Poco F5 Ocarina 0.5x: 26.8 -> 18.5 fps, replay 31 -> 42 ms; Mario Kart World alike). A game with scene overlays draws its 3D scene
        // smaller itself (fixed_025 .. fixed_075, HUD at full size); above 1x the host scale stays (no overlay goes above 1.0x)
        // 350: the host render-target scale is back in the Switch 2 engine (vka_resscale.inc, ported from the Switch 1 engine), for games WITHOUT their own palette only:
        // a palette game (Ocarina of Time, Mario Kart World and the other scene_res games) keeps its scene overlays and never gets DM_RES_SCALE (the host also refuses it
        // when a scene_res overlay is mounted: vka_rs_init). Opt-in through the factor below 1x; unverified on Switch 2 since 326 measured it slower on palette games
        if (palette) rs = null;
        if (palette) { p.overlay = overlayName(v < 1.0 ? factor : "1"); if (rs != null) p.env.add(rs); }   // 341: one overlay set for both windows (the palette scales the window's own scene)   // 324: Mode gives the window (720p / 1080p), the factor scales it all through the host   // EVOLVED: 273 — Dock: its own overlays (the console ResolutionParam raised: 1920x1080)
        else if (rs != null) p.env.add(rs);
        int u = upscalerIndex(upscaler);
        p.env.add("DM_VK_NDSR=" + NDSR[u]);
        p.env.add("DM_VK_FSR=0");             // no second FSR from the window to the screen (no double upscale)
        p.env.add("DM_VK_PRESENT_NEAREST=0"); // the window reaches the screen by a plain bilinear scale
        if (vrs > 0) {
            p.env.add("DM_VK_VRS_PATH=" + vrsPath);
            p.env.add("DM_VK_VRS_COVERAGE=" + ("wide".equals(cover) ? "wide" : "light"));   // EVOLVED: 273 (vka_pso.c vrs_pipe_rate)
            if ("khr607".equals(vrsPath)) { p.env.add("DM_VK_VRS=1"); p.env.add("DM_VK_VRS_RATE=" + (vrs == 1 ? 21 : 2)); }
            else p.env.add("DM_VK_OOT_HOTPASS_VRS=" + vrs);
            p.env.add("DM_VK_VRS_EXCLUDE_FS=" + VRS_FOG_FS);   // EVOLVED: 275 item 7 — never the fog
        }
        int[] s = scene(m, factor); p.crop = new int[]{m.w, m.h}; p.scene = s;
        p.note = "[nxlaunch] display: mode " + m.name + " (DM_OPMODE=" + m.op + " DM_GRAPHICS_SCALE=" + m.scale + ", window " + m.w + "x" + m.h + "), resolution " + factor + "x (scene "
                + s[0] + "x" + s[1] + (palette ? ", overlay " + p.overlay : "") + (rs != null ? ", DM_RES_SCALE=" + factor : "") + "), upscaler " + UPSCALER_NAMES[u] + " (DM_VK_NDSR=" + NDSR[u] + ", DM_VK_FSR=0), VRS "
                + VRS_NAMES[vrsIdx(vrs)] + (vrs > 0 ?" (" + vrsPath + ", coverage " + cover + ")" : "");
        return p;
    }

    // ---- Stored choices (pure on SharedPreferences, for the JVM test) ----
    static String str(SharedPreferences sp, String key, String id, String dflt) { return sp.getString(gk(key, id), sp.getString(key, dflt)); }
    static String mode(SharedPreferences sp, String id) { return str(sp, K_MODE, id, defaultMode(id)); }
    static String factor(SharedPreferences sp, String id) { String f = str(sp, K_FACTOR, id, defaultFactor(id)); for (String x : FACTORS) if (x.equals(f)) return f; return factorValue(f) > 1.0 ? "1" : "0.5"; }   // 341: 0.5x-1x only (an older 0.25x or above-1x choice clamps)
    static String upscaler(SharedPreferences sp, String id) { return str(sp, K_UPSCALER, id, "sgsr1"); }   // EVOLVED: 273 — SGSR 1 by default, as the official build
    static String cover(SharedPreferences sp, String id) { return "light"; }   // EVOLVED: 275 item 7 — Light only
    static int vrs(SharedPreferences sp, String id) {   // 0 or 2 (275 item 7: an old Wide choice is Off)
        if ("wide".equals(str(sp, K_COVER, id, "light"))) return 0;
        return sp.getInt(gk(K_VRS, id), sp.getInt(K_VRS, 0)) > 0 ? 2 : 0;
    }
    static String vrsPath(String id) { return "erick"; }   // the path with a measured result on Ocarina of Time (DM_VK_VRS_PATH; env.txt may say khr607)
    /** Who never chose gets Fidelity 30 (EVOLVED: 273: Handheld 720p at 1.0x; the 272 tests on the phone gave 20-33 ms of GPU there, Dock 0.67x 33-46 ms) */
    static String defaultMode(String id) { return HANDHELD; }
    static String defaultFactor(String id) { return "1"; }

    /** The old Resolution presets as Mode and factor (the 272 table) */
    static final Map<String, String[]> FROM_PRESET = new LinkedHashMap<>();
    static {
        FROM_PRESET.put("quality", new String[]{DOCK, "0.75"});
        FROM_PRESET.put("medium", new String[]{DOCK, MIGRATED_FACTOR});
        FROM_PRESET.put("balanced", new String[]{DOCK, MIGRATED_FACTOR});
        FROM_PRESET.put("performance", new String[]{HANDHELD, "0.75"});
        FROM_PRESET.put("max-performance", new String[]{HANDHELD, "0.5"});
        FROM_PRESET.put("fixed360", new String[]{HANDHELD, "0.5"});
        FROM_PRESET.put("fixed480", new String[]{HANDHELD, MIGRATED_FACTOR});
        FROM_PRESET.put("fixed540", new String[]{HANDHELD, "0.75"});
        FROM_PRESET.put("fixed1080", new String[]{DOCK, "1"});
        FROM_PRESET.put("direct720", new String[]{HANDHELD, "1"});
    }
    /** The old Upscaler (ndsr_choice2: 0 nearest, 1 bilinear, 2 FSR 1, 3 Native, 4 SGSR 1) as the new one */
    static String upscalerFrom(int ndsrChoice) { return ndsrChoice == 2 ? "fsr1" : ndsrChoice == 4 ? "sgsr1" : ndsrChoice == 3 ? "native" : ndsrChoice == 0 || ndsrChoice == 1 ? "bilinear" : null; }

    /**
     * Once per game: a stored res_preset (and the game's own ndsr_choice2) become its Mode, factor and Upscaler; nothing stored stays nothing (the default applies).
     * The old keys are kept (an older APK installed over this one still reads them). Returns whether anything was written
     */
    static boolean migrate(SharedPreferences sp, String id) {
        ZeldaDefaults.firstOpen(sp, id);   // EVOLVED: 279 item 1 (no saved config only)
        if (sp.getBoolean(gk(K_MIGRATED, id), false)) return migrate273(sp, id);
        SharedPreferences.Editor e = sp.edit();
        String rp = sp.getString(gk("res_preset", id), null);
        String[] mf = rp == null ? null : FROM_PRESET.get(rp);
        if (mf != null && !sp.contains(gk(K_MODE, id))) { e.putString(gk(K_MODE, id), mf[0]); e.putString(gk(K_FACTOR, id), mf[1]); }
        String ndsr = gk("ndsr_choice2", id);
        if (sp.contains(ndsr) && !sp.contains(gk(K_UPSCALER, id))) { String u = upscalerFrom(sp.getInt(ndsr, -1)); if (u != null) e.putString(gk(K_UPSCALER, id), u); }
        e.putBoolean(gk(K_MIGRATED, id), true);
        e.commit();
        migrate273(sp, id);
        return true;
    }
    /**
     * EVOLVED: 273, once per game: an FSR 1 that was not picked by hand (a 272 profile's or default's) becomes SGSR 1; one picked by hand (K_UPSCALER_MANUAL) stays.
     * Mode, factor, VRS, cap and the rest stay as stored: every choice the player made is kept
     */
    static boolean migrate273(SharedPreferences sp, String id) {
        migrate276(sp, id);
        if (sp.getBoolean(gk(K_MIGRATED_273, id), false)) return false;
        SharedPreferences.Editor e = sp.edit();
        if ("fsr1".equals(sp.getString(gk(K_UPSCALER, id), null)) && !sp.getBoolean(gk(K_UPSCALER_MANUAL, id), false)) e.putString(gk(K_UPSCALER, id), "sgsr1");
        e.putBoolean(gk(K_MIGRATED_273, id), true).commit();
        return true;
    }

    /**
     * EVOLVED: 276 item 7 — one source for Mode / Resolution / Upscaler (the "display:" line): once the old values became the new keys (migrate, above), the old keys go —
     * the game's res_preset, window, scene_res and ndsr_choice2 — so no second, disagreeing Resolution or Upscaler is read, shown or logged ("settings:")
     */
    static final String[] OLD_KEYS = {"res_preset", "window", "scene_res", "ndsr_choice2"};
    static boolean migrate276(SharedPreferences sp, String id) {
        String done = gk("res_migrated_276", id);
        if (sp.getBoolean(done, false) || !sp.getBoolean(gk(K_MIGRATED, id), false)) return false;
        SharedPreferences.Editor e = sp.edit();
        for (String k : OLD_KEYS) e.remove(gk(k, id));   // (the global defaults stay: games without GameDisplay still read them)
        e.putBoolean(done, true).commit();
        return true;
    }

    /** A one-tap profile's values: Mode, factor, Upscaler, VRS, mesh off, cap, Hold 60, full vegetation, RAM saver */
    static final class Preset {
        final String mode, factor, upscaler, cover; final int vrs, cap; final boolean meshOff, hold60, vegetation, ramSaver;
        Preset(String mode, String factor, String upscaler, int vrs, String cover, boolean meshOff, int cap, boolean hold60, boolean vegetation, boolean ramSaver) {
            this.mode = mode; this.factor = factor; this.upscaler = upscaler; this.vrs = vrs; this.cover = cover; this.meshOff = meshOff; this.cap = cap; this.hold60 = hold60; this.vegetation = vegetation; this.ramSaver = ramSaver;
        }
    }
    // EVOLVED: 273 — SGSR 1 in both; Performance 60 with the Wide VRS coverage; Fidelity 30 at Handheld 1.0x; the RAM saver off in both (the terrain holes of
    // pavelgajdo/Hokkaido@949a461 on Ocarina of Time; the player may still turn it on)
    // EVOLVED: 279 item 2 — Performance 60: Handheld 720p, 0.75x, FSR1, VRS Light, mesh off, 60 fps; Fidelity 30: Dock, 0.75x, FSR1, VRS Light, mesh on, 30 fps. The rest
    // of each (occlusion, draw distance and fog, foliage, LOD, shadows, ground plants and stones, the compute merge) is ZeldaDefaults.extras
    static final Preset PERFORMANCE_60 = new Preset(HANDHELD, "0.75", "fsr1", 0, "light", true, 60, true, false, false);   // 341: 720p window, 0.75x scene, mesh off, vegetation off
    static final Preset FIDELITY_30 = new Preset(null, "0.75", "fsr1", 0, "light", false, 30, false, true, false);   // 341: the player's window (1080p docked, 720p handheld), 0.75x scene, mesh on, full vegetation   // BUILD-A item 6: mesh on in Fidelity again, as up to 291 (the grass needs it); off in Performance and Low End
    // EVOLVED: 281 item 5 — Low End 30: Handheld 0.5x FSR1, VRS Light, mesh off, 30 fps, RAM saver Strong (with the memory level Low End: ZeldaDefaults.extras)
    static final Preset LOW_END_30 = new Preset(HANDHELD, "0.5", "fsr1", 0, "light", true, 30, false, false, false);   // 341: 720p window, 0.5x scene, mesh off, auto distance
    static final String LOW30 = "Low End 30", LOW30_LINE = Words.s("gd_low30_line", "For weaker phones or phones with 8 GB of RAM. 30 FPS at the lowest cost."),
            FID30_WARN = Words.s("gd_fid30_warn", "Precise occlusion: a more faithful picture; it may sit between 26 and 28 FPS in the heaviest areas.");

    static void apply(SharedPreferences sp, String id, Preset p) {
        // (279: the upscaler marked as chosen, so the 273 migration does not turn FSR1 back into SGSR1)
        SharedPreferences.Editor pe = sp.edit(); if (p.mode != null) pe.putString(gk(K_MODE, id), p.mode);
        pe.putString(gk(K_FACTOR, id), p.factor).putString(gk(K_UPSCALER, id), p.upscaler)
                .putInt(gk(K_VRS, id), p.vrs).putString(gk(K_COVER, id), p.cover).putBoolean(gk(K_UPSCALER_MANUAL, id), true).putBoolean(gk(K_MIGRATED_273, id), true)
                .putInt(gk("mesh_replay_policy", id), p.meshOff ? 1 : 0).remove(gk(Prefs.MESH_PLAYER, id)).putInt(gk("fps_cap", id), p.cap)
                .putBoolean(gk("hold60", id), p.hold60).putBoolean(gk("full_vegetation", id), p.vegetation)
                .putBoolean(gk("ram_saver", id), p.ramSaver).putBoolean(gk("ram_saver_strong", id), false).putBoolean(gk(K_MIGRATED, id), true)
                .putString(gk(K_PROFILE, id), p == PERFORMANCE_60 ? "perf60" : p == LOW_END_30 ? "low30" : "fid30").commit();
        if (ExperimentalOpts.OOT.equals(id)) ZeldaDefaults.extras(sp, id, p == PERFORMANCE_60 ? ZeldaDefaults.PERF60 : p == LOW_END_30 ? ZeldaDefaults.LOW30 : ZeldaDefaults.FID30);   // EVOLVED: 279 item 2 / 281 item 5
    }
    /** EVOLVED: 273 — whether the game runs the Performance 60 profile as applied (GameActivity asks the system for the game mode then) */
    static boolean perf60(SharedPreferences sp, String id) { return "perf60".equals(sp.getString(gk(K_PROFILE, id), null)) && PERFORMANCE_60.factor.equals(factor(sp, id)) && sp.getInt(gk("fps_cap", id), 0) == 60; }

    // ---- The launcher ----
    /** Whether above 1.0x is offered: not on a game whose NDSR stand-in denies DM_RES_SCALE (remembered from the host's res scale line: ressc_denied) */
    static boolean above1(Context c, String id) { return !Prefs.of(c).getBoolean(gk("ressc_denied", id), false); }

    /** A start's lines (GameActivity): replaces what the presets and the old Upscaler set; the overlay from the pack. Null for a game without Mode rows */
    static String env(Context c, String id, Map<String, String> packScenes, File packDir, List<String> env) {
        Profile prof = Profile.of(id);
        SharedPreferences sp = Prefs.of(c);
        if (!on(prof)) {   // EVOLVED: 274 §4 — Switch 1 (or a Switch 2 title without Mode rows): the one place its picture lines come from
            env.removeIf(l -> l.startsWith("DM_OPMODE=") || l.startsWith("DM_RES_SCALE=") || l.startsWith("DM_VK_PRESENT_SCALE=") || l.startsWith("DM_VK_VRS")
                    || l.startsWith("DM_VK_FSR=") || l.startsWith("DM_VK_FSR_SHARP=") || l.startsWith("DM_VK_NDSR=") || l.startsWith("DM_VK_NDSR_SHARP=") || l.startsWith("DM_VK_PRESENT_SGSR=") || l.startsWith("DM_VK_PRESENT_FXAA=") || l.startsWith("DM_VK_PRESENT_NEAREST="));   // 317: one upscaler (s1Env), not GameUpscaler's lines as well
            env.addAll(s1Env(sp, id));
            // 327: a Switch 2 game that sizes its 3D scenes by the graphics scale (graphics_scale rows: Mario Kart World), below 1x: the row for the mode's window times
            // the factor (the largest that fits, else the smallest: MKW handheld scale 2, 1280x720), as Banana Native's Game resolution; the game draws smaller itself
            double fv = s2Factor(id) ? factorValue(s1Factor(sp, id)) : 1.0;
            if (id != null && id.startsWith("04") && prof != null && "window".equals(prof.resolution)) {   // 327: Donkey Kong Bananza: the game's window at the mode's size times the factor
                boolean dock = DOCK.equals(s1Mode(sp, id));
                env.removeIf(l -> l.startsWith("DM_WINDOW_SIZE="));
                env.addAll(prof.resolutionEnv((int) Math.round((dock ? 1920 : 1280) * fv) + "x" + (int) Math.round((dock ? 1080 : 720) * fv)));
            } else if (id != null && id.startsWith("04") && fv <= 1.0 && prof != null) {   // (at 1x too: Mode alone set only DM_OPMODE, and MKW's handheld at scale 0 still drew 1920x1080)
                boolean dock = DOCK.equals(s1Mode(sp, id));
                List<String> gs = prof.resolutionEnv((int) Math.round((dock ? 1920 : 1280) * fv) + "x" + (int) Math.round((dock ? 1080 : 720) * fv));
                if (gs.stream().anyMatch(l -> l.startsWith("DM_GRAPHICS_SCALE="))) {
                    env.removeIf(l -> l.startsWith("DM_OPMODE=") || l.startsWith("DM_GRAPHICS_SCALE=") || l.startsWith("DM_GRAPHICS_SIZE="));
                    env.addAll(gs);
                }
            }
            return null;
        }
        migrate(sp, id);
        Map<String, Mode> ms = modes(prof.displayModes);
        Mode m = ms.get(mode(sp, id)); if (m == null) m = ms.values().iterator().next();
        Plan p = plan(m, factor(sp, id), upscaler(sp, id), vrs(sp, id), vrsPath(id), cover(sp, id), palette(prof), above1(c, id));
        env.removeIf(l -> l.startsWith("DM_OPMODE=") || l.startsWith("DM_GRAPHICS_SCALE=") || l.startsWith("DM_WINDOW_SIZE=") || l.startsWith("DM_ROMFS_OVERLAY=") || l.startsWith("DM_RES_SCALE=")
                || l.startsWith("DM_VK_NDSR=") || l.startsWith("DM_VK_FSR=") || l.startsWith("DM_VK_PRESENT_NEAREST=") || l.startsWith("DM_VK_VRS") || l.startsWith("DM_VK_OOT_HOTPASS_VRS="));   // (DM_VK_VRS* covers DM_VK_VRS_COVERAGE)
        env.addAll(p.env);
        // 350: games with their own resolution or picture solution (scene overlays, the wide-picture camera and HUD gates: oot_wide.c, dkb_wide.c, mkw_wide.c, mtf_wide.c)
        // never take the host render-target scale: DM_RES_SCALE dropped and DM_RES_SCALE_OFF=1 (the host then refuses one set by hand too: vka_resscale.inc vka_rs_init)
        if (OWN_RES.contains(id.toUpperCase(java.util.Locale.ROOT))) { env.removeIf(l -> l.startsWith("DM_RES_SCALE=") || l.startsWith("DM_RES_SCALE_OFF=")); env.add("DM_RES_SCALE_OFF=1"); }
        String note = p.note;
        if (p.overlay != null) {
            File ov = SceneRes.overlay(packScenes, packDir, p.overlay);
            if (ov != null) env.add(SceneRes.envLine(ov));
            else note = "[RED] [nxlaunch] display: the pack has no " + p.overlay + " overlay: Prepare again (the game's own palette until then). " + note;
        }
        return note;
    }

    /**
     * EVOLVED: 273 — GameActivity, every few seconds of play: what the game drew, kept by game, mode and factor (the labels from the next look at the page), compared
     * once with what was asked ([RED] in the log when they differ), and DM_RES_SCALE refused by the upscaler's stand-in remembered (ressc_denied: above 1.0x is
     * then offered as unavailable). Returns the line logged, or null
     */
    static String observe(Context c, String id) {
        Profile prof = Profile.of(id);
        if (Native.s1) return null;   // 298 item 5: the S1 host has no displayStatus
        int[] v = parseStatus(Native.displayStatus());
        if (v == null) return null;
        SharedPreferences sp = Prefs.of(c);
        if (!on(prof)) {   // EVOLVED: 274 §4 — Switch 1: the scene's size, for the Resolution label
            if (v[2] > 0 && v[3] > 0) sp.edit().putString(measureKey(id, s1Mode(sp, id), s1Factor(sp, id)), v[2] + "x" + v[3]).apply();
            return null;
        }
        Map<String, Mode> ms = modes(prof.displayModes);
        String mo = mode(sp, id), f = factor(sp, id); Mode m = ms.get(mo); if (m == null) return null;
        String key = measureKey(id, mo, f), now = "crop " + v[0] + "x" + v[1] + " scene " + v[2] + "x" + v[3] + " out " + v[4] + "x" + v[5] + " rs_denied " + v[6];
        SharedPreferences.Editor e = sp.edit();
        if (v[6] != 0) e.putBoolean(gk("ressc_denied", id), true);
        String line = null;
        if (!now.equals(sp.getString(key, null))) { e.putString(key, now); line = compare(plan(m, f, upscaler(sp, id), 0, vrsPath(id), palette(prof), true), v); }
        e.apply();
        return line;
    }

    /** The running game can be switched to Docked (CtrlScreen): its Mode is the Switch 1 kind's, is Handheld now and the game does not need it */
    static boolean canDock(Context c, String id) { return id != null && !on(Profile.of(id)) && ScreenMode.fixed(id) == null && HANDHELD.equals(s1Mode(Prefs.of(c), id)); }

    private static void choose(Context c, String title, String[] labels, int cur, java.util.function.IntConsumer pick) {
        new AlertDialog.Builder(c).setTitle(title).setSingleChoiceItems(labels, cur, (d, w) -> { pick.accept(w); d.dismiss(); }).setNegativeButton(Tx.s(R.string.common_cancel), null).show();
    }

    /** EVOLVED: 274 §4 — Settings › "Switch 2" and "Switch 1": each family's defaults (Mode, Resolution, Upscaler, VRS); a game's own choice overrides them.
     *  Switch 2 stores the plain keys (str's fallback), Switch 1 "s1_<key>" (s1Str's). Replaces the old global Resolution and Upscaler rows. */
    static void globalRows(Context a, boolean s1, android.widget.LinearLayout into) {
        SharedPreferences sp = Prefs.of(a); String p = s1 ? S1 : "";
        String[] modes = s1 ? S1_MODES : new String[]{HANDHELD, DOCK}, modeNames = s1 ? s1ModeNames() : s1ModeNames();
        String[] facs = s1 ? S1_FACTORS : FACTORS, ups = s1 ? S1_UPSCALERS : UPSCALERS, upn = s1 ? S1_UPSCALER_NAMES : UPSCALER_NAMES;
        Ui.Setting[] r = new Ui.Setting[4];
        Runnable show = () -> {
            r[0].value(modeNames[Math.max(0, java.util.Arrays.asList(modes).indexOf(sp.getString(p + K_MODE, HANDHELD)))]);
            r[1].value(sp.getString(p + K_FACTOR, "1") + "x");
            r[2].value(upn[Math.max(0, java.util.Arrays.asList(ups).indexOf(sp.getString(p + K_UPSCALER, "sgsr1")))]);
            r[3].value(VRS_NAMES[vrsIdx(sp.getInt(p + K_VRS, 0))]);
        };
        final String tMode = Tx.s(s1 ? R.string.defb_s1_mode : R.string.defb_s2_mode), tRes = Tx.s(s1 ? R.string.defb_s1_resolution : R.string.defb_s2_resolution);   // DEF-B B2: each panel's own row (SettingsSections)
        final String tUps = Tx.s(s1 ? R.string.defb_s1_upscaler : R.string.defb_s2_upscaler), tVrs = Tx.s(s1 ? R.string.defb_s1_vrs : R.string.defb_s2_vrs);
        r[0] = new Ui.Setting(a, "🎮", tMode, v -> choose(a, tMode, modeNames, 0, w -> { sp.edit().putString(p + K_MODE, modes[w]).apply(); show.run(); }));
        r[1] = new Ui.Setting(a, "🖼️", tRes, v -> { String[] l = new String[facs.length]; for (int i = 0; i < l.length; i++) l[i] = facs[i] + "x";
            choose(a, tRes, l, java.util.Arrays.asList(facs).indexOf(sp.getString(p + K_FACTOR, "1")), w -> { sp.edit().putString(p + K_FACTOR, facs[w]).apply(); show.run(); }); });
        r[2] = new Ui.Setting(a, "🔍", tUps, v -> choose(a, tUps, upn, java.util.Arrays.asList(ups).indexOf(sp.getString(p + K_UPSCALER, "sgsr1")),
                w -> { sp.edit().putString(p + K_UPSCALER, ups[w]).apply(); show.run(); }));
        r[3] = new Ui.Setting(a, "🧩", tVrs, v -> choose(a, tVrs, VRS_NAMES, vrsIdx(sp.getInt(p + K_VRS, 0)), w -> { sp.edit().putInt(p + K_VRS, vrsStore(w)).apply(); show.run(); }));
        if (s1) r[3].note(Tx.s(R.string.ui_off_by_default) + s1VrsWarn() + ".");
        for (Ui.Setting s : r) { if (s1 && s == r[3]) continue; s.chevron(a); into.addView(s.view); }   // 316: no VRS for Switch 1 (s1Vrs)
        show.run();
    }

    /** EVOLVED: 274 §4 — Game settings › Picture of a Switch 1 game: the same four selectors on its implementation (s1Env); no one-tap profiles */
    static void s1Rows(MainActivity a, Game g, java.util.function.Consumer<Ui.Setting> picture, Runnable done) { s1Rows((Context) a, g.titleId, picture, done); }
    /** 315: also the in-game menu's Screen tab of a Switch 1 game, or of a Switch 2 game without Mode rows (SidePanel) */
    static void s1Rows(Context a, String id, java.util.function.Consumer<Ui.Setting> picture, Runnable done) { s1Rows(a, id, picture, done, true); }
    /** 317: the Switch 1 console mode chosen while the game runs (SidePanel, Performance): kept as this game's Mode and posted to the host now (as Peanuts' Console mode) */
    static void s1SetMode(Context a, String id, boolean dock) {
        Prefs.of(a).edit().putString(gk(K_MODE, id), dock ? DOCK : HANDHELD).commit();
        if (a instanceof GameActivity && !Native.graphicsModeSet(-1, dock ? 1 : 0)) Native.note("Console mode: this host cannot change it while the game runs; it applies at the next start");
    }
    static boolean s1Dock(Context a, String id) { return DOCK.equals(s1Mode(Prefs.of(a), id)); }
    static void s1Rows(Context a, String id, java.util.function.Consumer<Ui.Setting> picture, Runnable done, boolean withMode) {
        SharedPreferences sp = Prefs.of(a);
        int mi = DOCK.equals(s1Mode(sp, id)) ? 1 : 0; String mo = S1_MODES[mi];
        if (withMode && !EldenSettings.on(id)) picture.accept(new Ui.Setting(a, "🎮", titleMode(), v -> choose(a, titleMode(), s1ModeNames(), mi, w -> { s1SetMode(a, id, w == 1); done.run(); }))
                .value(s1ModeNames()[mi]).chevron(a));   // 319: no note (it changes live; the old text said otherwise)
        if (!(a instanceof GameActivity) && s2Factor(id)) picture.accept(new Ui.Setting(a, "🖼️", titleRes(), v -> {   // 324: the scale only in the game settings; 327: on Switch 2 only where it really scales
            String[] l = new String[S1_FACTORS.length]; for (int i = 0; i < l.length; i++) l[i] = s1Label(sp, id, mo, S1_FACTORS[i]);
            choose(a, titleRes(), l, java.util.Arrays.asList(S1_FACTORS).indexOf(s1Factor(sp, id)), w -> { sp.edit().putString(gk(K_FACTOR, id), S1_FACTORS[w]).commit(); done.run(); });
        }).value(s1Label(sp, id, mo, s1Factor(sp, id))).chevron(a));
        int ui = java.util.Arrays.asList(S1_UPSCALERS).indexOf(s1Upscaler(sp, id));
        picture.accept(new Ui.Setting(a, "🔍", titleUpscaler(), v -> choose(a, titleUpscaler(), S1_UPSCALER_NAMES, ui, w -> { sp.edit().putString(gk(K_UPSCALER, id), S1_UPSCALERS[w]).putBoolean(gk(K_UPSCALER_MANUAL, id), true).commit(); done.run(); }))
                .value(S1_UPSCALER_NAMES[ui]).chevron(a));
        sharpRow(a, id, picture, done);   // 317
        if (id != null && id.startsWith("01")) {   // 318: Low RAM mode, Switch 1 only (at the next start)
            String[] ln = { Tx.s(R.string.s1_low_ram_auto), Tx.s(R.string.s1_low_ram_on), Tx.s(R.string.s1_low_ram_off) }; int lm = s1LowRam(sp, id);
            picture.accept(new Ui.Setting(a, "💾", Tx.s(R.string.s1_low_ram_mode), v -> choose(a, Tx.s(R.string.s1_low_ram_mode), ln, lm, w -> { sp.edit().putInt(gk("s1_low_ram", id), w).commit(); done.run(); }))
                    .value(ln[lm]).chevron(a));
        }
        int vr = s1Vrs(sp, id);
        if (vr >= 0) return;   // 316: no VRS row (s1Vrs)
        picture.accept(new Ui.Setting(a, "🧩", titleVrs(), v -> choose(a, titleVrs(), VRS_NAMES, vrsIdx(vr), w -> { sp.edit().putInt(gk(K_VRS, id), vrsStore(w)).putString(gk(K_COVER, id), "light").commit(); done.run(); }))
                .value(VRS_NAMES[vrsIdx(vr)]).note(Tx.s(R.string.ui_variable_rate_shading_by_pass_generic) + s1VrsWarn() + ".").chevron(a));
    }

    /** 317: FSR sharpness (RCAS stops, GameUpscaler.SHARPS), the game's own: DM_VK_FSR_SHARP and DM_VK_NDSR_SHARP at the next start, on both consoles */
    static void sharpRow(Context a, String id, java.util.function.Consumer<Ui.Setting> picture, Runnable done) {
        SharedPreferences sp = Prefs.of(a); float cur = GameUpscaler.presentSharp(sp, id);
        int ci = 0; for (int i = 0; i < GameUpscaler.SHARPS.length; i++) if (GameUpscaler.SHARPS[i] == cur) ci = i; final int sel = ci;
        picture.accept(new Ui.Setting(a, "🔆", Tx.s(R.string.common_fsr_sharpness), v -> choose(a, Tx.s(R.string.common_fsr_sharpness), GameUpscaler.SHARP_NAMES, sel, w -> { sp.edit().putFloat(gk("ndsr_sharp", id), GameUpscaler.SHARPS[w]).commit(); done.run(); }))
                .value(GameUpscaler.SHARP_NAMES[sel]).chevron(a));
    }
    /** 298 item 4: a Switch 2 game's Mode, Resolution factor, Upscaler and VRS rows (GameSettings › Picture and the in-game menu's Screen tab); done: redraw */
    static void s2Rows(Context a, String id, java.util.function.Consumer<Ui.Setting> picture, Runnable done) {
        Profile prof = Profile.of(id); SharedPreferences sp = Prefs.of(a);
        migrate(sp, id);
        Map<String, Mode> ms = modes(prof.displayModes);
        Mode m = ms.get(mode(sp, id)); if (m == null) m = ms.values().iterator().next();
        final Mode cur = m;
        List<String> modeNames = new ArrayList<>(ms.keySet());
        picture.accept(new Ui.Setting(a, "🎮", titleMode(), v -> {
            String[] labels = new String[modeNames.size()]; for (int i = 0; i < labels.length; i++) labels[i] = ms.get(modeNames.get(i)).label();
            choose(a, titleMode(), labels, modeNames.indexOf(cur.name), w -> { sp.edit().putString(gk(K_MODE, id), modeNames.get(w)).commit();
                // 318: the console's mode changes now (hle_oe nxhost_graphics_mode_set posts the dock notification); the 3D scene size follows at the next start (RomFS overlay)
                if (a instanceof GameActivity) Native.graphicsModeSet(-1, ms.get(modeNames.get(w)).op);
                done.run(); });
        }).value(cur.label()).note(NOTE_MODE).chevron(a));
        List<String> fs = factorChoices(factor(sp, id));
        boolean up = above1(a, id);
        if (!(a instanceof GameActivity)) picture.accept(new Ui.Setting(a, "🖼️", titleRes(), v -> {   // 324: the scale only in the game settings
            String[] labels = new String[fs.size()];
            for (int i = 0; i < labels.length; i++) labels[i] = label(cur, fs.get(i), sp.getString(measureKey(id, cur.name, fs.get(i)), null)) + (factorValue(fs.get(i)) > 1.0 && !up ? " (" + NOTE_ABOVE + ")" : "");
            choose(a, titleRes(), labels, fs.indexOf(factor(sp, id)), w -> { sp.edit().putString(gk(K_FACTOR, id), fs.get(w)).commit(); done.run(); });
        }).value(label(cur, factor(sp, id), sp.getString(measureKey(id, cur.name, factor(sp, id)), null))).chevron(a));
        picture.accept(new Ui.Setting(a, "🔍", titleUpscaler(), v ->
            choose(a, titleUpscaler(), UPSCALER_NAMES, upscalerIndex(upscaler(sp, id)), w -> { sp.edit().putString(gk(K_UPSCALER, id), UPSCALERS[w]).putBoolean(gk(K_UPSCALER_MANUAL, id), true).commit(); done.run(); })
        ).value(UPSCALER_NAMES[upscalerIndex(upscaler(sp, id))]).chevron(a));
        sharpRow(a, id, picture, done);   // 317
        picture.accept(new Ui.Setting(a, "🧩", titleVrs(), v ->
            choose(a, titleVrs(), VRS_NAMES, vrsIdx(vrs(sp, id)), w -> { sp.edit().putInt(gk(K_VRS, id), vrsStore(w)).putString(gk(K_COVER, id), "light").commit(); done.run(); })
        ).value(VRS_NAMES[vrsIdx(vrs(sp, id))]).note(Tx.s(R.string.ui_variable_rate_shading_light_shades_the) + vrsPath(id) + " path). From the next start; without driver support the log says so and every pixel is shaded.").chevron(a));
    }

    /** Game settings › Picture: Mode, Resolution, Upscaler, VRS and the two profiles; done: redraw the page */
    static void rows(MainActivity a, Game g, java.util.function.Consumer<Ui.Setting> picture, Runnable done) {
        String id = g.titleId; Profile prof = Profile.of(id); SharedPreferences sp = Prefs.of(a);
        if (!on(prof)) { s1Rows(a, g, picture, done); return; }   // EVOLVED: 274 §4
        s2Rows(a, id, picture, done);   // 298 item 4: the same four rows in the in-game menu (SidePanel)
        picture.accept(new Ui.Setting(a, "⚡", PERF60, v -> new AlertDialog.Builder(a).setTitle(PERF60).setMessage(Words.s("gd_perf60_msg", "Handheld 0.5x FSR1, VRS Light, mesh off, 60 fps, distance 100, foliage 25%, reduced plants, two frames in flight.\n\n") + PERF60_WARN)
                .setPositiveButton(android.R.string.ok, (d, w) -> { apply(sp, id, PERFORMANCE_60); done.run(); }).setNegativeButton(Tx.s(R.string.common_cancel), null).show()).note(PERF60_WARN));
        picture.accept(new Ui.Setting(a, "🌿", FID30, v -> { apply(sp, id, FIDELITY_30); done.run(); }).note(Words.s("gd_fid30_note", "Handheld 0.75x FSR1, VRS Light, mesh on, 30 fps, Precise occlusion, distance 120, reduced plants.") + " " + FID30_WARN));
        if (ExperimentalOpts.OOT.equals(id))   // EVOLVED: 281 item 5
            picture.accept(new Ui.Setting(a, "🔋", LOW30, v -> { apply(sp, id, LOW_END_30); done.run(); }).note(Words.s("gd_low30_note", "Handheld 0.5x FSR1, mesh off, 30 fps, distance 80 (automatic), foliage 25%, clock floor automatic, Low End memory.") + " " + LOW30_LINE));
    }
}
