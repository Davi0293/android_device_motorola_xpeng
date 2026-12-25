// SPDX-License-Identifier: Apache-2.0
package com.xpeng.panel;

import android.app.ActivityThread;
import android.content.ContentResolver;
import android.content.Context;
import android.graphics.Color;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.RelativeLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import cn.nubia.plugin.superresolution.SuperResolutionUtils;
import com.zte.performance.refreshrate.ScreenRefreshRateManager;

/**
 * "Super frame rate" in Game Space's panel: Off, 60, 90, 120, 144 Hz in place of RedMagic's Original, High (120) and Ultra high (144),
 * and how fast the game itself runs. Part of the panel's app (tools/redmagic-game-panel.py puts it in).
 *
 * RedMagic's panel only knows its own three. It keeps them: 60 and 90 are "High" to it, with its question about the mode "Rise" and
 * its memory per game. What it reads from and writes to game_gfrc_mode ("package+XYZ": X upscaling, Y generated pictures per real
 * one, Z on) goes through get() and put(), which turn that "High" into a session without generated pictures at a rate of the game's
 * own. The system then leaves the screen at that rate and does not limit the game. framegen/framegen-mode.sh sees framegen_hz and
 * lets our service generate anyway.
 */
public final class FrameRate {
    private static final String TAG = "FrameRate", PANEL = "cn.nubia.gameassist";
    private static final String MODE = "game_gfrc_mode";
    private static final String CHOICE = "framegen_screen";     // "package+60,package+90": what the player chose
    private static final String HZ = "framegen_hz";             // the same, only where it is on: for our service
    private static final String FPS = "framegen_fps";           // how fast the game runs; none: the service decides
    private static final int[] SCREEN = {0, 60, 90, 120, 144}, GAME = {0, 30, 45, 60, 90, 120};
    private static final char NO_UPSCALING = '9';               // with 0 the system would not start a session
    // "On" to the system like 1. So "90 Hz and upscaling" and "upscaling only" differ in the setting, and it starts a new session
    // between them; otherwise the service would see the change, and lift its limit of the game's fps, only seconds later
    private static final char ON = '6';

    private FrameRate() {}

    // ---- between the panel and the setting

    /** In place of Settings.Global.getString */
    public static String get(ContentResolver settings, String key) {
        final String all = Settings.Global.getString(settings, key);
        if (!MODE.equals(key) || all == null) return all;
        final StringBuilder out = new StringBuilder();
        for (String e : all.split(",")) {
            final int at = e.lastIndexOf('+');
            if (mode(e, at) && e.charAt(at + 3) == ON)
                e = e.substring(0, at + 1) + (e.charAt(at + 1) == NO_UPSCALING ? '0' : e.charAt(at + 1)) + "11";
            out.append(out.length() > 0 ? "," : "").append(e);
        }
        return out.toString();
    }

    /** In place of Settings.Global.putString */
    public static boolean put(ContentResolver settings, String key, String value) {
        if (!MODE.equals(key)) return Settings.Global.putString(settings, key, value);
        try {
            final String choice = text(settings, CHOICE), was = text(settings, HZ);
            final StringBuilder on = new StringBuilder(), out = new StringBuilder();
            for (String e : value == null ? new String[0] : value.split(",")) {
                final int at = e.lastIndexOf('+');
                final int rate = mode(e, at) && e.charAt(at + 2) == '1' && e.charAt(at + 3) != '0' ? number(choice, e.substring(0, at)) : 0;
                if (rate > 0) {
                    e = e.substring(0, at + 1) + (e.charAt(at + 1) == '0' ? NO_UPSCALING : e.charAt(at + 1)) + "0" + ON;
                    on.append(on.length() > 0 ? "," : "").append(e, 0, at + 1).append(rate);
                }
                out.append(out.length() > 0 ? "," : "").append(e);
            }
            // The rates go first: the service asks for them when the session starts
            Settings.Global.putString(settings, HZ, on.toString());
            for (String e : was.split(",")) {
                final int at = e.lastIndexOf('+');
                if (at > 0 && number(on.toString(), e.substring(0, at)) == 0) screen(e.substring(0, at), 0);
            }
            final boolean done = Settings.Global.putString(settings, key, value == null ? null : out.toString());
            // Not taken as long as the system still counts the game among those with generated pictures
            if (on.length() > 0) {
                final Handler later = new Handler(Looper.getMainLooper());
                for (int ms : new int[] {0, 600, 2000}) later.postDelayed(() -> screens(settings), ms);
            }
            return done;
        } catch (RuntimeException e) {
            Log.w(TAG, "game_gfrc_mode", e);
            return Settings.Global.putString(settings, key, value);
        }
    }

    /** In place of the panel's own call for its refresh rate tile: in the 60 and 90 Hz modes the rate is ours. The tile also gives the
     *  rate back to the system each time a game starts */
    public static void tile(ScreenRefreshRateManager manager, String who, String game, int rate) {
        int ours = 0;
        try {
            ours = number(text(ActivityThread.currentApplication().getContentResolver(), HZ), game);
        } catch (RuntimeException e) {
            Log.w(TAG, "tile", e);
        }
        manager.setRefreshRateByGameAssist(who, game, ours > 0 ? ours : rate);
    }

    private static void screens(ContentResolver settings) {
        final String game = text(settings, "red_magic_forground_pkg");
        final int rate = number(text(settings, HZ), game);
        if (rate > 0) screen(game, rate);
    }

    /** The screen's rate for this game, like the panel's own tile for it does; 0: the system decides again */
    private static void screen(String game, int rate) {
        try {
            ScreenRefreshRateManager.getInstance().setRefreshRateByGameAssist("GameAssist", game, rate);
        } catch (Exception | LinkageError e) {
            Log.w(TAG, "rate of " + game, e);
        }
    }

    // ---- the rows

    /** view: the panel's window "Super resolution / Super frame rate", just built */
    public static void attach(ScrollView view) {
        try {
            new Rows(view);
        } catch (RuntimeException | LinkageError e) {
            Log.w(TAG, "RedMagic's own row stays", e);
        }
    }

    private static final class Rows implements View.OnAttachStateChangeListener, Runnable {
        private final ContentResolver settings;
        private final Context context;
        private final float dp;
        private final RadioGroup old, screens, games;
        private final View gameRow;
        private final RadioButton origin;
        private final int high, ultra;

        Rows(ScrollView view) {
            context = view.getContext();
            settings = context.getContentResolver();
            dp = context.getResources().getDisplayMetrics().density;
            final RelativeLayout layout = view.findViewById(id("plugin_super_resolution_frame_rate_layout"));
            final TextView title = view.findViewById(id("plugin_super_resolution_frame_rate"));
            old = view.findViewById(id("plugin_super_resolution_frame_rate_radioGroup"));
            origin = view.findViewById(id("plugin_super_resolution_frame_rate_origin"));
            high = id("plugin_super_resolution_frame_rate_super");
            ultra = id("plugin_super_resolution_frame_rate_ultra");
            final boolean most = view.findViewById(ultra).getVisibility() == View.VISIBLE;     // some games may only have "High"

            screens = row();
            for (int rate : SCREEN)
                if (rate != 144 || most) add(screens, rate == 0 ? "Off" : rate + " Hz", rate, this::choose);
            style(screens);

            final TextView name = new TextView(context);
            name.setText("Game's own fps");
            name.setTextSize(12);
            name.setTextColor(title.getTextColors());
            name.setGravity(Gravity.CENTER_VERTICAL);
            games = row();
            for (int rate : GAME) add(games, rate == 0 ? "Auto" : String.valueOf(rate), rate, r -> save(FPS, r));
            final LinearLayout both = column();
            both.addView(name, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, px(28)));
            both.addView(games, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, px(48)));
            gameRow = both;

            final LinearLayout all = column();
            all.setId(View.generateViewId());
            all.addView(screens, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, px(48)));
            all.addView(gameRow, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
            final RelativeLayout.LayoutParams p = new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            p.addRule(RelativeLayout.BELOW, title.getId());
            layout.addView(all, p);
            // What hung below RedMagic's row now hangs below ours. Its row stays, unseen: it does the work
            for (int i = 0; i < layout.getChildCount(); i++) {
                final View v = layout.getChildAt(i);
                final RelativeLayout.LayoutParams q = (RelativeLayout.LayoutParams) v.getLayoutParams();
                if (q.getRule(RelativeLayout.BELOW) != old.getId()) continue;
                q.addRule(RelativeLayout.BELOW, all.getId());
                v.setLayoutParams(q);
            }
            old.setVisibility(View.GONE);
            update();
            view.addOnAttachStateChangeListener(this);
        }

        private void choose(int rate) {
            save(CHOICE, rate == 60 || rate == 90 ? rate : 0);
            if (rate > 0 && number(text(settings, FPS), game()) >= rate) save(FPS, 0);       // nothing left to generate
            final int want = rate == 0 ? origin.getId() : rate == 144 ? ultra : high;
            if (old.getCheckedRadioButtonId() != want) old.check(want);
            else FrameRate.put(settings, MODE, FrameRate.get(settings, MODE));               // the same to RedMagic: write it anew
            update();
        }

        // RedMagic goes back to "Original" by itself when its question is answered with "Cancel"
        private void update() {
            final int now = old.getCheckedRadioButtonId(), choice = number(text(settings, CHOICE), game());
            final int rate = now == ultra ? 144 : now != high ? 0 : choice > 0 ? choice : 120;
            check(screens, rate);
            boolean changed = false;
            for (int i = 0; i < games.getChildCount(); i++) {
                final View v = games.getChildAt(i);
                final int shown = (Integer) v.getTag() < rate ? View.VISIBLE : View.GONE;
                changed |= shown != v.getVisibility();
                v.setVisibility(shown);
            }
            if (changed) style(games);
            gameRow.setVisibility(rate > 0 ? View.VISIBLE : View.GONE);
            check(games, number(text(settings, FPS), game()));
        }

        private static void check(RadioGroup row, int rate) {
            final RadioButton b = row.findViewWithTag(rate);
            if (b != null && !b.isChecked()) row.check(b.getId());
        }

        @Override public void onViewAttachedToWindow(View v) {
            v.removeCallbacks(this);
            v.post(this);
        }
        @Override public void onViewDetachedFromWindow(View v) { v.removeCallbacks(this); }
        @Override public void run() {
            if (!screens.isAttachedToWindow()) return;
            update();
            screens.postDelayed(this, 300);
        }

        private interface Choice { void take(int rate); }

        private void add(RadioGroup row, String text, int rate, Choice choice) {
            final RadioButton b = new RadioButton(context);
            b.setId(View.generateViewId());
            b.setTag(rate);
            b.setText(text);
            b.setTextSize(12);
            b.setTextColor(Color.WHITE);
            b.setGravity(Gravity.CENTER);
            b.setButtonDrawable(null);
            b.setPadding(0, 0, 0, 0);
            b.setMinWidth(0);
            b.setMinimumWidth(0);
            b.setMaxLines(1);
            b.setOnClickListener(v -> choice.take(rate));
            final LinearLayout.LayoutParams theirs = (LinearLayout.LayoutParams) origin.getLayoutParams();
            final RadioGroup.LayoutParams p = new RadioGroup.LayoutParams((ViewGroup.MarginLayoutParams) theirs);
            p.weight = theirs.weight;                       // not copied, and without it the width is 0
            p.gravity = theirs.gravity;
            row.addView(b, p);
        }

        private RadioGroup row() {
            final RadioGroup g = new RadioGroup(context);
            g.setOrientation(LinearLayout.HORIZONTAL);
            g.setGravity(Gravity.CENTER_VERTICAL);
            return g;
        }

        private LinearLayout column() {
            final LinearLayout l = new LinearLayout(context);
            l.setOrientation(LinearLayout.VERTICAL);
            return l;
        }

        private void style(RadioGroup row) { SuperResolutionUtils.d(row, 6 * dp); }

        private String game() { return text(settings, "red_magic_forground_pkg"); }

        private void save(String key, int rate) {
            final String game = game();
            if (game.isEmpty()) return;
            final StringBuilder all = new StringBuilder(rate > 0 ? game + "+" + rate : "");
            for (String e : text(settings, key).split(","))
                if (e.contains("+") && !e.startsWith(game + "+")) all.append(all.length() > 0 ? "," : "").append(e);
            Settings.Global.putString(settings, key, all.toString());
        }

        private int id(String name) { return context.getResources().getIdentifier(name, "id", PANEL); }
        private int px(int d) { return Math.round(d * dp); }
    }

    // ---- lists of "package+value"

    private static boolean mode(String entry, int at) { return at > 0 && entry.length() == at + 4; }

    private static int number(String list, String game) {
        for (String e : list.split(",")) {
            if (!e.startsWith(game + "+")) continue;
            final String n = e.substring(game.length() + 1);
            return n.matches("\\d{2,3}") ? Integer.parseInt(n) : 0;
        }
        return 0;
    }

    private static String text(ContentResolver settings, String key) {
        final String s = Settings.Global.getString(settings, key);
        return s == null ? "" : s;
    }
}
