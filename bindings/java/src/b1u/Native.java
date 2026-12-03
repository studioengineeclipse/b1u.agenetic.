package b1u;

/**
 * The JNI entry points (bindings/java/native/b1u_jni.c). Handles are C pointers; Engine and
 * Synth own them and never pass a freed one. Text crosses as UTF-8 bytes.
 *
 * The library is loaded from the system property {@code b1u.jni} (a path to libb1u_jni.so)
 * when set, else as {@code b1u_jni} from {@code java.library.path}.
 */
final class Native {
    static {
        String path = System.getProperty("b1u.jni");
        if (path != null && !path.isEmpty()) System.load(new java.io.File(path).getAbsolutePath());
        else System.loadLibrary("b1u_jni");
    }

    private Native() {}

    static native byte[] version();

    static native long engineNew(int w, int h, int threads);
    static native void engineFree(long e);
    static native int engineWidth(long e);
    static native int engineHeight(long e);
    static native void enginePrompt(long e, byte[] prompt, long seed);
    static native void engineScene(long e, byte[] b1s);
    static native byte[] engineSceneText(long e);
    static native byte[] engineScenePrompt(long e);
    static native int engineFrameAt(long e, float t);
    static native void engineRender(long e, float t, int frame, byte[] rgb);
    static native void engineDetach(long e);

    static native int synthOptionCount();
    static native double[] synthDefaults();
    static native long synthLoad(byte[] path, double[] opts);
    static native long synthLoadText(byte[] path, byte[] options);
    static native int videoFrames(float duration, float fps);
    static native float videoTime(int frame, float fps);
    static native void synthFree(long s);
    static native long synthAttach(long e, long proto, byte[] prompt, long seed);
    static native void synthRetarget(long view, byte[] prompt, long seed);
    static native double[] synthStats(long view);
}
