package com.xpeng.doubletappower;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

public class DoubleTapPowerEntryActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Intent intent = new Intent("android.settings.action.DOUBLE_TAP_POWER_SETTINGS");
        intent.setPackage("com.android.settings");
        startActivity(intent);
        overrideActivityTransition(OVERRIDE_TRANSITION_OPEN, 0, 0);
        finish();
    }
}
