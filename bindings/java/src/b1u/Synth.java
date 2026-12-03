package b1u;

import java.nio.charset.StandardCharsets;
import java.nio.file.Path;

/**
 * A learned corpus (.b1w, from {@code b1u learn}) and the options B1U SYNTH generates with.
 * One Synth serves any number of engines, on any threads: each engine attached to it gets a
 * synthesiser of its own over the shared, read-only corpus (as {@code b1u serve} does).
 *
 * <p>Closing a Synth that engines still use is safe: the corpus is freed when the last of
 * them detaches or closes. No new engine can attach once it is closed.
 */
public final class Synth implements AutoCloseable {
    /** SYNTH options; {@link #defaults()} are the library's defaults (see include/b1u/synth.h) */
    public static final class Options {
        public int k, rounds, roundsCont, passes, blur, levels, threads;
        public float structure, coherence, chroma, guideMix, sharp, place, subject, grade, energy, anchor, cut, plate;
        public boolean fillHoles;

        private Options() {}

        public static Options defaults() {
            double[] v = Native.synthDefaults();
            Options o = new Options();
            o.k = (int) v[0]; o.rounds = (int) v[1]; o.roundsCont = (int) v[2]; o.passes = (int) v[3];
            o.structure = (float) v[4]; o.blur = (int) v[5]; o.coherence = (float) v[6]; o.chroma = (float) v[7];
            o.guideMix = (float) v[8]; o.sharp = (float) v[9]; o.levels = (int) v[10]; o.place = (float) v[11];
            o.subject = (float) v[12]; o.grade = (float) v[13]; o.energy = (float) v[14]; o.anchor = (float) v[15];
            o.cut = (float) v[16]; o.fillHoles = v[17] != 0; o.plate = (float) v[18]; o.threads = (int) v[19];
            return o;
        }

        /* the order of b1u_jni.c's O_* indices; the seed (last) is each engine's own */
        double[] toArray() {
            double[] v = {k, rounds, roundsCont, passes, structure, blur, coherence, chroma, guideMix, sharp, levels, place,
                          subject, grade, energy, anchor, cut, fillHoles ? 1 : 0, plate, threads, 1};
            if (v.length != Native.synthOptionCount()) throw new IllegalStateException("synth option layout mismatch");
            return v;
        }
    }

    /** statistics of an engine's last synthesised frame */
    public record Stats(double meanPatchError, double coherence, double coherenceDetail, double ms) {}

    private long handle;
    private int users;
    private boolean closed;

    private Synth(long handle) {
        this.handle = handle;
    }

    public static Synth load(Path corpus, Options options) {
        return new Synth(Native.synthLoad(corpus.toString().getBytes(StandardCharsets.UTF_8), options.toArray()));
    }

    /**
     * a corpus with options as the CLI spells them, e.g. {@code "--k 2 --grade 0 --fill-holes"}
     * (null: the defaults). They are parsed by the library, as the CLI parses them, so a bad
     * option fails with the CLI's own message.
     */
    public static Synth load(Path corpus, String options) {
        return new Synth(Native.synthLoadText(corpus.toString().getBytes(StandardCharsets.UTF_8),
                                              options == null ? null : options.getBytes(StandardCharsets.UTF_8)));
    }

    synchronized long acquire() {
        if (closed) throw new IllegalStateException("synth is closed");
        users++;
        return handle;
    }

    synchronized void release() {
        if (--users == 0 && closed) free();
    }

    private void free() {
        Native.synthFree(handle);
        handle = 0;
    }

    public synchronized boolean isClosed() {
        return closed;
    }

    @Override
    public synchronized void close() {
        if (closed) return;
        closed = true;
        if (users == 0) free();
    }
}
