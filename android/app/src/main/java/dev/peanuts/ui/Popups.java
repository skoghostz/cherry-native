package dev.peanuts.ui;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ValueAnimator;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Typeface;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.text.StaticLayout;
import android.text.TextPaint;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.DisplayCutout;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.accessibility.AccessibilityManager;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.LinearLayout;

import dev.peanuts.ingame.Look;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Pop-ups: short messages over the game, or over any screen of the app. A card in the in-game menus' grey with softly rounded corners, a fine line in its
 * kind's color along the edge it comes from, a round symbol in the same color (information yellow, done green, a warning orange with its symbol upside
 * down so the i reads as !) and one line of text, two when it is long. Each place has its edge: at the top a pop-up comes down from the top edge, at the
 * bottom left and bottom right it slides in from that side, at the bottom center it comes up from the bottom. While one comes in the others make room;
 * when its time is up it slips back toward its edge and fades. Every move takes 330 ms and eases out; with Android's animations off a pop-up simply
 * appears and goes. Touches go through to the game and the controller stays with it; TalkBack reads a pop-up out politely and keeps it as long as
 * Android's accessibility timeout asks. The queue's rules are {@link PopupQueue}'s.
 * <p>
 * Settings › App › Pop-ups ({@link #rows}): on or off, the place, the time, the size, how many at once and the sound (the menus' soft open sound, only
 * while Sounds is on). Kept in the app's prefs file, read again from the file in the game's process. Main thread; a call from another thread is posted
 * to it.
 */
public final class Popups {
    private Popups() {}

    /** A pop-up for the player; key: a later pop-up with the same key takes its place (null for none) */
    public static void info(Activity a, String text, String key) { show(a, PopupQueue.Kind.INFO, text, key); }

    /** Something worked (an amiibo was set) */
    public static void success(Activity a, String text, String key) { show(a, PopupQueue.Kind.SUCCESS, text, key); }

    /** Something the player should look at */
    public static void warning(Activity a, String text, String key) { show(a, PopupQueue.Kind.WARNING, text, key); }

    // ---- Settings › App › Pop-ups

    static final String[] PLACES = {dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_top_center), dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_top_left), dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_top_right), dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_bottom_left), dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_bottom_center), dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_bottom_right)};
    private static final int[] GRAVITY = {Gravity.TOP | Gravity.CENTER_HORIZONTAL, Gravity.TOP | Gravity.LEFT, Gravity.TOP | Gravity.RIGHT,
            Gravity.BOTTOM | Gravity.LEFT, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL, Gravity.BOTTOM | Gravity.RIGHT};

    /** The edge a pop-up comes from, and where its line is */
    private enum Edge { TOP, LEFT, BOTTOM, RIGHT }

    private static final Edge[] EDGE = {Edge.TOP, Edge.TOP, Edge.TOP, Edge.LEFT, Edge.BOTTOM, Edge.RIGHT};
    static final String[] TIMES = {secs(2), secs(3), secs(5), secs(8)};
    private static String secs(int n) { return dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_n_seconds, n); }
    private static final int[] SECONDS = {2, 3, 5, 8};
    static final String[] SIZES = {dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_small), dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_normal), dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_large)};
    private static final float[] SP = {12, 14, 17};
    static final String[] AT_ONCE = {dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_up_to_four), dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_up_to_two), dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_one_at_a_time)};
    private static final int[] MAX = {PopupQueue.ON_SCREEN, 2, 1};

    @SuppressWarnings("deprecation")
    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences("peanuts", Context.MODE_MULTI_PROCESS);   // read again from the file: Settings writes it, the game's process reads it
    }

    private static int pick(Context c, String key, int n, int deflt) {
        int i = prefs(c).getInt(key, deflt);
        return i >= 0 && i < n ? i : deflt;
    }

    /** The rows of Settings › App › Pop-ups, added to the card Settings builds its rows in (SettingsSections puts them in their group) */
    public static void rows(Activity a, LinearLayout card) {
        toggle(a, card, dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_pop_ups), "popups_on", dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_short_messages_over_the_game_like));
        choice(a, card, dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_pop_up_place), "popups_place", PLACES, 0);
        choice(a, card, dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_pop_up_time), "popups_time", TIMES, 1);
        choice(a, card, dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_pop_up_size), "popups_size", SIZES, 1);
        choice(a, card, dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_pop_ups_at_once), "popups_at_once", AT_ONCE, 0);
        toggle(a, card, dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_pop_up_sound), "popups_sound", dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui296_the_menus_soft_open_sound_when));
    }

    private static void toggle(Activity a, LinearLayout card, String title, String key, String line) {
        PUi.Setting r = new PUi.Setting(a, "", title, null).value(line)
                .toggle(a, prefs(a).getBoolean(key, true), (b, on) -> { Feel.toggled(b, on); prefs(a).edit().putBoolean(key, on).apply(); if (on) sample(a); });
        r.view.setOnClickListener(v -> r.toggle.toggle());
        card.addView(r.view);
    }

    private static void choice(Activity a, LinearLayout card, String title, String key, String[] words, int deflt) {
        PUi.Setting r = new PUi.Setting(a, "", title, null).chevron(a).value(words[pick(a, key, words.length, deflt)]);
        r.view.setOnClickListener(Haptics.on(Haptics.Word.TICK, v -> new AlertDialog.Builder(a).setTitle(title)
                .setSingleChoiceItems(words, pick(a, key, words.length, deflt), (d, w) -> {
                    prefs(a).edit().putInt(key, w).apply();
                    r.value(words[w]);
                    d.dismiss();
                    sample(a);
                })
                .setNegativeButton(dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.common_cancel), null)
                .show()));
        card.addView(r.view);
    }

    /** A pop-up as the settings make it now, after one changed */
    private static void sample(Activity a) {
        if (now != null) now.clear();
        info(a, dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.cn_popups_sample), "sample");
    }

    // ---- on screen

    private static final int[] TINT = {Look.YELLOW, 0xFF81C995, Look.BAD};   // information, done, warning
    private static final DecelerateInterpolator OUT = new DecelerateInterpolator(1f);   // ease out, 1 - (1 - t)^2
    private static final Path RING = new Path();   // the info symbol's ring, 64 units square (radius 16, 2.91 wide)
    static {
        RING.setFillType(Path.FillType.EVEN_ODD);
        RING.addCircle(32, 32, 16, Path.Direction.CW);
        RING.addCircle(32, 32, 13.09f, Path.Direction.CW);
    }

    private static Screen now;   // the screen pop-ups show on: one activity at a time

    private static void show(Activity a, PopupQueue.Kind kind, String text, String key) {
        if (a == null || text == null || text.isEmpty()) return;
        if (Looper.myLooper() != Looper.getMainLooper()) { a.runOnUiThread(() -> show(a, kind, text, key)); return; }
        if (a.isFinishing() || a.isDestroyed() || !prefs(a).getBoolean("popups_on", true)) return;
        if (now != null && (now.a != a || now.layer.getParent() == null)) now.clear();   // another screen, or the activity set another content view
        if (now == null) {
            ViewGroup content = a.findViewById(android.R.id.content);
            if (content == null) return;
            now = new Screen(a, content);
        }
        int ms = SECONDS[pick(a, "popups_time", SECONDS.length, 1)] * 1000;
        AccessibilityManager am = a.getSystemService(AccessibilityManager.class);
        if (am != null) ms = am.getRecommendedTimeoutMillis(ms, AccessibilityManager.FLAG_CONTENT_TEXT);
        PopupQueue.Item same = now.q.push(kind, text, key, ms, SystemClock.uptimeMillis());
        Card c = same == null ? null : now.cards.get(same);
        if (c != null) c.retext();
        now.pump();
    }

    /** A Runnable that runs r at its n-th call: the end of moves that run side by side */
    private static Runnable after(int n, Runnable r) {
        int[] left = {n};
        return () -> { if (--left[0] == 0) r.run(); };
    }

    /** The pop-ups of one activity: a layer over its content, the queue, a card for each pop-up on screen */
    private static final class Screen {
        final Activity a;
        final FrameLayout layer;
        final PopupQueue q = new PopupQueue();
        final Map<PopupQueue.Item, Card> cards = new HashMap<>();
        final Handler h = new Handler(Looper.getMainLooper());
        final Runnable pump = this::pump;
        final List<Runnable> afterMove = new ArrayList<>();
        ValueAnimator move;
        final int gravity, max, dir;   // dir: 1 when the pop-ups stack down from the top edge, -1 up from the bottom
        final Edge edge;
        final boolean across;   // the line runs across the card (top, bottom), not along a side
        final TextPaint paint = new TextPaint(Paint.ANTI_ALIAS_FLAG);
        // the card's measures, all from the text's line height L
        final float L, one, two, line, lead, gap, margin, side, drop, radius;

        Screen(Activity a, ViewGroup content) {
            this.a = a;
            int place = pick(a, "popups_place", PLACES.length, 0);
            gravity = GRAVITY[place];
            edge = EDGE[place];
            across = edge == Edge.TOP || edge == Edge.BOTTOM;
            dir = place < 3 ? 1 : -1;
            max = MAX[pick(a, "popups_at_once", MAX.length, 0)];
            paint.setTextSize(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_SP, SP[pick(a, "popups_size", SP.length, 1)], a.getResources().getDisplayMetrics()));
            paint.setTypeface(Typeface.create(Typeface.DEFAULT, 500, false));
            paint.setColor(Look.TEXT);
            L = paint.getFontSpacing();
            one = Math.round(L * 1.92f);   // the card with one line, without its line
            two = Math.round(L * 3.84f);   // with two
            line = Math.max(1, Math.round(L * 0.12f));
            lead = edge == Edge.LEFT ? L * 0.384f : L * 0.3f;   // from the card's start to the symbol's square
            gap = Math.max(1, Math.round(a.getResources().getDisplayMetrics().density * 2));
            margin = L * 2.67f;   // from the screen's top or bottom edge to the first pop-up
            side = L * 0.56f;
            drop = L * 0.96f;   // how far a pop-up slips back toward its edge as it goes
            radius = L * 0.4f;
            layer = new FrameLayout(a);
            content.addView(layer, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }

        /** The room for a line of text: the screen's width less the card's sides (text at the start of one line or of two) */
        float room(boolean twoLines) {
            View p = (View) layer.getParent();
            int w = p != null && p.getWidth() > 0 ? p.getWidth() : a.getResources().getDisplayMetrics().widthPixels;
            return w - 2 * side - start(twoLines) - end(twoLines);
        }

        /** Where the text starts in a card, and the room after it to the card's end (the line's too, on the right) */
        float start(boolean twoLines) { return lead + L * (twoLines ? 3.886f : 2.066f); }

        float end(boolean twoLines) { return L * (twoLines ? 1.17f : 1.07f) + (edge == Edge.RIGHT ? line : 0); }

        /** The next move: a pop-up comes in or goes; when nothing moves, a wake-up for the next one whose time is up */
        void pump() {
            if (now != this) return;
            h.removeCallbacks(pump);
            if (a.isDestroyed() || layer.getParent() == null) { clear(); return; }
            PopupQueue.Step s = q.next(SystemClock.uptimeMillis(), max);
            if (s != null) { if (s.in) enter(s.item); else leave(s.item); return; }
            if (q.moving()) return;   // the move's end pumps again
            if (q.idle()) { clear(); return; }
            long w = q.wake();
            if (w != Long.MAX_VALUE) h.postAtTime(pump, w);
        }

        void settle() { q.still(); pump(); }

        void enter(PopupQueue.Item it) {
            Card c = new Card(this, it);
            cards.put(it, c);
            FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, gravity);
            WindowInsets wi = ((View) layer.getParent()).getRootWindowInsets();   // the content's: the new layer is not attached yet
            DisplayCutout cut = wi == null ? null : wi.getDisplayCutout();
            lp.topMargin = Math.round(Math.max(margin, cut == null ? 0 : cut.getSafeInsetTop() + side));
            lp.bottomMargin = Math.round(Math.max(margin, cut == null ? 0 : cut.getSafeInsetBottom() + side));
            lp.leftMargin = Math.round(Math.max(side, cut == null ? 0 : cut.getSafeInsetLeft() + side));
            lp.rightMargin = Math.round(Math.max(side, cut == null ? 0 : cut.getSafeInsetRight() + side));
            Runnable done = after(2, this::settle);   // its own slide and the others making room
            switch (edge) {   // past its edge: it slides in from there
                case TOP: c.setTranslationY(-(lp.topMargin + c.h)); done.run(); break;
                case BOTTOM: c.setTranslationY(lp.bottomMargin + c.h); done.run(); break;
                case LEFT: c.setTranslationX(-(lp.leftMargin + c.w)); break;
                case RIGHT: c.setTranslationX(lp.rightMargin + c.w); break;
            }
            layer.addView(c, lp);
            layer.bringToFront();
            if (!across) c.animate().translationX(0).setDuration(PopupQueue.MOVE_MS).setInterpolator(OUT).withEndAction(done);
            c.post(() -> c.setContentDescription(it.text));   // a change TalkBack reads out (the card is a polite live region)
            relayout(done);
            if (prefs(a).getBoolean("popups_sound", true)) { Sounds.refresh(a); Sounds.play(a, UiTones.OPEN); }
        }

        void leave(PopupQueue.Item it) {
            Card c = cards.get(it);
            Runnable gone = () -> {
                if (c != null) layer.removeView(c);
                cards.remove(it);
                q.gone(it);
                relayout(this::settle);   // the others close up
            };
            if (c == null) { gone.run(); return; }
            float dx = edge == Edge.LEFT ? -drop : edge == Edge.RIGHT ? drop : 0, dy = edge == Edge.TOP ? -drop : edge == Edge.BOTTOM ? drop : 0;
            c.animate().translationXBy(dx).translationYBy(dy).alpha(0f).setDuration(PopupQueue.MOVE_MS).setInterpolator(OUT).withEndAction(gone);
        }

        /**
         * Every card that stays to its place, in one move; a move still under way is taken over from where its cards are, and what waited for its end
         * waits for this one's
         */
        void relayout(Runnable done) {
            if (done != null) afterMove.add(done);
            if (move != null) { move.removeAllListeners(); move.cancel(); move = null; }
            List<Card> cs = new ArrayList<>();
            List<float[]> ys = new ArrayList<>();
            boolean moves = false;
            for (PopupQueue.Item i : q.shown()) {
                Card c = cards.get(i);
                if (c == null || i.leaving()) continue;
                float to = dir * q.offset(i, x -> cards.containsKey(x) ? cards.get(x).th : one, gap);
                cs.add(c);
                ys.add(new float[] {c.getTranslationY(), to});
                moves |= c.getTranslationY() != to;
            }
            if (!moves) { h.post(this::moved); return; }
            move = ValueAnimator.ofFloat(0f, 1f).setDuration(PopupQueue.MOVE_MS);
            move.setInterpolator(OUT);
            move.addUpdateListener(v -> {
                float f = (float) v.getAnimatedValue();
                for (int k = 0; k < cs.size(); k++) cs.get(k).setTranslationY(ys.get(k)[0] + (ys.get(k)[1] - ys.get(k)[0]) * f);
            });
            move.addListener(new AnimatorListenerAdapter() {
                @Override public void onAnimationEnd(Animator x) { move = null; moved(); }
            });
            move.start();
        }

        void moved() {
            if (move != null) return;
            List<Runnable> run = new ArrayList<>(afterMove);
            afterMove.clear();
            for (Runnable r : run) r.run();
        }

        void clear() {
            h.removeCallbacksAndMessages(null);
            if (move != null) { move.removeAllListeners(); move.cancel(); move = null; }
            for (Card c : cards.values()) c.animate().cancel();
            ViewGroup p = (ViewGroup) layer.getParent();
            if (p != null) p.removeView(layer);
            if (now == this) now = null;
        }
    }

    /** One pop-up, drawn as its measures say (the card, its line, the symbol, the text); its text and size eased over on a new text */
    private static final class Card extends View {
        final Screen s;
        final PopupQueue.Item item;
        final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
        StaticLayout text, old;
        int w, h, tw, th;   // its size now, and the size it goes to
        float swap = 1;   // 0 to 1 while a new text comes in from above and the old one slides out below
        ValueAnimator grow;

        Card(Screen s, PopupQueue.Item item) {
            super(s.a);
            this.s = s;
            this.item = item;
            text = lay(item.text);
            w = tw = width(text);
            h = th = height(text);
            setFocusable(false);
            setClickable(false);
            setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_YES);
            setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
        }

        StaticLayout lay(String t) {
            String wrapped = PopupQueue.wrap(t, s.room(false), x -> s.paint.measureText(x));
            boolean twoLines = wrapped.indexOf('\n') >= 0 || s.paint.measureText(wrapped) > s.room(false);
            int room = (int) Math.max(1, s.room(twoLines));
            return StaticLayout.Builder.obtain(wrapped, 0, wrapped.length(), s.paint, room)
                    .setMaxLines(2).setEllipsize(TextUtils.TruncateAt.END).setIncludePad(false).build();
        }

        static boolean twoLines(StaticLayout l) { return l.getLineCount() > 1; }

        int width(StaticLayout l) {
            float most = 0;
            for (int i = 0; i < l.getLineCount(); i++) most = Math.max(most, l.getLineWidth(i));
            return (int) Math.ceil(s.start(twoLines(l)) + most + s.end(twoLines(l)));
        }

        int height(StaticLayout l) { return (int) ((twoLines(l) ? s.two : s.one) + (s.across ? s.line : 0)); }

        /** The same key brought a new text: the old text slides out below, the new one comes in from above, the card eases to its new size */
        void retext() {
            if (grow != null) { grow.removeAllListeners(); grow.cancel(); }
            old = text;
            text = lay(item.text);
            int fw = w, fh = h;
            tw = width(text);
            th = height(text);
            grow = ValueAnimator.ofFloat(0f, 1f).setDuration(PopupQueue.MOVE_MS);
            grow.setInterpolator(OUT);
            grow.addUpdateListener(v -> {
                swap = (float) v.getAnimatedValue();
                w = Math.round(fw + (tw - fw) * swap);
                h = Math.round(fh + (th - fh) * swap);
                requestLayout();
                invalidate();
            });
            grow.addListener(new AnimatorListenerAdapter() {
                @Override public void onAnimationEnd(Animator x) { old = null; swap = 1; grow = null; invalidate(); }
            });
            grow.start();
            setContentDescription(item.text);
            s.relayout(null);
        }

        @Override protected void onMeasure(int wSpec, int hSpec) { setMeasuredDimension(w, h); }

        @Override protected void onDraw(Canvas c) {
            int tint = TINT[item.kind.ordinal()];
            float r = s.radius, ln = s.line;
            float top = s.edge == Edge.TOP ? ln : 0, base = h - (s.across ? ln : 0);   // the part of the card under or beside its line
            fill.setColor(Look.SHEET);
            c.drawRoundRect(0, 0, w, h, r, r, fill);
            // the line along its edge: the card's own rounded shape, cut to a strip at that edge
            c.save();
            switch (s.edge) {
                case TOP: c.clipRect(0, 0, w, ln); break;
                case BOTTOM: c.clipRect(0, h - ln, w, h); break;
                case LEFT: c.clipRect(0, 0, ln, h); break;
                case RIGHT: c.clipRect(w - ln, 0, w, h); break;
            }
            fill.setColor(tint);
            c.drawRoundRect(0, 0, w, h, r, r, fill);
            c.restore();
            // the info symbol (a ring with a stem and a dot, 64 units square) in a square as tall as the card's text part
            c.save();
            c.translate(s.lead, top);
            c.scale(base / 64f, base / 64f);
            if (item.kind == PopupQueue.Kind.WARNING) c.rotate(180, 32, 32);
            c.drawPath(RING, fill);
            c.drawRect(30, 30, 34, 40, fill);
            c.drawRect(30, 24, 34, 28, fill);
            c.restore();
            // the text, clipped to the card: the old one slides down and out as the new one comes down into its place
            c.save();
            c.clipRect(s.edge == Edge.LEFT ? ln : 0, top, w - (s.edge == Edge.RIGHT ? ln : 0), top + base);
            if (old != null) drawText(c, old, top, base, swap * base / 2f, 1 - swap);
            drawText(c, text, top, base, (swap - 1) * base / 2f, swap);
            c.restore();
        }

        private void drawText(Canvas c, StaticLayout l, float top, float base, float dy, float alpha) {
            c.save();
            c.translate(s.start(twoLines(l)), top + (base - l.getHeight()) / 2f + dy);
            s.paint.setAlpha(Math.round(255 * alpha));
            l.draw(c);
            s.paint.setAlpha(255);
            c.restore();
        }
    }
}
