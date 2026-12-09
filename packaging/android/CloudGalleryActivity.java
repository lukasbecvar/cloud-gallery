package app.cloudgallery;

import org.libsdl.app.SDLActivity;

// android app entrypoint
public class CloudGalleryActivity extends SDLActivity
{
    @Override
    protected String[] getLibraries()
    {
        return new String[] {"main"};
    }
}
