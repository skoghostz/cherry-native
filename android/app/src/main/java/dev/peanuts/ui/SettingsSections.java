package dev.peanuts.ui;

import dev.nxnative.android.PrefsSplit;
import dev.nxnative.android.PrefsSplit.Console;

import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import java.util.function.BiFunction;

/**
 * The sections of Settings as data, in three panels that never share a row (DEF-B B2): Switch 1 (Peanuts' engine, 0100… games: gear "1"), Switch 2 (Banana's
 * engine and ours, 0400… games: gear "2") and the App (the menu's App group: no engine switch). Each section has its label, icon, line and groups; each group
 * its rows. A row is found by its title's string resource (its entry name, "common_gpu_driver"), never by the translated text: SettingsPage turns a row's title
 * back into the resource names whose text it is in the app's language (that is how the 290 pages went empty in Portuguese: the table had the English titles).
 * Every row names its console and the launcher keys it writes; a SettingsPage of one console refuses a row of another (forConsole, Panel.check).
 * Plain Java, no Android: SettingsSplitJvmTest (Gradle check) and peanuts/tests/test_settings_sections.py run on it.
 */
public final class SettingsSections {
    private SettingsSections() {}

    /** A row: its title's string resource (entry name), its English title (the fallback, and the search's), its tile's icon, its console and the keys it writes */
    public static final class Row {
        public final String res, title, icon;
        public final Console console;
        public final List<String> keys;
        Row(Console c, String res, String title, String icon, String... keys) {
            if (c == null) throw new IllegalArgumentException("a row needs its console: " + res);
            this.console = c; this.res = res; this.title = title; this.icon = icon; this.keys = Collections.unmodifiableList(java.util.Arrays.asList(keys));
        }
    }

    /** A group of rows under its label, in one card */
    public static final class Group {
        public final String labelRes, label;
        public final List<Row> rows;
        Group(String labelRes, String label, Row... rows) { this.labelRes = labelRes; this.label = label; this.rows = Collections.unmodifiableList(java.util.Arrays.asList(rows)); }
    }

    /** A section: a page of its own, an entry of the sidebar or the drawer */
    public static final class Section {
        public final String key, labelRes, label, icon, lineRes, line;
        public final Console console;
        public final List<Group> groups;
        Section(Console c, String key, String labelRes, String label, String icon, String lineRes, String line, Group... groups) {
            this.console = c; this.key = key; this.labelRes = labelRes; this.label = label; this.icon = icon; this.lineRes = lineRes; this.line = line;
            this.groups = Collections.unmodifiableList(java.util.Arrays.asList(groups));
            for (Group g : groups) for (Row r : g.rows) if (r.console != c) throw new IllegalStateException("section " + key + " (" + c + ") takes a " + r.console + " row: " + r.res);
        }
    }

    /** Where a row goes: its section and its group's label ("More" for a row the table does not know) */
    public static final class Place {
        public final Section section;
        public final String group;
        public final String icon;   // the tile's icon, null when the table does not know the row
        public final Row row;       // null when the table does not know the row
        Place(Section s, String group, String icon, Row row) { section = s; this.group = group; this.icon = icon; this.row = row; }
        @Override public String toString() { return section.key + "/" + group; }
    }

    public static final String MORE = "More";

    private static Row r(Console c, String res, String title, String icon, String... keys) { return new Row(c, res, title, icon, keys); }
    private static Row s1(String res, String title, String icon, String... keys) { return r(Console.S1, res, title, icon, keys); }
    private static Row s2(String res, String title, String icon, String... keys) { return r(Console.S2, res, title, icon, keys); }
    private static Row app(String res, String title, String icon, String... keys) { return r(Console.APP, res, title, icon, keys); }
    private static Group g(String res, String label, Row... rows) { return new Group(res, label, rows); }

    // ---- Switch 1 (gear "1"): Peanuts 0.1.10's Library, Console and Graphics, Graphics first as on the Switch 2 panel (issue 36); only 0100… games, only the Switch 1 engine (settings_s1) ----
    private static List<Section> s1Panel(BiFunction<String, String, String> t) {
        Console c = Console.S1;
        return list(
                sec(t, c, "s1_graphics", "defb_sec_graphics", "Graphics", "driver", "defb_line_s1_graphics", "Every Switch 1 game's defaults. A game's own settings come first.",
                        g("defb_grp_driver", "Driver", s1("defb_s1_import_driver", "Switch 1: Import a GPU driver", "driver")),
                        g("defb_grp_picture", "Picture", s1("defb_s1_mode", "Switch 1: Mode", "game", "s1_op_mode"), s1("defb_s1_resolution", "Switch 1: Resolution", "search", "s1_res_factor"),
                                s1("defb_s1_upscaler", "Switch 1: Upscaler", "search", "s1_upscaler"), s1("defb_s1_vrs", "Switch 1: VRS", "gauge", "s1_vrs_rate"),
                                // 296: the 0.1.11 Graphics rows (the Switch 1 engine's)
                                s1("ui_console_mode", "Console mode", "docked"), s1("ui_resolution_scale", "Resolution scale", "scale"),
                                s1("ui296_crt_filter", "CRT filter", "crt"), s1("ui296_crt_filter_bottom", "CRT filter on the bottom screen", "crt"),
                                s1("ui_smooth_experience", "Smooth Experience", "peanut"))),
                sec(t, c, "s1_library", "defb_sec_library", "Library", "library", "defb_line_s1_library", "Where the app finds your Switch 1 games, the space they take and the time you played.",
                        g("defb_grp_folders", "Folders", s1("pn_game_folder", "Game folder", "folder"), s1("pn_update_folder", "Update folder", "update"), s1("pn_dlc_folder", "DLC folder", "dlc"),
                                s1("pn_build_folders", "Build folders", "build"), s1("pn_rescan", "Rescan", "search"),
                                // 296: the 0.1.11 Library rows (Switch 1 library)
                                s1("ui296_update_and_dlc_folder", "Update and DLC folder", "addons"), s1("ui296_build_folder", "Build folder", "folder-build"), s1("ui021_saves_folder", "Saves folder", "folder-saves"),
                                s1("ui296_frontend_pictures", "Frontend pictures", "picture"), s1("ui296_frontend_folder", "Frontend folder", "external"), s1("ui_add_folder_2", "Add folder", "add"),
                                s1("ui_load_nsp_xci_directly", "Load NSP / XCI directly", "download")),
                        g("ui296_grp_builds", "Builds", s1("ui_only_while_charging", "Only while charging", "battery"), s1("ui_overnight", "Overnight", "sleep"),
                                s1("ui_build_kits", "Build kits", "build"), s1("ui_mod_kits", "Mod kits", "mods")),
                        g("defb_grp_space", "Space", s1("pn_free_up_space", "Free up space", "trash")),
                        g("defb_grp_play_time", "Play time", s1("pn_played", "Played", "clock"))),
                sec(t, c, "s1_console", "defb_sec_console", "Console", "console", "defb_line_s1_console", "What Switch 1 games find on a console of their own: its keys and its firmware.",
                        g("defb_grp_keys_firmware", "Keys and firmware", s1("pn_keys", "Keys", "key"), s1("pn_firmware", "Firmware", "driver"),
                                s1("defb_s1_import", "Switch 1 import", "download"))));
    }

    // ---- Switch 2 (gear "2"): Banana's global settings and ours; only 0400… games, only the Switch 2 engine (settings_s2) ----
    private static List<Section> s2Panel(BiFunction<String, String, String> t) {
        Console c = Console.S2;
        return list(
                sec(t, c, "graphics", "defb_sec_graphics", "Graphics", "driver", "defb_line_s2_graphics", "Every Switch 2 game's defaults. A game's own settings come first.",
                        g("defb_grp_driver", "Driver", s2("common_gpu_driver", "GPU driver", "driver", "gpu_driver"), s2("defb_s2_import_driver", "Import a GPU driver", "driver")),
                        g("defb_grp_picture", "Picture", s2("defb_s2_mode", "Mode", "game", "op_mode"), s2("defb_s2_resolution", "Resolution", "search", "res_factor"),
                                s2("defb_s2_upscaler", "Upscaler", "search", "upscaler"), s2("defb_s2_vrs", "VRS", "gauge", "vrs_rate"),
                                s2("common_fsr_sharpness", "FSR sharpness", "search", "present_fsr_sharp", "ndsr_sharp"), s2("common_dynamic_resolution", "Dynamic resolution", "gauge", "drs2"),
                                s2("common_display", "Display", "screen-landscape", "stretch"), s2("common_picture_size", "Picture size", "screen-landscape", "picture_size")),
                        g("defb_grp_speed", "Speed", s2("common_frame_rate_cap", "Frame rate cap", "gauge", "fps_cap"), s2("settings_frame_generation", "Frame generation", "gauge"),
                                s2("common_use_fast_cores", "Use fast cores", "gauge", "pin_threads"), s2("settings_overlay", "Overlay", "list", "overlay"),
                                s2("settings_building_shaders_label", "Building shaders label", "list", "layer_label"))),
                sec(t, c, "system", "defb_sec_system", "System", "console", "defb_line_s2_system", "The clock, the folders and the shaders of Switch 2 games.",
                        g("defb_grp_clock", "Clock", s2("common_time_of_day", "Time of day", "clock", "time_override")),
                        g("defb_grp_folders", "Folders", s2("common_folders", "Folders", "folder"), s2("settings_storage", "Storage", "storage"),
                                s2("settings_update_shaders_automatically", "Update shaders automatically", "download", "auto_shader_update"))),
                sec(t, c, "s2_developer", "defb_sec_developer", "Developer", "build", "defb_line_s2_developer", "Every switch of the Switch 2 engine. Leave them as they are unless you were asked to change one.",
                        g("defb_grp_testing", "Testing", s2("settings_advanced", "Advanced", "settings"), s2("settings_tester_settings", "Tester settings", "build", "tester_rows"))));
    }

    // ---- App (the menu's App group): no engine switch (settings_app) ----
    private static List<Section> appPanel(BiFunction<String, String, String> t) {
        Console c = Console.APP;
        return list(
                sec(t, c, "controls", "defb_sec_controls", "Controls", "controller", "defb_line_controls", "Buttons, touch controls and the controller, for every game.",
                        g("defb_grp_buttons", "Buttons", app("common_button_mapping", "Button mapping", "controller", "pad_map"), app("settings_xbox_button_label_swap", "Xbox button label swap", "controller", "xbox_buttons")),
                        g("defb_grp_touch", "Touch", app("common_on_screen_controls", "On-screen controls", "game", "touch_mode"), app("settings_show_hide_button", "Show / hide button", "game", "touch_toggle"),
                                app("settings_touch_look", "Touch look", "game", "touch_look"), app("game_motion_sensitivity", "Motion sensitivity", "controller", "motion_sens")),
                        g("defb_grp_controller", "Controller", app("settings_controller_in_game_panel", "Controller: in-game panel", "controller", "panel_pad"), app("common_rumble", "Rumble", "controller", "rumble"),
                                app("settings_panel_look", "Panel look", "list", "panel_look"), app("game_player_1", "Player 1", "controller", "player_one"), app("game_pause_on_return", "Pause on return", "play", "pause_return"),
                                app("ui_quick_menu_button", "Quick menu button", "controller"), app("ui_mods_tab", "Mods tab", "mods"))),
                sec(t, c, "screens", "defb_sec_screens", "Screens", "companion", "defb_line_screens", "What each screen shows, and when the screen stays on.",
                        g("defb_grp_display", "Display", app("common_screen_rotation", "Screen rotation", "screen-landscape", "rotation_auto"),
                                app("settings_keep_the_screen_on_while", "Keep the screen on while preparing", "awake", "keep_screen_preparing"), app("settings_startup_log", "Startup log", "list", "startup_log"),
                                app("ui_start_screen", "Start screen", "play")),
                        g("ui296_grp_companion", "Companion", app("ui_bottom_screen", "Bottom screen", "companion"), app("ui_swap_screens", "Swap screens", "companion"),
                                app("ui_dual_screen_companions", "Dual-screen companions", "companion"), app("ui_companion_beside_the_game", "Companion beside the game", "companion"),
                                app("ui_companion_on_a_tv", "Companion on a TV", "companion"), app("ui_games_without_a_companion", "Games without a companion", "companion"),
                                app("ui_tv_and_monitors", "TV and monitors", "screen-landscape"))),
                sec(t, c, "users", "ui296_sec_users", "Users", "user", "ui296_line_users", "Who plays, and the Miis and amiibo games can use.",
                        g("ui296_sec_users", "Users", app("common_users", "Users", "user"), app("ui_miis", "Miis", "user")),
                        g("ui_amiibo", "amiibo", app("ui_amiibo", "amiibo", "amiibo"), app("ui_amiibo_pictures", "amiibo pictures", "picture"))),
                sec(t, c, "app", "defb_sec_app", "App", "settings", "defb_line_app", "How the app looks and feels, and its updates.",
                        g("defb_grp_look", "Look", app("settings_language_title", "Language", "settings", "language"), app("settings_theme", "Theme", "settings", "ui_theme"),
                                app("settings_background", "Background", "settings", "ui_background"), app("settings_home_layout", "Home layout", "library", "home_layout"),
                                app("settings_ui_sounds", "Sounds", "play", "ui_sounds"), app("settings_my_sound", "My sound", "play"), app("settings_sample_games", "Sample games", "game", "demo_games"),
                                app("ui_home_view", "Home view", "library"), app("ui_haptics", "Haptics", "haptics"), app("ui_motion", "Motion", "motion"),
                                app("ui_sounds", "Sounds", "play")),
                        g("ui296_grp_popups", "Pop-ups", app("ui296_pop_ups", "Pop-ups", "layers"), app("ui296_pop_up_place", "Pop-up place", "layers"), app("ui296_pop_up_time", "Pop-up time", "clock"),
                                app("ui296_pop_up_size", "Pop-up size", "layers"), app("ui296_pop_ups_at_once", "Pop-ups at once", "layers"), app("ui296_pop_up_sound", "Pop-up sound", "sound")),
                        g("ui296_grp_notices", "Notices", app("ui_graphics_driver_notice", "Graphics driver notice", "driver"), app("ui_preparing_graphics_notice", "Preparing graphics notice", "hourglass"),
                                app("ui_play_with_other_apps_sound", "Play with other apps' sound", "audio")),
                        g("defb_grp_updates", "Updates", app("common_check_for_updates", "Check for updates", "download"), app("settings_auto_update_check", "Check for updates automatically", "download", "update_notify_off"), app("defb_update_channel", "Update channel", "download", "update_channel"),
                                app("settings_backup_before_update", "Back up saves before updating", "download", "backup_before_update"), app("settings_player_wiki", "Player wiki", "info"),
                                app("ui_app_update", "App update", "download"), app("ui_beta_updates", "Beta updates", "download"), app("ui_changelog", "Changelog", "info"))),
                sec(t, c, "help", "defb_sec_help", "Help", "info", "defb_line_help", "Checks for this device, the log, and answers to common questions.",
                        g("defb_grp_checks", "Checks", app("common_readiness_check", "Readiness check", "check"), app("settings_graphics_self_test", "Graphics self-test", "play")),
                        g("defb_grp_logs", "Logs", app("common_share_log", "Share log", "share")),
                        g("ui296_grp_answers", "Answers", app("ui296_questions_and_answers", "Questions and answers", "info"))),
                sec(t, c, "developer", "defb_sec_developer", "Developer", "build", "defb_line_app_developer", "For adb and the developer view only.",
                        g("defb_grp_testing", "Testing", app("settings_adb_control_debug", "ADB control (debug)", "build", "adb_control"), app("defb_developer_view", "Developer view", "build", "developer_readout"))),
                sec(t, c, "about", "defb_sec_about", "About", "cherry", "cherry_settings_about_note", "The app, the games in it and the people who made it."));
    }

    private static Section sec(BiFunction<String, String, String> t, Console c, String key, String labelRes, String label, String icon, String lineRes, String line, Group... groups) {
        Group[] tg = new Group[groups.length];
        for (int i = 0; i < groups.length; i++) tg[i] = new Group(groups[i].labelRes, t.apply(groups[i].labelRes, groups[i].label), groups[i].rows.toArray(new Row[0]));
        return new Section(c, key, labelRes, t.apply(labelRes, label), icon, lineRes, lineRes == null ? line : t.apply(lineRes, line), tg);
    }
    private static List<Section> list(Section... s) { return Collections.unmodifiableList(java.util.Arrays.asList(s)); }

    /** English: the tables as written (tests, a context with no resources) */
    public static final BiFunction<String, String, String> ENGLISH = (res, en) -> en;

    /** One console's panel, its labels in the app's language (t: string resource entry name and English → the text) */
    public static List<Section> forConsole(Console c, BiFunction<String, String, String> t) {
        return c == Console.S1 ? s1Panel(t) : c == Console.S2 ? s2Panel(t) : appPanel(t);
    }

    /** The panel SettingsPage shows now (use: lay() of a console's Settings); the App panel until one is chosen */
    public static List<Section> ALL = forConsole(Console.APP, ENGLISH);
    public static Console CURRENT = Console.APP;
    public static void use(Console c, BiFunction<String, String, String> t) { CURRENT = c; ALL = forConsole(c, t); }

    /** A row of one console placed on a page of another: refused (DEF-B B2: the 290 Graphics page had both consoles' Resolution and Upscaler) */
    public static void check(Console page, Row row) {
        if (row != null && row.console != page) throw new IllegalStateException("a " + row.console + " row (" + row.res + ") on the " + page + " panel");
    }

    /** What each section holds, in a few words: a tablet's tile of it (SettingsPage's hub); its line */
    public static String summary(Section s, boolean twoScreens) { return s.line; }
    /** 296: Peanuts 0.1.11's SettingsPage passes the device's kind (DeviceScreens): two screens or one */
    public static String summary(Section s, DeviceScreens.Kind kind) { return summary(s, kind == DeviceScreens.Kind.TWO_SCREENS); }
    public static String icon(Section s, DeviceScreens.Kind kind) { return s.key.equals("screens") ? kind.icon : s.icon; }

    /** A section's icon on this device: Screens shows two screens on a device with a second one, one screen on any other */
    public static String icon(Section s, boolean twoScreens) { return s.key.equals("screens") && !twoScreens ? "screen-landscape" : s.icon; }

    /** The rows whose icon shows what they are set to now: the row's resource, then pairs of how its value line starts and the icon for it */
    static final String[][] BY_VALUE = {
            {"common_screen_rotation", "Automatic", "screen-rotate", "Landscape", "screen-landscape", "Reverse", "screen-landscape-reverse"},   // Peanuts 0.2.1: the reverse fixed side
            {"settings_keep_the_screen_on_while", "on", "awake", "off", "sleep"}};

    public static boolean followsValue(String res) {
        for (String[] r : BY_VALUE) if (r[0].equals(res)) return true;
        return false;
    }

    public static String icon(Place p, String res, CharSequence value, Boolean on) {
        for (String[] r : BY_VALUE) {
            if (!r[0].equals(res)) continue;
            String now = on != null ? (on ? "on" : "off") : value == null ? "" : value.toString();
            for (int i = 1; i + 1 < r.length; i += 2) if (now.startsWith(r[i])) return r[i + 1];
        }
        return p == null ? null : p.icon;
    }

    public static Section section(String key) {
        for (Section s : ALL) if (s.key.equals(key)) return s;
        return null;
    }

    /** The first section of the panel showing now */
    public static Section first() { return ALL.get(0); }

    /**
     * Where a row goes: res, the resource names its title is the text of (SettingsPage.resOf; the English title matches too, for a row built with a literal);
     * a row this panel does not know goes to the first section's "More". Placing never puts a row in another console's panel: the panel's own table only
     */
    public static Place place(Set<String> res, String title) {
        for (Section s : ALL) for (Group g : s.groups) for (Row r : g.rows) if (res.contains(r.res) || r.title.equals(title)) return new Place(s, g.label, r.icon, r);
        return new Place(first(), MORE, null, null);
    }
    public static Place place(String title, String heading) { return place(Collections.<String>emptySet(), title); }

    /** The section of a heading: the panel's first section */
    static Section ofHeading(String heading) {
        if (heading != null) for (Section s : ALL) if (s.label.equalsIgnoreCase(heading.trim())) return s;
        return heading != null && heading.trim().equalsIgnoreCase("about") && section("about") != null ? section("about") : first();
    }

    /** The place a name points at (`nav to=settings section=...`): a section's label or key, or a group's label; null when it is none */
    public static Place find(String name) {
        if (name == null) return null;
        String n = name.trim();
        for (Section s : ALL) if (s.label.equalsIgnoreCase(n) || s.key.equalsIgnoreCase(n)) return new Place(s, null, s.icon, null);
        for (Section s : ALL) for (Group g : s.groups) if (g.label.equalsIgnoreCase(n)) return new Place(s, g.label, s.icon, null);
        return null;
    }

    public static List<String> names() {
        List<String> out = new ArrayList<>();
        for (Section s : ALL) out.add(s.label);
        return out;
    }

    public static List<String> groupOrder(Section s) {
        List<String> out = new ArrayList<>();
        for (Group g : s.groups) out.add(g.label);
        out.add(MORE);
        return out;
    }

    public static int order(Section s, String group, String title) {
        for (Group g : s.groups) if (g.label.equals(group)) for (int i = 0; i < g.rows.size(); i++) { Row r = g.rows.get(i); if (r.title.equals(title) || r.res.equals(title)) return i; }
        return Integer.MAX_VALUE;
    }

    /** Every row of a panel (SettingsSplitJvmTest) */
    public static List<Row> rows(Console c) {
        List<Row> out = new ArrayList<>();
        for (Section s : forConsole(c, ENGLISH)) for (Group g : s.groups) out.addAll(g.rows);
        return out;
    }

    /** Every string resource a panel's tables use (SettingsSplitJvmTest: each in values/ and values-pt-rBR/) */
    public static Set<String> resources() {
        Set<String> out = new LinkedHashSet<>();
        for (Console c : Console.values()) for (Section s : forConsole(c, ENGLISH)) {
            out.add(s.labelRes); if (s.lineRes != null) out.add(s.lineRes);
            for (Group g : s.groups) { out.add(g.labelRes); for (Row r : g.rows) out.add(r.res); }
        }
        return out;
    }

    /** The keys a console's rows write: each must be that console's file's (PrefsSplit.consoleOf) */
    public static boolean keysMatch(Row r) {
        for (String k : r.keys) if (PrefsSplit.consoleOf(k) != r.console) return false;
        return true;
    }
}
