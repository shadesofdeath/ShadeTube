package io.github.shadesofdeath.shadetube;

// Whether the sound goes to something personal (wired / USB headphones or a headset, Bluetooth audio) or out loud, for
// src/app/AudioFocus_android.cpp: unplugging pauses playback like on the desktop (Settings: pause on device loss).
// Android's device callback says when outputs come and go; "becoming noisy" comes first, before Android moves the
// sound to the speaker. Process-wide, started once.

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.os.Handler;
import android.os.Looper;

final class AudioRoute {
    private static AudioManager audio;
    private static boolean personal;

    private AudioRoute() {}

    static void start(Context c) {
        if (audio != null) return;
        audio = c.getSystemService(AudioManager.class);
        personal = scan();
        Handler main = new Handler(Looper.getMainLooper());
        audio.registerAudioDeviceCallback(new AudioDeviceCallback() {
            @Override public void onAudioDevicesAdded(AudioDeviceInfo[] added) { changed(scan()); }
            @Override public void onAudioDevicesRemoved(AudioDeviceInfo[] removed) { changed(scan()); }
        }, main);
        c.registerReceiver(new BroadcastReceiver() {
            @Override public void onReceive(Context ctx, Intent i) { changed(false); }
        }, new IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY));
    }

    // Read by the native watcher when it starts.
    static boolean personal() {
        return personal;
    }

    private static void changed(boolean now) {
        if (now == personal) return;
        personal = now;
        MainActivity.nativeAudioRoute(now);
    }

    private static boolean scan() {
        for (AudioDeviceInfo d : audio.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
            switch (d.getType()) {
                case AudioDeviceInfo.TYPE_WIRED_HEADPHONES:
                case AudioDeviceInfo.TYPE_WIRED_HEADSET:
                case AudioDeviceInfo.TYPE_USB_HEADSET:
                case AudioDeviceInfo.TYPE_BLUETOOTH_A2DP:
                case AudioDeviceInfo.TYPE_BLE_HEADSET:
                    return true;
                default:
                    break;
            }
        }
        return false;
    }
}
