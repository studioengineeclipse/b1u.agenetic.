package b1u;

import java.awt.image.BufferedImage;
import java.lang.ref.Cleaner;
import java.nio.charset.StandardCharsets;

/**
 * A B1U engine: content (a prompt or a .b1s scene) rendered on the atom fabric, optionally
 * with its final pixels generated from a corpus ({@link #attach(Synth)}).
 *
 * <p>Same inputs, same pixels: {@code render(t)} after {@code prompt(p, seed)} is
 * {@code b1u render p --seed seed -t t} with the same size, byte for byte, with or without
 * a corpus, for any fabric thread count and from any Java thread.
 *
 * <p>An Engine is used by one thread at a time (its methods synchronise, so sharing one
 * serialises the callers). Use one engine per thread for parallel work: engines are
 * independent, and any number of them may share one Synth.
 */
public final class Engine implements AutoCloseable {
    private static final Cleaner CLEANER = Cleaner.create();

    /* what native memory an engine holds, freed by close() or, if it was never closed, by
     * the cleaner once the Engine is unreachable */
    private static final class State implements Runnable {
        long handle;
        Synth synth;

        @Override
        public synchronized void run() {
            if (handle != 0) Native.engineFree(handle); /* frees an attached view too */
            handle = 0;
            if (synth != null) synth.release();
            synth = null;
        }
    }

    private final State state = new State();
    private final Cleaner.Cleanable cleanable;
    private final int width, height;
    private byte[] prompt; /* UTF-8; for the synthesiser's caption ranking */
    private long seed;
    private long view;

    public Engine(int width, int height, int threads) {
        state.handle = Native.engineNew(width, height, threads);
        this.width = width;
        this.height = height;
        cleanable = CLEANER.register(this, state);
    }

    private long h() {
        if (state.handle == 0) throw new IllegalStateException("engine is closed");
        return state.handle;
    }

    public int width() { return width; }

    public int height() { return height; }

    /** content from a prompt, as {@code b1u render "prompt" --seed seed} */
    public synchronized Engine prompt(String prompt, long seed) {
        byte[] p = prompt.getBytes(StandardCharsets.UTF_8);
        Native.enginePrompt(h(), p, seed);
        this.prompt = p;
        this.seed = seed;
        if (view != 0) Native.synthRetarget(view, p, seed);
        return this;
    }

    /**
     * content from a .b1s scene (what {@code b1u scene} writes, or the Ruby scene DSL), as
     * {@code b1u render --scene file.b1s}; the corpus ranks by the scene's own prompt
     */
    public synchronized Engine scene(String b1s) {
        Native.engineScene(h(), b1s.getBytes(StandardCharsets.UTF_8));
        this.prompt = Native.engineScenePrompt(h());
        this.seed = 0; /* the CLI's default seed */
        if (view != 0) Native.synthRetarget(view, prompt, seed);
        return this;
    }

    /** the current scene as .b1s text, or null for a raw program */
    public synchronized String sceneText() {
        byte[] t = Native.engineSceneText(h());
        return t == null ? null : new String(t, StandardCharsets.UTF_8);
    }

    /** the frame number of time t on the scene's own timeline (t x its fps) */
    public synchronized int frameAt(float t) {
        return Native.engineFrameAt(h(), t);
    }

    /** the still at time t: RGB8, row-major, width*height*3 bytes */
    public synchronized byte[] render(float t) {
        return render(t, frameAt(t));
    }

    /** frame {@code frame} at time t; consecutive frame numbers continue a video (the synth field carries over) */
    public synchronized byte[] render(float t, int frame) {
        byte[] rgb = new byte[width * height * 3];
        Native.engineRender(h(), t, frame, rgb);
        return rgb;
    }

    /** frames in a video of this duration, as {@code b1u video -d duration --fps fps} makes it */
    public static int videoFrames(float duration, float fps) {
        return Native.videoFrames(duration, fps);
    }

    /** the time of video frame {@code frame}, in single precision as the CLI computes it */
    public static float videoTime(int frame, float fps) {
        return Native.videoTime(frame, fps);
    }

    /**
     * the frames of {@code b1u video ... -d duration --fps fps}, rendered in order as they are
     * iterated: frame i is {@code render(videoTime(i, fps), i)}
     */
    public Iterable<byte[]> video(float duration, float fps) {
        int n = videoFrames(duration, fps);
        return () -> new java.util.Iterator<>() {
            int i;

            @Override
            public boolean hasNext() {
                return i < n;
            }

            @Override
            public byte[] next() {
                if (i >= n) throw new java.util.NoSuchElementException();
                byte[] f = render(videoTime(i, fps), i);
                i++;
                return f;
            }
        };
    }

    /** the still at time t as an image */
    public BufferedImage image(float t) {
        return toImage(render(t), width, height);
    }

    public static BufferedImage toImage(byte[] rgb, int w, int h) {
        BufferedImage im = new BufferedImage(w, h, BufferedImage.TYPE_INT_RGB);
        int[] px = new int[w * h];
        for (int i = 0; i < px.length; i++)
            px[i] = (rgb[i * 3] & 255) << 16 | (rgb[i * 3 + 1] & 255) << 8 | (rgb[i * 3 + 2] & 255);
        im.setRGB(0, 0, w, h, px, 0, w);
        return im;
    }

    /**
     * generate every frame's final pixels from the synth's corpus, as {@code --corpus} does.
     * The engine gets a synthesiser of its own over the shared corpus, seeded and ranked for
     * this engine's content (and re-targeted when the content changes).
     */
    public synchronized Engine attach(Synth synth) {
        long proto = synth.acquire();
        Synth old;
        synchronized (state) {
            view = Native.synthAttach(h(), proto, prompt, seed); /* frees a previous view */
            old = state.synth;
            state.synth = synth;
        }
        if (old != null) old.release();
        return this;
    }

    public synchronized Engine detach() {
        Synth old;
        synchronized (state) {
            Native.engineDetach(h());
            view = 0;
            old = state.synth;
            state.synth = null;
        }
        if (old != null) old.release();
        return this;
    }

    /** statistics of the last synthesised frame (null without a corpus) */
    public synchronized Synth.Stats synthStats() {
        if (view == 0) return null;
        double[] v = Native.synthStats(view);
        return new Synth.Stats(v[0], v[1], v[2], v[3]);
    }

    public static String version() {
        return new String(Native.version(), StandardCharsets.UTF_8);
    }

    @Override
    public synchronized void close() {
        view = 0;
        cleanable.clean();
    }
}
