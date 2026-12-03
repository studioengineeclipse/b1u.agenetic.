// Tests for the Kotlin layer, against the real CLI.
//   java -cp build/java:build/kotlin/b1u-kotlin-test.jar -Db1u.jni=build/libb1u_jni.so B1UTestKt bin/b1u <scratch dir>
// What they establish: Kotlin's video frames are `b1u video`'s frames (decoded by the JDK's
// own PNG reader), corpus options given as text mean what they mean to the CLI, and a corpus
// serves Kotlin threads as it serves serial code.
import b1u.B1UException
import b1u.Engine
import b1u.Synth
import b1u.kotlin.component1
import b1u.kotlin.component2
import b1u.kotlin.component3
import b1u.kotlin.component4
import b1u.kotlin.corpus
import b1u.kotlin.engine
import b1u.kotlin.frames
import b1u.kotlin.prompt
import java.io.File
import java.nio.file.Files
import java.nio.file.Path
import javax.imageio.ImageIO
import kotlin.concurrent.thread

const val W = 192
const val H = 108
var pass = 0
var fail = 0
lateinit var bin: String
lateinit var tmp: Path

fun check(what: String, f: () -> Any?) {
    val r = try {
        f()
    } catch (e: Throwable) {
        fail++
        println("  FAIL $what: $e")
        return
    }
    if (r == true) {
        pass++
        println("  ok   $what")
    } else {
        fail++
        println("  FAIL $what${if (r is String) ": $r" else ""}")
    }
}

/** run the CLI with arguments from a NUL-separated UTF-8 file (the JVM's argv charset may not be UTF-8) */
fun run(vararg args: String): Triple<Int, String, String> {
    val argf = Files.createTempFile(tmp, "args", "")
    Files.write(argf, args.joinToString("") { it + "\u0000" }.toByteArray())
    val err = Files.createTempFile(tmp, "err", "")
    val p = ProcessBuilder("xargs", "-0", "-a", argf.toString(), bin).redirectError(err.toFile()).start()
    val out = p.inputStream.readBytes().decodeToString()
    val rc = p.waitFor()
    val e = Files.readString(err)
    Files.delete(argf)
    Files.delete(err)
    // xargs reports a command's failure as 123; the CLI's own exit code is in its message
    return Triple(rc, out, e)
}

fun cli(vararg args: String): String {
    val (rc, out, e) = run(*args)
    if (rc != 0) throw IllegalStateException("b1u ${args.joinToString(" ")} failed: $e")
    return out
}

/** a PNG decoded by the JDK's reader, as RGB8 */
fun pixels(file: File): ByteArray {
    val im = ImageIO.read(file)
    val rgb = ByteArray(im.width * im.height * 3)
    for (y in 0 until im.height) for (x in 0 until im.width) {
        val c = im.getRGB(x, y)
        val o = (y * im.width + x) * 3
        rgb[o] = (c shr 16).toByte()
        rgb[o + 1] = (c shr 8).toByte()
        rgb[o + 2] = c.toByte()
    }
    return rgb
}

fun same(a: ByteArray, b: ByteArray): Any {
    if (a.size != b.size) return "sizes ${a.size} / ${b.size}"
    val diff = a.indices.filter { a[it] != b[it] }
    return if (diff.isEmpty()) true else "${diff.size} of ${a.size} bytes differ (first at ${diff[0]})"
}

fun main(args: Array<String>) {
    bin = args.getOrElse(0) { "bin/b1u" }
    tmp = Files.createTempDirectory(Path.of(args.getOrElse(1) { System.getProperty("java.io.tmpdir") }), "b1u-kotlin")
    println("[Kotlin layer over the Java binding: video frames, option text and threads, against the CLI]")

    check("engine { } renders the CLI's still and closes the engine") {
        lateinit var e: Engine
        val rgb = engine(W, H, 2) { e = this; prompt("neon city at night", 5).render(0.5f) }
        val out = tmp.resolve("s.png").toString()
        cli("render", "neon city at night", "--seed", "5", "-t", "0.5", "-w", "$W", "-h", "$H", "-o", out)
        val r = same(rgb, pixels(File(out)))
        try {
            e.render(0f)
            "the engine is still open"
        } catch (_: IllegalStateException) {
            r
        }
    }

    val c = tmp.resolve("c.b1w").toString()
    val f = tmp.resolve("f.png").toString()
    val m = tmp.resolve("m.png").toString()
    cli("render", "a forest path with stone ruins anime", "-w", "320", "-h", "180", "-o", f)
    cli("render", "snowy mountains at dawn", "-w", "320", "-h", "180", "-o", m)
    cli("learn", f, "--tags", "forest ruins path", m, "--tags", "mountains snow", "-w", "320", "-h", "180", "-o", c)
    val copts = arrayOf("--corpus", c, "--k", "2", "--grade", "0")

    corpus(Path.of(c), "--k 2 --grade 0 --threads 2").use { corp ->
        check("frames() = `b1u video` frame by frame (8 frames at 8 fps, the synth field carried between them)") {
            val prefix = tmp.resolve("v").toString()
            cli("video", "a forest glade with ruins", "-w", "$W", "-h", "$H", "--seed", "4", "-d", "1", "--fps", "8", "--no-audio", "-o", prefix, *copts)
            engine(W, H, 2) {
                prompt("a forest glade with ruins", 4).attach(corp)
                var n = 0
                for ((i, rgb) in frames(1f, 8f).withIndex()) {
                    val file = File("%s_%05d.png".format(prefix, i))
                    if (!file.exists()) return@engine "the CLI wrote no frame $i"
                    val d = same(rgb, pixels(file))
                    if (d != true) return@engine "frame $i: $d"
                    n++
                }
                if (n == 8 && !File("%s_%05d.png".format(prefix, 8)).exists()) true else "$n frames"
            }
        }

        check("frames() is lazy and ordered: its first 3 are a full run's first 3") {
            val head = engine(W, H, 2) { prompt("a forest glade with ruins", 4).attach(corp); frames(1f, 8f).take(3).toList() }
            val all = engine(W, H, 2) { prompt("a forest glade with ruins", 4).attach(corp); frames(1f, 8f).toList() }
            if (all.size != 8) "${all.size} frames" else (0 until 3).map { same(head[it], all[it]) }.firstOrNull { it != true } ?: true
        }

        check("options as text = the same options as fields") {
            val o = Synth.Options.defaults().apply { k = 2; grade = 0f }
            Synth.load(Path.of(c), o).use { byFields ->
                val a = engine(W, H, 2) { prompt("a forest glade with ruins", 4).attach(byFields).render(2.5f) }
                val b = engine(W, H, 2) { prompt("a forest glade with ruins", 4).attach(corp).render(2.5f) }
                same(a, b)
            }
        }

        check("4 Kotlin threads x 2 renders over one corpus = the serial renders") {
            val ps = listOf("a forest glade with ruins", "snowy mountains at dawn", "neon city at night", "an anime school hallway at sunset")
            fun r(i: Int) = engine(W, H, 1) { prompt(ps[i], 20L + i).attach(corp).render(0.5f * (i + 1)) }
            val serial = ps.indices.map { r(it) }
            val got = arrayOfNulls<ByteArray>(8)
            (0 until 4).map { k -> thread { for (j in 0 until 2) got[k * 2 + j] = r((k * 2 + j) % ps.size) } }.forEach { it.join() }
            got.indices.map { j -> got[j]?.let { same(it, serial[j % ps.size]) } ?: "job $j produced nothing" }.firstOrNull { it != true } ?: true
        }

        check("synth statistics destructure") {
            engine(W, H, 2) {
                prompt("a forest glade with ruins").attach(corp).render(1f)
                val (err, coherence, _, ms) = synthStats()
                err >= 0 && coherence > 0 && ms > 0
            }
        }
    }

    check("a bad option fails with the CLI's own message") {
        val (_, _, cliErr) = run("render", "x", "-w", "64", "-h", "36", *copts, "--coherence", "2", "-o", tmp.resolve("x.png").toString())
        try {
            corpus(Path.of(c), "--coherence 2")
            "accepted --coherence 2"
        } catch (e: B1UException) {
            if (cliErr.trim() == "b1u: ${e.message}") true else "CLI '${cliErr.trim()}' / binding '${e.message}'"
        }
    }

    tmp.toFile().deleteRecursively()
    println("\nkotlin layer: $pass passed, $fail failed")
    kotlin.system.exitProcess(if (fail == 0) 0 else 1)
}
