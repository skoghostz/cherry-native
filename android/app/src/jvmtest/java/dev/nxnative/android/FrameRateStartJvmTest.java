package dev.nxnative.android;

/** The frame limit a Switch 1 game starts with (FrameRateCaps.startLimit, limitRate): a saved 90 or 120 is kept where the limit alone sets the rate */
public final class FrameRateStartJvmTest {
    static int n;
    static void eq(int want, int got, String what) { n++; if (want != got) throw new AssertionError(what + ": " + got + ", not " + want); }

    static Profile game(int max) {
        Profile p = new Profile("0100000000001000", "Test", 0, "", "", "", "");
        p.s1 = true; p.fpsLimit = 60; p.fpsLimitMax = max;
        return p;
    }
    /** DM_FPS_LIMIT for a saved cap; pace is what Prefs.paceCap makes of it (0 for 60 and above) */
    static int start(Profile p, int saved, int hz) { return FrameRateCaps.limitRate(FrameRateCaps.startLimit(p, saved, saved >= 60 ? 0 : Math.max(saved, 0)), hz); }

    public static void main(String[] args) {
        Profile p = game(120);
        eq(120, start(p, 120, 120), "a saved 120");
        eq(90, start(p, 90, 120), "a saved 90");
        eq(60, start(p, 120, 60), "120 on a 60 Hz screen");
        eq(90, start(p, 120, 90), "120 on a 90 Hz screen");
        for (int v : new int[] {45, 40, 30, 20}) eq(v, start(p, v, 120), "a saved " + v);
        eq(60, start(p, 0, 120), "a saved 60");
        eq(60, start(game(60), 120, 120), "a game that allows 60 at most");
        eq(90, start(game(90), 120, 120), "a game that allows 90 at most");
        p.fpsLocker = "x"; eq(60, start(p, 120, 120), "a game whose clock is patched");
        p.fpsLocker = ""; p.fpsLockerPlan = "x"; eq(60, start(p, 120, 120), "a game with a clock plan");
        p = game(120); p.s1 = false; eq(60, start(p, 120, 120), "not a Switch 1 game");
        System.out.println("ok " + n);
    }
}
