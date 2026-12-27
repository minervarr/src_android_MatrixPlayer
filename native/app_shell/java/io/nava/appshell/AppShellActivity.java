package io.nava.appshell;

import android.app.NativeActivity;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.text.Editable;
import android.text.TextWatcher;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;

/**
 * The Java half of {@code app_shell_android}: {@link NativeActivity} plus the
 * things a purely native Android app cannot do for itself.
 *
 * <h2>Why this exists at all</h2>
 *
 * <p>Everything else in this library is C++, and {@code AndroidHost} reaches
 * the system through JNI without any Java of its own. Text input is the one
 * seam where that is not possible.
 *
 * <p>NativeActivity hands native code {@code AKEY_EVENT}s, which carry
 * keycodes, not characters. That is enough for Latin typing and useless for
 * everything else: Korean assembles jamo into syllables, Chinese and Japanese
 * choose candidates over a pinyin or romaji reading, and dictation produces no
 * key presses at all. None of that is a sequence of keystrokes, and
 * reconstructing it natively means writing an input method.
 *
 * <p>So we do not. An off-screen {@link EditText} holds the real buffer, the
 * IME edits it exactly as it would in any Android app, and a {@link
 * TextWatcher} mirrors the resulting string down to C++ after every change.
 * Composition, candidate windows, autocorrect, dictation, hardware keyboards
 * and paste all work because Android is doing them.
 *
 * <p>The field is positioned off-screen rather than made {@code GONE} or
 * zero-sized: an unfocusable or unlaid-out view is not a valid IME target, and
 * some input methods refuse to attach to one.
 *
 * <h2>Using it</h2>
 *
 * <p>Subclass it, and <strong>add a static initializer that loads your native
 * library</strong>:
 *
 * <pre>{@code
 * public class MyActivity extends AppShellActivity {
 *     static { System.loadLibrary("my_app"); }
 * }
 * }</pre>
 *
 * <p>That block is not optional and cannot live here, because only the
 * consumer knows the library's name. Without it every {@code native} method
 * below throws {@code UnsatisfiedLinkError} at runtime — even though the
 * library is already mapped into the process and the symbols are exported.
 * NativeActivity brings it up with {@code dlopen()} from its own native code,
 * which never tells the Java runtime about it, and the JVM resolves native
 * methods only against libraries it was itself asked to load. The second load
 * costs nothing: the runtime refcounts and simply registers it.
 *
 * <p>Point your Gradle module at this directory to compile it:
 *
 * <pre>{@code
 * sourceSets.main.java.srcDirs += 'path/to/app_shell/platform/android/java'
 * }</pre>
 *
 * <p>The JNI symbol names are derived from the class that DECLARES the native
 * methods, which is this one — so they resolve for any subclass, and a
 * consumer never writes JNI of its own.
 */
public class AppShellActivity extends NativeActivity {

    // ---- down-calls into C++ (see os/ime_bridge.cc) ------------------------

    /** Mirrors the IME's buffer natively. {@code cursor} is in UTF-16 units. */
    private static native void nativeOnTextChanged(String text, int cursor);

    /** The user accepted the text (IME action / Enter). */
    private static native void nativeOnTextCommitted();

    /** The IME went away without the native side asking (back gesture). */
    private static native void nativeOnKeyboardHidden();

    /**
     * How many pixels of the bottom of our window the on-screen keyboard is
     * currently covering. Zero when it is down.
     *
     * <p>The IME inset and ONLY the IME inset. The display cutout is read
     * natively instead ({@code os/safe_area.cc}), and reporting it here as well
     * would give the same number two sources that can disagree.
     *
     * <p>They are also different in kind, which is why {@code Host} keeps them
     * apart rather than summing them into one "unusable edge". A cutout is
     * glass: a hole through the display, there on every frame, that no API can
     * remove. A keyboard is software: it comes, it goes, and it only ever eats
     * the bottom. Merge them and you get a choice of two bugs — a permanent
     * dead strip along the bottom once the keyboard has been up once, or a
     * camera notch that stops being avoided the moment it goes down.
     *
     * <p>System bars contribute to neither: they are hidden rather than avoided
     * (see {@code platform/android/fullscreen.hh}), and insetting for a bar
     * that is not on screen just wastes the strip.
     */
    private static native void nativeOnImeInset(int bottom);

    private EditText input_;
    private boolean  suppress_;   // guards the echo while native sets the text

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);

        maybeRequestHdrColorMode();

        // Keep our own surface from being resized or panned when the IME opens.
        // The app draws its own layout and moves the focused field itself,
        // using the imeBottom inset above; letting the window manager also pan
        // would apply the correction twice.
        getWindow().setSoftInputMode(
                WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING);

        input_ = new EditText(this);
        input_.setFocusable(true);
        input_.setFocusableInTouchMode(true);
        // Off-screen, not invisible: see the class comment.
        input_.setLayoutParams(new ViewGroup.LayoutParams(1, 1));
        input_.setX(-100.0f);
        input_.setY(-100.0f);
        input_.setGravity(Gravity.TOP);
        input_.setBackgroundColor(0);
        // NO_FULLSCREEN keeps the IME from replacing the screen with its own
        // extract editor in landscape, which would cover the app entirely.
        input_.setImeOptions(EditorInfo.IME_ACTION_SEARCH
                | EditorInfo.IME_FLAG_NO_FULLSCREEN);
        input_.setSingleLine(true);

        addContentView(input_, input_.getLayoutParams());

        input_.addTextChangedListener(new TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) {}
            @Override public void onTextChanged(CharSequence s, int a, int b, int c) {}

            @Override
            public void afterTextChanged(Editable e) {
                // suppress_ breaks the loop when showKeyboard() seeds the field:
                // setText() fires this watcher, which would report the text
                // back down as if the user had typed it.
                if (suppress_) return;
                nativeOnTextChanged(e.toString(), input_.getSelectionEnd());
            }
        });

        input_.setOnEditorActionListener((v, actionId, ev) -> {
            if (actionId == EditorInfo.IME_ACTION_SEARCH
                    || actionId == EditorInfo.IME_ACTION_DONE
                    || actionId == EditorInfo.IME_ACTION_GO) {
                nativeOnTextCommitted();
                return true;
            }
            return false;
        });

        // Back while the IME is up dismisses the IME rather than the activity,
        // and the native side has to learn that its field lost the keyboard —
        // nothing else tells it.
        input_.setOnKeyListener((v, keyCode, ev) -> {
            if (keyCode == KeyEvent.KEYCODE_BACK && ev.getAction() == KeyEvent.ACTION_UP) {
                nativeOnKeyboardHidden();
            }
            return false;
        });

        // Pushed rather than polled: the native side would otherwise need a JNI
        // round trip every frame to ask whether the keyboard had moved.
        final View root = getWindow().getDecorView();
        root.setOnApplyWindowInsetsListener((v, insets) -> {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                nativeOnImeInset(insets.getInsets(WindowInsets.Type.ime()).bottom);
            }
            // Before API 30 there is no way to ask for the IME inset on its
            // own — getSystemWindowInsets returns one merged rectangle that
            // also contains the bars and the cutout, and subtracting a guess
            // for those would be worse than reporting nothing. The keyboard
            // simply overlaps on those releases, which is what every app did
            // before WindowInsets.Type existed.
            return v.onApplyWindowInsets(insets);
        });
    }

    // ---- up-calls FROM C++ -------------------------------------------------
    //
    // Everything here is marshalled to the UI thread, because every View,
    // Window and InputMethodManager method below requires it and the caller is
    // the native app thread. Everything that needs no UI thread (display, clipboard,
    // intent data, MediaStore, URLs) is plain JNI in activity_sys.cc.

    /** Opens the IME, seeding it with the field's current contents. */
    @SuppressWarnings("unused")
    public void showKeyboard(final String initialText, final int cursorUnits) {
        runOnUiThread(() -> {
            suppress_ = true;
            input_.setText(initialText == null ? "" : initialText);
            int len = input_.getText().length();
            input_.setSelection(cursorUnits < 0 || cursorUnits > len ? len : cursorUnits);
            suppress_ = false;

            input_.requestFocus();
            InputMethodManager imm =
                    (InputMethodManager) getSystemService(INPUT_METHOD_SERVICE);
            if (imm != null) imm.showSoftInput(input_, InputMethodManager.SHOW_IMPLICIT);
        });
    }

    @SuppressWarnings("unused")
    public void hideKeyboard() {
        runOnUiThread(() -> {
            InputMethodManager imm =
                    (InputMethodManager) getSystemService(INPUT_METHOD_SERVICE);
            if (imm != null) imm.hideSoftInputFromWindow(input_.getWindowToken(), 0);
            input_.clearFocus();
        });
    }

    /**
     * Name of the {@code <meta-data>} an app sets to ask for an HDR window.
     *
     * <pre>{@code
     * <meta-data android:name="io.nava.appshell.HDR" android:value="true" />
     * }</pre>
     */
    private static final String HDR_META = "io.nava.appshell.HDR";

    private static final String TAG = "AppShell";

    /**
     * Asks the window manager for an HDR colour mode, if — and only if — the
     * consumer opted in through the manifest.
     *
     * <p><strong>Opt-in, never inferred.</strong> An HDR window is not free:
     * on many devices it forces the panel into a different, more
     * power-hungry mode for as long as it is up, and an app whose content is
     * ordinary SDR gains nothing for that cost. So the default is off and
     * stays off, and every existing consumer of this library sees no change
     * whatsoever.
     *
     * <p><strong>This must happen in {@code onCreate}</strong>, before the
     * NativeActivity's surface exists. The colour mode is a property of the
     * window, and the set of {@code VkSurfaceFormatKHR} pairs a driver
     * enumerates for a surface can depend on it — asking afterwards means the
     * native side has already chosen a format from a list that did not
     * include the HDR ones.
     *
     * <p>This is a request, not a guarantee. {@code setColorMode} is silent
     * about refusal, and a device may honour it, ignore it, or honour it only
     * while the app is in the foreground. Nothing here reports success;
     * native code must ask the surface what it actually got rather than
     * assume this worked.
     */
    private void maybeRequestHdrColorMode() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return;
        try {
            Bundle meta = getPackageManager().getActivityInfo(
                    getComponentName(), PackageManager.GET_META_DATA).metaData;
            if (meta == null || !meta.getBoolean(HDR_META, false)) {
                Log.i(TAG, "HDR colour mode NOT requested (no " + HDR_META + " meta-data)");
                return;
            }
            getWindow().setColorMode(ActivityInfo.COLOR_MODE_HDR);
            // Logged because it is otherwise UNOBSERVABLE. setColorMode returns
            // nothing and reports no refusal, so without this line there is no
            // way to tell "we never asked" from "we asked and were ignored" --
            // and those want opposite fixes.
            Log.i(TAG, "HDR colour mode requested (COLOR_MODE_HDR)");
        } catch (Exception e) {
            // A missing entry, a renamed component, an OEM that throws from
            // setColorMode: all mean "no HDR window", which is a state the
            // native side already has to handle because the request can be
            // refused silently anyway.
        }
    }

    /**
     * Ask the system to hold this activity at a particular orientation.
     *
     * <p>{@code mode} is an {@link ActivityInfo} {@code SCREEN_ORIENTATION_*}
     * constant, passed through unchanged — the caller is native code that
     * already knows which one it wants, and translating an enum here would
     * only mean maintaining the same table twice.
     * {@code SCREEN_ORIENTATION_UNSPECIFIED} (-1) hands control back to the
     * user's own rotation setting, which is what an app should do when it has
     * no opinion.
     *
     * <p>A REQUEST. The system may decline it — a foldable's outer display, a
     * freeform or split-screen window, or a device policy can all override
     * what an activity asks for — so nothing may depend on it having taken
     * effect. It is also why this returns nothing: the honest answer arrives
     * later, as a configuration change, and the caller sees it as a resize
     * like any other.
     *
     * <p>Marshalled to the UI thread. {@code setRequestedOrientation} is not
     * safe to call from the native app thread, and the caller here is a native
     * up-call that always is on it.
     */
    @SuppressWarnings("unused")
    public void requestOrientation(final int mode) {
        try {
            runOnUiThread(new Runnable() {
                @Override public void run() {
                    try {
                        setRequestedOrientation(mode);
                    } catch (Exception e) {
                        Log.w(TAG, "setRequestedOrientation(" + mode + ") refused", e);
                    }
                }
            });
        } catch (Exception e) {
            // An activity already finishing has no live UI thread to post to.
            Log.w(TAG, "requestOrientation(" + mode + ") could not be posted", e);
        }
    }

    /**
     * Keep the panel lit while native code is in a long job. Window flags
     * belong to the UI thread; the native caller may be the glue thread.
     */
    @SuppressWarnings("unused")
    public void setKeepScreenOn(final boolean on) {
        runOnUiThread(() -> {
            if (on) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            else    getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        });
    }
}
