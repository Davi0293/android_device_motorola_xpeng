// SPDX-License-Identifier: Apache-2.0
package com.xpeng.gamefps;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

public class Boot extends BroadcastReceiver {
    @Override public void onReceive(Context c, Intent i) {
        if (Intent.ACTION_BOOT_COMPLETED.equals(i.getAction())) Watch.schedule(c);
    }
}
