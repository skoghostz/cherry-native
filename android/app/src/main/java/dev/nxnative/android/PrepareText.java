package dev.nxnative.android;

import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * The words of Prepare (the on-device job's card and Home's game cards) for the player: what happened and what to do, in one or two short sentences, with the
 * technical part (file paths, a tool's last [RED] line, exit codes, build IDs) kept apart for the card's Details, which the player can open and copy. Also what a
 * failure offers: Retry when running the step again can help, Try anyway when the job can go on with a check relaxed (with an honest warning), nothing when this app
 * version does not include the game, and an update when this app build itself is broken (its files do not match each other). No Android classes: LauncherJvmTest
 * runs it on the Mac.
 */
public final class PrepareText {
    /** 296: Peanuts 0.1.11 (Prepare): a damaged game file, which no retry mends */
    public static final String CAUSE_DAMAGED = "game_file_damaged";   // PEANUTS: Home and Prepare use the same failure summary
    private PrepareText() {}

    /**
     * What a failed job's card offers: run the step again, go on with the check relaxed (Job "try_anyway"), nothing (this app cannot do it), or another app build
     * (this build is broken: no Retry; the release app offers Check for updates)
     */
    static final String FIX_RETRY = "retry", FIX_ANYWAY = "anyway", FIX_NONE = "none", FIX_UPDATE = "update";

    /**
     * The start of vk_android_build.py check_translator's refusal after "[RED] ": the APK's translator library is not the one its own tools expect (a library from
     * another source tree, an embedded source that is not the lock's, a library without --tree-sha). Nothing on the phone can mend it; Gradle's nxPackXlateCheck
     * stops such a build (android/ONDEVICE.md, In the APK). test_android_preparetext.py checks the tool still prints this text
     */
    static final String XLATE_MISMATCH = "translator does not match the lock file: ";   // the tool's own words (vk_android_build.py check_translator): matched, never translated

    /** The card's text for an APK whose translator does not match its tools (XLATE_MISMATCH) */
    static String XLATE_MISMATCH_TEXT() { return Words.s("prepare_this_app_build_s_shader_transl", "This app build's shader translator does not match its own tools, so retrying will not help. Install the latest release ")
            + Words.s("prepare_of_the_app_or_report", "of the app, or report this with the log from Details."); }

    /** A failure: text for the card (short, plain), detail for Details (may be long), fix: FIX_* */
    static final class Failure {
        final String text, detail, fix;
        // PEANUTS begin: why, for a failure whose cause the player can mend (CAUSE_*; "" for the others), with its counts: Job.fail keeps them in job.json, where
        // the build reads them (dev.peanuts.build.AutoRelax: such a job is not tried anyway for the player) and the pack's note gets them (dev.peanuts.build.PackNote)
        final String cause;
        final long lacks, of;

        Failure(String text, String detail, String fix, String cause, long lacks, long of) {
            this.text = text; this.detail = detail == null ? "" : detail; this.fix = fix; this.cause = cause; this.lacks = lacks; this.of = of;
        }

        Failure(String text, String detail, String fix) { this(text, detail, fix, "", 0, 0); }
        // PEANUTS end
    }

    /** PEANUTS: a failure's cause (Failure.cause): shaders that come from files the import does not have, in an import without add-on content (addonNotImported) */
    static final String CAUSE_ADDON = "addon_not_imported";
    /** PEANUTS: a failure's cause: a guest Vulkan game packed from a version it cannot play from (GUEST_VULKAN_ONLY, #2184); dev.peanuts.build.Prepare ends the build as VERSION_UNPLAYABLE on it */
    public static final String CAUSE_GUEST_VULKAN = "guest_vulkan_version";
    /**
     * PEANUTS: what pack_android.py's [RED] line says (its GUEST_VULKAN_ONLY) when a guest Vulkan game (guest_vulkan row: Hades) is packed from another main build than
     * the row's, before the version it plays from and a ';'. test_android_preparetext.py checks the tool still prints this text
     */
    static final String GUEST_VULKAN_ONLY = "draws with its own Vulkan shaders, which this app passes to the phone only for";
    /** PEANUTS: what shader_split.py's [RED] line for such a file says after the file's path */
    static final String DAMAGED = ": the game file is damaged: ";

    /** The warning Try anyway shows before it relaxes a check: what may go wrong, plainly */
    static String ANYWAY_WARNING() { return Words.s("prepare_this_goes_on_without_the_check", "This goes on without the check that stopped it. The game may not start, may crash, or may draw parts wrongly or not at all. ")
            + Words.s("prepare_it_has_not_been_tested", "It has not been tested this way. Your dump and saves are not changed."); }

    /** The warning of a build the profile does not list (Try anyway / Play anyway on it): the app has the shaders and fixes of the listed builds only, so it is likely, not just possible, that parts are missing (Forgejo #258, #281) */
    static String UNSUPPORTED_WARNING() { return Words.s("prepare_this_version_is_not_supported", "This version is not supported: the app has the shaders and fixes of the supported version only, so parts of the picture are likely to be missing, ")
            + Words.s("prepare_and_the_game_may_not", "and the game may not start or may crash. Bug reports for it can't be fixed. Your dump and saves are not changed."); }

    static String lower(String s) { return s.isEmpty() ? s : s.substring(0, 1).toLowerCase(Locale.ROOT) + s.substring(1); }

    static String capital(String s) { return s.isEmpty() ? s : s.substring(0, 1).toUpperCase(Locale.ROOT) + s.substring(1); }

    /**
     * A tool step (step: Job.STEP_TEXT's words) that ended with a non-zero exit code; lastRed: its log's last [RED] line (or null), log: the step's log file. The
     * kinds the tools report most (memory, storage, shaders that did not translate, a dump whose shaders are not the profile's) get a sentence of their own
     */
    static Failure toolStopped(String step, int code, String lastRed, String log) {
        String red = lastRed == null ? "" : lastRed.replaceFirst("^\\[RED\\]\\s*", "").trim();
        String detail = step + " ended with code " + code + "." + (red.isEmpty() ? "" : "\nLast error: " + red) + (log == null ? "" : "\nLog: " + log);   // PEANUTS: build text in the player's words (0.1.8)
        String what = step + " stopped.";
        if (red.startsWith(XLATE_MISMATCH))
            return new Failure(what + " " + XLATE_MISMATCH_TEXT(), detail, FIX_UPDATE);
        // PEANUTS begin: a damaged game file stops the step the same way at every try: no Retry (FIX_NONE), and the build offers the game's sheet (CAUSE_DAMAGED)
        if (red.contains(DAMAGED))
            return new Failure(what + " A game file is damaged: " + shown(red.substring(0, red.indexOf(DAMAGED)))
                    + ". Copy or dump the game again, then import it again.", detail, FIX_NONE, CAUSE_DAMAGED, 0, 0);
        // PEANUTS end
        // PEANUTS begin: a guest Vulkan game's other version (#2184) stops the same way at every try: no Retry (FIX_NONE), the card names the version it plays from,
        // and the build offers the game's sheet, where that update is added (CAUSE_GUEST_VULKAN)
        int only = red.indexOf(GUEST_VULKAN_ONLY);
        if (only >= 0) {
            String rest = red.substring(only + GUEST_VULKAN_ONLY.length()).trim(), version = rest.contains(";") ? rest.substring(0, rest.indexOf(';')).trim() : "";
            return new Failure(what + " This game plays only from " + (version.isEmpty() ? "" : version + ", ")
                    + "the version its own Vulkan shaders were checked with. Add that update to the game, then build again.", detail, FIX_NONE, CAUSE_GUEST_VULKAN, 0, 0);
        }
        // PEANUTS end
        if (red.contains("MemoryError") || red.contains("out of memory") || code == 137)
            return new Failure(what + Words.s("prepare_the_phone_ran_out_of", " The phone ran out of memory. Close other apps, then tap Retry."), detail, FIX_RETRY);
        if (red.contains("No space left") || red.contains("ENOSPC"))
            return new Failure(what + Words.s("prepare_the_storage_is_full_free", " The storage is full. Free some space, then tap Retry."), detail, FIX_RETRY);
        if (red.contains("did not build: no library written"))
            return new Failure(what + Words.s("prepare_some_shaders_could_not_be", " Some shaders could not be translated, so no shader library was made. Try anyway makes it without them (those parts may not show)."), detail, FIX_ANYWAY);
        if (red.contains("are not in the package"))
            return new Failure(what + Words.s("prepare_your_dump_s_shaders_are_2", " Your dump's shaders are not the ones this app expects for this game version. If you dumped the game again, tap Retry."), detail, FIX_RETRY);
        return new Failure(what + Words.s("prepare_tap_retry_if_it_stops", " Tap Retry. If it stops again, Details has the log."), detail, FIX_RETRY);
    }

    /**
     * A step's log read for the reason of a stop: the last [RED] line, or a Python traceback's last line ("KeyError: 'x'") when it comes later. The packer's runner
     * (android/ondevice/dm_pack.c) writes an uncaught exception as a [RED] line of its own; the traceback is read too, so a tool run without it (or whose [RED] line
     * could not be written) still gives its card a reason. Lines as PackService's Tail hands them over: trimmed, one at a time
     */
    static final class StopReason {
        static final Pattern EXCEPTION = Pattern.compile("^(?:[A-Za-z_][A-Za-z0-9_]*\\.)*[A-Za-z_][A-Za-z0-9_]*(?:Error|Exception|Exit|Interrupt)(?::\\s.*)?$");   // PEANUTS: build text in the player's words (0.1.8)
        private boolean inTrace;
        volatile String reason;   // read by the step once its Tail thread is done

        /** line: one trimmed log line; true when it is a [RED] line */
        boolean line(String line) {
            if (line.startsWith("[RED] ")) { reason = line; inTrace = false; return true; }
            if (line.startsWith("Traceback (most recent call last):")) inTrace = true;
            else if (inTrace && EXCEPTION.matcher(line).matches()) { reason = line; inTrace = false; }   // frames and code lines before it never match: "File …", "raise …"
            return false;
        }
    }

    /** The job itself failed (an exception in the service): plain words, the exception in Details */
    static Failure crashed(String step, String exception) {
        return new Failure(step + Words.s("prepare_stopped_because_of_an_error", " stopped because of an error in the app. Tap Retry. If it stops again, Details has the error."), exception, FIX_RETRY);
    }

    /** A step that Android ended several times (most likely for memory) */
    static Failure killed(String step, int times, String gb) {
        return new Failure(step + Words.s("prepare_was_stopped_by_android", " was stopped by Android ") + times + Words.s("prepare_times_most_likely_for_lack", " times, most likely for lack of memory (it needs up to ") + gb + Words.s("prepare_gb_close_other_apps_then", " GB). Close other apps, then tap Retry."),
                "", FIX_RETRY);
    }

    /** The split's shaders differ from the profile's list: a dump of another version, modified or incomplete; Try anyway builds what the profile's list finds in it */
    static Failure shadersDiffer(String name, String version, String detail) {
        return new Failure(Words.s("prepare_your_dump_s_shaders_are", "Your dump's shaders are not the ones this app knows for ") + name + " (" + version + Words.s("prepare_the_dump_may_be_incomplete", "). The dump may be incomplete or modified: dump the game again ")
                + Words.s("prepare_and_tap_retry_or_try", "and tap Retry, or Try anyway."), detail, FIX_ANYWAY);
    }

    // PEANUTS begin: a split that lacks some of the profile's shaders says how many and names one, and tells add-on content (DLC) that was not imported from a dump
    // of another version (2026-11-15). PackService.splitMatchesProfile gathers the evidence. No game is known that needs the add-on words: the case they were
    // written for (Mario Kart 8 Deluxe, 135 of 29,785) was the shaders of another version in the profile's shader_versions, which is no failure at all now
    // (ShaderLibs.otherVersionKeys, checked first). They are said only when nothing else is known to explain the missing shaders (ShaderLibs.addonCase, the rule of
    // scripts/pack_android.py lacking_shaders), as one possible reason and no more, and are untested against a real game
    private static String count(long n) { return String.format(Locale.getDefault(), "%,d", n); }

    /** The game for a main text: its name, then the version in the player's words when there is one ("Some Game, version 1.2.0"; Profile.shownVersion) */
    private static String forGame(String name, String version) { return name + (version == null || version.isEmpty() ? "" : ", " + version); }

    /** A RomFS path for the card's main text, which carries no slash: "/Course/Gu_Cloud/course.ptcl" → "Course › Gu_Cloud › course.ptcl" */
    static String shown(String romfsPath) { return romfsPath.replaceFirst("^/+", "").replace("/", " › "); }

    /**
     * absent of the profile's total shaders are missing, every one of them from a file (file: one of them, a RomFS path) that the import does not have, and the
     * import has no add-on content. nup: the game is a .nup file (the app's own import, or the PC builder's), which has to be made again with the DLC (the game
     * sheet's Import again); else a dump folder. No profile says whether its game has add-on content, so it is named as one possible reason, not as a fact. The
     * failure carries its cause and counts (CAUSE_ADDON): the build stops with this card and lets the player choose, where it presses Try anyway by itself for
     * the other failures
     */
    static Failure addonNotImported(String name, long absent, long total, String file, boolean nup, String detail) {
        return new Failure(count(absent) + " of the " + count(total) + " shaders this app knows for " + name + " are missing, all of them from files that are not in your "
                + "game files, for example " + shown(file) + ". One possible reason is DLC that was not part of the " + (nup ? "import" : "dump") + ": if you have DLC for "
                + "this game, " + (nup ? "set the DLC folder in Settings under Library, then tap Import again in the game's sheet"
                : "dump the game again with its DLC and tap Retry") + ". Try anyway builds without them, so what those files hold may be drawn without "
                + "its materials.", detail, FIX_ANYWAY, CAUSE_ADDON, absent, total);
    }

    /** shadersDiffer with what is missing: missing of the profile's total shaders, example: a RomFS path of one, or its key */
    static Failure shadersDiffer(String name, String version, long missing, long total, String example, String detail) {
        return new Failure(count(missing) + " of the " + count(total) + " shaders this app knows for " + forGame(name, version) + (version == null || version.isEmpty() ? "" : ",") + " are not in your game files"
                + (example.startsWith("/") ? ", for example one from " + shown(example) : "") + ". The game files may be incomplete or changed. Dump the game again and "
                + "tap Retry, or tap Try anyway.", detail, FIX_ANYWAY);
    }

    /** shadersDiffer when the dump could not be asked what it lacks: the same words, and the add-on content named as a possible reason */
    static Failure shadersDifferUnread(String name, String version, String detail) {
        return new Failure(shadersDiffer(name, version, detail).text + " If you have DLC for this game, it may be missing from the game files.", detail, FIX_ANYWAY);
    }

    /** The split read no shader at all, of a game whose profile does not say it has none (ShaderLibs.noNvnShaders): no pack is made, since it could not draw */
    static Failure noShadersRead(String name, String detail) {
        return new Failure("The app found no shaders in the game files of " + name + ", so the game could not draw and was not built. Dump the game again, then tap "
                + "Retry. If it stops again, share the build log with a bug report.", detail, FIX_RETRY);
    }
    // PEANUTS end

    /** A job for a game this app version does not include (Profile.missing): nothing to retry */
    static Failure notIncluded(String sentence) { return new Failure(sentence, "", FIX_NONE); }

    /**
     * The card's main text for a failed job. A job of this version keeps its short text in "error" (structured) and the rest in "error_detail"; an older job kept
     * everything in "error": then the card says only where it stopped, and the old text goes to Details (failedDetail)
     */
    static String failedText(String step, String error, boolean structured) {
        if (structured && !error.isEmpty()) return error;
        return Words.s("prepare_preparing_stopped_while", "Preparing stopped while ") + lower(step) + Words.s("prepare_tap_retry_details_says_why", ". Tap Retry. Details says why.");
    }
    // PEANUTS end

    static String failedDetail(String error, String detail, boolean structured) { return structured ? detail : error; }

    /**
     * The line under the progress bar: "37 %", then the shaders when the job knows how many there are ("21,548 shaders left" during the step, "1,234 of 22,852
     * shaders" otherwise), the time left and the unchanged ones a shader update keeps. Never "0 of 0": without a total the shaders are left out
     */
    static String progressLine(long percent, boolean during, long done, long total, String eta, long kept) {
        StringBuilder s = new StringBuilder(String.format(Locale.getDefault(), "%d %%", percent));
        if (total > 0) {
            if (during) s.append(String.format(Locale.getDefault(), Words.s("cn_preparetext_left", ", %1$,d shaders left"), Math.max(0, total - done)));   // PEANUTS: build text in the player's words (0.1.8)
            else if (done > 0) s.append(String.format(Locale.getDefault(), Words.s("cn_preparetext_progress", ", %1$,d of %2$,d shaders"), done, total));
            else s.append(String.format(Locale.getDefault(), Words.s("cn_preparetext_total", ", %1$,d shaders to make"), total));
        } else if (kept > 0) {
            s.append(Words.s("prepare_shaders_up_to_date_nothing", "  ·  shaders up to date: nothing to translate"));
        }
        if (during && eta != null && !eta.isEmpty()) s.append(", ").append(eta);
        if (kept > 0 && total > 0) s.append(String.format(Locale.getDefault(), Words.s("cn_preparetext_kept", ", %1$,d kept from before"), kept));
        return s.toString();
    }

    /**
     * A step and what its tool says it is doing now (a "stage: <text>" line), with a count when there is one: "Finding the shaders: reading the game's program",
     * "Rewriting the game's code: rewriting main (1 of 3)". The tools write the text in lower case after the colon
     */
    static String withNote(String step, String note, String count) {
        return step + (note == null || note.isEmpty() ? "" : ": " + note) + (count == null || count.isEmpty() ? "" : ", " + count);   // PEANUTS: build text in the player's words (0.1.8)
    }

    /**
     * " · still working, last update 3 min ago" after a minute or more without a line from the running step's tool, else "": a phase that prints nothing for long
     * (a large file read, a storage flush) shows that the app has not stopped watching it, and how long it has been
     */
    static String quietText(long seconds) {
        if (seconds < 60) return "";
        long m = seconds / 60;
        return m < 60 ? Words.s("prepare_still_working_last_update", " · still working, last update ") + m + Words.s("cn_preparetext_ago", " min ago")
                : String.format(Locale.getDefault(), " · still working, last update %d h %02d min ago", m / 60, m % 60);
    }

    /**
     * The shaders step while a delta update writes out the shaders it keeps from the older library (vk_android_build.py's "keep" stage, before it translates the
     * others): "Keeping the shaders already translated: 12,000 of 42,800"
     */
    static String keepText(long done, long total) {
        return Words.s("prepare_keeping_the_shaders_already_transl", "Keeping the shaders already translated") + (total > 0 ? String.format(Locale.getDefault(), ": %,d of %,d", Math.min(done, total), total) : "");
    }

    /**
     * A step and its count from the tool's progress lines (Job.stepText; not the shaders step's, which counts shaders). The split counts the dump's files it
     * reads, not shaders (shader_split.py's "progress: <files done>/<files>"), so its count says so: "Finding the shaders: 1,203 of 1,890 files". part: the
     * tool's "<n>%" inside a large file, added as ", 40 % of a large file" (PEANUTS: build text in the player's words (0.1.8))
     */
    /** A step's count alone, for after its stage text (withNote): "203 of 1,442 files", "40 % of a large file"; "" while it has none */
    static String countText(boolean files, long done, long total, String part) {
        String c = total > 0 ? String.format(Locale.getDefault(), files ? "%,d of %,d " + (total == 1 ? "file" : "files") : "%,d of %,d", done, total) : "";   // PEANUTS: build text in the player's words (0.1.8)
        String p = part != null && part.matches("\\d+%") ? part.replace("%", " %") + Words.s("cn_preparetext_large", " of a large file") : "";
        return c.isEmpty() ? p : p.isEmpty() ? c : c + ", " + p;
    }

    static String stepCountText(String step, boolean files, long done, long total, String part) {
        String count = files ? (total > 0 ? String.format(Locale.getDefault(), ": %,d of %,d %s", done, total, total == 1 ? "file" : "files") : "")
                : total > 1 ? String.format(Locale.getDefault(), ": %,d of %,d", done, total) : total == 1 || done == 0 ? "" : String.format(Locale.getDefault(), ": %,d", done);   // PEANUTS: build text in the player's words (0.1.8)
        return step + count + (part != null && part.matches("\\d+%") ? (count.isEmpty() ? ": " : ", ") + part.replace("%", " %") + Words.s("cn_preparetext_large", " of a large file") : "");
    }

    /**
     * Why a game card needs preparing, in a few words for the card (the full reason goes to its Details): no pack yet, a pack that cannot be read, a pack whose code
     * was left unfinished, or a Prepare that stopped part way (a job beside the dump that is not done)
     */
    static String needsPreparing(boolean packThere, boolean unfinished, boolean jobStopped) {
        if (jobStopped) return Words.s("prepare_preparing_was_not_finished_tap", "Preparing was not finished. Tap Continue to go on where it stopped.");
        if (unfinished) return Words.s("prepare_the_pack_s_game_code", "The pack's game code was left unfinished. Prepare finishes it (a few minutes; shaders are kept).");
        if (packThere) return Words.s("prepare_the_pack_cannot_be_read", "The pack cannot be read. Prepare makes it again.");
        return Words.s("prepare_no_pack_yet_prepare_makes", "No pack yet. Prepare makes one from your dump.");
    }

    /** vk_android_build.py open_packs under Try anyway (DMSH_VK_REQUIRE_ALL=0): "[RED] <n> of the <m> shaders to build are not in the package …" */
    private static final Pattern MISSING = Pattern.compile("^\\[RED\\] (\\d+) of the (\\d+) shaders to build are not in the package .*library is written without them");

    /** {n, m} from the shaders step's line naming the shaders this game version lacks (Try anyway), else null */
    static long[] missingShaders(String line) {
        Matcher m = MISSING.matcher(line);
        return m.find() ? new long[] {Long.parseLong(m.group(1)), Long.parseLong(m.group(2))} : null;
    }

    /** One sentence for the player after a Try anyway whose game version lacks some of the profile's shaders; supported: Profile.supportedShort */
    static String missingShadersText(long n, long of, String supported) {
        return String.format(Locale.US, "%,d of its %,d shaders are not in this game version, so some things may not draw. All of them are in %s.", n, of, supported);
    }

    // ---- Prepare without shaders (a game the shader layer covers, ShaderLibs.layerCovers; android/SHADERS.md "Prepare without shaders") ----

    /** The done line of a code-only job (Job.codeOnly) */
    static String READY_CODE_ONLY() { return Words.s("prepare_ready_to_play_it_builds", "Ready to play. It builds shaders while you play."); }

    /** A whole Prepare of a game the layer covers that stopped in its shader translation (Ondevice: the resume question, the job's Manage): finish with the code only */
    static String SKIP_SHADERS() { return Words.s("prepare_finish_without_shaders", "Finish without shaders"); }
    static String SKIP_SHADERS_TEXT() { return Words.s("prepare_or_finish_with_the_game", "Or finish with the game's code only: the game then plays and builds its shaders while you play; Build all on its page makes the whole set later."); }

    /** The checkbox of Prepare's dialog: the whole shader set in the same job */
    static String ALSO_SHADERS() { return Words.s("prepare_also_build_all_shaders_now", "Also build all shaders now"); }

    /** Prepare's text for a game the layer covers: the code only, then the game plays; the shaders are the player's later, optional step */
    static String codeOnlyText(String timeText) {
        return Words.s("prepare_the_app_rewrites_the_game", "The app rewrites the game's code (a few minutes), then the game plays. It builds shaders while you play, so the first minutes in a new place may stutter.\n\n")
                + Words.s("prepare_the_whole_set_of_shaders", "The whole set of shaders is optional: tick \"") + ALSO_SHADERS() + Words.s("prepare_to_translate_it_in_the", "\" to translate it in the same job (") + timeText + Words.s("prepare_best_on_the_charger_or", ", best on the charger), or do it later with Build all on the game's page.");
    }

    /** The one-time explanation at the first start of a game with no shader library (MainActivity.launch, Prefs.layerExplained) */
    static String LAYER_FIRST_RUN() { return Words.s("prepare_shaders_build_as_you_play_the", "Shaders build as you play. The first start can show a black or half-empty picture for several minutes, ")
            + Words.s("prepare_longest_in_a_big_game", "longest in a big game (it starts with the title and intro, then each new place): the phone is making the first shaders and gets warm, so keep it charging. ")
            + Words.s("prepare_a_label_at_the_top", "A label at the top shows the progress, and later starts are much faster because the shaders are kept. ")
            + Words.s("prepare_build_all_on_the_game_2", "Build all on the game's page makes the whole set now, and Import a library there takes one built on a computer."); }

    /** The game page's shaders row for a game that builds its shaders as it plays (GameSettings): its title, with the count built so far (LayerPending.built) */
    static String layerRowTitle(int built) { return String.format(Locale.US, "Shaders: built while playing (%,d built)", built); }

    /** The game page's row title for a game on an older library that the layer fills (Pack.shaderLayerFills) */
    static String OLDER_LAYER_TITLE() { return Words.s("prepare_shaders_older_built_while_playing", "Shaders: older, built while playing"); }

    /**
     * Its words: the game plays now and what the older library lacks is built while it runs. same: the library is of the profile's own inputs (its shaders are as this version
     * makes them); otherwise they may differ, and only Update shaders makes them all again. dump: Prepare can run on the phone
     */
    static String olderLayerText(boolean same, boolean dump) {
        return Words.s("prepare_the_game_plays_now_on", "The game plays now on its older shaders; those it needs and the library lacks are built while you play. ")
                + (same ? "" : Words.s("prepare_the_ones_it_has_stay", "The ones it has stay as they were made; Update shaders makes them all again with this version. "))
                + (dump ? Words.s("prepare_update_shaders_builds_the_whole", "Update shaders builds the whole set now, which takes a while: keep the phone charging. Later: the game page \u203a Storage \u203a Prepare again.")
                        : Words.s("prepare_the_whole_set_can_come", "The whole set can come from a computer with Import a library."));
    }

    /** Its Build all button; minutes: ShaderLibs.minutes of the game's shader count */
    static String buildAllLabel(int[] minutes) { return String.format(Locale.US, "Build all (about %d-%d min)", minutes[0], minutes[1]); }

    /** The game page's row for a game the phone cannot prepare that plays on an older shader library (GameSettings.olderShadersRow) */
    static String OLDER_NO_DUMP() { return Words.s("prepare_the_game_plays_with_the_shader", "The game plays with the shaders it has, of an older version. This game's file is not one the phone can prepare, so the new ones come from a computer: ")
            + Words.s("prepare_build_them_there_scripts_pack", "build them there (scripts/pack_android.py) and add the library with Import a library."); }

    /** The game card's state for that game (MainActivity.check): it plays; nothing is updated on the phone */
    static String READY_OLDER() { return Words.s("prepare_ready_u00b7_older_shaders", "Ready \u00b7 older shaders"); }
    /** The card's state while a pack's shaders are checked in the background (Ondevice.sampledKeep), and what the page says once they are found current */
    static String CHECKING_SHADERS() { return Words.s("prepare_ready_u00b7_checking_shaders_u2026", "Ready \u00b7 checking shaders\u2026"); }
    static String SHADERS_UP_TO_DATE() { return Words.s("prepare_shaders_up_to_date", "Shaders up to date"); }

    /**
     * The recommendation of an optional shader build (ShaderState.need: the game plays without it): minutes: ShaderLibs.minutesText of what it translates; layer: the shader
     * layer builds the missing shaders while the game runs (else the game plays on its older shaders)
     */
    static String recommendText(String minutes, boolean layer) {
        return Words.s("prepare_recommended_build_all_shaders", "Recommended: build all shaders now for smoother play (%1$s, best on the charger).", minutes) + " "
                + (layer ? Words.s("prepare_you_can_play_now_built_as_you_play", "You can play now; missing shaders are built as you play.")
                        : Words.s("prepare_you_can_play_now_older", "You can play now on the older shaders."));
    }
    // PEANUTS: (EVOLVED: 273, §14 — brought with the Peanuts UI)
    // PEANUTS begin: the failed card's main line (both build cards): what stopped and what to do, in the player's words. The tool's own last line (an exception,
    // an exit code, a file name) stays in Details and the build log, where a bug report takes it from: on the card it read as the app's words (2026-11-24)
    public static String failureSummary(String step, String error, String detail) {
        String summary = error.split("\n", 2)[0].trim();
        return summary.isEmpty() ? step + " stopped. " + RETRY_SHARE : summary;
    }
    // PEANUTS: (EVOLVED: 273, §14 — brought with the Peanuts UI)
    /** What a failure the app cannot name asks of the player: the card keeps the tool's own words for Details and the build log */
    static final String RETRY_SHARE = "Tap Retry. If it stops again, share the build log with a bug report.";
}
