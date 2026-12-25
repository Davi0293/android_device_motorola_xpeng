// SPDX-License-Identifier: Apache-2.0
package com.xpeng.gamefps;

import android.content.ContentResolver;
import android.content.Context;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.drawable.GradientDrawable;
import android.provider.Settings;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * How fast the game itself should run while frame generation is on, as a row of tiles at the bottom of the panel's window.
 * Settings.Global framegen_fps: "package+30,package+60"; without an entry the service decides (init.xpeng.redmagic.rc passes it on).
 */
class Strip {
    private static final String KEY = "framegen_fps";
    private static final int[] RATES = {0, 30, 45, 48, 60, 90, 120};
    private static final int HEIGHT = 48;           // dp

    private final Context context;
    private final WindowManager windows;
    private final ContentResolver settings;
    private final float dp;
    private LinearLayout row;
    private String game = "";

    Strip(Context c) {
        context = c;
        windows = c.getSystemService(WindowManager.class);
        settings = c.getContentResolver();
        dp = c.getResources().getDisplayMetrics().density;
    }

    /** frame: of the window we belong to. Without frame generation there is nothing to choose. Returns whether there are tiles to show */
    boolean show(int[] frame) {
        game = text("red_magic_forground_pkg");
        if (game.isEmpty() || !generates()) {
            hide();
            return false;
        }
        if (row != null) {
            mark();
            return true;
        }
        row = build();
        mark();
        // The window has a margin that one does not see: 16 dp, at the right 12
        final int height = px(HEIGHT);
        final WindowManager.LayoutParams p = new WindowManager.LayoutParams(frame[2] - frame[0] - px(28), height,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSLUCENT);
        p.gravity = Gravity.TOP | Gravity.LEFT;
        p.x = frame[0] + px(16);
        p.y = frame[3] - px(16) - height;
        p.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        p.setFitInsetsTypes(0);
        p.setTitle("GameFrameRate");
        try {
            windows.addView(row, p);
        } catch (RuntimeException e) {
            Log.w("gamefps", "cannot show the tiles: " + e);
            row = null;
        }
        return true;        // also if it failed: no need to hurry then
    }

    void hide() {
        if (row == null) return;
        try {
            windows.removeViewImmediate(row);
        } catch (RuntimeException e) {
            Log.w("gamefps", "cannot remove the tiles: " + e);
        }
        row = null;
    }

    private LinearLayout build() {
        final LinearLayout l = new LinearLayout(context);
        l.setGravity(Gravity.CENTER_VERTICAL);
        l.setPadding(px(18), px(4), px(14), px(8));
        final GradientDrawable back = new GradientDrawable();
        back.setColor(0xFF17181C);
        final float r = 16 * dp;
        back.setCornerRadii(new float[] {0, 0, 0, 0, r, r, r, r});
        l.setBackground(back);
        final TextView name = tile("Game\nfps", 11);
        name.setTextColor(0x99FFFFFF);
        name.setGravity(Gravity.CENTER_VERTICAL);
        l.addView(name, new LinearLayout.LayoutParams(px(36), LinearLayout.LayoutParams.MATCH_PARENT));
        for (int rate : RATES) {
            final TextView t = tile(rate == 0 ? "Auto" : String.valueOf(rate), 13);
            t.setTag(rate);
            t.setOnClickListener(v -> {
                save((Integer) v.getTag());
                mark();
            });
            final LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1);
            p.leftMargin = px(5);
            l.addView(t, p);
        }
        return l;
    }

    private TextView tile(String text, int size) {
        final TextView t = new TextView(context);
        t.setText(text);
        t.setTextSize(size);
        t.setGravity(Gravity.CENTER);
        t.setMaxLines(2);
        return t;
    }

    private void mark() {
        final int now = chosen();
        for (int i = 0; i < row.getChildCount(); i++) {
            final View v = row.getChildAt(i);
            if (!(v.getTag() instanceof Integer)) continue;
            final boolean on = (Integer) v.getTag() == now;
            final GradientDrawable back = new GradientDrawable();
            back.setCornerRadius(6 * dp);
            back.setColor(on ? 0xFFD8203E : 0x1FFFFFFF);
            v.setBackground(back);
            ((TextView) v).setTextColor(on ? Color.WHITE : 0xCCFFFFFF);
        }
    }

    // game_gfrc_mode: "package+XYZ,...": Y generated pictures per real one, Z on
    private boolean generates() {
        final String mode = entry(text("game_gfrc_mode"));
        return mode.length() == 3 && mode.charAt(1) != '0' && mode.charAt(2) != '0';
    }

    private int chosen() {
        final String rate = entry(text(KEY));
        return rate.matches("\\d{2,3}") ? Integer.parseInt(rate) : 0;
    }

    private void save(int rate) {
        final StringBuilder all = new StringBuilder(rate > 0 ? game + "+" + rate : "");
        for (String e : text(KEY).split(","))
            if (e.contains("+") && !e.startsWith(game + "+")) all.append(all.length() > 0 ? "," : "").append(e);
        Settings.Global.putString(settings, KEY, all.toString());
    }

    private String entry(String list) {
        for (String e : list.split(",")) if (e.startsWith(game + "+")) return e.substring(game.length() + 1);
        return "";
    }

    private String text(String key) {
        final String s = Settings.Global.getString(settings, key);
        return s == null ? "" : s;
    }

    private int px(int d) { return Math.round(d * dp); }
}
