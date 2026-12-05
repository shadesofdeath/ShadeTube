package io.github.shadesofdeath.shadetube;

// Keeps the app's process in the foreground while music plays (Media.java), with the media notification: Android
// stops background apps otherwise. Paused, it leaves the foreground and keeps the notification.

import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;

public class PlaybackService extends Service {
    private static PlaybackService running;

    static void start(Context c) {
        if (running != null) {
            running.foreground();
            return;
        }
        try {
            c.startForegroundService(new Intent(c, PlaybackService.class));
        } catch (RuntimeException e) {   // not allowed from the background (Android 12+): the next play from the app is
        }
    }

    // Paused: out of the foreground, the notification stays (swipeable).
    static void background(Context c) {
        if (running != null) running.stopForeground(STOP_FOREGROUND_DETACH);
    }

    static void stop(Context c) {
        if (running != null) {
            running.stopForeground(STOP_FOREGROUND_REMOVE);
            running.stopSelf();
        }
    }

    private void foreground() {
        if (Media.current == null) return;
        if (Build.VERSION.SDK_INT >= 29)
            startForeground(Media.NOTIFICATION_ID, Media.current, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK);
        else
            startForeground(Media.NOTIFICATION_ID, Media.current);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        running = this;
        foreground();
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        running = null;
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
