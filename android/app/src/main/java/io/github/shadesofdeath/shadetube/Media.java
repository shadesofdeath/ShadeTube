package io.github.shadesofdeath.shadetube;

// The app's media session (src/app/Smtc_android.cpp): the media notification, the lock screen, headset / Bluetooth
// buttons and Android's media controls. Process-wide (static): the music outlives the activity. While something plays,
// PlaybackService stays in the foreground with the notification so Android lets the app play on in the background.
// Audio focus too: playing takes it (other players pause), a call pauses until it ends, another player starting stops
// this one. Every method runs on the main thread.

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.drawable.Icon;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.media.MediaMetadata;
import android.media.session.MediaSession;
import android.media.session.PlaybackState;
import android.os.Handler;
import android.os.Looper;

import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.InetAddress;
import java.net.URL;
import java.util.regex.Pattern;

final class Media {
    static final int NOTIFICATION_ID = 1;
    static final String CHANNEL = "playback";
    // MainActivity.nativeMediaButton's buttons (Smtc::Button's order).
    static final int PLAY = 0, PAUSE = 1, NEXT = 2, PREVIOUS = 3, STOP = 4;

    private static final Handler main = new Handler(Looper.getMainLooper());
    private static MediaSession session;
    private static String metaKey = "", coverUrl = "";
    private static Bitmap cover;
    private static String title = "", artist = "";
    private static boolean playing, canPrev, canNext;
    static Notification current;   // the notification PlaybackService shows

    // Audio focus: Android's turn-taking between players, calls and voice prompts.
    private static AudioManager audio;
    private static AudioFocusRequest focusRequest;
    private static boolean hasFocus;
    private static boolean resumeOnGain;   // paused for a call / a voice prompt: plays again when it is over

    private Media() {}

    static void update(Context c, String t, String a, String album, String url, boolean play, long pos, long dur,
                       boolean prev, boolean next) {
        ensure(c);
        if (play && !playing) resumeOnGain = false;   // playing again (the user, or the resume itself)
        if (play && !hasFocus && !requestFocus()) {
            MainActivity.nativeMediaButton(PAUSE);   // a call is going on: no music over it
            play = false;
        }
        title = t;
        artist = a;
        playing = play;
        canPrev = prev;
        canNext = next;
        final String key = t + '\u001f' + a + '\u001f' + album + '\u001f' + dur;
        if (!key.equals(metaKey)) {
            metaKey = key;
            if (!url.equals(coverUrl)) {
                coverUrl = url;
                cover = null;
                if (!url.isEmpty()) loadCover(c, url);
            }
            setMetadata(album, dur);
        }
        long actions = PlaybackState.ACTION_PLAY | PlaybackState.ACTION_PAUSE | PlaybackState.ACTION_PLAY_PAUSE
                | PlaybackState.ACTION_SEEK_TO | PlaybackState.ACTION_STOP;
        if (prev) actions |= PlaybackState.ACTION_SKIP_TO_PREVIOUS;
        if (next) actions |= PlaybackState.ACTION_SKIP_TO_NEXT;
        session.setPlaybackState(new PlaybackState.Builder()
                .setActions(actions)
                .setState(play ? PlaybackState.STATE_PLAYING : PlaybackState.STATE_PAUSED, pos, play ? 1f : 0f)
                .build());
        session.setActive(true);
        notify(c);
    }

    static void clear(Context c) {
        metaKey = "";
        playing = false;
        resumeOnGain = false;
        if (hasFocus) audio.abandonAudioFocusRequest(focusRequest);
        hasFocus = false;
        if (session != null) session.setActive(false);
        PlaybackService.stop(c);
        c.getSystemService(NotificationManager.class).cancel(NOTIFICATION_ID);
    }

    private static boolean requestFocus() {
        hasFocus = audio.requestAudioFocus(focusRequest) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
        return hasFocus;
    }

    private static void focusChanged(int change) {
        switch (change) {
            case AudioManager.AUDIOFOCUS_GAIN:
                hasFocus = true;
                if (resumeOnGain && !playing) MainActivity.nativeMediaButton(PLAY);
                resumeOnGain = false;
                break;
            case AudioManager.AUDIOFOCUS_LOSS:   // another player took over: stay paused
                hasFocus = false;
                resumeOnGain = false;
                if (playing) MainActivity.nativeMediaButton(PAUSE);
                break;
            case AudioManager.AUDIOFOCUS_LOSS_TRANSIENT:   // a call, a voice prompt: pause until it is over
                resumeOnGain = playing;
                if (playing) MainActivity.nativeMediaButton(PAUSE);
                break;
            default:   // LOSS_TRANSIENT_CAN_DUCK: Android lowers the volume itself (setWillPauseWhenDucked(false))
                break;
        }
    }

    private static void ensure(Context c) {
        if (session != null) return;
        audio = c.getSystemService(AudioManager.class);
        focusRequest = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build())
                .setWillPauseWhenDucked(false)
                .setOnAudioFocusChangeListener(Media::focusChanged, main)
                .build();
        NotificationChannel ch = new NotificationChannel(CHANNEL, "Playback", NotificationManager.IMPORTANCE_LOW);
        ch.setShowBadge(false);
        c.getSystemService(NotificationManager.class).createNotificationChannel(ch);
        session = new MediaSession(c, "ShadeTube");
        session.setCallback(new MediaSession.Callback() {
            @Override public void onPlay() { MainActivity.nativeMediaButton(PLAY); }
            @Override public void onPause() { MainActivity.nativeMediaButton(PAUSE); }
            @Override public void onSkipToNext() { MainActivity.nativeMediaButton(NEXT); }
            @Override public void onSkipToPrevious() { MainActivity.nativeMediaButton(PREVIOUS); }
            @Override public void onStop() { MainActivity.nativeMediaButton(STOP); }
            @Override public void onSeekTo(long pos) { MainActivity.nativeMediaSeek(pos); }
        });
        // A tap on the notification brings the app back.
        Intent open = new Intent(c, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
        session.setSessionActivity(PendingIntent.getActivity(c, 0, open, PendingIntent.FLAG_IMMUTABLE));
    }

    private static void setMetadata(String album, long dur) {
        MediaMetadata.Builder b = new MediaMetadata.Builder()
                .putString(MediaMetadata.METADATA_KEY_TITLE, title)
                .putString(MediaMetadata.METADATA_KEY_ARTIST, artist)
                .putString(MediaMetadata.METADATA_KEY_ALBUM, album)
                .putLong(MediaMetadata.METADATA_KEY_DURATION, dur);
        if (cover != null) b.putBitmap(MediaMetadata.METADATA_KEY_ALBUM_ART, cover);
        session.setMetadata(b.build());
    }

    // ponytail: one cover download per track change, no cache; the native image cache could hand over its bitmap.
    private static void loadCover(Context c, String url) {
        // SSRF protection: reject non-HTTPS URLs and local/private addresses
        if (!isAllowedCoverUrl(url)) {
            android.util.Log.w("ShadeTube", "loadCover: rejected URL (SSRF protection): " + url);
            return;
        }
        new Thread(() -> {
            Bitmap bmp = null;
            try {
                HttpURLConnection conn = (HttpURLConnection) new URL(url).openConnection();
                conn.setConnectTimeout(10000);
                conn.setReadTimeout(10000);
                // Do not follow redirects to prevent SSRF via redirect
                conn.setInstanceFollowRedirects(false);
                try (InputStream in = conn.getInputStream()) {
                    bmp = BitmapFactory.decodeStream(in);
                }
            } catch (Exception ignored) {
            }
            final Bitmap got = bmp;
            main.post(() -> {
                if (got == null || !url.equals(coverUrl) || session == null) return;
                cover = got;
                MediaMetadata m = session.getController().getMetadata();
                MediaMetadata.Builder b = m != null ? new MediaMetadata.Builder(m) : new MediaMetadata.Builder();
                session.setMetadata(b.putBitmap(MediaMetadata.METADATA_KEY_ALBUM_ART, got).build());
                notify(c);
            });
        }, "cover").start();
    }

    // Validates cover art URL: must be HTTPS, not point to local/private addresses
    private static boolean isAllowedCoverUrl(String url) {
        try {
            URL u = new URL(url);
            if (!"https".equalsIgnoreCase(u.getProtocol())) return false; // reject http://
            String host = u.getHost();
            if (host == null || host.isEmpty()) return false;
            // Resolve host to IP and check for private/local addresses
            InetAddress addr = InetAddress.getByName(host);
            byte[] ip = addr.getAddress();
            if (ip == null) return false;
            // Check for IPv4 private ranges (10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16, 127.0.0.0/8, 169.254.0.0/16)
            // and IPv6 loopback (::1) and link-local (fe80::/10)
            if (ip.length == 4) { // IPv4
                int b0 = ip[0] & 0xFF;
                int b1 = ip[1] & 0xFF;
                if (b0 == 10) return false;                            // 10.0.0.0/8
                if (b0 == 172 && b1 >= 16 && b1 <= 31) return false;   // 172.16.0.0/12
                if (b0 == 192 && b1 == 168) return false;              // 192.168.0.0/16
                if (b0 == 127) return false;                           // 127.0.0.0/8
                if (b0 == 169 && b1 == 254) return false;              // 169.254.0.0/16
                if (b0 == 0) return false;                             // 0.0.0.0/8
            } else if (ip.length == 16) { // IPv6
                // Loopback ::1
                boolean isLoopback = true;
                for (int i = 0; i < 15; i++) if (ip[i] != 0) { isLoopback = false; break; }
                if (isLoopback && ip[15] == 1) return false;
                // Link-local fe80::/10
                if ((ip[0] & 0xFF) == 0xFE && (ip[1] & 0xC0) == 0x80) return false;
                // Unique local fc00::/7
                if ((ip[0] & 0xFE) == 0xFC) return false;
            }
            return true;
        } catch (Exception e) {
            return false; // malformed URL or resolution failed
        }
    }

    private static Notification.Action action(Context c, int icon, String name, int button) {
        Intent i = new Intent(c, MediaActionReceiver.class).putExtra("button", button);
        PendingIntent pi = PendingIntent.getBroadcast(c, button, i, PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        return new Notification.Action.Builder(Icon.createWithResource(c, icon), name, pi).build();
    }

    @SuppressWarnings("deprecation")
    private static void notify(Context c) {
        Notification.Builder b = new Notification.Builder(c, CHANNEL)
                .setSmallIcon(android.R.drawable.ic_media_play)
                .setContentTitle(title)
                .setContentText(artist)
                .setLargeIcon(cover)
                .setContentIntent(session.getController().getSessionActivity())
                .setOngoing(playing)
                .setVisibility(Notification.VISIBILITY_PUBLIC)
                .setShowWhen(false);
        // Android 10-12 show these; 13+ builds its controls from the session's actions.
        b.addAction(action(c, android.R.drawable.ic_media_previous, "Previous", PREVIOUS));
        b.addAction(playing ? action(c, android.R.drawable.ic_media_pause, "Pause", PAUSE)
                            : action(c, android.R.drawable.ic_media_play, "Play", PLAY));
        b.addAction(action(c, android.R.drawable.ic_media_next, "Next", NEXT));
        b.setStyle(new Notification.MediaStyle().setMediaSession(session.getSessionToken()).setShowActionsInCompactView(0, 1, 2));
        current = b.build();
        if (playing) PlaybackService.start(c);
        else PlaybackService.background(c);
        c.getSystemService(NotificationManager.class).notify(NOTIFICATION_ID, current);
    }
}
