package com.android.systemui.keyguard;

import android.animation.Animator;
import android.animation.ObjectAnimator;
import android.app.Activity;
import android.content.res.ColorStateList;
import android.content.res.Configuration;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.text.InputType;
import android.text.method.PasswordTransformationMethod;
import android.util.Slog;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;

import com.android.internal.widget.LockPatternUtils;
import com.android.internal.widget.LockPatternView;
import com.android.internal.widget.LockscreenCredential;
import com.android.internal.widget.VerifyCredentialResponse;
import com.android.systemui.R;

import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Native Android 15 Material You Keyguard Lockscreen Activity for OpenWSA.
 *
 * Features:
 *   - Stock Android 15 monochrome Material vector icons (lock, right-arrow confirm, backspace)
 *   - Genuine framework com.android.internal.widget.LockPatternView (transparent bg, fade trail, stealth mode)
 *   - Native 6+ digit Auto-Confirm PIN support (LockPatternUtils.isAutoPinConfirmEnabled / getPinLength)
 *   - Adaptive responsive layout: automatically switches between Horizontal (landscape) and Vertical
 *     (portrait/square/narrow) layouts and dynamically scales LockPatternView / PIN keypad so ZERO
 *     dots or keys ever clip at any window size or aspect ratio!
 *   - Direct Boot (RUNNING_LOCKED) host pointer & keyboard injection bridge (works even before UserApp starts!)
 */
public class OpenWsaKeyguardActivity extends Activity {
    private static final String TAG = "OpenWsaKeyguardUI";

    private static final int CRED_NONE = -1;
    private static final int CRED_PATTERN = 1;
    private static final int CRED_PIN = 3;
    private static final int CRED_PASSWORD = 4;

    private static volatile OpenWsaKeyguardActivity sActiveInstance;
    private static long sSynthDownTime = 0L;

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService mVerifyExec = Executors.newSingleThreadExecutor();

    private LockPatternUtils mLockPatternUtils;
    private int mCredentialType = CRED_PIN;
    private boolean mAutoPinConfirm = false;
    private int mAutoPinLength = -1;

    private boolean mDark = true;
    private int mAccent = 0xFFA8C7FA;
    private int mOnAccent = 0xFF062E6F;
    private int mAccentContainer = 0xFF284777;
    private int mOnAccentContainer = 0xFFD6E3FF;
    private int mBgColor = 0xFF131316;
    private int mSurfaceColor = 0xFF1F2024;
    private int mSurfaceHighColor = 0xFF2B2D33;
    private int mOutlineColor = 0xFF8E9199;
    private int mTextPrimary = 0xFFE3E2E6;
    private int mTextSecondary = 0xFFC4C6D0;
    private int mErrorColor = 0xFFFFB4AB;

    private FrameLayout mRootView;
    private LinearLayout mContentLayout;
    private LinearLayout mHeaderCol;
    private LinearLayout mTextGroup;
    private LinearLayout mInputCol;
    private FrameLayout mLockBadge;
    private ImageView mLockIcon;
    private TextView mClockView;
    private TextView mDateView;
    private TextView mSubtitleView;
    private TextView mErrorView;

    // Responsive layout tracking
    private int mLastLayoutW = 0;
    private int mLastLayoutH = 0;
    private boolean mVerticalMode = false;

    // PIN state
    private final StringBuilder mPinBuf = new StringBuilder();
    private FrameLayout mPinDotsBox;
    private LinearLayout mPinDotsRow;
    private View mPinShakeTarget;
    private View mPinEnterBtn;
    private final List<LinearLayout> mPinRowLayouts = new ArrayList<>();
    private final List<View> mPinKeyViews = new ArrayList<>();

    // Password state
    private LinearLayout mPasswordCard;
    private EditText mPasswordInput;
    private View mPasswordSubmitBtn;

    // Native Android 15 Framework LockPatternView
    private LockPatternView mLockPatternView;
    private final Runnable mClearPatternTask = () -> {
        if (mLockPatternView != null) {
            mLockPatternView.clearPattern();
        }
    };

    private volatile boolean mVerifying = false;
    private volatile boolean mUnlocked = false;
    private long mLockoutDeadlineMs = 0L;

    private final Runnable mClockTick = new Runnable() {
        @Override
        public void run() {
            updateClockAndLockout();
            mHandler.postDelayed(this, 1000L);
        }
    };

    /**
     * Direct-Boot-safe pointer bridge called from OpenWsaSysUiBridge (KG_PTR).
     * Works 100% even in FBE Direct Boot (RUNNING_LOCKED) before UserApp/UserInput starts!
     * action: 0=DOWN, 1=UP, 2=MOVE, 3=CANCEL; normX/normY in [0..1].
     */
    public static void injectNormalizedPointer(int action, float normX, float normY) {
        final OpenWsaKeyguardActivity act = sActiveInstance;
        if (act == null || act.isFinishing() || act.isDestroyed()) {
            return;
        }
        act.mHandler.post(() -> {
            try {
                View decor = act.getWindow() != null ? act.getWindow().getDecorView() : null;
                if (decor == null) {
                    return;
                }
                int w = decor.getWidth();
                int h = decor.getHeight();
                if (w <= 0 || h <= 0) {
                    return;
                }
                float clampedX = Math.max(0f, Math.min(1f, normX)) * (w - 1);
                float clampedY = Math.max(0f, Math.min(1f, normY)) * (h - 1);
                long now = SystemClock.uptimeMillis();
                int motionAction;
                if (action == 0) {
                    sSynthDownTime = now;
                    motionAction = MotionEvent.ACTION_DOWN;
                } else if (action == 1) {
                    motionAction = MotionEvent.ACTION_UP;
                } else if (action == 2) {
                    if (sSynthDownTime == 0L) {
                        sSynthDownTime = now;
                    }
                    motionAction = MotionEvent.ACTION_MOVE;
                } else {
                    motionAction = MotionEvent.ACTION_CANCEL;
                }
                long downTime = (sSynthDownTime != 0L) ? sSynthDownTime : now;
                MotionEvent ev = MotionEvent.obtain(downTime, now, motionAction, clampedX, clampedY, 0);
                ev.setSource(InputDevice.SOURCE_TOUCHSCREEN);
                act.dispatchTouchEvent(ev);
                ev.recycle();
                if (action == 1 || action == 3) {
                    sSynthDownTime = 0L;
                }
            } catch (Throwable t) {
                Slog.w(TAG, "injectNormalizedPointer failed: " + t.getMessage());
            }
        });
    }

    /**
     * Direct-Boot-safe host keyboard bridge called from OpenWsaSysUiBridge (KG_KEY).
     */
    public static void injectHostKey(int vk, int codepoint) {
        final OpenWsaKeyguardActivity act = sActiveInstance;
        if (act == null || act.isFinishing() || act.isDestroyed()) {
            return;
        }
        act.mHandler.post(() -> act.handleHostKeyOnUiThread(vk, codepoint));
    }

    private void handleHostKeyOnUiThread(int vk, int codepoint) {
        if (mVerifying || isLockedOut()) {
            return;
        }
        if (mCredentialType == CRED_PIN) {
            if (vk >= 0x30 && vk <= 0x39) {
                appendPinDigit((char) ('0' + (vk - 0x30)));
                return;
            }
            if (vk >= 0x60 && vk <= 0x69) {
                appendPinDigit((char) ('0' + (vk - 0x60)));
                return;
            }
            if (codepoint >= '0' && codepoint <= '9') {
                appendPinDigit((char) codepoint);
                return;
            }
            if (vk == 0x08) { // VK_BACK
                backspacePin();
                return;
            }
            if (vk == 0x0D) { // VK_RETURN
                submitPin();
                return;
            }
        } else if (mCredentialType == CRED_PASSWORD && mPasswordInput != null) {
            if (vk == 0x0D) { // VK_RETURN
                submitPassword();
                return;
            }
            if (vk == 0x08) { // VK_BACK
                CharSequence cur = ((TextView) mPasswordInput).getText();
                if (cur != null && cur.length() > 0) {
                    String s = cur.toString();
                    mPasswordInput.setText(s.substring(0, s.length() - 1));
                    mPasswordInput.setSelection(s.length() - 1);
                }
                return;
            }
            if (codepoint >= 32 && codepoint < 0x10FFFF && codepoint != 127) {
                CharSequence cur = ((TextView) mPasswordInput).getText();
                String s = (cur != null ? cur.toString() : "") + new String(Character.toChars(codepoint));
                mPasswordInput.setText(s);
                mPasswordInput.setSelection(s.length());
            }
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        sActiveInstance = this;
        setShowWhenLocked(true);
        setTurnScreenOn(true);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        mLockPatternUtils = new LockPatternUtils(this);
        if (!mLockPatternUtils.isSecure(0)) {
            Slog.i(TAG, "No screen lock configured -> auto-unlocking immediately");
            mUnlocked = true;
            KeyguardService.notifyUserUnlocked();
            finishAndRemoveTask();
            return;
        }

        mCredentialType = resolveCredentialType();
        if (mCredentialType == CRED_PIN) {
            try {
                mAutoPinConfirm = mLockPatternUtils.isAutoPinConfirmEnabled(0);
                mAutoPinLength = mLockPatternUtils.getPinLength(0);
                if (mAutoPinLength < 6) {
                    mAutoPinConfirm = false;
                }
            } catch (Throwable ignored) {
                mAutoPinConfirm = false;
                mAutoPinLength = -1;
            }
        }
        resolveMaterialPalette();
        buildUi();
        checkExistingLockout();
    }

    @Override
    protected void onResume() {
        super.onResume();
        sActiveInstance = this;
        if (mLockPatternUtils != null && !mLockPatternUtils.isSecure(0)) {
            mUnlocked = true;
            KeyguardService.notifyUserUnlocked();
            finishAndRemoveTask();
            return;
        }
        mHandler.removeCallbacks(mClockTick);
        mHandler.post(mClockTick);
    }

    @Override
    protected void onPause() {
        super.onPause();
        mHandler.removeCallbacks(mClockTick);
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        if (sActiveInstance == this) {
            sActiveInstance = null;
        }
        mHandler.removeCallbacks(mClockTick);
        mHandler.removeCallbacks(mClearPatternTask);
        mVerifyExec.shutdownNow();
        if (!mUnlocked) {
            KeyguardService.notifyUserCancelled();
        }
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        if (mRootView != null) {
            mRootView.post(() -> applyResponsiveLayout(mRootView.getWidth(), mRootView.getHeight()));
        }
    }

    @Override
    public void onBackPressed() {
        // Never allow Back button to bypass Keyguard!
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (mCredentialType == CRED_PIN && !mVerifying && !isLockedOut()) {
            if (keyCode >= KeyEvent.KEYCODE_0 && keyCode <= KeyEvent.KEYCODE_9) {
                appendPinDigit((char) ('0' + (keyCode - KeyEvent.KEYCODE_0)));
                return true;
            }
            if (keyCode >= KeyEvent.KEYCODE_NUMPAD_0 && keyCode <= KeyEvent.KEYCODE_NUMPAD_9) {
                appendPinDigit((char) ('0' + (keyCode - KeyEvent.KEYCODE_NUMPAD_0)));
                return true;
            }
            if (keyCode == KeyEvent.KEYCODE_DEL) {
                backspacePin();
                return true;
            }
            if (keyCode == KeyEvent.KEYCODE_ENTER || keyCode == KeyEvent.KEYCODE_NUMPAD_ENTER) {
                submitPin();
                return true;
            }
        }
        return super.onKeyDown(keyCode, event);
    }

    private int resolveCredentialType() {
        try {
            int t = mLockPatternUtils.getCredentialTypeForUser(0);
            if (t == CRED_PATTERN || t == CRED_PIN || t == CRED_PASSWORD) {
                return t;
            }
        } catch (Throwable ignored) {
        }
        return CRED_PIN;
    }

    private void resolveMaterialPalette() {
        int uiMode = getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK;
        mDark = (uiMode == Configuration.UI_MODE_NIGHT_YES);
        try {
            mAccent = getResources().getColor(
                    mDark ? android.R.color.system_accent1_200 : android.R.color.system_accent1_600,
                    getTheme());
            mOnAccent = getResources().getColor(
                    mDark ? android.R.color.system_accent1_800 : android.R.color.system_accent1_0,
                    getTheme());
            mAccentContainer = getResources().getColor(
                    mDark ? android.R.color.system_accent1_700 : android.R.color.system_accent1_100,
                    getTheme());
            mOnAccentContainer = getResources().getColor(
                    mDark ? android.R.color.system_accent1_100 : android.R.color.system_accent1_900,
                    getTheme());
            mBgColor = getResources().getColor(
                    mDark ? android.R.color.system_neutral1_900 : android.R.color.system_neutral1_50,
                    getTheme());
            mSurfaceColor = getResources().getColor(
                    mDark ? android.R.color.system_neutral1_800 : android.R.color.system_neutral1_100,
                    getTheme());
            mSurfaceHighColor = getResources().getColor(
                    mDark ? android.R.color.system_neutral1_700 : android.R.color.system_neutral1_200,
                    getTheme());
            mOutlineColor = getResources().getColor(
                    mDark ? android.R.color.system_neutral2_400 : android.R.color.system_neutral2_500,
                    getTheme());
        } catch (Throwable ignored) {
            mAccent = mDark ? 0xFFA8C7FA : 0xFF0B57D0;
            mOnAccent = mDark ? 0xFF062E6F : 0xFFFFFFFF;
            mAccentContainer = mDark ? 0xFF284777 : 0xFFD3E3FD;
            mOnAccentContainer = mDark ? 0xFFD3E3FD : 0xFF041E49;
            mBgColor = mDark ? 0xFF131316 : 0xFFF8F9FD;
            mSurfaceColor = mDark ? 0xFF1F2024 : 0xFFEBEFF7;
            mSurfaceHighColor = mDark ? 0xFF2B2D33 : 0xFFDFE4EF;
            mOutlineColor = mDark ? 0xFF8E9199 : 0xFF74777F;
        }
        mTextPrimary = mDark ? 0xFFE3E2E6 : 0xFF1B1B1F;
        mTextSecondary = mDark ? 0xFFC4C6D0 : 0xFF5A5D66;
        mErrorColor = mDark ? 0xFFFFB4AB : 0xFFBA1A1A;
    }

    private int dp(float v) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private Drawable getTintedVector(int resId, int tintColor) {
        Drawable d = getDrawable(resId);
        if (d != null) {
            d = d.mutate();
            d.setTint(tintColor);
        }
        return d;
    }

    private void buildUi() {
        mRootView = new FrameLayout(this);
        mRootView.setBackgroundColor(mBgColor);

        mContentLayout = new LinearLayout(this);
        mContentLayout.setOrientation(LinearLayout.HORIZONTAL);
        mContentLayout.setGravity(Gravity.CENTER);
        mContentLayout.setPadding(dp(24), dp(18), dp(24), dp(18));

        // Header container: switches cleanly between:
        //   - Landscape / Exact Square (w >= h): VERTICAL column on the left (Lock badge on top, Time/Date/Subtitle below)
        //   - Portrait (w < h): HORIZONTAL top bar above the input box (Time/Date/Subtitle left-aligned on left, Lock badge on right!)
        // Lock badge is ALWAYS VISIBLE in every size & aspect ratio!
        mHeaderCol = new LinearLayout(this);
        mHeaderCol.setOrientation(LinearLayout.VERTICAL);
        mHeaderCol.setGravity(Gravity.CENTER_VERTICAL | Gravity.START);

        mLockBadge = new FrameLayout(this);
        GradientDrawable badgeBg = new GradientDrawable();
        badgeBg.setShape(GradientDrawable.OVAL);
        badgeBg.setColor(mSurfaceColor);
        mLockBadge.setBackground(badgeBg);
        mLockIcon = new ImageView(this);
        mLockIcon.setImageDrawable(getTintedVector(R.drawable.ic_keyguard_lock, mAccent));
        mLockIcon.setScaleType(ImageView.ScaleType.FIT_CENTER);
        mLockBadge.addView(mLockIcon, new FrameLayout.LayoutParams(dp(22), dp(22), Gravity.CENTER));

        mTextGroup = new LinearLayout(this);
        mTextGroup.setOrientation(LinearLayout.VERTICAL);
        mTextGroup.setGravity(Gravity.START);

        mClockView = new TextView(this);
        mClockView.setTextColor(mTextPrimary);
        mClockView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 46);
        mClockView.setTypeface(Typeface.create("sans-serif-light", Typeface.NORMAL));
        mClockView.setIncludeFontPadding(false);
        mClockView.setMaxLines(1);
        mTextGroup.addView(mClockView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        mDateView = new TextView(this);
        mDateView.setTextColor(mTextSecondary);
        mDateView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        mDateView.setMaxLines(1);
        LinearLayout.LayoutParams dateLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        dateLp.topMargin = dp(4);
        dateLp.bottomMargin = dp(16);
        mTextGroup.addView(mDateView, dateLp);

        mSubtitleView = new TextView(this);
        mSubtitleView.setTextColor(mTextPrimary);
        mSubtitleView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        mSubtitleView.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mSubtitleView.setMaxLines(1);
        if (mCredentialType == CRED_PASSWORD) {
            mSubtitleView.setText("输入密码以解锁");
        } else if (mCredentialType == CRED_PATTERN) {
            mSubtitleView.setText("绘制解锁图案");
        } else {
            mSubtitleView.setText("输入 PIN 码以解锁");
        }
        mTextGroup.addView(mSubtitleView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        mErrorView = new TextView(this);
        mErrorView.setTextColor(mErrorColor);
        mErrorView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        mErrorView.setMinLines(1);
        mErrorView.setMaxLines(2);
        LinearLayout.LayoutParams errLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        errLp.topMargin = dp(6);
        mTextGroup.addView(mErrorView, errLp);

        mHeaderCol.addView(mLockBadge, new LinearLayout.LayoutParams(dp(44), dp(44)));
        mHeaderCol.addView(mTextGroup, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        mContentLayout.addView(mHeaderCol);

        // Input column: Credential input area
        mInputCol = new LinearLayout(this);
        mInputCol.setOrientation(LinearLayout.VERTICAL);
        mInputCol.setGravity(Gravity.CENTER);

        if (mCredentialType == CRED_PASSWORD) {
            buildPasswordUi(mInputCol);
        } else if (mCredentialType == CRED_PATTERN) {
            buildPatternUi(mInputCol);
        } else {
            buildPinUi(mInputCol);
        }

        mContentLayout.addView(mInputCol);

        mRootView.addView(mContentLayout, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Automatically adapt Horizontal (landscape) <-> Vertical (narrow/square/portrait) on ANY resize!
        mRootView.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            int w = r - l;
            int h = b - t;
            if (w > 0 && h > 0 && (w != mLastLayoutW || h != mLastLayoutH)) {
                mRootView.post(() -> applyResponsiveLayout(w, h));
            }
        });

        setContentView(mRootView);
        applyResponsiveLayout(dp(640), dp(460));
        updateClockAndLockout();
    }

    private void applyResponsiveLayout(int w, int h) {
        if (w <= 0 || h <= 0 || mContentLayout == null || mHeaderCol == null || mTextGroup == null || mInputCol == null) {
            return;
        }
        mLastLayoutW = w;
        mLastLayoutH = h;

        // Exact-square breakpoint:
        //   - Landscape & exact square (w >= h): Horizontal (left header + right input)
        //   - Portrait (w < h, strictly taller than wide): Vertical (top bar [Time/Date Left | Lock Right] + bottom input)
        // Lock icon badge is ALWAYS VISIBLE in all sizes & aspect ratios!
        boolean vertical = (w < h);
        mVerticalMode = vertical;

        if (mLockBadge != null) {
            mLockBadge.setVisibility(View.VISIBLE);
        }

        if (vertical) {
            int padX = Math.max(dp(16), Math.min(dp(24), w / 14));
            int padY = Math.max(dp(12), Math.min(dp(20), h / 22));
            mContentLayout.setOrientation(LinearLayout.VERTICAL);
            mContentLayout.setPadding(padX, padY, padX, padY);

            // Top bar: HORIZONTAL -> Left: Time/Date/Subtitle (left-aligned), Right: Lock icon badge!
            mHeaderCol.setOrientation(LinearLayout.HORIZONTAL);
            mHeaderCol.setGravity(Gravity.CENTER_VERTICAL);
            if (mHeaderCol.getChildCount() >= 2 && mHeaderCol.getChildAt(0) != mTextGroup) {
                mHeaderCol.removeAllViews();
                mHeaderCol.addView(mTextGroup);
                mHeaderCol.addView(mLockBadge);
            }

            boolean compactV = (h < dp(420) || w < dp(320));
            int badgeSize = compactV ? dp(36) : dp(42);
            int iconSize = compactV ? dp(18) : dp(21);
            if (mLockIcon != null) {
                mLockIcon.setLayoutParams(new FrameLayout.LayoutParams(iconSize, iconSize, Gravity.CENTER));
            }
            LinearLayout.LayoutParams tgLp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
            tgLp.rightMargin = dp(10);
            mTextGroup.setGravity(Gravity.START);
            mTextGroup.setLayoutParams(tgLp);

            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(badgeSize, badgeSize);
            blp.gravity = Gravity.CENTER_VERTICAL | Gravity.END;
            mLockBadge.setLayoutParams(blp);

            mClockView.setTextSize(TypedValue.COMPLEX_UNIT_SP, compactV ? 30 : 38);
            mDateView.setTextSize(TypedValue.COMPLEX_UNIT_SP, compactV ? 11.5f : 12.5f);
            LinearLayout.LayoutParams dlp = (LinearLayout.LayoutParams) mDateView.getLayoutParams();
            dlp.topMargin = dp(2);
            dlp.bottomMargin = compactV ? dp(4) : dp(8);
            mDateView.setLayoutParams(dlp);
            mSubtitleView.setTextSize(TypedValue.COMPLEX_UNIT_SP, compactV ? 12.5f : 13.5f);

            int headerEstH = compactV ? dp(94) : dp(116);
            int availW = Math.max(dp(150), w - padX * 2);
            int availH = Math.max(dp(150), h - padY * 2 - headerEstH - dp(8));
            int inputWidth = resizeInputWidgets(availW, availH);

            // Align top header bar width cleanly with the input box underneath (so time aligns to box left & lock to box right!)
            int headerW = Math.max(Math.min(availW, inputWidth + dp(8)), Math.min(availW, dp(220)));
            LinearLayout.LayoutParams hLp = new LinearLayout.LayoutParams(headerW, ViewGroup.LayoutParams.WRAP_CONTENT);
            hLp.gravity = Gravity.CENTER_HORIZONTAL;
            hLp.bottomMargin = compactV ? dp(8) : dp(12);
            mHeaderCol.setLayoutParams(hLp);

            LinearLayout.LayoutParams iLp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, 0, 1.0f);
            mInputCol.setLayoutParams(iLp);
        } else {
            boolean compactH = (w < dp(480) || h < dp(370));
            int padX = compactH ? Math.max(dp(14), w / 22) : dp(26);
            int padY = compactH ? Math.max(dp(10), h / 24) : dp(20);
            int colGap = compactH ? dp(10) : dp(18);
            mContentLayout.setOrientation(LinearLayout.HORIZONTAL);
            mContentLayout.setPadding(padX, padY, padX, padY);

            // Left column: VERTICAL -> Lock badge on top (ALWAYS visible), Time/Date/Subtitle below!
            mHeaderCol.setOrientation(LinearLayout.VERTICAL);
            mHeaderCol.setGravity(Gravity.CENTER_VERTICAL | Gravity.START);
            if (mHeaderCol.getChildCount() >= 2 && mHeaderCol.getChildAt(0) != mLockBadge) {
                mHeaderCol.removeAllViews();
                mHeaderCol.addView(mLockBadge);
                mHeaderCol.addView(mTextGroup);
            }

            int badgeSize = compactH ? dp(34) : dp(44);
            int iconSize = compactH ? dp(17) : dp(22);
            if (mLockIcon != null) {
                mLockIcon.setLayoutParams(new FrameLayout.LayoutParams(iconSize, iconSize, Gravity.CENTER));
            }
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(badgeSize, badgeSize);
            blp.bottomMargin = compactH ? dp(8) : dp(14);
            blp.gravity = Gravity.START;
            mLockBadge.setLayoutParams(blp);

            mTextGroup.setGravity(Gravity.START);
            mTextGroup.setLayoutParams(new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

            mClockView.setTextSize(TypedValue.COMPLEX_UNIT_SP, compactH ? (w < dp(400) ? 28 : 34) : 46);
            mDateView.setTextSize(TypedValue.COMPLEX_UNIT_SP, compactH ? 11.5f : 14);
            LinearLayout.LayoutParams dlp = (LinearLayout.LayoutParams) mDateView.getLayoutParams();
            dlp.topMargin = dp(4);
            dlp.bottomMargin = compactH ? dp(8) : dp(16);
            mDateView.setLayoutParams(dlp);
            mSubtitleView.setTextSize(TypedValue.COMPLEX_UNIT_SP, compactH ? 12.5f : 14);

            int headerFixedW = compactH ? Math.max(dp(140), (int) ((w - padX * 2 - colGap) * 0.42f)) : dp(236);
            LinearLayout.LayoutParams hLp = new LinearLayout.LayoutParams(headerFixedW, ViewGroup.LayoutParams.WRAP_CONTENT);
            hLp.rightMargin = colGap;
            mHeaderCol.setLayoutParams(hLp);

            LinearLayout.LayoutParams iLp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.0f);
            mInputCol.setLayoutParams(iLp);

            int availW = Math.max(dp(160), w - padX * 2 - colGap - headerFixedW);
            int availH = Math.max(dp(160), h - padY * 2);
            resizeInputWidgets(availW, availH);
        }
        mContentLayout.requestLayout();
    }

    private int resizeInputWidgets(int availW, int availH) {
        int outW = availW;
        if (mLockPatternView != null) {
            int gridSize = Math.max(dp(140), Math.min(Math.min(availW - dp(6), availH - dp(6)), dp(276)));
            LinearLayout.LayoutParams lp = (LinearLayout.LayoutParams) mLockPatternView.getLayoutParams();
            if (lp.width != gridSize || lp.height != gridSize) {
                lp.width = gridSize;
                lp.height = gridSize;
                mLockPatternView.setLayoutParams(lp);
            }
            outW = gridSize;
        }
        if (mPinDotsBox != null && !mPinKeyViews.isEmpty()) {
            int maxBoxW = Math.min(dp(260), Math.max(dp(160), availW - dp(8)));
            int gapX = Math.max(dp(5), Math.min(dp(12), maxBoxW / 24));
            int keyW = Math.min(dp(74), Math.max(dp(44), (maxBoxW - gapX * 2) / 3));
            int dotsH = Math.min(dp(42), Math.max(dp(30), availH / 7));
            int gapY = Math.max(dp(5), Math.min(dp(10), availH / 34));
            int keyH = Math.min(dp(52), Math.max(dp(32), (availH - dotsH - dp(10) - gapY * 3) / 4));

            int rowW = keyW * 3 + gapX * 2;
            LinearLayout.LayoutParams boxLp = (LinearLayout.LayoutParams) mPinDotsBox.getLayoutParams();
            boxLp.width = rowW;
            boxLp.height = dotsH;
            boxLp.bottomMargin = Math.max(dp(6), gapY + dp(2));
            mPinDotsBox.setLayoutParams(boxLp);

            for (int r = 0; r < mPinRowLayouts.size(); r++) {
                LinearLayout row = mPinRowLayouts.get(r);
                LinearLayout.LayoutParams rlp = (LinearLayout.LayoutParams) row.getLayoutParams();
                rlp.topMargin = (r > 0) ? gapY : 0;
                row.setLayoutParams(rlp);
                for (int c = 0; c < row.getChildCount(); c++) {
                    View k = row.getChildAt(c);
                    LinearLayout.LayoutParams klp = (LinearLayout.LayoutParams) k.getLayoutParams();
                    klp.width = keyW;
                    klp.height = keyH;
                    klp.leftMargin = (c > 0) ? gapX : 0;
                    k.setLayoutParams(klp);
                }
            }
            outW = rowW;
        }
        if (mPasswordCard != null) {
            int cardW = Math.min(dp(280), Math.max(dp(180), availW - dp(8)));
            LinearLayout.LayoutParams clp = (LinearLayout.LayoutParams) mPasswordCard.getLayoutParams();
            clp.width = cardW;
            mPasswordCard.setLayoutParams(clp);
            outW = cardW;
        }
        return outW;
    }

    private void buildPinUi(LinearLayout parent) {
        mPinDotsBox = new FrameLayout(this);
        GradientDrawable dotsBg = new GradientDrawable();
        dotsBg.setCornerRadius(dp(20));
        dotsBg.setColor(mSurfaceColor);
        mPinDotsBox.setBackground(dotsBg);
        mPinDotsBox.setPadding(dp(14), dp(6), dp(14), dp(6));

        mPinDotsRow = new LinearLayout(this);
        mPinDotsRow.setOrientation(LinearLayout.HORIZONTAL);
        mPinDotsRow.setGravity(Gravity.CENTER);
        mPinDotsBox.addView(mPinDotsRow, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER));
        mPinShakeTarget = mPinDotsBox;

        LinearLayout.LayoutParams boxLp = new LinearLayout.LayoutParams(dp(246), dp(42));
        boxLp.bottomMargin = dp(12);
        parent.addView(mPinDotsBox, boxLp);
        refreshPinDots();

        final String[][] rows = {
                {"1", "2", "3"},
                {"4", "5", "6"},
                {"7", "8", "9"},
                {"DEL", "0", "OK"}
        };
        int keyW = dp(74);
        int keyH = dp(52);
        int gapX = dp(12);
        int gapY = dp(10);

        mPinRowLayouts.clear();
        mPinKeyViews.clear();
        for (int r = 0; r < rows.length; r++) {
            LinearLayout rowLayout = new LinearLayout(this);
            rowLayout.setOrientation(LinearLayout.HORIZONTAL);
            rowLayout.setGravity(Gravity.CENTER);
            LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            if (r > 0) {
                rowLp.topMargin = gapY;
            }
            for (int c = 0; c < 3; c++) {
                String label = rows[r][c];
                View keyView;
                if ("DEL".equals(label)) {
                    keyView = createIconPadKey(R.drawable.ic_keyguard_backspace, mOnAccentContainer, mAccentContainer);
                    keyView.setContentDescription("删除");
                    keyView.setOnClickListener(v -> backspacePin());
                } else if ("OK".equals(label)) {
                    if (mAutoPinConfirm) {
                        keyView = new View(this);
                        keyView.setVisibility(View.INVISIBLE);
                    } else {
                        keyView = createIconPadKey(R.drawable.ic_keyguard_enter_arrow, mOnAccent, mAccent);
                        keyView.setContentDescription("确认");
                        keyView.setOnClickListener(v -> submitPin());
                        mPinEnterBtn = keyView;
                    }
                } else {
                    final char digit = label.charAt(0);
                    keyView = createDigitPadKey(label);
                    keyView.setOnClickListener(v -> appendPinDigit(digit));
                }
                LinearLayout.LayoutParams keyLp = new LinearLayout.LayoutParams(keyW, keyH);
                if (c > 0) {
                    keyLp.leftMargin = gapX;
                }
                rowLayout.addView(keyView, keyLp);
                mPinKeyViews.add(keyView);
            }
            mPinRowLayouts.add(rowLayout);
            parent.addView(rowLayout, rowLp);
        }
    }

    private View createDigitPadKey(String digit) {
        TextView tv = new TextView(this);
        tv.setText(digit);
        tv.setGravity(Gravity.CENTER);
        tv.setTextColor(mTextPrimary);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 21);
        tv.setTypeface(Typeface.create("sans-serif", Typeface.NORMAL));
        tv.setFocusable(false);
        tv.setClickable(true);
        tv.setBackground(makePillRipple(mSurfaceColor, dp(26)));
        return tv;
    }

    private View createIconPadKey(int iconResId, int iconTint, int bgColor) {
        FrameLayout box = new FrameLayout(this);
        box.setFocusable(false);
        box.setClickable(true);
        box.setBackground(makePillRipple(bgColor, dp(26)));
        ImageView iv = new ImageView(this);
        iv.setImageDrawable(getTintedVector(iconResId, iconTint));
        iv.setScaleType(ImageView.ScaleType.FIT_CENTER);
        box.addView(iv, new FrameLayout.LayoutParams(dp(22), dp(22), Gravity.CENTER));
        return box;
    }

    private Drawable makePillRipple(int fillColor, int cornerRadiusPx) {
        GradientDrawable shape = new GradientDrawable();
        shape.setCornerRadius(cornerRadiusPx);
        shape.setColor(fillColor);
        int rippleColor = mDark ? 0x33FFFFFF : 0x26000000;
        return new RippleDrawable(ColorStateList.valueOf(rippleColor), shape, null);
    }

    private void buildPasswordUi(LinearLayout parent) {
        mPasswordCard = new LinearLayout(this);
        mPasswordCard.setOrientation(LinearLayout.VERTICAL);
        mPasswordCard.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams cardLp = new LinearLayout.LayoutParams(dp(268), ViewGroup.LayoutParams.WRAP_CONTENT);

        mPasswordInput = new EditText(this);
        mPasswordInput.setHint("输入密码");
        mPasswordInput.setHintTextColor(mTextSecondary);
        mPasswordInput.setTextColor(mTextPrimary);
        mPasswordInput.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        mPasswordInput.setSingleLine(true);
        mPasswordInput.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
        mPasswordInput.setTransformationMethod(PasswordTransformationMethod.getInstance());
        mPasswordInput.setImeOptions(EditorInfo.IME_ACTION_DONE);
        mPasswordInput.setPadding(dp(18), dp(12), dp(18), dp(12));

        GradientDrawable inputBg = new GradientDrawable();
        inputBg.setCornerRadius(dp(24));
        inputBg.setColor(mSurfaceColor);
        inputBg.setStroke(dp(1), mOutlineColor);
        mPasswordInput.setBackground(inputBg);

        mPasswordInput.setOnEditorActionListener((v, actionId, event) -> {
            if (actionId == EditorInfo.IME_ACTION_DONE ||
                    (event != null && event.getKeyCode() == KeyEvent.KEYCODE_ENTER)) {
                submitPassword();
                return true;
            }
            return false;
        });
        mPasswordInput.setOnKeyListener((v, keyCode, event) -> {
            if (event.getAction() == KeyEvent.ACTION_DOWN &&
                    (keyCode == KeyEvent.KEYCODE_ENTER || keyCode == KeyEvent.KEYCODE_NUMPAD_ENTER)) {
                submitPassword();
                return true;
            }
            return false;
        });
        mPasswordCard.addView(mPasswordInput, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(48)));

        FrameLayout submitBtn = new FrameLayout(this);
        submitBtn.setClickable(true);
        submitBtn.setFocusable(false);
        submitBtn.setContentDescription("解锁");
        submitBtn.setBackground(makePillRipple(mAccent, dp(24)));

        LinearLayout inner = new LinearLayout(this);
        inner.setOrientation(LinearLayout.HORIZONTAL);
        inner.setGravity(Gravity.CENTER);
        TextView lbl = new TextView(this);
        lbl.setText("解锁");
        lbl.setTextColor(mOnAccent);
        lbl.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        lbl.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        inner.addView(lbl);

        ImageView arrow = new ImageView(this);
        arrow.setImageDrawable(getTintedVector(R.drawable.ic_keyguard_enter_arrow, mOnAccent));
        LinearLayout.LayoutParams arrLp = new LinearLayout.LayoutParams(dp(18), dp(18));
        arrLp.leftMargin = dp(6);
        inner.addView(arrow, arrLp);

        submitBtn.addView(inner, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER));
        submitBtn.setOnClickListener(v -> submitPassword());
        mPasswordSubmitBtn = submitBtn;

        LinearLayout.LayoutParams btnLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(46));
        btnLp.topMargin = dp(14);
        mPasswordCard.addView(submitBtn, btnLp);

        parent.addView(mPasswordCard, cardLp);
        mPasswordInput.requestFocus();
    }

    private void buildPatternUi(LinearLayout parent) {
        mLockPatternView = new LockPatternView(this);
        mLockPatternView.setBackgroundColor(0x00000000);
        mLockPatternView.setColors(mOutlineColor, mAccent, mErrorColor);
        mLockPatternView.setFadePattern(true);
        try {
            mLockPatternView.setInStealthMode(!mLockPatternUtils.isVisiblePatternEnabled(0));
        } catch (Throwable ignored) {
        }
        mLockPatternView.setOnPatternListener(new LockPatternView.OnPatternListener() {
            @Override
            public void onPatternStart() {
                mHandler.removeCallbacks(mClearPatternTask);
                if (mErrorView != null) {
                    mErrorView.setText("");
                }
            }

            @Override
            public void onPatternCleared() {
            }

            @Override
            @SuppressWarnings("rawtypes")
            public void onPatternCellAdded(List pattern) {
            }

            @Override
            @SuppressWarnings({"rawtypes", "unchecked"})
            public void onPatternDetected(List pattern) {
                if (mVerifying || isLockedOut()) {
                    mLockPatternView.clearPattern();
                    return;
                }
                if (pattern == null || pattern.size() < 4) {
                    mLockPatternView.setDisplayMode(LockPatternView.DisplayMode.Wrong);
                    if (mErrorView != null) {
                        mErrorView.setText("至少连接 4 个点");
                    }
                    schedulePatternClear(900L);
                    return;
                }
                List<LockPatternView.Cell> copy = new ArrayList<>();
                for (Object o : pattern) {
                    if (o instanceof LockPatternView.Cell) {
                        copy.add((LockPatternView.Cell) o);
                    }
                }
                verifyPattern(copy);
            }
        });

        int gridSize = dp(248);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(gridSize, gridSize);
        parent.addView(mLockPatternView, lp);
    }

    private void schedulePatternClear(long delayMs) {
        mHandler.removeCallbacks(mClearPatternTask);
        mHandler.postDelayed(mClearPatternTask, delayMs);
    }

    private void appendPinDigit(char d) {
        if (mVerifying || isLockedOut()) {
            return;
        }
        int maxLen = (mAutoPinConfirm && mAutoPinLength >= 6) ? mAutoPinLength : 16;
        if (mPinBuf.length() >= maxLen) {
            return;
        }
        mPinBuf.append(d);
        if (mErrorView != null) {
            mErrorView.setText("");
        }
        refreshPinDots();
        if (mAutoPinConfirm && mAutoPinLength >= 6 && mPinBuf.length() == mAutoPinLength) {
            submitPin();
        }
    }

    private void backspacePin() {
        if (mVerifying || mPinBuf.length() == 0) {
            return;
        }
        mPinBuf.deleteCharAt(mPinBuf.length() - 1);
        refreshPinDots();
    }

    private void refreshPinDots() {
        if (mPinDotsRow == null) {
            return;
        }
        mPinDotsRow.removeAllViews();
        int len = mPinBuf.length();
        if (mAutoPinConfirm && mAutoPinLength >= 6) {
            int dotSize = dp(11);
            int margin = dp(5);
            for (int i = 0; i < mAutoPinLength; i++) {
                View dot = new View(this);
                GradientDrawable gd = new GradientDrawable();
                gd.setShape(GradientDrawable.OVAL);
                if (i < len) {
                    gd.setColor(mAccent);
                } else {
                    gd.setColor(0x00000000);
                    gd.setStroke(dp(1.5f), mOutlineColor);
                }
                dot.setBackground(gd);
                LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dotSize, dotSize);
                lp.leftMargin = margin;
                lp.rightMargin = margin;
                mPinDotsRow.addView(dot, lp);
            }
            return;
        }
        if (len == 0) {
            TextView hint = new TextView(this);
            hint.setText("输入 PIN 码");
            hint.setTextColor(mTextSecondary);
            hint.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
            mPinDotsRow.addView(hint);
            return;
        }
        int dotSize = dp(10);
        int margin = dp(5);
        for (int i = 0; i < len; i++) {
            View dot = new View(this);
            GradientDrawable gd = new GradientDrawable();
            gd.setShape(GradientDrawable.OVAL);
            gd.setColor(mAccent);
            dot.setBackground(gd);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dotSize, dotSize);
            lp.leftMargin = margin;
            lp.rightMargin = margin;
            mPinDotsRow.addView(dot, lp);
        }
    }

    private void submitPin() {
        if (mVerifying || isLockedOut()) {
            return;
        }
        if (mPinBuf.length() < 4) {
            if (mErrorView != null) {
                mErrorView.setText("PIN 码至少 4 位");
            }
            shake(mPinShakeTarget);
            return;
        }
        final String pin = mPinBuf.toString();
        mVerifying = true;
        setInputEnabled(false);
        mVerifyExec.execute(() -> {
            VerifyCredentialResponse resp = null;
            Throwable err = null;
            try (LockscreenCredential cred = LockscreenCredential.createPin(pin)) {
                resp = mLockPatternUtils.verifyCredential(cred, 0, 0);
            } catch (Throwable t) {
                err = t;
            }
            final VerifyCredentialResponse finalResp = resp;
            final Throwable finalErr = err;
            mHandler.post(() -> onCredentialVerifyResult(finalResp, finalErr, "PIN 码错误，请重试"));
        });
    }

    private void submitPassword() {
        if (mVerifying || isLockedOut() || mPasswordInput == null) {
            return;
        }
        CharSequence cs = ((TextView) mPasswordInput).getText();
        String pwd = (cs != null) ? cs.toString() : "";
        if (pwd.isEmpty()) {
            shake(mPasswordInput);
            return;
        }
        mVerifying = true;
        setInputEnabled(false);
        mVerifyExec.execute(() -> {
            VerifyCredentialResponse resp = null;
            Throwable err = null;
            try (LockscreenCredential cred = LockscreenCredential.createPassword(pwd)) {
                resp = mLockPatternUtils.verifyCredential(cred, 0, 0);
            } catch (Throwable t) {
                err = t;
            }
            final VerifyCredentialResponse finalResp = resp;
            final Throwable finalErr = err;
            mHandler.post(() -> onCredentialVerifyResult(finalResp, finalErr, "密码错误，请重试"));
        });
    }

    private void verifyPattern(List<LockPatternView.Cell> pattern) {
        if (mVerifying || isLockedOut()) {
            return;
        }
        mVerifying = true;
        setInputEnabled(false);
        mVerifyExec.execute(() -> {
            VerifyCredentialResponse resp = null;
            Throwable err = null;
            try (LockscreenCredential cred = LockscreenCredential.createPattern(pattern)) {
                resp = mLockPatternUtils.verifyCredential(cred, 0, 0);
            } catch (Throwable t) {
                err = t;
            }
            final VerifyCredentialResponse finalResp = resp;
            final Throwable finalErr = err;
            mHandler.post(() -> onCredentialVerifyResult(finalResp, finalErr, "解锁图案错误，请重试"));
        });
    }

    private void onCredentialVerifyResult(VerifyCredentialResponse resp, Throwable err, String wrongMsg) {
        mVerifying = false;
        if (err != null) {
            Slog.e(TAG, "verifyCredential threw exception", err);
            setInputEnabled(true);
            if (mErrorView != null) {
                mErrorView.setText("验证服务异常: " + err.getClass().getSimpleName());
            }
            return;
        }
        if (resp != null && resp.isMatched()) {
            mUnlocked = true;
            if (mLockPatternView != null) {
                mLockPatternView.setDisplayMode(LockPatternView.DisplayMode.Correct);
            }
            try {
                mLockPatternUtils.reportSuccessfulPasswordAttempt(0);
            } catch (Throwable ignored) {
            }
            KeyguardService.notifyUserUnlocked();
            finishAndRemoveTask();
            overridePendingTransition(0, 0);
            return;
        }

        if (resp != null && resp.isCredCertainlyIncorrect()) {
            mLockPatternUtils.reportFailedPasswordAttempt(0);
        }
        checkExistingLockout();
        if (resp != null && resp.hasTimeout()) {
            java.time.Duration timeout = resp.getTimeout();
            mLockoutDeadlineMs = Math.max(mLockoutDeadlineMs, SystemClock.elapsedRealtime() + timeout.toMillis());
            mLockPatternUtils.reportPasswordLockout(timeout, 0);
        }

        if (mCredentialType == CRED_PIN) {
            mPinBuf.setLength(0);
            refreshPinDots();
            shake(mPinShakeTarget);
        } else if (mCredentialType == CRED_PASSWORD && mPasswordInput != null) {
            mPasswordInput.setText("");
            shake(mPasswordInput);
        } else if (mCredentialType == CRED_PATTERN && mLockPatternView != null) {
            mLockPatternView.setDisplayMode(LockPatternView.DisplayMode.Wrong);
            schedulePatternClear(900L);
        }

        if (!isLockedOut()) {
            setInputEnabled(true);
            if (mErrorView != null) {
                mErrorView.setText(wrongMsg);
            }
        } else {
            updateClockAndLockout();
        }
    }

    private void setInputEnabled(boolean enabled) {
        if (mPasswordInput != null) {
            mPasswordInput.setEnabled(enabled);
        }
        if (mPasswordSubmitBtn != null) {
            mPasswordSubmitBtn.setEnabled(enabled);
        }
        if (mPinEnterBtn != null) {
            mPinEnterBtn.setEnabled(enabled);
        }
        if (mLockPatternView != null) {
            if (enabled) {
                mLockPatternView.enableInput();
            } else {
                mLockPatternView.disableInput();
            }
        }
    }

    private void checkExistingLockout() {
        try {
            long deadline = mLockPatternUtils.getLockoutEndTime(0).toMillis();
            if (deadline > SystemClock.elapsedRealtime()) {
                mLockoutDeadlineMs = deadline;
                setInputEnabled(false);
            } else {
                mLockoutDeadlineMs = 0L;
            }
        } catch (Throwable ignored) {
        }
    }

    private boolean isLockedOut() {
        return mLockoutDeadlineMs > SystemClock.elapsedRealtime();
    }

    private void updateClockAndLockout() {
        Date now = new Date();
        if (mClockView != null) {
            mClockView.setText(new SimpleDateFormat("HH:mm", Locale.getDefault()).format(now));
        }
        if (mDateView != null) {
            mDateView.setText(new SimpleDateFormat("M月d日 EEEE", Locale.CHINA).format(now));
        }
        if (mLockoutDeadlineMs > 0L) {
            long remMs = mLockoutDeadlineMs - SystemClock.elapsedRealtime();
            if (remMs > 0L) {
                long sec = (remMs + 999L) / 1000L;
                setInputEnabled(false);
                if (mErrorView != null) {
                    mErrorView.setText("尝试次数过多，请 " + sec + " 秒后重试");
                }
            } else {
                mLockoutDeadlineMs = 0L;
                setInputEnabled(true);
                if (mErrorView != null) {
                    mErrorView.setText("");
                }
            }
        }
    }

    private void shake(View target) {
        if (target == null) {
            return;
        }
        float d = dp(8);
        ObjectAnimator anim = ObjectAnimator.ofFloat(target, "translationX", 0f, -d, d, -d * 0.7f, d * 0.7f, 0f);
        ((Animator) anim).setDuration(320L);
        anim.start();
    }
}
