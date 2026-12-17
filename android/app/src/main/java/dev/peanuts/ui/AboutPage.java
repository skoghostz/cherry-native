package dev.peanuts.ui;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

import dev.nxnative.android.R;

/**
 * Settings › About (EVOLVED: 288 part D): one page that scrolls, no tabs. At its top the app's badge, its name, the version label made by the build
 * (BuildConfig: version name, build number, commit) and what it is based on; then Made by, Credits (the projects it is built from, each opening its page) and
 * Licenses (every open-source license it carries, with All notices: the app's full license notice). The Peanuts Native parts that were about that project (its games
 * list, "Peanuts cracked", its contributors, its GitHub and update buttons, which pointed at igawa6/peanuts-native and moceure/BananaNative) are gone.
 */
final class AboutPage {
    private AboutPage() {}

    /** The About section's page below its top. update and faq are kept in the signature for SettingsPage; neither button is shown (their links are not this project's) */
    static void fill(Activity a, LinearLayout col, boolean wide, CharSequence buildTag, Runnable update, Runnable faq) {
        LinearLayout body = new LinearLayout(a);
        body.setOrientation(LinearLayout.VERTICAL);
        PUi.add(col, body, 4);
        overview(a, body);
        LinearLayout made = section(a, a.getString(R.string.about_made_by));
        made.addView(linkRow(a, AboutData.MADE_BY_NAME, null, null, null, initial(a, AboutData.MADE_BY_NAME, 36, 11)));
        PUi.add(body, made, 14);
        LinearLayout credits = section(a, a.getString(R.string.about_credits));
        for (String[] c : AboutData.CREDITS) credits.addView(linkRow(a, c[0], dev.nxnative.android.Tx.display(c[1]), null, c[2], initial(a, c[0], 36, 11)));
        PUi.add(body, credits, 12);
        LinearLayout lic = section(a, a.getString(R.string.about_licenses));
        for (String[] l : AboutData.LICENSES) lic.addView(linkRow(a, l[0], l[1], l[2], l[3], null));
        PUi.add(body, lic, 12);
        View first = SettingsPage.firstClickable(body);
        if (first != null) first.setFocusedByDefault(true);
    }

    static String number(long n) { return java.text.NumberFormat.getIntegerInstance().format(n); }   // (BottomPanel)

    /** The version label the build made: "1.0.10 · 288@abcdef0" (+dirty) */
    static String versionLabel() {
        String c = dev.nxnative.android.BuildConfig.NX_COMMIT; if (c.length() > 7) c = c.substring(0, 7);
        return dev.nxnative.android.BuildConfig.VERSION_NAME + " · " + dev.nxnative.android.BuildConfig.VERSION_CODE + "@" + c + ("true".equals(dev.nxnative.android.BuildConfig.NX_DIRTY) ? "+dirty" : "");
    }

    private static void overview(Activity a, LinearLayout body) {
        LinearLayout top = PUi.row(a);
        top.addView(PUi.badge(a, 68));
        LinearLayout names = new LinearLayout(a);
        names.setOrientation(LinearLayout.VERTICAL);
        names.setPadding(PUi.dp(a, 14), 0, 0, 0);
        names.addView(PUi.text(a, dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui_cherry_native), 24, R.color.bn_text, 800));
        names.addView(PUi.text(a, a.getString(R.string.about_based_on), 13, R.color.bn_text, 400));
        top.addView(names, PUi.weight());
        body.addView(top);
        TextView tag = PUi.chip(a, versionLabel());
        tag.setTextIsSelectable(true);
        PUi.add(body, tag, 10, PUi.wrap());
        TextView what = PUi.body(a, a.getString(R.string.about_what));
        what.setLineSpacing(0, 1.3f);
        PUi.add(body, what, 12);
    }

    private static TextView initial(Activity a, String name, int sizeDp, int radiusDp) {
        TextView t = PUi.text(a, name.substring(0, 1).toUpperCase(java.util.Locale.ROOT), sizeDp * 0.44f, R.color.bn_accent, 800);
        t.setGravity(Gravity.CENTER);
        t.setIncludeFontPadding(false);
        t.setBackground(PUi.round(PUi.col(a, R.color.bn_tint), PUi.dp(a, radiusDp), 0, 0));
        t.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        t.setLayoutParams(new LinearLayout.LayoutParams(PUi.dp(a, sizeDp), PUi.dp(a, sizeDp)));
        return t;
    }

    // ---- Pieces ----

    /** A card with its label inside at the top (Made by, Contributors, Built on, In this app) */
    private static LinearLayout section(Activity a, String label) {
        LinearLayout card = PUi.listCard(a);
        TextView l = PUi.section(a, label);
        l.setPadding(PUi.dp(a, 10), PUi.dp(a, 6), 0, PUi.dp(a, 4));
        card.addView(l);
        return card;
    }

    /** A row that opens a page: optional leading tile, the title over its line, an optional license pill, the "opens outside" mark */
    private static View linkRow(Activity a, String title, String line, String pill, String url, View lead) {
        LinearLayout r = PUi.row(a);
        r.setMinimumHeight(PUi.dp(a, 48));
        r.setPadding(PUi.dp(a, 10), PUi.dp(a, 6), PUi.dp(a, 10), PUi.dp(a, 6));
        r.setBackground(PUi.ripple(a, PUi.round(Color.TRANSPARENT, PUi.dp(a, 12), 0, 0)));
        if (lead != null) r.addView(lead);
        LinearLayout col = new LinearLayout(a);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(PUi.dp(a, lead != null ? 12 : 4), 0, PUi.dp(a, 8), 0);
        col.addView(PUi.text(a, title, 15, R.color.bn_text, 600));
        if (line != null && !line.isEmpty()) col.addView(PUi.small(a, line));
        r.addView(col, PUi.weight());
        if (pill != null) {
            TextView t = PUi.text(a, pill, 11, R.color.bn_accent, 600);
            t.setSingleLine(true);
            t.setBackground(PUi.round(Color.TRANSPARENT, PUi.dp(a, 999), PUi.col(a, R.color.bn_card_stroke), PUi.dp(a, 1)));
            t.setPadding(PUi.dp(a, 8), PUi.dp(a, 3), PUi.dp(a, 8), PUi.dp(a, 3));
            LinearLayout.LayoutParams pp = PUi.wrap();
            pp.setMarginEnd(PUi.dp(a, 8));
            r.addView(t, pp);
        }
        if (url == null) { r.setContentDescription(title + (line == null ? "" : ", " + line)); return r; }   // (288: no link known: shown, not a link)
        ImageView out = new ImageView(a);
        out.setImageDrawable(Icons.get(a, "external", Icons.Ink.QUIET));
        out.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        r.addView(out, new LinearLayout.LayoutParams(PUi.dp(a, 18), PUi.dp(a, 18)));
        r.setClickable(true);
        r.setFocusable(true);
        r.setContentDescription(title + (line == null ? "" : ", " + line) + dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.cn_aboutpage_browser));
        r.setOnClickListener(v -> { Haptics.play(v, Haptics.Word.TICK); open(a, url); });
        return r;
    }

    /** All notices: android/NOTICE.md and NOTICE as the build copied them into the APK (assets/notices/), in a scrolling dialog */
    static void notices(Activity a) {
        StringBuilder t = new StringBuilder();
        for (String f : new String[] {"NOTICE.md", "NOTICE"}) {
            try (InputStream in = a.getAssets().open("notices/" + f)) { java.io.ByteArrayOutputStream o = new java.io.ByteArrayOutputStream(); byte[] buf = new byte[8192]; int k; while ((k = in.read(buf)) > 0) o.write(buf, 0, k); if (t.length() > 0) t.append("\n\n"); t.append(new String(o.toByteArray(), StandardCharsets.UTF_8)); }
            catch (java.io.IOException e) { /* (a build without it: the other one alone) */ }
        }
        TextView v = PUi.small(a, t.length() > 0 ? t : a.getString(R.string.about_notices_missing));
        v.setTextIsSelectable(true);
        int p = PUi.dp(a, 16); v.setPadding(p, p, p, p);
        android.widget.ScrollView sv = new android.widget.ScrollView(a); sv.addView(v);
        new android.app.AlertDialog.Builder(a).setTitle(R.string.about_all_notices).setView(sv).setPositiveButton(android.R.string.ok, null).show();
    }

    /** A page in the browser */
    static void open(Activity a, String url) {
        if (AboutData.NOTICES.equals(url)) { notices(a); return; }
        try { a.startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url))); }
        catch (android.content.ActivityNotFoundException e) { Toast.makeText(a, dev.nxnative.android.Tx.s(dev.nxnative.android.R.string.ui_no_browser_to_open) + url, Toast.LENGTH_LONG).show(); }
    }

    /** Views side by side, wrapping to the next line when one does not fit (AdvancedPage's chips do the same) */
    static final class Flow extends ViewGroup {
        private final int gap;
        Flow(Context c, int gap) { super(c); this.gap = gap; }

        @Override protected void onMeasure(int wSpec, int hSpec) {
            int maxW = MeasureSpec.getSize(wSpec), x = 0, y = 0, rowH = 0;
            for (int i = 0; i < getChildCount(); i++) {
                View c = getChildAt(i);
                if (c.getVisibility() == GONE) continue;
                c.measure(MeasureSpec.makeMeasureSpec(maxW, MeasureSpec.AT_MOST), MeasureSpec.UNSPECIFIED);
                if (x > 0 && x + c.getMeasuredWidth() > maxW) { x = 0; y += rowH + gap; rowH = 0; }
                x += c.getMeasuredWidth() + gap;
                rowH = Math.max(rowH, c.getMeasuredHeight());
            }
            setMeasuredDimension(maxW, y + rowH);
        }

        @Override protected void onLayout(boolean changed, int l, int t, int r, int b) {
            int maxW = r - l, x = 0, y = 0, rowH = 0;
            for (int i = 0; i < getChildCount(); i++) {
                View c = getChildAt(i);
                if (c.getVisibility() == GONE) continue;
                if (x > 0 && x + c.getMeasuredWidth() > maxW) { x = 0; y += rowH + gap; rowH = 0; }
                c.layout(x, y, x + c.getMeasuredWidth(), y + c.getMeasuredHeight());
                x += c.getMeasuredWidth() + gap;
                rowH = Math.max(rowH, c.getMeasuredHeight());
            }
        }
    }
}
