// Tests for the Java binding, against the real CLI.
//   java -cp build/java -Db1u.jni=build/libb1u_jni.so B1UTest bin/b1u <scratch dir>
// What they establish, beyond "it links":
// - the binding renders what the CLI renders (pixels decoded by the JDK's own PNG reader),
//   for prompts, .b1s scenes and corpus synthesis, including text outside the BMP;
// - many Java threads, each with an engine, over ONE shared corpus, give exactly the serial
//   results: the shared-corpus design `b1u serve` relies on, under real concurrency;
// - lifetimes are safe: a corpus closed while engines use it lives until the last detaches.

import b1u.B1UException;
import b1u.Engine;
import b1u.Synth;

import java.awt.image.BufferedImage;
import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import javax.imageio.ImageIO;

public final class B1UTest {
    static int pass, fail;
    static String bin;
    static Path tmp;
    static final int W = 192, H = 108;

    interface Check { Object run() throws Exception; }

    static void check(String what, Check c) {
        Object r;
        try {
            r = c.run();
        } catch (Throwable e) {
            fail++;
            System.out.println("  FAIL " + what + ": " + e);
            return;
        }
        if (Boolean.TRUE.equals(r)) {
            pass++;
            System.out.println("  ok   " + what);
        } else {
            fail++;
            System.out.println("  FAIL " + what + (r instanceof String ? ": " + r : ""));
        }
    }

    /**
     * run the CLI; returns stdout. The arguments go through a NUL-separated UTF-8 file and
     * `xargs -0`, not ProcessBuilder's argv: the JVM encodes argv in its native charset,
     * which under a C/POSIX locale turns an emoji into '?' before the CLI ever sees it.
     */
    static String cli(String... args) throws IOException, InterruptedException {
        Path argf = tmp.resolve("args-" + System.nanoTime());
        StringBuilder sb = new StringBuilder();
        for (String a : args) sb.append(a).append('\0');
        Files.write(argf, sb.toString().getBytes(StandardCharsets.UTF_8));
        Process p = new ProcessBuilder("xargs", "-0", "-a", argf.toString(), bin).redirectError(ProcessBuilder.Redirect.DISCARD).start();
        byte[] out = p.getInputStream().readAllBytes();
        int rc = p.waitFor();
        Files.delete(argf);
        if (rc != 0) throw new IOException("b1u failed: " + Arrays.toString(args));
        return new String(out, StandardCharsets.UTF_8);
    }

    /** the CLI's still, decoded by the JDK's PNG reader, as RGB8 */
    static byte[] cliPixels(String prompt, Long seed, float t, String... extra) throws Exception {
        Path out = tmp.resolve("cli-" + System.nanoTime() + ".png");
        List<String> a = new ArrayList<>(List.of("render", prompt, "-w", "" + W, "-h", "" + H, "-t", "" + t));
        if (seed != null) a.addAll(List.of("--seed", "" + seed));
        a.addAll(Arrays.asList(extra));
        a.addAll(List.of("-o", out.toString()));
        cli(a.toArray(new String[0]));
        BufferedImage im = ImageIO.read(new ByteArrayInputStream(Files.readAllBytes(out)));
        Files.delete(out);
        byte[] rgb = new byte[im.getWidth() * im.getHeight() * 3];
        for (int y = 0; y < im.getHeight(); y++)
            for (int x = 0; x < im.getWidth(); x++) {
                int c = im.getRGB(x, y), o = (y * im.getWidth() + x) * 3;
                rgb[o] = (byte) (c >> 16);
                rgb[o + 1] = (byte) (c >> 8);
                rgb[o + 2] = (byte) c;
            }
        return rgb;
    }

    static Object same(byte[] a, byte[] b) {
        if (a.length != b.length) return "sizes " + a.length + " / " + b.length;
        int n = 0, first = -1;
        for (int i = 0; i < a.length; i++)
            if (a[i] != b[i]) { n++; if (first < 0) first = i; }
        return n == 0 ? Boolean.TRUE : n + " of " + a.length + " bytes differ (first at " + first + ")";
    }

    static byte[] render(String prompt, long seed, float t, int threads, Synth s) {
        try (Engine e = new Engine(W, H, threads)) {
            e.prompt(prompt, seed);
            if (s != null) e.attach(s);
            return e.render(t);
        }
    }

    public static void main(String[] args) throws Exception {
        bin = args.length > 0 ? args[0] : "bin/b1u";
        tmp = Files.createTempDirectory(Path.of(args.length > 1 ? args[1] : System.getProperty("java.io.tmpdir")), "b1u-java");
        System.out.println("[Java binding (JNI): the CLI's pixels, from any thread, over one shared corpus]");

        check("version is the CLI's", () -> cli("version").trim().equals("b1u " + Engine.version()));

        // prompts: a 24 fps scene (t=1 is frame 24) and a 3D scene
        for (Object[] c : new Object[][] {{"snowy mountains at dawn", 1L, 1.0f}, {"neon city at night", 5L, 0.5f}}) {
            check("render = CLI render: \"" + c[0] + "\" seed " + c[1] + " t=" + c[2], () ->
                same(render((String) c[0], (Long) c[1], (Float) c[2], 2, null), cliPixels((String) c[0], (Long) c[1], (Float) c[2])));
        }
        // text outside the Basic Multilingual Plane reaches the engine as the CLI's UTF-8
        // (JNI's own "modified UTF-8" would encode it differently and change the scene seed)
        String emoji = "a forest glade 🌲 with ruins";
        check("a prompt with an emoji renders as in the CLI (standard UTF-8 across JNI)", () -> {
            if (!cli("scene", emoji).contains("prompt \"" + emoji + "\"")) return "the CLI did not receive the emoji intact";
            try (Engine e = new Engine(W, H, 2)) {
                e.prompt(emoji, 3);
                if (!e.sceneText().contains("prompt \"" + emoji + "\"")) return "the engine did not receive the emoji intact";
            }
            return same(render(emoji, 3, 0.5f, 2, null), cliPixels(emoji, 3L, 0.5f));
        });

        check("1 and 4 fabric threads give identical frames", () ->
            same(render("a lighthouse on islands by the ocean at sunset", 9, 1.5f, 1, null),
                 render("a lighthouse on islands by the ocean at sunset", 9, 1.5f, 4, null)));

        check("a .b1s scene from `b1u scene` renders as its prompt, and reads back identically", () -> {
            String b1s = cli("scene", "three marble pillars in a misty forest", "--seed", "3");
            try (Engine a = new Engine(W, H, 2); Engine b = new Engine(W, H, 2)) {
                a.scene(b1s);
                b.prompt("three marble pillars in a misty forest", 3);
                if (!a.sceneText().equals(b1s)) return "scene text does not round-trip";
                return same(a.render(0.5f), b.render(0.5f));
            }
        });

        // a corpus, learned by the CLI
        Path corpus = tmp.resolve("c.b1w");
        cli("render", "a forest path with stone ruins anime", "-w", "320", "-h", "180", "-o", tmp.resolve("f.png").toString());
        cli("render", "snowy mountains at dawn", "-w", "320", "-h", "180", "-o", tmp.resolve("m.png").toString());
        cli("learn", tmp.resolve("f.png").toString(), "--tags", "forest ruins path", tmp.resolve("m.png").toString(),
            "--tags", "mountains snow", "-w", "320", "-h", "180", "-o", corpus.toString());
        Synth.Options o = Synth.Options.defaults();
        o.k = 2;
        o.grade = 0;
        o.threads = 2;
        try (Synth synth = Synth.load(corpus, o)) {
            check("options: library defaults come through (k=6, subject 0.4, plate auto)", () -> {
                Synth.Options d = Synth.Options.defaults();
                return d.k == 6 && d.subject == 0.4f && d.plate == -1f && !d.fillHoles;
            });
            for (Object[] c : new Object[][] {{"a forest glade with ruins", 4L, 2.5f}, {"neon city at night", 0L, 0.5f}}) {
                check("synth render = CLI --corpus render: \"" + c[0] + "\" seed " + c[1], () ->
                    same(render((String) c[0], (Long) c[1], (Float) c[2], 2, synth),
                         cliPixels((String) c[0], (Long) c[1] == 0 ? null : (Long) c[1], (Float) c[2],
                                   "--corpus", corpus.toString(), "--k", "2", "--grade", "0")));
            }
            check("re-targeting an attached engine (new prompt and seed) = a fresh engine", () -> {
                try (Engine e = new Engine(W, H, 2)) {
                    e.prompt("neon city at night", 2).attach(synth);
                    e.render(0.5f);
                    e.prompt("a forest glade with ruins", 4);
                    return same(e.render(2.5f), render("a forest glade with ruins", 4, 2.5f, 2, synth));
                }
            });
            check("synth statistics are reported", () -> {
                try (Engine e = new Engine(W, H, 2)) {
                    e.prompt("a forest glade with ruins", 4).attach(synth).render(1f);
                    Synth.Stats st = e.synthStats();
                    return st != null && st.meanPatchError() >= 0 && st.coherence() > 0 && st.ms() > 0;
                }
            });

            // concurrency: 8 Java threads x 3 jobs, each with its own engine, all on one corpus
            String[] prompts = {"a forest glade with ruins", "snowy mountains at dawn", "neon city at night", "an anime school hallway at sunset"};
            byte[][] serial = new byte[prompts.length][];
            for (int i = 0; i < prompts.length; i++) serial[i] = render(prompts[i], 10 + i, 0.25f * (i + 1), 2, synth);
            check("8 threads x 3 renders over one shared corpus = the serial renders", () -> {
                ExecutorService pool = Executors.newFixedThreadPool(8);
                try {
                    List<Future<Object>> fs = new ArrayList<>();
                    for (int j = 0; j < 24; j++) {
                        final int i = j % prompts.length;
                        fs.add(pool.submit((Callable<Object>) () -> same(render(prompts[i], 10 + i, 0.25f * (i + 1), 2, synth), serial[i])));
                    }
                    for (int j = 0; j < fs.size(); j++) {
                        Object r = fs.get(j).get();
                        if (r != Boolean.TRUE) return "job " + j + " (" + prompts[j % prompts.length] + "): " + r;
                    }
                    return true;
                } finally {
                    pool.shutdown();
                }
            });

            check("a corpus closed while an engine uses it lives until the engine is done", () -> {
                Synth s2 = Synth.load(corpus, o);
                try (Engine e = new Engine(W, H, 2)) {
                    e.prompt(prompts[0], 10).attach(s2);
                    s2.close();
                    if (!s2.isClosed()) return "not closed";
                    Object r = same(e.render(0.25f), serial[0]);
                    try {
                        new Engine(W, H, 1).attach(s2);
                        return "attached to a closed corpus";
                    } catch (IllegalStateException expected) {
                        return r;
                    }
                }
            });
        }

        check("failures are exceptions with the library's message", () -> {
            try {
                Synth.load(tmp.resolve("missing.b1w"), Synth.Options.defaults());
                return "loaded a missing corpus";
            } catch (B1UException e) {
                if (!e.getMessage().contains("missing.b1w")) return "message: " + e.getMessage();
            }
            try (Engine e = new Engine(W, H, 1)) {
                e.scene("b1u-scene 1\nno_such_field 3\n");
                return "accepted a bad scene";
            } catch (B1UException e) {
                if (e.getMessage().isEmpty()) return "empty message";
            }
            Engine e = new Engine(W, H, 1);
            e.close();
            try {
                e.render(0);
                return "rendered after close";
            } catch (IllegalStateException expected) {
                return true;
            }
        });

        try (var files = Files.list(tmp)) {
            for (Path p : (Iterable<Path>) files::iterator) Files.delete(p);
        }
        Files.delete(tmp);
        System.out.println("\njava binding: " + pass + " passed, " + fail + " failed");
        System.exit(fail == 0 ? 0 : 1);
    }
}
