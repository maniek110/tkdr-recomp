package org.tkdr.recomp;

import org.libsdl.app.SDLActivity;

/**
 * tkdr activity: SDL2's SDLActivity, with two twists:
 *  - SDL2 is linked statically into libmain.so, so only "main" is loaded;
 *  - Back (button or gesture) toggles the in-game settings instead of closing the app.
 */
public class TkdrActivity extends SDLActivity {
    /** Implemented in runtime/android/android_main.c; raises a flag read by the game loop. */
    public static native void nativeBack();

    @Override
    protected String[] getLibraries() {
        return new String[] { "main" };
    }

    @Override
    public void onBackPressed() {
        nativeBack();
    }
}
