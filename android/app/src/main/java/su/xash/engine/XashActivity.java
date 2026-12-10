package su.xash.engine;

import android.annotation.SuppressLint;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.res.AssetManager;
import android.graphics.Matrix;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings.Secure;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.DisplayCutout;
import android.view.WindowManager;
import android.widget.RelativeLayout;

import org.libsdl.app.SDLActivity;

import su.xash.engine.util.CrashReports;
import su.xash.engine.util.Prefs;
import su.xash.engine.util.SoftKeyboardPan;

import java.io.File;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

public class XashActivity extends SDLActivity {
	private boolean mUseVolumeKeys;
	private volatile float[] mWindowInsets = new float[4];
	private String mPackageName;
	private static final String TAG = "XashActivity";

	// fixed render size requested with -width/-height, 0 when the native size is used
	private volatile int mRenderWidth;
	private volatile int mRenderHeight;

	// -notouchhistory turns off the extra touch samples, see dispatchTouchHistory
	private boolean mNoTouchHistory;

	private static int parseIntArg(String argv, String name) {
		String[] tokens = argv.trim().split("\\s+");
		for (int i = 0; i + 1 < tokens.length; i++) {
			if (tokens[i].equals(name)) {
				try {
					return Integer.parseInt(tokens[i + 1]);
				} catch (NumberFormatException e) {
					return 0;
				}
			}
		}
		return 0;
	}

	// Render into a fixed size surface (-width/-height) and let Android stretch it to the whole screen.
	// A size picked in the game's video menu is remembered and wins over the command line.
	private void applyFixedRenderSize() {
		if (mSurface == null) return;

		int w = 0, h = 0;

		SharedPreferences prefs = getSharedPreferences("xash_preferences", MODE_PRIVATE);
		if (prefs.getBoolean("render_size_set", false)) {
			w = prefs.getInt("render_width", 0);
			h = prefs.getInt("render_height", 0);
		} else {
			String argv = getIntent().getStringExtra("argv");
			if (argv == null) return;

			w = parseIntArg(argv, "-width");
			h = parseIntArg(argv, "-height");
		}

		if (w < 320 || h < 200) return;

		mRenderWidth = w;
		mRenderHeight = h;

		// SDL adds the surface with wrap_content, which would shrink the view to the fixed size
		mSurface.setLayoutParams(new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
		mSurface.getHolder().setFixedSize(w, h);
	}

	// Called by the engine (video menu, vid_setmode) to change the render size while the game runs.
	// 0x0 goes back to the native size. SDL gets the new surface size and sends a resize event,
	// so the window and the GL context stay alive.
	private void setRenderSize(final int w, final int h) {
		getSharedPreferences("xash_preferences", MODE_PRIVATE).edit()
			.putBoolean("render_size_set", true)
			.putInt("render_width", w)
			.putInt("render_height", h)
			.apply();

		runOnUiThread(new Runnable() {
			@Override
			public void run() {
				if (mSurface == null) return;

				if (w >= 320 && h >= 200) {
					mRenderWidth = w;
					mRenderHeight = h;
					mSurface.setLayoutParams(new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
					mSurface.getHolder().setFixedSize(w, h);
				} else {
					mRenderWidth = 0;
					mRenderHeight = 0;
					mSurface.getHolder().setSizeFromLayout();
				}
			}
		});
	}

	// Touch and mouse positions arrive in real screen pixels, SDL expects them in render surface pixels.
	private MotionEvent scaleToRenderSize(MotionEvent ev) {
		if (mRenderWidth <= 0 || mSurface == null) return null;

		// only touch and mouse positions, not joysticks or relative mouse movement
		if ((ev.getSource() & InputDevice.SOURCE_CLASS_POINTER) == 0) return null;

		int vw = mSurface.getWidth(), vh = mSurface.getHeight();
		if (vw <= 0 || vh <= 0 || (vw == mRenderWidth && vh == mRenderHeight)) return null;

		int[] loc = new int[2];
		mSurface.getLocationInWindow(loc);

		Matrix m = new Matrix();
		m.postTranslate(-loc[0], -loc[1]);
		m.postScale((float) mRenderWidth / vw, (float) mRenderHeight / vh);
		m.postTranslate(loc[0], loc[1]);

		MotionEvent copy = MotionEvent.obtain(ev);
		copy.transform(m);
		return copy;
	}

	// Android reads the finger several times between two frames and hands all of it over in one
	// event, but SDL only looks at the newest position. The older ones are sent first, as moves of
	// their own, so the game gets every sample the screen produced (like a mouse with a higher
	// polling rate). The total movement is the same, it arrives in smaller and more exact steps.
	private void dispatchTouchHistory(MotionEvent ev) {
		if (mNoTouchHistory) return;
		if (ev.getActionMasked() != MotionEvent.ACTION_MOVE) return;
		if (!ev.isFromSource(InputDevice.SOURCE_TOUCHSCREEN)) return;

		int history = ev.getHistorySize();
		if (history <= 0) return;

		int pointers = ev.getPointerCount();
		MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[pointers];
		MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[pointers];

		for (int i = 0; i < pointers; i++) {
			props[i] = new MotionEvent.PointerProperties();
			ev.getPointerProperties(i, props[i]);
			coords[i] = new MotionEvent.PointerCoords();
		}

		// if the game stalled for long, the oldest samples are not worth sending
		for (int h = Math.max(0, history - 64); h < history; h++) {
			for (int i = 0; i < pointers; i++)
				ev.getHistoricalPointerCoords(i, h, coords[i]);

			MotionEvent sample = MotionEvent.obtain(ev.getDownTime(), ev.getHistoricalEventTime(h),
				MotionEvent.ACTION_MOVE, pointers, props, coords, ev.getMetaState(), ev.getButtonState(),
				ev.getXPrecision(), ev.getYPrecision(), ev.getDeviceId(), ev.getEdgeFlags(),
				ev.getSource(), ev.getFlags());

			try {
				super.dispatchTouchEvent(sample);
			} finally {
				sample.recycle();
			}
		}
	}

	@Override
	public boolean dispatchTouchEvent(MotionEvent ev) {
		MotionEvent scaled = scaleToRenderSize(ev);
		MotionEvent event = scaled != null ? scaled : ev;

		try {
			dispatchTouchHistory(event);
			return super.dispatchTouchEvent(event);
		} finally {
			if (scaled != null) scaled.recycle();
		}
	}

	@Override
	public boolean dispatchGenericMotionEvent(MotionEvent ev) {
		MotionEvent scaled = scaleToRenderSize(ev);
		if (scaled == null) return super.dispatchGenericMotionEvent(ev);
		try {
			return super.dispatchGenericMotionEvent(scaled);
		} finally {
			scaled.recycle();
		}
	}

	@Override
	protected void onCreate(Bundle savedInstanceState) {
		super.onCreate(savedInstanceState);

		applyFixedRenderSize();

		String launchArgs = getIntent().getStringExtra("argv");
		mNoTouchHistory = launchArgs != null && launchArgs.contains("-notouchhistory");

		setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
		if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
			//getWindow().addFlags(WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES);
			getWindow().getAttributes().layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
		}

		SoftKeyboardPan.assistActivity(this);

		// mSurface is null if SDL failed to start and shows its error dialog
		if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P && mSurface != null) {
			mSurface.setOnApplyWindowInsetsListener((view, insets) -> {
				updateWindowInsets(view, insets);
				return insets;
			});
			mSurface.addOnLayoutChangeListener((view, l, t, r, b, ol, ot, or, ob) ->
				updateWindowInsets(view, view.getRootWindowInsets()));
			mSurface.requestApplyInsets();
		}
	}

	// JNI reads a snapshot; all View access stays on Android's UI thread.
	private float[] getWindowInsets() {
		return mWindowInsets;
	}

	private void updateWindowInsets(View surface, WindowInsets insets) {
		if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P)
			return;

		if (insets == null || surface.getWidth() <= 0 || surface.getHeight() <= 0)
			return;

		// Only the display cutout: system bars are hidden in immersive mode and reporting them while they're swiped in would shift the whole layout.
		int left = 0, top = 0, right = 0, bottom = 0;
		DisplayCutout cutout = insets.getDisplayCutout();
		if (cutout != null) {
			left = cutout.getSafeInsetLeft();
			top = cutout.getSafeInsetTop();
			right = cutout.getSafeInsetRight();
			bottom = cutout.getSafeInsetBottom();
		}
		float width = surface.getWidth(), height = surface.getHeight();
		mWindowInsets = new float[] { left / width, top / height, right / width, bottom / height };
	}

	@Override
	public void onDestroy() {
		super.onDestroy();

		// Now that we don't exit from native code, we need to exit here, resetting
		// application state (actually global variables that we don't cleanup on exit)
		//
		// When the issue with global variables will be resolved, remove that exit() call
		System.exit(0);
	}

	@Override
	protected String[] getLibraries() {
		return new String[]{"SDL2", "xash"};
	}

	@SuppressLint("HardwareIds")
	private String getAndroidID() {
		return Secure.getString(getContentResolver(), Secure.ANDROID_ID);
	}

	@SuppressLint("ApplySharedPref")
	private void saveAndroidID(String id) {
		getSharedPreferences("xash_preferences", MODE_PRIVATE).edit().putString("xash_id", id).commit();
	}

	private String loadAndroidID() {
		return getSharedPreferences("xash_preferences", MODE_PRIVATE).getString("xash_id", "");
	}

	@Override
	public String getCallingPackage() {
		if (mPackageName != null) {
			return mPackageName;
		}

		return super.getCallingPackage();
	}

	private AssetManager getAssets(boolean isEngine) {
		AssetManager am = null;

		if (isEngine) {
			am = getAssets();
		} else {
			try {
				am = getPackageManager().getResourcesForApplication(getCallingPackage()).getAssets();
			} catch (Exception e) {
				Log.e(TAG, "Unable to load mod assets!");
				e.printStackTrace();
			}
		}

		return am;
	}

	private String[] getAssetsList(boolean isEngine, String path) {
		AssetManager am = getAssets(isEngine);

		try {
			return am.list(path);
		} catch (Exception e) {
			e.printStackTrace();
		}

		return new String[]{};
	}

	@Override
	public boolean dispatchKeyEvent(KeyEvent event) {
		if (SDLActivity.mBrokenLibraries) {
			return false;
		}

		int keyCode = event.getKeyCode();
		if (!mUseVolumeKeys) {
			if (keyCode == KeyEvent.KEYCODE_VOLUME_DOWN || keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_CAMERA || keyCode == KeyEvent.KEYCODE_ZOOM_IN || keyCode == KeyEvent.KEYCODE_ZOOM_OUT) {
				return false;
			}
		}

		return getWindow().superDispatchKeyEvent(event);
	}

	private static void appendStringExtra(StringBuilder sb, Intent intent, String key) {
		String value = intent.getStringExtra(key);
		if (value != null)
			sb.append("  ").append(key).append(" = ").append(value).append('\n');
	}

	// record intent info, so that it could be consumed later for crash reporting
	private void recordLaunchInfo() {
		// do not overwrite current launch info with pending crash log, shouldn't happen but might
		File pendingCrash = new File(getFilesDir(), "crashes/" + CrashReports.STACKTRACE_NAME);
		if (pendingCrash.exists() && pendingCrash.length() > 0)
			return;

		// write Android version, fingerprint, supported abis, etc
		CrashReports.writeSystemInfo(this);

		// now create intent info and pass it to crash reporting
		Intent intent = getIntent();
		if (intent == null)
			return;
		StringBuilder sb = new StringBuilder();
		sb.append("Action: ").append(intent.getAction()).append('\n');
		sb.append("Data: ").append(intent.getDataString()).append('\n');
		sb.append("Calling package: ").append(getCallingPackage()).append('\n');
		sb.append("Extras:\n");
		// only write intent extras that we care about
		appendStringExtra(sb, intent, "gamedir");
		appendStringExtra(sb, intent, "gamelibdir");
		appendStringExtra(sb, intent, "pakfile");
		appendStringExtra(sb, intent, "basedir");
		appendStringExtra(sb, intent, "package");
		appendStringExtra(sb, intent, "argv");
		sb.append("  usevolume = ").append(intent.getBooleanExtra("usevolume", false)).append('\n');
		String[] env = intent.getStringArrayExtra("env");
		if (env != null)
			sb.append("  env = ").append(Arrays.toString(env)).append('\n');
		CrashReports.writeIntentInfo(this, sb.toString());
	}

	// TODO: REMOVE LATER, temporary launchers support?
	@Override
	protected String[] getArguments() {
		File crashDir = new File(getFilesDir(), "crashes");
		crashDir.mkdirs();
		nativeSetenv("XASH3D_CRASH_DIR", crashDir.getAbsolutePath());

		recordLaunchInfo();

		String gamedir = getIntent().getStringExtra("gamedir");
		if (gamedir == null) gamedir = "valve";
		nativeSetenv("XASH3D_GAME", gamedir);

		String gamelibdir = getIntent().getStringExtra("gamelibdir");
		if (gamelibdir != null) nativeSetenv("XASH3D_GAMELIBDIR", gamelibdir);

		String rodir = System.getenv("XASH3D_RODIR");
		if (rodir == null) {
			// FIXME: we are using rodir as a supplier for downloaded game libraries
			rodir = getFilesDir().getAbsolutePath() + "/gamelibs";
			nativeSetenv("XASH3D_RODIR", rodir);
		}
		Log.i(TAG, "XASH3D_RODIR = " + rodir);

		String pakfile = getIntent().getStringExtra("pakfile");
		if (pakfile != null) nativeSetenv("XASH3D_EXTRAS_PAK2", pakfile);

		// Not started from the library, use the location from settings
		String basedir = getIntent().getStringExtra("basedir");
		if (basedir == null) {
			basedir = Prefs.getGamePath(this).getAbsolutePath();
		}
		nativeSetenv("XASH3D_BASEDIR", basedir);

		mUseVolumeKeys = getIntent().getBooleanExtra("usevolume", false);
		mPackageName = getIntent().getStringExtra("package");

		String[] env = getIntent().getStringArrayExtra("env");
		if (env != null) {
			for (int i = 0; i < env.length; i += 2)
				nativeSetenv(env[i], env[i + 1]);
		}

		String argv = getIntent().getStringExtra("argv");
		if (argv == null) argv = "-console -log";

		String[] args = argv.split(" ");

		// tell the engine the real screen size, so it can compute the FOV for it
		if (parseIntArg(argv, "-dispwidth") == 0) {
			int vw = mSurface != null ? mSurface.getWidth() : 0;
			int vh = mSurface != null ? mSurface.getHeight() : 0;
			if (vw <= 0 || vh <= 0) {
				DisplayMetrics dm = new DisplayMetrics();
				getWindowManager().getDefaultDisplay().getRealMetrics(dm);
				vw = dm.widthPixels;
				vh = dm.heightPixels;
			}

			List<String> list = new ArrayList<>(Arrays.asList(args));
			list.add("-dispwidth");
			list.add(String.valueOf(vw));
			list.add("-dispheight");
			list.add(String.valueOf(vh));
			args = list.toArray(new String[0]);
		}

		return args;
	}
}
