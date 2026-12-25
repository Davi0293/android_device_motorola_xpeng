// SPDX-License-Identifier: Apache-2.0
package com.xpeng.gamefps;

import android.app.job.JobInfo;
import android.app.job.JobParameters;
import android.app.job.JobScheduler;
import android.app.job.JobService;
import android.content.ComponentName;
import android.content.Context;
import android.database.ContentObserver;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Starts when the in-game panel opens (it writes nubia_game_assist_show 1, and 0 when it goes, also to make room for the settings
 * of one of its items) and looks for the window with "Super frame rate". That one gets the tiles (Strip). topfullscreenornot is 0
 * while it is open. Nothing of us runs between two uses of the panel.
 */
public class Watch extends JobService {
    private static final String PANEL = "nubia_game_assist_show", WINDOW = "SuperResolutionSettingWindow";
    private static final Pattern FRAME = Pattern.compile(" frame=\\[(-?\\d+),(-?\\d+)\\]\\[(-?\\d+),(-?\\d+)\\]");

    private final Handler main = new Handler(Looper.getMainLooper());
    private JobParameters job;
    private ContentObserver observer;
    private Strip strip;
    private int[] frame;                            // of the window
    private long lookedAt;
    private int looks;

    static void schedule(Context c) {
        c.getSystemService(JobScheduler.class).schedule(new JobInfo.Builder(1, new ComponentName(c, Watch.class))
                .addTriggerContentUri(new JobInfo.TriggerContentUri(Settings.Global.getUriFor(PANEL), 0))
                .setTriggerContentUpdateDelay(0).setTriggerContentMaxDelay(0).build());
    }

    @Override public boolean onStartJob(JobParameters p) {
        job = p;
        strip = new Strip(this);
        observer = new ContentObserver(main) {
            @Override public void onChange(boolean self, Uri uri) { changed(); }
        };
        for (Uri u : new Uri[] {Settings.Global.getUriFor(PANEL), Settings.Global.getUriFor("game_gfrc_mode"), Settings.System.getUriFor("topfullscreenornot")})
            getContentResolver().registerContentObserver(u, false, observer);
        changed();
        return true;
    }

    @Override public boolean onStopJob(JobParameters p) {
        end(false);
        schedule(this);
        return false;
    }

    private void changed() {
        frame = null;
        looks = 0;
        main.removeCallbacks(look);
        main.post(look);
    }

    // Android tells apps without a window about changes up to ten seconds late, so this looks itself until the tiles are there.
    // The settings are cheap to read; where the window is takes a process of its own
    private final Runnable look = new Runnable() {
        @Override public void run() {
            if (job == null) return;
            if (Settings.Global.getInt(getContentResolver(), PANEL, 0) == 1) {
                frame = null;
                looks = 0;
                strip.hide();
                main.postDelayed(this, 300);
                return;
            }
            final long now = SystemClock.uptimeMillis();
            if (frame == null || now - lookedAt > 2000) {
                frame = window();
                lookedAt = now;
            }
            if (frame != null) {
                looks = 0;
                main.postDelayed(this, strip.show(frame) ? 2000 : 250);
                return;
            }
            strip.hide();
            // The panel went: its item's settings come within half a second, or it was closed
            if (++looks < 6) main.postDelayed(this, 200);
            else end(true);
        }
    };

    /** Where the window is, or null */
    private static int[] window() {
        try {
            final Process p = new ProcessBuilder("dumpsys", "window", WINDOW).redirectErrorStream(true).start();
            int[] frame = null;
            boolean visible = false;
            try (BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream()))) {
                for (String l; (l = r.readLine()) != null; ) {
                    final Matcher m = FRAME.matcher(l);
                    if (frame == null && l.contains("Frames:") && m.find()) {
                        frame = new int[4];
                        for (int i = 0; i < 4; i++) frame[i] = Integer.parseInt(m.group(i + 1));
                    }
                    visible |= l.trim().equals("isVisible=true");
                }
            }
            return visible ? frame : null;
        } catch (Exception e) {
            Log.w("gamefps", "no window list: " + e);
            return null;
        }
    }

    private void end(boolean finished) {
        if (job == null) return;
        main.removeCallbacks(look);
        getContentResolver().unregisterContentObserver(observer);
        strip.hide();
        final JobParameters done = job;
        job = null;
        if (!finished) return;
        schedule(this);                             // the same job again, from the next change on
        jobFinished(done, false);
    }
}
