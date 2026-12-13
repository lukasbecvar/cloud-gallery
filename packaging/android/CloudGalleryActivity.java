package app.cloudgallery;

import android.app.Activity;
import android.content.Context;
import android.graphics.Insets;
import android.os.Build;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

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
            w.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
            w.clearFlags(WindowManager.LayoutParams.FLAG_TRANSLUCENT_STATUS | WindowManager.LayoutParams.FLAG_TRANSLUCENT_NAVIGATION);
            w.setStatusBarColor(argb);
            w.setNavigationBarColor(argb);
            if (Build.VERSION.SDK_INT >= 29)
            {
                w.setNavigationBarContrastEnforced(false);
            }
            if (Build.VERSION.SDK_INT >= 30)
            {
                WindowInsetsController c = w.getInsetsController();
                if (c != null)
                {
                    int mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                    c.setSystemBarsAppearance(light ? mask : 0, mask);
                }
            }
            else
            {
                View d = w.getDecorView();
                int mask = View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
                int flags = d.getSystemUiVisibility();
                d.setSystemUiVisibility(light ? (flags | mask) : (flags & ~mask));
            }
        });
    }
}
