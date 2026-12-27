package com.pocketnt.app;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.InsetDrawable;
import android.media.AudioManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.LocaleList;
import android.os.Looper;
import android.os.SystemClock;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.RoundedCorner;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.KeyEvent;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;
import android.window.OnBackInvokedDispatcher;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;

/** What the desktop and the windows of single programs have in common: the panel, its bar and the keys. */
abstract class PanelActivity extends Activity implements Link.Listener {
    protected Session session;
    protected PanelView panel;
    protected LinearLayout bar;
    private MouseDock mouseDock;
    private boolean keyboardShown;
    protected final Handler main = new Handler(Looper.getMainLooper());
    private boolean shown;
    private static boolean keepsCrashes;
    private LocaleList language;
    private View handle;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        session = Session.get(this);
        language = getResources().getConfiguration().getLocales();
        if (!keepsCrashes) Report.keepCrashes(getApplicationContext());
        keepsCrashes = true;
        setVolumeControlStream(AudioManager.STREAM_MUSIC);
        if (Build.VERSION.SDK_INT >= 33) {
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    OnBackInvokedDispatcher.PRIORITY_DEFAULT, this::onBackPressed);
        }
    }

    /**
     * Another language does not make a new activity, as it would by itself: without the old one Windows would be turned
     * off, or its program started once more.
     */
    @Override
    public void onConfigurationChanged(Configuration c) {
        super.onConfigurationChanged(c);
        if (c.getLocales().equals(language)) return;
        language = c.getLocales();
        onLanguage();
        Language.changed(this, session);
    }

    /** The texts that stay on the screen are to be in another language. */
    protected void onLanguage() {
        if (panel == null) return;
        handle.setContentDescription(getString(R.string.bar_handle));
        bar.setVisibility(View.GONE);
        bar.removeAllViews();
        fillBar();
    }

    /** What the bar has, in the language of now. */
    protected abstract void fillBar();

    boolean isShown() {
        return shown;
    }

    @Override
    protected void onStart() {
        super.onStart();
        shown = true;
        if (panel != null) {
            panel.setSmoothWhenZoomed(savedSmoothZoom());
            panel.post(this::onSize);
        }
    }

    @Override
    protected void onStop() {
        super.onStop();
        shown = false;
        onSize();
    }

    /** The panel has another size, or is seen again or no more. */
    protected abstract void onSize();

    /** Where this activity's input goes, null while there is nothing. */
    protected abstract Link link();

    /** The clipboard may only be read while the window has the focus. */
    @Override
    public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (panel == null) return;
        if (!focused) {
            panel.releaseKeys();
            return;
        }
        session.nowAt(this);
        session.sendClipboard();
        if (link() != null) link().focus();
    }

    /** What is typed on a keyboard is for Windows, also when a button had the focus or nothing had. */
    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        if (panel != null && panel.isShown() && !panel.hasFocus() && bar.getVisibility() != View.VISIBLE && PanelView.fromKeyboard(e))
            panel.requestFocus();
        return super.dispatchKeyEvent(e);
    }

    /** Win, Alt+Tab and the like come to Windows, where Android can leave them to an app (from 17 on). */
    private void captureKeys() {
        if (Build.VERSION.SDK_INT < 37) return;
        WindowManager.LayoutParams at = getWindow().getAttributes();
        at.setKeyboardCaptureEnabled(true);
        getWindow().setAttributes(at);
    }

    protected static final String PREF_DISPLAY_SCALE = "display_scale_percent";
    protected static final String PREF_SMOOTH_ZOOM = "display_smooth_zoom";
    protected static final int MIN_SCALE_PERCENT = 100;
    protected static final int MAX_SCALE_PERCENT = 350;
    private static volatile boolean sessionCustomScale;

    protected boolean sessionUsedCustomScale() {
        return sessionCustomScale;
    }

    /** Saved display scale percent (0 = Auto, or 100..350). */
    protected int savedDisplayScale() {
        int pct = getSharedPreferences("app", MODE_PRIVATE).getInt(PREF_DISPLAY_SCALE, 0);
        if (pct <= 0) return 0;
        return Math.max(MIN_SCALE_PERCENT, Math.min(MAX_SCALE_PERCENT, pct));
    }

    /** Whether zoomed/scaled frames use bilinear filtering (1:1 frames always stay crisp). */
    protected boolean savedSmoothZoom() {
        return getSharedPreferences("app", MODE_PRIVATE).getBoolean(PREF_SMOOTH_ZOOM, true);
    }

    /** How large Windows shows things: on a phone's screen about twice as large as on a monitor, so that they can be touched. */
    private float scale() {
        if ((getResources().getConfiguration().uiMode & Configuration.UI_MODE_TYPE_MASK) == Configuration.UI_MODE_TYPE_DESK) return 1;
        return Math.max(1, getResources().getDisplayMetrics().density / 1.4f);
    }

    /** Automatic DPI for this screen when no custom display scale is chosen. */
    protected int autoDpi() {
        if (Gpu.unfit()) return 96;  // the CPU draws everything: fewer pixels matter more than sharp ones
        return Math.min(480, 24 * (int) (4 * scale() + 0.25f));
    }

    /** The DPI that will be used for the next (or new) Windows session. */
    protected int configuredDpi() {
        int pct = savedDisplayScale();
        if (pct > 0) return Math.max(96, Math.min(480, Math.round(96f * pct / 100f)));
        return autoDpi();
    }

    /** The DPI for Windows, in the steps it has itself, so that a pixel of its is one of the screen: text is sharp then. */
    protected int desktopDpi() {
        int running = session.dpi();
        if (running > 0) return running;
        Gpu.decide(this);
        sessionCustomScale = savedDisplayScale() > 0;
        return configuredDpi();
    }

    /** Windows' pixels for the panel. */
    protected int[] desktopSize() {
        int w = panel.getWidth(), h = panel.getHeight();
        if (w <= 0 || h <= 0) return new int[] {0, 0};
        boolean custom = session.running() ? sessionCustomScale : savedDisplayScale() > 0;
        if (custom) return new int[] {Math.max(320, w), Math.max(320, h)};
        float each = Math.max(1, scale() * 96 / desktopDpi());
        if (each < 1.2f) each = 1;  // things are a little larger or smaller, but sharp
        return new int[] {Math.max(320, Math.round(w / each)), Math.max(320, Math.round(h / each))};
    }

    /**
     * How far from the sides things have to stay, in Windows' pixels, so that the round corners of the screen do not
     * cut the clock, Start or a window's buttons. 0 on a screen, or in a part of it, that has none.
     */
    protected int edge() {
        WindowInsets in = panel.getRootWindowInsets();
        int[] size = desktopSize();
        if (in == null || size[0] <= 0) return 0;
        double r = 0, scale = panel.getWidth() / (double) size[0];
        for (int at : new int[] {RoundedCorner.POSITION_TOP_LEFT, RoundedCorner.POSITION_TOP_RIGHT,
                RoundedCorner.POSITION_BOTTOM_LEFT, RoundedCorner.POSITION_BOTTOM_RIGHT}) {
            RoundedCorner c = in.getRoundedCorner(at);
            if (c != null) r = Math.max(r, c.getRadius() / scale);
        }
        // The lowest line of the clock is 8 pixels above the edge, and the taskbar leaves 12 beside it anyway, at 96 DPI.
        double unit = desktopDpi() / 96.0, up = Math.max(0, r - 8 * unit);
        return (int) Math.max(0, Math.ceil(r - Math.sqrt(r * r - up * up) - 12 * unit));
    }

    // ---- The panel ----

    protected void showPanel() {
        captureKeys();
        FrameLayout frame = new FrameLayout(this);
        frame.setLayoutDirection(View.LAYOUT_DIRECTION_LTR);  // the bar is at the left edge in every language
        frame.setBackgroundColor(Color.BLACK);
        panel = new PanelView(this);
        panel.setSmoothWhenZoomed(savedSmoothZoom());
        frame.addView(panel, new FrameLayout.LayoutParams(-1, -1));
        panel.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            if (r - l != or - ol || b - t != ob - ot) onSize();
        });

        bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.VERTICAL);
        bar.setPadding(dp(6), dp(6), dp(6), dp(6));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xD00A1530);
        bg.setCornerRadius(dp(12));
        bar.setBackground(bg);
        bar.setVisibility(View.GONE);
        ScrollView all = new ScrollView(this);  // for a low screen
        all.addView(bar);
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(-2, -2, Gravity.START | Gravity.CENTER_VERTICAL);
        lp.leftMargin = dp(24);
        frame.addView(all, lp);
        // The bar would cover a part of the desktop: a handle at the edge shows and hides it, by a tap or drawn out.
        GradientDrawable grip = new GradientDrawable();
        grip.setColor(0xC00A1530);
        grip.setStroke(dp(1), 0x90FFFFFF);
        float r = dp(8);
        grip.setCornerRadii(new float[] {0, 0, r, r, r, r, 0, 0});
        TextView handle = text("\u203A", 20, Color.WHITE);
        handle.setGravity(Gravity.CENTER);
        handle.setPadding(0, 0, dp(8), dp(4));
        handle.setBackground(new InsetDrawable(grip, -dp(1), 0, dp(8), 0));
        handle.setContentDescription(getString(R.string.bar_handle));
        handle.setOnClickListener(v -> showBar(bar.getVisibility() != View.VISIBLE));
        handle.setOnTouchListener(new View.OnTouchListener() {
            private float from;

            @Override
            public boolean onTouch(View v, MotionEvent e) {
                if (e.getActionMasked() == MotionEvent.ACTION_DOWN) from = e.getRawX();
                if (e.getActionMasked() != MotionEvent.ACTION_UP) return true;
                float way = e.getRawX() - from;
                if (Math.abs(way) < dp(12)) v.performClick();
                else showBar(way > 0);
                return true;
            }
        });
        this.handle = handle;
        frame.addView(handle, new FrameLayout.LayoutParams(dp(24), dp(64), Gravity.START | Gravity.CENTER_VERTICAL));
        panel.onTouched(() -> {
            if (bar.getVisibility() == View.VISIBLE) barLeft = SystemClock.uptimeMillis();
            showBar(false);
        });

        KeyRow keys = new KeyRow(this, panel);
        FrameLayout.LayoutParams kp = new FrameLayout.LayoutParams(-1, dp(40), Gravity.BOTTOM);
        frame.addView(keys, kp);

        MouseDock dock = new MouseDock(this, panel);
        mouseDock = dock;
        FrameLayout.LayoutParams mp = new FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        mp.bottomMargin = dp(12);
        frame.addView(dock, mp);
        dock.setVisibility(View.GONE);

        panel.onKeyboard(height -> {
            keys.setVisibility(height > 0 ? View.VISIBLE : View.GONE);
            keys.setTranslationY(-height);
            keyboardShown = height > 0;
            refreshMouseDock();
            return height > 0 ? dp(40) : 0;
        });
        panel.onMouseMode(this::refreshMouseDock);
        refreshMouseDock();

        getWindow().setDecorFitsSystemWindows(false);
        setContentView(frame);
        hideSystemBars();
        panel.requestFocus();
        matchAwake();
    }

    private long barLeft;  // when a touch beside the bar hid it
    private View hint;

    protected void showBar(boolean on) {
        bar.setVisibility(on ? View.VISIBLE : View.GONE);
        if (!on) return;
        if (hint != null) ((ViewGroup) hint.getParent()).removeView(hint);
        hint = null;
        getSharedPreferences("app", MODE_PRIVATE).edit().putBoolean("knows the bar", true).apply();
    }

    /** The taskbar's button for the bar was tapped. That touch has hidden it if it was there. */
    void menuAsked() {
        if (panel != null && SystemClock.uptimeMillis() - barLeft > 1000) showBar(true);
    }

    /** Starts a program of Windows, with its arguments after tabs. */
    void launch(String program) {
        Link l = session.link();
        if (l != null) l.start(program);
    }

    /** A 32-bit program was started, and Windows was installed without what those need: what may help. */
    void wrongProcessor(String program) {
        if (isFinishing()) return;
        int sep = Math.max(program.lastIndexOf('\\'), program.lastIndexOf('/'));
        String shown = sep >= 0 ? program.substring(sep + 1) : program;
        boolean hasPath = program.length() > 3 && program.charAt(1) == ':' && (program.charAt(2) == '\\' || program.charAt(2) == '/');
        AlertDialog.Builder d = new AlertDialog.Builder(this).setTitle(R.string.x86_title).setMessage(getString(R.string.x86_about, shown))
                .setPositiveButton(android.R.string.ok, null);
        if (hasPath) {
            d.setNeutralButton(R.string.x86_unpack, (dlg, which) -> Programs.unpack(this, session.kernel.root(), program));
        }
        d.show();
    }

    /** Says where the bar is, until the user has opened it once. */
    protected void showHint() {
        if (panel == null || hint != null || getSharedPreferences("app", MODE_PRIVATE).getBoolean("knows the bar", false)) return;
        TextView t = text(getString(R.string.bar_hint), 14, Color.WHITE);
        t.setPadding(dp(14), dp(10), dp(14), dp(10));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xF01565C0);
        bg.setCornerRadius(dp(10));
        t.setBackground(bg);
        t.setOnClickListener(v -> showBar(true));
        FrameLayout.LayoutParams at = new FrameLayout.LayoutParams(-2, -2, Gravity.START | Gravity.CENTER_VERTICAL);
        at.leftMargin = dp(28);
        ((ViewGroup) panel.getParent()).addView(t, at);
        hint = t;
        main.postDelayed(() -> t.setVisibility(View.GONE), 15000);
    }

    // ---- The screen stays on ----

    /** Only while this is in front, so the phone's own setting stays as it is. */
    void matchAwake() {
        if (panel == null) return;  // the setup looks after it itself
        if (session.awake()) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (awakeButton != null) awakeButton.setText(session.wantsAwake() ? "\u2713 " + getString(R.string.bar_awake) : getString(R.string.bar_awake));
    }

    private TextView awakeButton;

    protected void addAwakeButton() {
        awakeButton = (TextView) barButton(R.string.bar_awake, () -> {
            session.wantAwake(!session.wantsAwake());
            Toast.makeText(this, session.wantsAwake() ? R.string.awake_on : R.string.awake_off, Toast.LENGTH_LONG).show();
        });
        matchAwake();
    }

    private void hideSystemBars() {
        WindowInsetsController c = getWindow().getInsetsController();
        if (c == null) return;
        c.hide(WindowInsets.Type.systemBars());
        c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
    }

    /** The bar's mouse button: touches become a trackpad with a pointer, or the desktop is touched directly. */
    protected void toggleMouseMode() {
        if (panel == null) return;
        panel.toggleMouse();
        refreshMouseDock();
    }

    private void refreshMouseDock() {
        if (mouseDock == null || panel == null) return;
        mouseDock.setVisibility(panel.mouseMode() && !keyboardShown ? View.VISIBLE : View.GONE);
    }

    // ---- What the session tells us (on the link's thread) ----

    @Override
    public void onFrame(Bitmap frame) {
        PanelView p = panel;
        if (p != null) p.show(frame);
    }

    @Override
    public void onCaret(Rect caret, Rect window) {
        main.post(() -> {
            if (panel != null) panel.setCaret(caret, window);
        });
    }

    @Override
    public void onTouchKind(boolean drags, int x, int y) {
        main.post(() -> {
            if (panel != null) panel.setTouchKind(drags, x, y);
        });
    }

    @Override
    public void onPointerShape(int shape) {
        main.post(() -> {
            if (panel != null) panel.setPointerShape(shape);
        });
    }

    @Override
    public void onCursor(int x, int y, int buttons) {
        main.post(() -> {
            if (panel != null) panel.setCursor(x, y, buttons);
        });
    }

    void askForMicrophone() {
        if (!isDestroyed() && checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED)
            requestPermissions(new String[] {Manifest.permission.RECORD_AUDIO}, 1);
    }

    // ---- Small view helpers ----

    protected void showLog() {
        StringBuilder sb = new StringBuilder();
        File log = session.kernel.log();
        try (FileInputStream in = new FileInputStream(log)) {
            long skip = Math.max(0, log.length() - 16384);
            in.skip(skip);
            sb.append(Link.readAll(in));
        } catch (IOException e) {
            sb.append(e.getMessage());
        }
        TextView t = text(sb.toString(), 11, 0xFFCFD8DC);
        t.setTypeface(android.graphics.Typeface.MONOSPACE);
        t.setTextIsSelectable(true);
        ScrollView s = new ScrollView(this);
        s.setBackgroundColor(0xFF0A1530);
        s.addView(t);
        new AlertDialog.Builder(this).setTitle(R.string.log_title).setView(s)
                .setNeutralButton(R.string.help_report, (d, w) -> Report.show(this))
                .setPositiveButton(R.string.close, null).show();
    }

    /** Windows did not start, or ended. `again` is null where there is nothing to try. */
    protected void showLost(int title, String why, Runnable again) {
        if (isDestroyed() || isFinishing()) return;
        AlertDialog.Builder b = new AlertDialog.Builder(this).setTitle(title).setMessage(why).setCancelable(false)
                .setNegativeButton(R.string.close, (d, w) -> finishAndRemoveTask());
        if (again != null) b.setPositiveButton(R.string.lost_again, (d, w) -> again.run());
        AlertDialog d = b.setNeutralButton(R.string.help_report, null).show();
        // The report opens above it, and leads back to it.
        d.getButton(AlertDialog.BUTTON_NEUTRAL).setOnClickListener(v -> Report.show(this));
    }

    protected TextView text(String s, int sp, int color) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        return t;
    }

    protected View barButton(int label, Runnable r) {
        TextView t = text(getString(label), 13, Color.WHITE);
        t.setPadding(dp(10), dp(8), dp(10), dp(8));
        t.setGravity(Gravity.CENTER);
        t.setOnClickListener(v -> {
            showBar(false);
            r.run();
        });
        t.setFocusable(false);
        bar.addView(t, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return t;
    }

    protected int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}
