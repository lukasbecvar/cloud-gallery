package app.cloudgallery;

import android.Manifest;
import android.app.Activity;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.Insets;
import android.media.MediaScannerConnection;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.Handler;
import android.provider.MediaStore;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;

// android app entrypoint
public class CloudGalleryActivity extends SDLActivity
{
    // safe area = status bar, navigation bar and notch only, without the gesture margins sdl adds
    static class Surface extends SDLSurface
    {
        Surface(Context context)
        {
            super(context);
        }

        @Override
        public WindowInsets onApplyWindowInsets(View v, WindowInsets insets)
        {
            WindowInsets result = super.onApplyWindowInsets(v, insets);
            if (Build.VERSION.SDK_INT >= 30)
            {
                Insets bars = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
                SDLActivity.onNativeInsetsChanged(bars.left, bars.right, bars.top, bars.bottom);
            }
            return result;
        }
    }

    @Override
    protected String[] getLibraries()
    {
        return new String[] {"main"};
    }

    @Override
    protected SDLSurface createSDLSurface(Context context)
    {
        return new Surface(context);
    }

    // app colors of the bars, the navigation bar over the full screen viewer is dark and see-through instead
    private static int sBarsColor = 0xff000000;
    private static boolean sBarsLight = false;

    // full screen viewer: the navigation bar is shown with its controls, sdl must not hide it again
    private static boolean sNavShown = false;

    // called from native code: bars in the app background color, dark icons on a light background
    public static void setSystemBars(final int argb, final boolean light)
    {
        final Activity activity = mSingleton;
        if (activity == null)
        {
            return;
        }
        activity.runOnUiThread(() ->
        {
            Window w = activity.getWindow();
            if (w == null)
            {
                return;
            }
            sBarsColor = argb;
            sBarsLight = light;
            w.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
            w.clearFlags(WindowManager.LayoutParams.FLAG_TRANSLUCENT_STATUS | WindowManager.LayoutParams.FLAG_TRANSLUCENT_NAVIGATION);
            w.setStatusBarColor(argb);
            if (Build.VERSION.SDK_INT >= 29)
            {
                w.setNavigationBarContrastEnforced(false);
            }
            barsAppearance(w, light, View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR, Build.VERSION.SDK_INT >= 30 ? WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS : 0);
            navigationBarColors(w);
        });
    }

    // navigation bar in the app colors, over the full screen viewer dark and see-through with light icons
    private static void navigationBarColors(Window w)
    {
        boolean overPhoto = sNavShown && mFullscreenModeActive;
        w.setNavigationBarColor(overPhoto ? 0x66000000 : sBarsColor);
        barsAppearance(w, !overPhoto && sBarsLight, View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR, Build.VERSION.SDK_INT >= 30 ? WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS : 0);
    }

    // dark icons on a light bar: old flag before android 11, insets controller from it on
    private static void barsAppearance(Window w, boolean light, int oldFlag, int appearance)
    {
        if (Build.VERSION.SDK_INT >= 30)
        {
            WindowInsetsController c = w.getInsetsController();
            if (c != null)
            {
                c.setSystemBarsAppearance(light ? appearance : 0, appearance);
            }
        }
        else
        {
            View d = w.getDecorView();
            int flags = d.getSystemUiVisibility();
            d.setSystemUiVisibility(light ? (flags | oldFlag) : (flags & ~oldFlag));
        }
    }

    // called from native code: in full screen the navigation bar slides in over the photo (layout stays), or hides again
    public static void setNavigationBar(final boolean shown)
    {
        final Activity activity = mSingleton;
        if (activity == null)
        {
            return;
        }
        activity.runOnUiThread(() ->
        {
            Window w = activity.getWindow();
            if (w == null)
            {
                return;
            }
            sNavShown = shown;
            View d = w.getDecorView();
            if (mFullscreenModeActive)
            {
                d.setSystemUiVisibility(shown ? FULLSCREEN_FLAGS : (FULLSCREEN_FLAGS | HIDDEN_FLAGS));
            }
            else
            {
                d.setSystemUiVisibility(d.getSystemUiVisibility() & ~(HIDDEN_FLAGS | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY)); // a late hide must not stay outside full screen
            }
            navigationBarColors(w);
        });
    }

    private static final int FULLSCREEN_FLAGS = View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE;
    private static final int HIDDEN_FLAGS = View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.INVISIBLE;

    // bars that show in full screen hide again after 2 s, checked when it runs: the viewer may be closed by then
    private final Runnable mRehideBars = () ->
    {
        Window w = getWindow();
        if (w != null && mFullscreenModeActive && !sNavShown)
        {
            w.getDecorView().setSystemUiVisibility(FULLSCREEN_FLAGS | HIDDEN_FLAGS);
        }
    };

    // replaces the sdl handler, its delayed hide also ran after full screen ended and took the bars from the file list
    @Override
    public void onSystemUiVisibilityChange(int visibility)
    {
        Window w = getWindow();
        Handler h = w != null ? w.getDecorView().getHandler() : null;
        if (h == null)
        {
            return;
        }
        h.removeCallbacks(mRehideBars);
        final boolean barsShown = (visibility & View.SYSTEM_UI_FLAG_FULLSCREEN) == 0 || (visibility & View.SYSTEM_UI_FLAG_HIDE_NAVIGATION) == 0;
        if (mFullscreenModeActive && !sNavShown && barsShown)
        {
            h.postDelayed(mRehideBars, 2000);
        }
    }

    // called from native code on a worker thread: copies a finished file into the public Download folder (optional subfolder)
    public static boolean saveToDownloads(String source, String folder, String name, String mime)
    {
        final Activity activity = mSingleton;
        if (activity == null)
        {
            return false;
        }
        try
        {
            if (Build.VERSION.SDK_INT >= 29)
            {
                ContentResolver resolver = activity.getContentResolver();
                ContentValues values = new ContentValues();
                values.put(MediaStore.MediaColumns.DISPLAY_NAME, name);
                values.put(MediaStore.MediaColumns.MIME_TYPE, mime);
                values.put(MediaStore.MediaColumns.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS + (folder.isEmpty() ? "" : "/" + folder));
                values.put(MediaStore.MediaColumns.IS_PENDING, 1);
                Uri uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
                if (uri == null)
                {
                    return false;
                }
                try (InputStream in = new FileInputStream(source); OutputStream out = resolver.openOutputStream(uri))
                {
                    copy(in, out);
                }
                catch (Exception e)
                {
                    resolver.delete(uri, null, null);
                    return false;
                }
                values.clear();
                values.put(MediaStore.MediaColumns.IS_PENDING, 0);
                resolver.update(uri, values, null, null);
                return true;
            }
            // android 9: plain file in the public folder, needs the storage permission
            if (activity.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) != PackageManager.PERMISSION_GRANTED)
            {
                activity.runOnUiThread(() -> activity.requestPermissions(new String[] {Manifest.permission.WRITE_EXTERNAL_STORAGE}, 7301));
                return false;
            }
            File dir = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS);
            if (!folder.isEmpty())
            {
                dir = new File(dir, folder);
            }
            dir.mkdirs();
            int dot = name.lastIndexOf('.');
            String base = dot > 0 ? name.substring(0, dot) : name, ext = dot > 0 ? name.substring(dot) : "";
            File target = new File(dir, name);
            for (int i = 2; target.exists(); i++)
            {
                target = new File(dir, base + " (" + i + ")" + ext);
            }
            try (InputStream in = new FileInputStream(source); OutputStream out = new FileOutputStream(target))
            {
                copy(in, out);
            }
            MediaScannerConnection.scanFile(activity, new String[] {target.getPath()}, new String[] {mime}, null);
            return true;
        }
        catch (Exception e)
        {
            return false;
        }
    }

    private static void copy(InputStream in, OutputStream out) throws java.io.IOException
    {
        if (out == null)
        {
            throw new java.io.IOException("no output stream");
        }
        byte[] buf = new byte[256 * 1024];
        int n;
        while ((n = in.read(buf)) > 0)
        {
            out.write(buf, 0, n);
        }
    }
}
