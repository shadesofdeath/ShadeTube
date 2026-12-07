package io.github.shadesofdeath.shadetube;

// The media notification's buttons on Android 10-12 (Media.java; 13+ uses the session's own controls).

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

public class MediaActionReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context c, Intent intent) {
        MainActivity.nativeMediaButton(intent.getIntExtra("button", Media.PAUSE));
    }
}
