package io.github.shadesofdeath.shadetube;

// The Android shell around libshadetube.so (src/app/main_android.cpp): one activity whose SurfaceView shows the app's
// frames, inside the system bars and above the soft keyboard. It forwards the surface, touches, keys, typed text, the
// back gesture and opened links to the native code, and does what only Java can for it: the soft keyboard, the
// clipboard, links, haptics, the bar colors and the Spotify login (a WebView whose cookies are handed back).
// The native side calls the public methods below from its own thread; anything touching views hops to the UI thread.

import android.app.Activity;
import android.app.PendingIntent;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInstaller;
import android.content.res.Configuration;
import android.graphics.Color;
import android.hardware.display.DisplayManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.view.Display;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.webkit.CookieManager;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.URL;
import java.util.Locale;
import java.util.regex.Pattern;

public class MainActivity extends Activity implements SurfaceHolder.Callback {
    static {
        System.loadLibrary("shadetube");
    }

    // ---- into the native code (main_android.cpp, LoginWindow_android.cpp)
    native void nativeStart(String filesDir, String cacheDir, String musicDir, String locale, float density);
    native void nativeSurface(Object surface, int width, int height);
    native void nativeSurfaceDestroyed();
    native void nativeForeground(boolean on);
    native void nativeRefreshRate(float hz);   // the display's refresh rate: frames are paced on it
    native void nativeTouch(int action, float x, float y);
    native void nativeKey(int keyCode, int unicodeChar, int meta, boolean down);
    native void nativeCommitText(String text);
    native void nativeDeleteBefore(int before);
    native void nativeBack();
    native void nativeOpenLink(String link);
    static native void nativeLoginResult(String cookieHeader);
    static native void nativeMediaButton(int button);   // Smtc_android.cpp (Media.java's session and notification)
    static native void nativeMediaSeek(long positionMs);
    static native void nativeAudioRoute(boolean personal);   // AudioFocus_android.cpp (AudioRoute.java)

    private final Handler ui = new Handler(Looper.getMainLooper());
    private FrameLayout root;
    private AppView view;
    private View login;   // the login overlay while it is open
    private int barColor = Color.BLACK;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        Window w = getWindow();
        if (Build.VERSION.SDK_INT >= 30) {
            w.setDecorFitsSystemWindows(false);
        } else {
            w.getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
        }
        w.setStatusBarColor(Color.TRANSPARENT);
        w.setNavigationBarColor(Color.TRANSPARENT);

        root = new FrameLayout(this);
        root.setBackgroundColor(barColor);
        view = new AppView(this);
        root.addView(view, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        // The surface stays clear of the status bar, the navigation bar, a display cutout and the soft keyboard.
        root.setOnApplyWindowInsetsListener((v, insets) -> {
            int l, t, r, b;
            if (Build.VERSION.SDK_INT >= 30) {
                android.graphics.Insets bars = insets.getInsets(WindowInsets.Type.systemBars()
                        | WindowInsets.Type.displayCutout());
                android.graphics.Insets ime = insets.getInsets(WindowInsets.Type.ime());
                l = bars.left;
                t = bars.top;
                r = bars.right;
                b = Math.max(bars.bottom, ime.bottom);
            } else {
                l = insets.getSystemWindowInsetLeft();
                t = insets.getSystemWindowInsetTop();
                r = insets.getSystemWindowInsetRight();
                b = insets.getSystemWindowInsetBottom();
            }
            v.setPadding(l, t, r, b);
            return insets;
        });
        setContentView(root);

        File music = getExternalFilesDir(Environment.DIRECTORY_MUSIC);
        Locale loc = getResources().getConfiguration().getLocales().get(0);
        String locale = loc.getLanguage() + (loc.getCountry().isEmpty() ? "" : "_" + loc.getCountry());
        AudioRoute.start(getApplicationContext());   // before the app: its watcher reads the route when it starts
        nativeStart(getFilesDir().getAbsolutePath(), getCacheDir().getAbsolutePath(),
                music != null ? music.getAbsolutePath() : "", locale, getResources().getDisplayMetrics().density);
        // The refresh rate, now and whenever it changes (60 <-> 90 / 120 Hz on many phones): frames are paced on it.
        reportRefreshRate();
        getSystemService(DisplayManager.class).registerDisplayListener(new DisplayManager.DisplayListener() {
            @Override public void onDisplayAdded(int id) {}
            @Override public void onDisplayRemoved(int id) {}
            @Override public void onDisplayChanged(int id) {
                if (id == Display.DEFAULT_DISPLAY) reportRefreshRate();
            }
        }, ui);
        handleIntent(getIntent());
    }

    private void reportRefreshRate() {
        nativeRefreshRate(getWindowManager().getDefaultDisplay().getRefreshRate());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleIntent(intent);
    }

    // A link to open: a VIEW intent's URI, or the text of a share (the first URL in it).
    // Validates the link before passing to native code: only shadetube:// or known Spotify/YouTube domains.
    private void handleIntent(Intent intent) {
        if (intent == null) return;
        String link = null;
        if (Intent.ACTION_VIEW.equals(intent.getAction()) && intent.getData() != null) {
            link = intent.getData().toString();
        } else if (Intent.ACTION_SEND.equals(intent.getAction())) {
            String text = intent.getStringExtra(Intent.EXTRA_TEXT);
            if (text != null) {
                for (String word : text.split("\\s+")) {
                    if (word.startsWith("http://") || word.startsWith("https://")) {
                        link = word;
                        break;
                    }
                }
            }
        }
        if (link != null && isAllowedLink(link)) {
            nativeOpenLink(link);
        }
    }

    // Validates that the link is a supported scheme/domain before passing to native code.
    // Allowed: shadetube:// (invites, remote), https://open.spotify.com, https://spotify.link,
    // https://youtu.be, https://youtube.com, https://m.youtube.com, https://music.youtube.com
    private boolean isAllowedLink(String link) {
        try {
            URL url = new URL(link);
            String scheme = url.getProtocol().toLowerCase();
            if ("shadetube".equals(scheme)) return true;
            if (!"https".equals(scheme)) return false; // reject http:// and other schemes
            String host = url.getHost().toLowerCase();
            if (host.startsWith("www.")) host = host.substring(4);
            return ALLOWED_HOSTS.matcher(host).matches();
        } catch (Exception e) {
            return false; // malformed URL
        }
    }

    private static final Pattern ALLOWED_HOSTS = Pattern.compile(
        "^(open\\.spotify\\.com|spotify\\.link|youtu\\.be|youtube\\.com|m\\.youtube\\.com|music\\.youtube\\.com)$"
    );

    @Override
    protected void onResume() {
        super.onResume();
        nativeForeground(true);
    }

    @Override
    protected void onPause() {
        nativeForeground(false);
        super.onPause();
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {
        if (login != null) {
            WebView web = login.findViewWithTag("web");
            if (web != null && web.canGoBack()) web.goBack();
            else endLogin(null);
            return;
        }
        nativeBack();
    }

    @Override
    public void onConfigurationChanged(Configuration c) {
        super.onConfigurationChanged(c);
        root.requestApplyInsets();
    }

    // ---- SurfaceHolder.Callback

    @Override
    public void surfaceCreated(SurfaceHolder h) {}

    @Override
    public void surfaceChanged(SurfaceHolder h, int format, int width, int height) {
        nativeSurface(h.getSurface(), width, height);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder h) {
        nativeSurfaceDestroyed();
    }

    // ---- called by the native code (any thread)

    private volatile boolean keyboardWanted;

    // Back from another window (a permission prompt...), Android brings back the keyboard it had: the app's own
    // state wins.
    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) showKeyboard(keyboardWanted);
    }

    public void showKeyboard(boolean show) {
        keyboardWanted = show;
        ui.post(() -> {
            InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
            if (show) {
                view.requestFocus();
                imm.restartInput(view);
                imm.showSoftInput(view, 0);
            } else {
                imm.hideSoftInputFromWindow(view.getWindowToken(), 0);
            }
        });
    }

    public void setClipboard(String text) {
        ui.post(() -> {
            ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
            cm.setPrimaryClip(ClipData.newPlainText("ShadeTube", text));
        });
    }

    public String getClipboard() {
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        ClipData clip = cm.getPrimaryClip();
        if (clip == null || clip.getItemCount() == 0) return "";
        CharSequence t = clip.getItemAt(0).coerceToText(this);
        return t != null ? t.toString() : "";
    }

    public void openUrl(String url) {
        ui.post(() -> {
            try {
                startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url)).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            } catch (Exception e) {
                android.util.Log.w("ShadeTube", "no app opens " + url);
            }
        });
    }

    // ---- the in-app update (app/Updater.cpp): the release APK into a package-installer session. The system asks the
    // user ("Update this app?"; the first time it asks to allow installs from ShadeTube), checks the signature against
    // the installed app's and replaces the app. Its answers go to InstallReceiver (not exported). Called on a native
    // worker thread; returns "" or the error.

    public String installApk(String path) {
        PackageInstaller installer = getPackageManager().getPackageInstaller();
        int id = -1;
        try {
            PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
            params.setAppPackageName(getPackageName());
            File apk = new File(path);
            params.setSize(apk.length());
            id = installer.createSession(params);
            try (PackageInstaller.Session session = installer.openSession(id)) {
                try (InputStream in = new FileInputStream(apk); OutputStream out = session.openWrite("base.apk", 0, apk.length())) {
                    byte[] buffer = new byte[1 << 16];
                    for (int n; (n = in.read(buffer)) > 0;) out.write(buffer, 0, n);
                    session.fsync(out);
                }
                // Explicit (the receiver by class); mutable, so the installer can add its status (Android 12+).
                Intent status = new Intent(this, InstallReceiver.class);
                int flags = PendingIntent.FLAG_UPDATE_CURRENT | (Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0);
                session.commit(PendingIntent.getBroadcast(this, id, status, flags).getIntentSender());
            }
            return "";
        } catch (Exception e) {
            if (id >= 0) installer.abandonSession(id);
            android.util.Log.w("ShadeTube", "update install", e);
            return e.getMessage() != null ? e.getMessage() : e.toString();
        }
    }


    public void haptic() {
        ui.post(() -> view.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS));
    }

    // src/recognize/Capture_android.cpp: song recognition listens through the microphone.
    public boolean hasMicPermission() {
        return checkSelfPermission(android.Manifest.permission.RECORD_AUDIO) == android.content.pm.PackageManager.PERMISSION_GRANTED;
    }

    public void requestMicPermission() {
        runOnUiThread(() -> requestPermissions(new String[] {android.Manifest.permission.RECORD_AUDIO}, 2));
    }

    // A phone (the compact layout from the start): its narrow side under 600 dp.
    public boolean isPhone() {
        return getResources().getConfiguration().smallestScreenWidthDp < 600;
    }

    public boolean isNightMode() {
        return (getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK)
                == Configuration.UI_MODE_NIGHT_YES;
    }

    // The theme's base color around the surface (behind the system bars), and the bars' icons dark on a light theme.
    @SuppressWarnings("deprecation")
    public void setBarColor(int argb, boolean light) {
        ui.post(() -> {
            barColor = argb;
            root.setBackgroundColor(argb);
            if (Build.VERSION.SDK_INT >= 30) {
                WindowInsetsController c = getWindow().getInsetsController();
                if (c != null) {
                    int mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                            | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                    c.setSystemBarsAppearance(light ? mask : 0, mask);
                }
            } else {
                View d = getWindow().getDecorView();
                int f = d.getSystemUiVisibility();
                int lightFlags = View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
                d.setSystemUiVisibility(light ? f | lightFlags : f & ~lightFlags);
            }
        });
    }

    // Full screen (the visualizer, karaoke): the system bars hide until swiped in.
    @SuppressWarnings("deprecation")
    public void setImmersive(boolean on) {
        ui.post(() -> {
            if (Build.VERSION.SDK_INT >= 30) {
                WindowInsetsController c = getWindow().getInsetsController();
                if (c == null) return;
                if (on) {
                    c.hide(WindowInsets.Type.systemBars());
                    c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                } else {
                    c.show(WindowInsets.Type.systemBars());
                }
            }
        });
    }

    public void moveToBack() {
        ui.post(() -> moveTaskToBack(true));
    }

    // The media session (Smtc_android.cpp -> Media.java).
    public void mediaUpdate(String title, String artist, String album, String coverUrl, boolean playing, long positionMs,
                            long durationMs, boolean canPrev, boolean canNext) {
        final Context app = getApplicationContext();
        ui.post(() -> Media.update(app, title, artist, album, coverUrl, playing, positionMs, durationMs, canPrev, canNext));
    }

    public void mediaClear() {
        final Context app = getApplicationContext();
        ui.post(() -> Media.clear(app));
    }

    public void finishAndExit() {
        ui.post(this::finishAndRemoveTask);
    }

    // ---- the login (LoginWindow_android.cpp)

    private String loginCookieUrl;
    private String[] loginRequired;

    public void startLogin(String title, String startUrl, String cookieUrl, String[] required) {
        ui.post(() -> {
            if (login != null) endLogin(null);
            loginCookieUrl = cookieUrl;
            loginRequired = required;
            CookieManager cookies = CookieManager.getInstance();
            cookies.removeAllCookies(null);   // a new sign-in, whoever signed in before

            LinearLayout panel = new LinearLayout(this);
            panel.setOrientation(LinearLayout.VERTICAL);
            panel.setBackgroundColor(barColor);
            LinearLayout bar = new LinearLayout(this);
            bar.setGravity(Gravity.CENTER_VERTICAL);
            int pad = (int) (12 * getResources().getDisplayMetrics().density);
            bar.setPadding(pad, pad / 2, pad / 2, pad / 2);
            TextView label = new TextView(this);
            label.setText(title);
            label.setTextSize(18);
            label.setTextColor(isLight(barColor) ? Color.BLACK : Color.WHITE);
            bar.addView(label, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
            Button close = new Button(this);
            close.setText("✕");
            close.setOnClickListener(b -> endLogin(null));
            bar.addView(close);
            panel.addView(bar);

            WebView web = new WebView(this);
            web.setTag("web");
            web.getSettings().setJavaScriptEnabled(true);
            web.getSettings().setDomStorageEnabled(true);
            web.setWebViewClient(new WebViewClient() {
                @Override
                public void onPageFinished(WebView v, String url) {
                    checkLogin();
                }
            });
            panel.addView(web, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
            login = panel;
            root.addView(panel, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT));
            web.loadUrl(startUrl);
            pollLogin();
        });
    }

    private void pollLogin() {
        ui.postDelayed(() -> {
            if (login == null) return;
            checkLogin();
            pollLogin();
        }, 1000);
    }

    private void checkLogin() {
        if (login == null) return;
        String header = CookieManager.getInstance().getCookie(loginCookieUrl);
        if (header == null) return;
        for (String name : loginRequired) {
            boolean found = false;
            for (String part : header.split(";")) {
                String p = part.trim();
                int eq = p.indexOf('=');
                if (eq > 0 && p.substring(0, eq).equals(name) && eq + 1 < p.length()) found = true;
            }
            if (!found) return;
        }
        endLogin(header);
    }

    private void endLogin(String header) {
        if (login == null) return;
        View panel = login;
        login = null;
        root.removeView(panel);
        WebView web = panel.findViewWithTag("web");
        if (web != null) web.destroy();
        nativeLoginResult(header);
    }

    private static boolean isLight(int argb) {
        return (Color.red(argb) * 299 + Color.green(argb) * 587 + Color.blue(argb) * 114) / 1000 > 140;
    }

    // ---- the app's surface: touches, keys and the input method

    final class AppView extends SurfaceView {
        private int composing;   // characters of the input method's composing text already typed

        AppView(Context c) {
            super(c);
            getHolder().addCallback(MainActivity.this);
            setFocusable(true);
            setFocusableInTouchMode(true);
        }

        @Override
        public boolean onTouchEvent(MotionEvent e) {
            int action = e.getActionMasked();
            // The first finger only (a second one is ignored); ACTION_POINTER_UP of the first is its release.
            if (action == MotionEvent.ACTION_POINTER_DOWN) return true;
            if (action == MotionEvent.ACTION_POINTER_UP) {
                if (e.getActionIndex() != 0) return true;
                action = MotionEvent.ACTION_UP;
            }
            if (action > MotionEvent.ACTION_CANCEL) return true;
            if (action == MotionEvent.ACTION_MOVE) {
                for (int i = 0; i < e.getHistorySize(); ++i)
                    nativeTouch(action, e.getHistoricalX(0, i), e.getHistoricalY(0, i));
            }
            nativeTouch(action, e.getX(0), e.getY(0));
            return true;
        }

        private boolean forward(int keyCode, KeyEvent e, boolean down) {
            switch (keyCode) {
            case KeyEvent.KEYCODE_BACK:
            case KeyEvent.KEYCODE_VOLUME_UP:
            case KeyEvent.KEYCODE_VOLUME_DOWN:
            case KeyEvent.KEYCODE_VOLUME_MUTE:
            case KeyEvent.KEYCODE_HOME:
                return false;   // the system's
            default:
                nativeKey(keyCode, e.getUnicodeChar(e.getMetaState()), e.getMetaState(), down);
                return true;
            }
        }

        @Override
        public boolean onKeyDown(int keyCode, KeyEvent e) {
            return forward(keyCode, e, true) || super.onKeyDown(keyCode, e);
        }

        @Override
        public boolean onKeyUp(int keyCode, KeyEvent e) {
            return forward(keyCode, e, false) || super.onKeyUp(keyCode, e);
        }

        @Override
        public boolean onCheckIsTextEditor() {
            return true;
        }

        // The app keeps the text: the input method's composing text is typed as it changes (replaced each time),
        // committed text is typed, its backspace deletes before the caret.
        @Override
        public InputConnection onCreateInputConnection(EditorInfo info) {
            info.inputType = InputType.TYPE_CLASS_TEXT;
            info.imeOptions = EditorInfo.IME_ACTION_DONE | EditorInfo.IME_FLAG_NO_EXTRACT_UI
                    | EditorInfo.IME_FLAG_NO_FULLSCREEN;
            composing = 0;
            return new BaseInputConnection(this, false) {
                private void replaceComposing(CharSequence text) {
                    if (composing > 0) nativeDeleteBefore(composing);
                    if (text.length() > 0) nativeCommitText(text.toString());
                }

                @Override
                public boolean commitText(CharSequence text, int newCursorPosition) {
                    replaceComposing(text);
                    composing = 0;
                    return true;
                }

                @Override
                public boolean setComposingText(CharSequence text, int newCursorPosition) {
                    replaceComposing(text);
                    composing = text.length();
                    return true;
                }

                @Override
                public boolean finishComposingText() {
                    composing = 0;
                    return true;
                }

                @Override
                public boolean deleteSurroundingText(int before, int after) {
                    if (composing > 0) {
                        int n = Math.min(before, composing);
                        composing -= n;
                    }
                    if (before > 0) nativeDeleteBefore(before);
                    return true;
                }

                @Override
                public boolean sendKeyEvent(KeyEvent e) {
                    boolean down = e.getAction() == KeyEvent.ACTION_DOWN;
                    if (e.getAction() == KeyEvent.ACTION_DOWN || e.getAction() == KeyEvent.ACTION_UP)
                        nativeKey(e.getKeyCode(), e.getUnicodeChar(e.getMetaState()), e.getMetaState(), down);
                    return true;
                }

                @Override
                public boolean performEditorAction(int actionCode) {
                    nativeKey(KeyEvent.KEYCODE_ENTER, 0, 0, true);
                    nativeKey(KeyEvent.KEYCODE_ENTER, 0, 0, false);
                    return true;
                }
            };
        }
    }
}
