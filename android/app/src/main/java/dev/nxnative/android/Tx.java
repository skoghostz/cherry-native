package dev.nxnative.android;

import android.content.res.Resources;

/** The launcher's text from resources (the strings.xml files of res; English is the fallback), for the places that have no Context at hand.
 *  The Application's resources follow the app's language (Languages.apply: LocaleManager.setApplicationLocales), in every process. */
public final class Tx {   // DEF-B B7: public, the dev.peanuts classes take their text from resources too
    private Tx() {}

    private static Resources res() { return NxApp.app.getResources(); }

    public static String s(int id) { return res().getString(id); }

    /** A string; with arguments it is a format string with positional %1$s / %2$d */
    public static String s(int id, Object... args) { return args.length == 0 ? res().getString(id) : res().getString(id, args); }

    /** A list of labels (a string-array resource) */
    public static String[] arr(int id) { return res().getStringArray(id); }

    /** A string that depends on a count (plurals; the language picks the form) */
    public static String n(int id, int count, Object... args) { return res().getQuantityString(id, count, args); }

    /** Translates display-only text from the platform-neutral settings models. */
    public static String display(String label) {
        if (label == null) return null;
        switch (label) {
            case "Game": return s(R.string.screenshot_game);
            case "Companion": return s(R.string.screenshot_companion);
            case "No TV": return s(R.string.screenshot_no_tv);
            case "Tablet": return s(R.string.screenshot_device_tablet);
            case "Phone": return s(R.string.screenshot_device_phone);
            case "Foldable": return s(R.string.screenshot_device_foldable);
            case "Handheld": return s(R.string.screenshot_device_handheld);
            case "Two screens": return s(R.string.screenshot_device_two_screens);
            case "With a controller connected, the game shares the screen with its companion. Without one, the game has the whole screen and Companion in the in-game menu opens the companion over it.": return s(R.string.screenshot_screen_shared);
            case "The game has the whole screen. Companion in the in-game menu opens its companion over it.": return s(R.string.screenshot_screen_full);
            case "Classic": return s(R.string.screenshot_default_theme);
            case "Grid": return s(R.string.screenshot_grid);
            case "Row": return s(R.string.screenshot_row);
            case "Compact": return s(R.string.screenshot_compact);
            case "Carousel": return s(R.string.screenshot_carousel);
            case "Covers": return s(R.string.screenshot_covers);
            case "Off. Turn it on for a start and play without logs and notices.": return s(R.string.screenshot_smooth_off);
            case "On. A calm start and no notices over the game. Pick each part below.": return s(R.string.screenshot_smooth_all);
            case "On, but nothing below is picked.": return s(R.string.screenshot_smooth_none);
            case "More": return s(R.string.screenshot_more);
            case "Pause the game": return s(R.string.cn_display_pause);
            case "Quick menu": return s(R.string.cn_display_quick);
            case "Back up the save": return s(R.string.cn_display_backup);
            case "Share log": return s(R.string.cn_display_sharelog);
            case "Stop the game": return s(R.string.cn_display_stop);
            case "Arrange screens": return s(R.string.cn_display_arrange);
            case "Not now": return s(R.string.cn_display_not_now);
            case "Off in Settings": return s(R.string.cn_display_disabled);
            case "Needs a controller": return s(R.string.cn_display_pad);
            case "Not beside the game": return s(R.string.cn_display_beside);
            case "On the TV": return s(R.string.cn_display_tv);
            case "Beside the game": return s(R.string.cn_display_next);
            case "On the device's screen": return s(R.string.cn_display_device);
            case "Still loading": return s(R.string.cn_display_loading);
            case "Did not load": return s(R.string.cn_display_failed);
            case "The game menu at the left, the settings at the right.": return s(R.string.cn_display_two_card);
            case "Everything in one place over the game.": return s(R.string.cn_display_one_card);
            case "The game in full view on top, the menu below.": return s(R.string.cn_display_lower_card);
            case "Off": return s(R.string.cn_display_off);
            case "On": return s(R.string.cn_display_on);
            case "Auto": return s(R.string.cn_display_auto);
            case "Top": return s(R.string.cn_display_top);
            case "Centre": return s(R.string.cn_display_centre);
            case "Bottom": return s(R.string.cn_display_bottom);
            case "Scanlines": return s(R.string.cn_display_lines);
            case "CRT (scanlines, mask, vignette)": return s(R.string.cn_display_tube);
            case "Curved CRT (as CRT, with a curved screen)": return s(R.string.cn_display_curved);
            case "Dot matrix (a handheld LCD's dots)": return s(R.string.cn_display_dots);
            case "LCD3x (an LCD's RGB subpixels)": return s(R.string.cn_display_lcd);
            case "The game's cover and a peanut instead of log lines, until the game shows.": return s(R.string.cn_display_smooth_start);
            case "No notice while the game makes graphics in the background. On a first run parts of the picture may be missing for a moment.": return s(R.string.cn_display_smooth_warm);
            case "No notice when the graphics driver left out parts of the picture.": return s(R.string.cn_display_smooth_skip);
            case "Less than a minute": return s(R.string.cn_display_short);
            case "Not played": return s(R.string.cn_display_never);
            case " last time": return s(R.string.cn_display_previous);
            case "its developers: the Switch 2 engine (1.0.13) and the RAM, texture and pipeline-cache work ported to the Switch 1 engine": return s(R.string.cn_display_aster);
            case "its developers: the Switch 1 engine for Mali GPUs": return s(R.string.cn_display_mali);
            case "pull requests #2 to #4: launcher fixes, Switch 1 fixes, Super Mario Galaxy 1 and 2, Zelda: Tears of the Kingdom 1.0.0": return s(R.string.cn_display_pr);
            case "the guest Vulkan engine fixes (igawa6/peanuts-native#1290, MIT)": return s(R.string.cn_display_vulkan);
            case "the first-run assistant's flow (DEF-B B4: the idea only, no code; Eden is GPL-3.0)": return s(R.string.cn_display_eden);
            case "English (US)": return s(R.string.cn_display_english);
            case "English (UK)": return s(R.string.cn_display_british);
            case "Japanese": return s(R.string.cn_display_ja);
            case "French": return s(R.string.cn_display_fr);
            case "French (Canada)": return s(R.string.cn_display_ca);
            case "German": return s(R.string.cn_display_de);
            case "Italian": return s(R.string.cn_display_it);
            case "Spanish (Spain)": return s(R.string.cn_display_es);
            case "Spanish (Latin America)": return s(R.string.cn_display_la);
            case "Dutch": return s(R.string.cn_display_nl);
            case "Portuguese": return s(R.string.cn_display_pt);
            case "Portuguese (Brazil)": return s(R.string.cn_display_br);
            case "Russian": return s(R.string.cn_display_ru);
            case "Korean": return s(R.string.cn_display_ko);
            case "Chinese (Simplified)": return s(R.string.cn_display_hans);
            case "Chinese (Traditional)": return s(R.string.cn_display_hant);
            case "Polish": return s(R.string.cn_display_pl);
            case "Thai": return s(R.string.cn_display_th);
            case "not a console language, so English (US)": return s(R.string.cn_display_fallback);
            case "Importing the game": return s(R.string.cn_display_importing);
            case "Converting the game's code": return s(R.string.cn_display_convert);
            case "Finding the shaders": return s(R.string.cn_display_search);
            case "Making shaders for this phone": return s(R.string.cn_display_translate);
            case "Finishing up": return s(R.string.cn_display_finishing);
            case "Installing the companion": return s(R.string.cn_display_installing);
            case "Two menus": return s(R.string.cn_ingamepanel_two);
            case "One menu at the right": return s(R.string.cn_ingamepanel_one);
            case "Bottom screen": return s(R.string.cn_ingamepanel_lower);
            case "Button mapping": return s(R.string.sidebar_button_mapping);
            case "Back to the game": return s(R.string.sidebar_game_return);
            case " played": return s(R.string.cn_library_played);
            default: return label;
        }
    }

    public static String clockRange(String label) { return label.replace(" to ", s(R.string.screenshot_hour_separator)); }

    public static String folderSummary(String fallback) {
        String translated = s(R.string.screenshot_add_folder_note);
        return translated.isEmpty() ? fallback : translated;
    }

    public static String gameLanguage(String text) {
        String prefix = "Phone's language · ";
        return text.startsWith(prefix) ? s(R.string.cn_format_follow) + display(text.substring(prefix.length())) : display(text);
    }

    public static String duration(String text) {
        return display(text).replace(" h ", s(R.string.cn_format_h_space))
                .replace(" h", s(R.string.cn_gamemenu_hours)).replace(" min", s(R.string.cn_gamemenu_mins));
    }

    public static String smoothLine(boolean on, int picked) {
        int total = dev.peanuts.smooth.SmoothItems.ALL.size();
        if (on && picked > 0 && picked < total) return s(R.string.cn_format_smooth_some, picked, total);
        return display(dev.peanuts.smooth.SmoothItems.rowLine(on, picked));
    }
}
