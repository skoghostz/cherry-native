package dev.peanuts.ui;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * The areas of a game's page (GamePage), as data: each area's label, icon
 * and line, and for every row upstream's GameSettings and MainActivity.gameTab build, the area, the group and the Peanuts icon it gets. Keyed by the
 * row's title as upstream builds it. A row this table does not know (upstream added one) goes to the area of the heading it was built under, in a
 * group "More", with its own emoji, so nothing is lost after an update. Plain Java, no Android: peanuts/tests/test_game_page.py runs GameAreasJvmTest on it.
 */
public final class GameAreas {
    private GameAreas() {}

    public static final String GRAPHICS = "graphics", MODS = "mods", SAVES = "saves", OPTIONS = "options", CONTROLS = "controls", COMPANION = "companion",
            BUILD = "build", FILES = "files", HELP = "help", ADVANCED = "advanced", AMIIBO = "amiibo";
    public static final String MORE = "More";

    /** One area: its key, its label on its tile and over its page, its Peanuts icon, and the line the bottom screen and a phone's page show under its name */
    public static final class Area {
        public final String key, icon;
        public String label, line;   // 296: in the app's language (words)
        public final String enLabel;   // the English label, which the table's groups are named by
        Area(String key, String label, String icon, String line) { this.key = key; this.label = label; this.icon = icon; this.line = line; this.enLabel = label; }
    }

    /** The areas in the order of their tiles; Advanced last, as a quieter tile across the width */
    public static final List<Area> ALL = Collections.unmodifiableList(Arrays.asList(
            new Area(GRAPHICS, "Graphics", "picture", "How the game is drawn and how fast it runs. What is not set here follows Settings."),
            new Area(MODS, "Mods & Cheats", "mods", "Cheats and mods you added from this device. A cheat works at once in the game, a mod from its next start."),
            new Area(SAVES, "Saves", "saves", "The game's saves: back one up, bring one back, or give it to another user."),
            new Area(OPTIONS, "Game options", "game", "The game's own switches and its language. Most apply from the next start."),
            new Area(CONTROLS, "Controls", "controller", "Rumble, buttons and motion for this game. What is not set here follows Settings."),
            new Area(AMIIBO, "amiibo", "amiibo", "Your amiibo and every one this game uses: what each does here, the game's data on it, and Import."),
            new Area(COMPANION, "Companion", "companion", "The second screen's page made for this game, and what that screen shows while it runs."),
            new Area(BUILD, "Build", "build", "Makes the game from your files: the base, its update and DLC, where it goes and how long it takes."),
            new Area(FILES, "Files", "storage", "The game's files, its pack, its folders and its shortcut."),
            new Area(HELP, "Help", "info", "Your play time, the newest log for a bug report, and the game's details."),
            new Area(ADVANCED, "Advanced", "settings", "For testing and troubleshooting. Each switch starts at Auto.")));

    /** 296 (Cherry): an area's label and line in the app's language (GamePage.localize; the JVM test keeps the English) */
    public static void words(String key, String label, String line) {
        Area a = area(key);
        if (a == null) return;
        if (label != null) a.label = label;
        if (line != null) a.line = line;
    }

    /** 296 (Cherry): a row's title, heading or value as the app shows it (PT-BR) to the English this table is keyed by; GamePage.localize fills it */
    private static final Map<String, String> ALIAS = new HashMap<>();

    private static final Map<String, String> SHOWN = new HashMap<>();

    public static void alias(String shown, String english) {
        if (shown == null || english == null || shown.equals(english)) return;
        ALIAS.put(shown.trim(), english);
        SHOWN.putIfAbsent(english, shown.trim());
    }

    /** A group's name as the page shows it (its English name when no alias) */
    public static String shown(String english) {
        String s = SHOWN.get(english);
        return s != null ? s : english;
    }

    static String en(String s) {
        if (s == null) return null;
        String e = ALIAS.get(s.trim());
        return e != null ? e : s;
    }

    /** The English titles, headings and values the table is keyed by: GamePage.localize aliases only these */
    public static java.util.Set<String> keys() {
        java.util.Set<String> out = new java.util.HashSet<>(ROWS.keySet());
        out.addAll(HEADINGS.keySet());
        for (String[] r : BY_VALUE) for (String s : r) out.add(s);
        for (String g : GROUP_ORDER) out.add(g.substring(g.indexOf('/') + 1));
        out.add(MORE);
        return out;
    }

    public static Area area(String key) {
        for (Area a : ALL) if (a.key.equals(key)) return a;
        return null;
    }

    /** The area before (-1) or after (+1) this one, round, among those the page has */
    public static String step(List<String> shown, String key, int delta) {
        if (shown.isEmpty()) return key;
        int i = shown.indexOf(key);
        if (i < 0) return shown.get(0);
        return shown.get(Math.floorMod(i + delta, shown.size()));
    }

    /** Where a row goes: its area, its group, its icon (null: keep its emoji) and its place in the group */
    public static final class Place {
        public final String area, group, icon;
        public final int order;
        Place(String area, String group, String icon, int order) { this.area = area; this.group = group; this.icon = icon; this.order = order; }
        @Override public String toString() { return area + "/" + group + "/" + icon; }
    }

    private static final Map<String, Place> ROWS = new HashMap<>();
    private static final List<String> GROUP_ORDER = new ArrayList<>();

    private static void group(String area, String group, String... titlesAndIcons) {
        if (!GROUP_ORDER.contains(area + "/" + group)) GROUP_ORDER.add(area + "/" + group);   // 298: a group may be named again (its Switch 2 rows after its own)
        int base = 0;
        for (Place q : ROWS.values()) if (q.area.equals(area) && q.group.equals(group)) base = Math.max(base, q.order + 1);
        for (int i = 0; i < titlesAndIcons.length; i += 2) {
            if (ROWS.containsKey(titlesAndIcons[i])) throw new IllegalStateException("GameAreas: " + titlesAndIcons[i] + " is in two groups");   // no row in two cards
            ROWS.put(titlesAndIcons[i], new Place(area, group, titlesAndIcons[i + 1], base + i / 2));
        }
    }

    static {
        group(GRAPHICS, "Driver", "GPU driver", "driver");
        GROUP_ORDER.add(GRAPHICS + "/Preset");   // 298: the presets come before the picture
        group(GRAPHICS, "Picture", "Resolution", "resolution", "Window", "window", "3D scene", "scene", "Upscaling quality", "pie", "Graphics quality", "quality",
                "Console mode", "docked", "Resolution scale", "scale", "Upscaler", "upscale", "Motion clarity", "clarity", "Sharpness", "contrast",
                "Temporal sharpness", "contrast", "FSR sharpness", "contrast", "Display", "display", "Aspect ratio", "aspect");
        group(GRAPHICS, "Speed", "Frame rate cap", "gauge", "Hold 60 fps", "lock", "Full game speed", "fast-forward", "Dynamic resolution", "dynamic");   // (Frame generation: Cherry's row below; 0.2.1 listed it here too)
        group(OPTIONS, "Game options", "Switch 2 Edition", "cartridge", "Full vegetation", "leaf", "Hidden layers off", "layers", "Cheats", "mods",
                "Cheat files", "folder", "Link Play", "link", "Game language", "language", "Time of day", "sun", "amiibo", "amiibo");
        group(CONTROLS, "Controls", "Rumble", "rumble", "Button mapping", "buttons", "Motion sensitivity", "aim");
        group(COMPANION, "Companion", "Dual-screen companion", "companion", "Install from file", "pack-in", "Second screen", "screens-cover");
        group(SAVES, "Saves", "Back up saves", "save-up", "Restore saves", "history", "Import save", "save-down", "Copy to another user", "users",
                "Delete save data", "trash");
        group(BUILD, "Prepare", "Prepare again", "prism", "Preparing", "hourglass");
        group(FILES, "Pack", "Export pack…", "pack-out", "Import pack…", "pack-in");
        group(FILES, "On this device", "Folders", "folder", "Add to home screen", "shortcut");
        group(HELP, "Help", "Played", "clock", "Share log…", "share", "Share log", "share", "Share build log", "log-build");
        group(ADVANCED, "Advanced", "GPU timing", "timing", "Instanced draws", "copies", "Classic render passes", "passes", "Background pipelines", "pipeline",
                "RAM saver", "memory", "Use fast cores", "cores", "Pause on return", "pause", "Advanced switches", "search");
        // 298 item 3 (b): the Switch 2 rows Cherry's GameSettings builds for a 0400... game, keyed by their English titles (GamePage.localize maps PT to EN)
        group(GRAPHICS, "Preset", "Performance 60", "gauge", "Fidelity 30", "quality", "Low End 30", "memory", "Recommended", "check", "Custom", "settings");
        group(GRAPHICS, "Picture", "Mode", "docked", "VRS", "dynamic", "Game upscaler (DLSS)", "upscale", "Screen scaling", "scale", "Screen sharpness", "contrast",
                "Picture size", "display", "Overlay", "display", "Low RAM mode", "memory", "Building shaders label", "hourglass");
        group(GRAPHICS, "Speed", "Automatic mesh shaders", "prism", "Frame generation", "fast-forward", "Keep GPU clock up", "gauge");
        group(OPTIONS, "Game options", "Cover image", "picture", "Banner", "picture");
        group(CONTROLS, "Controls", "On-screen controls", "controller", "On-screen controls look", "controller", "Controller panel", "controller",
                "Xbox button labels", "buttons", "Screen rotation", "display");
        group(BUILD, "Shaders", "Shaders", "prism", "Shaders while playing", "prism", "Shader check skipped", "prism");
        group(HELP, "Details", "Title ID", "info");
        group(ADVANCED, "Live", "Occlusion", "layers", "Ground plants and stones", "leaf", "Optimize the game's computes", "cores", "Two frames in flight at 60 (experimental)", "copies",
                "GPU clock floor", "gauge", "Keep the CPU awake", "cores", "Memory use", "memory", "Draw distance", "scene", "Fog at the cut", "scene", "Foliage distance", "leaf",
                "Automatic distance", "scene", "Restore Zelda defaults", "history");
        group(ADVANCED, "Tester", "Extra environment", "terminal", "Incremental push descriptors", "search", "Occlusion without queries", "search", "Passes in one piece", "search",
                "Automatic GPU clock floor", "search", "Automatic busy wait", "search", "GPU profile at spikes", "search", "NaN guard", "search", "Two frames in flight at 30", "search",
                "Dispatch order", "search", "Compute 9e6b as 8x4x2", "search", "Mesh: direct payload", "search", "Memory page index", "search", "Depth-only passes without colour", "search",
                "Barriers by attachment", "search", "Free images of finalized pools", "search", "Temporal GSR2 (Qualcomm)", "search", "Import pipeline keys", "pipeline",
                "Export pipeline keys", "pipeline", "Pipeline prewarm", "pipeline", "Presentation sharpness", "contrast", "Fast FP16 shader math", "search");
    }

    /** 298 item 3 (c, e): the areas only the Peanuts engine has (Switch 1): no row of theirs shows for a Switch 2 title, so their tiles do not show */
    public static final java.util.Set<String> S1_AREAS = new java.util.HashSet<>(Arrays.asList(AMIIBO, COMPANION));   // Mods & Cheats shows on both: the Switch 2 host reads mods' files and runs cheats too
    /** 298 item 3 (e): the rows of one console only, by English title (the other console's page never shows them) */
    public static final java.util.Set<String> S2_ONLY = new java.util.HashSet<>(Arrays.asList("Performance 60", "Fidelity 30", "Low End 30",   // 318: "Mode" shows on both consoles (GameDisplay.s1Rows has one for Switch 1)
           
            "Game upscaler (DLSS)", "Automatic mesh shaders", "Keep GPU clock up", "Occlusion", "Ground plants and stones", "Optimize the game's computes",
            "Two frames in flight at 60 (experimental)", "GPU clock floor", "Keep the CPU awake", "Memory use", "Draw distance", "Fog at the cut", "Foliage distance",
            "Automatic distance", "Restore Zelda defaults", "Incremental push descriptors", "Occlusion without queries", "Passes in one piece", "Automatic GPU clock floor",
            "Automatic busy wait", "GPU profile at spikes", "NaN guard", "Two frames in flight at 30", "Dispatch order", "Compute 9e6b as 8x4x2", "Mesh: direct payload",
            "Memory page index", "Depth-only passes without colour", "Barriers by attachment", "Free images of finalized pools", "Temporal GSR2 (Qualcomm)",
            "Import pipeline keys", "Export pipeline keys", "Pipeline prewarm", "Presentation sharpness"));
    public static final java.util.Set<String> S1_ONLY = new java.util.HashSet<>(Arrays.asList("Display",   // 318: Display (stretch / fill) is the Switch 1 host's; a Switch 2 game has Aspect ratio
            "Console mode", "Resolution scale", "Cheats", "Cheat files", "amiibo",
            "Dual-screen companion", "Install from file", "Second screen"));

    /** Whether a row (its English title, the area it goes to) shows on this title's page: a Switch 2 title (0400...) shows no S1 row nor any row of the Peanuts-only areas, a Switch 1 title no S2 row */
    public static boolean shows(String titleId, String title, String area) {
        boolean s2 = titleId != null && titleId.startsWith("04");
        String en = en(title);
        if (s2) return !(en != null && S1_ONLY.contains(en.trim())) && !S1_AREAS.contains(area);
        return !(en != null && S2_ONLY.contains(en.trim()));
    }

    /** The headings upstream builds its rows under (its sections and the Saves and Storage tabs' labels), to the area a row it adds later goes to */
    private static final Map<String, String> HEADINGS = new HashMap<>();
    static {
        for (String h : new String[] {"picture", "speed"}) HEADINGS.put(h, GRAPHICS);
        for (String h : new String[] {"game options", "mods & cheats", "mods"}) HEADINGS.put(h, OPTIONS);
        HEADINGS.put("controls", CONTROLS);
        HEADINGS.put("companion", COMPANION);
        HEADINGS.put("advanced", ADVANCED);
        HEADINGS.put("whose save", SAVES);
        HEADINGS.put("saves", SAVES);
        for (String h : new String[] {"game files", "pack"}) HEADINGS.put(h, FILES);
        HEADINGS.put("more", HELP);
    }

    /** A profile option's switch (GameSettings.optionIcon: an emoji by what its name touches) to its Peanuts icon */
    private static final Map<String, String> OPTION_EMOJI = new HashMap<>();
    static {
        OPTION_EMOJI.put("🔭", "resolution");
        OPTION_EMOJI.put("🧠", "memory");
        OPTION_EMOJI.put("⏩", "fast-forward");
        OPTION_EMOJI.put("🎚️", "settings");
    }

    /** The place of a row by its title; heading is the label it was built under (null: none), emoji its tile's emoji (a profile option's icon) */
    public static Place place(String title, String heading, String emoji) {
        title = en(title);
        heading = en(heading);
        Place p = title == null ? null : ROWS.get(title.trim());
        if (p != null) return p;
        String area = heading == null ? null : HEADINGS.get(heading.trim().toLowerCase(Locale.ROOT));
        if (area == null) area = OPTIONS;
        String icon = emoji == null ? null : OPTION_EMOJI.get(emoji.trim());
        if (area.equals(OPTIONS) && icon != null) return new Place(OPTIONS, "Game options", icon, 2);   // a profile's own switch: after Full vegetation and Hidden layers off, as upstream has it
        return new Place(area, MORE, null, 1000);
    }

    /** The groups of an area in the order its page shows them (More last) */
    public static List<String> groups(String area) {
        List<String> out = new ArrayList<>();
        for (String g : GROUP_ORDER) if (g.startsWith(area + "/")) out.add(g.substring(area.length() + 1));
        out.add(MORE);
        return out;
    }

    /**
     * A row whose icon follows its value (as in Settings: SettingsSections.BY_VALUE): its title, then pairs of the value's first word and the icon; a row
     * with a switch has "on" and "off". The table's icon stays when the value says something else
     */
    static final String[][] BY_VALUE = {
            {"Console mode", "Docked", "docked", "Handheld", "console"},
            {"Second screen", "On", "screens-cover", "Off", "screens-android"}};

    /** The icon of a row as it is set now: by its value or its switch where the row's icon follows them, else the table's (null: keep the emoji) */
    public static String icon(Place p, String title, CharSequence value, Boolean on) {
        if (p == null) return null;
        title = en(title);
        if (value != null) value = en(value.toString());
        for (String[] r : BY_VALUE) {
            if (!r[0].equals(title)) continue;
            String v = on != null ? (on ? "on" : "off") : value == null ? "" : value.toString().trim();
            for (int i = 1; i + 1 < r.length; i += 2) if (v.regionMatches(true, 0, r[i], 0, r[i].length())) return r[i + 1];
        }
        return p.icon;
    }

    /** A value shortened for a tile's line: the words before a bracket or a colon (Fit (keep aspect) to Fit), at most 28 characters */
    public static String shortValue(CharSequence v) {
        if (v == null) return null;
        String s = v.toString().trim();
        int cut = s.length();
        for (String c : new String[] {" (", ": ", "; ", ". ", " " + (char) 0xB7 + " "}) { int i = s.indexOf(c); if (i > 0 && i < cut) cut = i; }   // and upstream's middle dot (spelled as a char: no dot in a string here)
        s = s.substring(0, cut).trim();
        if (s.length() > 28) s = s.substring(0, 27).trim() + "…";
        return s.isEmpty() ? null : s;
    }

    /** A tile's line from the values it names, in order, the empty ones left out, joined with commas */
    public static String line(String... values) {
        List<String> out = new ArrayList<>();
        for (String v : values) if (v != null && !v.trim().isEmpty() && !out.contains(v.trim())) out.add(v.trim());
        return String.join(", ", out);
    }

    /** Every title the table knows, for the test */
    static java.util.Set<String> titles() { return ROWS.keySet(); }
}
