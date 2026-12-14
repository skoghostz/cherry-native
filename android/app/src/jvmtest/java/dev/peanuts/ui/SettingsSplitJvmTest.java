package dev.peanuts.ui;

import dev.nxnative.android.PrefsSplit;
import dev.nxnative.android.PrefsSplit.Console;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.HashSet;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * DEF-B B2: the two settings panels never share a row. Every row names its console, sits in a section of that console, writes only that console's file's keys, and
 * a page of one console refuses a row of another; every string resource of the tables is in values/ and values-pt-rBR/. Args: the res folder. Gradle's check task
 * (settingsSplitTest) and dm/tools/tests/test_android_settingssplit.py run it. Exit 0 and "ok N", or a message and exit 1.
 */
public final class SettingsSplitJvmTest {
    static int n;
    static void ok(boolean c, String what) { n++; if (!c) { System.err.println("FAIL " + what); System.exit(1); } }

    /** Every string name in a values folder's strings*.xml */
    static Set<String> names(Path dir) throws Exception {
        Set<String> out = new HashSet<>();
        try (java.util.stream.Stream<Path> fs = Files.list(dir)) {
            for (Path xml : (Iterable<Path>) fs.filter(p -> p.getFileName().toString().startsWith("strings") && p.toString().endsWith(".xml"))::iterator) {
                Matcher m = Pattern.compile("<string\\s+name=\"([^\"]+)\"").matcher(new String(Files.readAllBytes(xml), StandardCharsets.UTF_8));
                while (m.find()) out.add(m.group(1));
            }
        }
        return out;
    }

    public static void main(String[] a) throws Exception {
        for (Console c : Console.values()) {
            Set<String> res = new HashSet<>();
            for (SettingsSections.Section s : SettingsSections.forConsole(c, SettingsSections.ENGLISH)) {
                ok(s.console == c, "section " + s.key + " in the " + c + " panel");
                for (SettingsSections.Group g : s.groups) for (SettingsSections.Row r : g.rows) {
                    ok(r.console == c, r.res + " is a " + r.console + " row in the " + c + " panel");
                    ok(SettingsSections.keysMatch(r), r.res + " writes a key of another console's file: " + r.keys);
                    ok(res.add(r.res), r.res + " twice in the " + c + " panel");
                }
            }
        }
        // no two panels share a row, by resource or by title
        for (Console x : Console.values()) for (Console y : Console.values()) {
            if (x.ordinal() >= y.ordinal()) continue;
            Set<String> rx = new HashSet<>(), tx = new HashSet<>();
            for (SettingsSections.Row r : SettingsSections.rows(x)) { rx.add(r.res); tx.add(r.title); }
            for (SettingsSections.Row r : SettingsSections.rows(y)) { ok(!rx.contains(r.res), r.res + " in the " + x + " and " + y + " panels"); ok(!tx.contains(r.title), "\"" + r.title + "\" in the " + x + " and " + y + " panels"); }
        }
        // no row of the S1 panel writes a Switch 2 key and the other way round
        for (SettingsSections.Row r : SettingsSections.rows(Console.S1)) for (String k : r.keys) ok(PrefsSplit.consoleOf(k) == Console.S1, "S1 row key " + k);
        for (SettingsSections.Row r : SettingsSections.rows(Console.S2)) for (String k : r.keys) ok(PrefsSplit.consoleOf(k) == Console.S2, "S2 row key " + k);
        // a page refuses a row of another console
        SettingsSections.Row s1row = SettingsSections.rows(Console.S1).get(0);
        boolean refused = false;
        try { SettingsSections.check(Console.S2, s1row); } catch (IllegalStateException e) { refused = true; }
        ok(refused, "the S2 page took an S1 row");
        SettingsSections.check(Console.S1, s1row);
        // placing on a panel only finds that panel's rows
        SettingsSections.use(Console.S2, SettingsSections.ENGLISH);
        Set<String> want = new HashSet<>(); want.add(s1row.res);
        ok(SettingsSections.place(want, s1row.title).row == null, "the S2 panel placed an S1 row: " + s1row.res);
        SettingsSections.use(Console.APP, SettingsSections.ENGLISH);
        // Menu sounds and the launcher sound pack have different titles after translation.
        Set<String> menuSounds = java.util.Collections.singleton("ui_sounds");
        ok(SettingsSections.resources().contains("ui_sounds"), "missing Menu sounds resource");
        ok(SettingsSections.place(menuSounds, "菜单音效").row != null, "Menu sounds fell into More");
        ok(SettingsSections.place(menuSounds, "菜单音效").row.res.equals("ui_sounds"), "wrong sound row");
        SettingsSections.use(Console.S1, SettingsSections.ENGLISH);
        ok(SettingsSections.place(menuSounds, "菜单音效").row == null, "Menu sounds in the Switch 1 library");
        SettingsSections.use(Console.APP, SettingsSections.ENGLISH);
        // 298 item 3 (e): the game page's table (GameAreas): a row marked for one console never shows on the other's page, and the Peanuts-only areas never on a Switch 2 title
        String s1 = "01007EF00011E000", s2 = "0400486024DEC000";
        for (String t : GameAreas.S2_ONLY) ok(!GameAreas.S1_ONLY.contains(t), "\"" + t + "\" marked for both consoles");
        for (String t : GameAreas.titles()) {
            String area = GameAreas.place(t, null, null).area;
            if (GameAreas.S2_ONLY.contains(t)) { ok(!GameAreas.shows(s1, t, area), "S2 row \"" + t + "\" on a Switch 1 page"); ok(GameAreas.shows(s2, t, area), "S2 row \"" + t + "\" missing on a Switch 2 page"); }
            if (GameAreas.S1_ONLY.contains(t)) { ok(!GameAreas.shows(s2, t, area), "S1 row \"" + t + "\" on a Switch 2 page"); ok(GameAreas.shows(s1, t, area), "S1 row \"" + t + "\" missing on a Switch 1 page"); }
            if (GameAreas.S1_AREAS.contains(area)) ok(!GameAreas.shows(s2, t, area), "\"" + t + "\" (" + area + ") on a Switch 2 page");
        }
        for (String t : GameAreas.S2_ONLY) ok(GameAreas.titles().contains(t), "S2 row \"" + t + "\" not in the table");
        // every resource in English and in Portuguese
        if (a.length > 0) {
            Path res = Paths.get(a[0]);
            Set<String> en = names(res.resolve("values")), pt = names(res.resolve("values-pt-rBR"));
            for (String r : SettingsSections.resources()) { ok(en.contains(r), r + " not in values/strings.xml"); ok(pt.contains(r), r + " not in values-pt-rBR/strings.xml"); }
        }
        System.out.println("ok " + n);
    }
}
