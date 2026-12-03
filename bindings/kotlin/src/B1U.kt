// B1U for Kotlin (JVM, Android): an idiomatic layer over the Java binding (bindings/java).
// It adds no arithmetic, so its pixels are the Java binding's, which are the CLI's.
//
//   corpus(Path.of("anime.b1w"), "--k 2 --grade 0").use { c ->
//       engine(1280, 720) {
//           prompt("a girl with a sword fights a robot in a city arena anime", 7).attach(c)
//           frames(duration = 4f, fps = 24f).forEachIndexed { i, rgb -> save(i, rgb) }
//       }
//   }
@file:JvmName("B1U")

package b1u.kotlin

import b1u.Engine
import b1u.Synth
import java.nio.file.Path

/** an engine for the duration of [block], closed afterwards (also when [block] throws) */
inline fun <T> engine(width: Int, height: Int, threads: Int = 0, block: Engine.() -> T): T =
    Engine(width, height, threads).use { it.block() }

/**
 * a learned corpus with options as the CLI spells them, e.g. `"--k 2 --grade 0 --fill-holes"`
 * (null: the defaults). The library parses them as the CLI does: a bad option fails with the
 * CLI's own message.
 */
fun corpus(path: Path, options: String? = null): Synth = Synth.load(path, options)

/** content from a prompt with the CLI's default seed (0) */
fun Engine.prompt(prompt: String): Engine = prompt(prompt, 0L)

/**
 * the frames of `b1u video ... -d duration --fps fps` as a lazy sequence: each frame is rendered
 * when the sequence reaches it, in order, so consecutive frames continue the video. Iterate it
 * once, on the engine's thread.
 */
fun Engine.frames(duration: Float, fps: Float): Sequence<ByteArray> = sequence {
    for (i in 0 until Engine.videoFrames(duration, fps)) yield(render(Engine.videoTime(i, fps), i))
}

/** `val (error, coherence, detail, ms) = engine.synthStats()` */
operator fun Synth.Stats.component1() = meanPatchError()
operator fun Synth.Stats.component2() = coherence()
operator fun Synth.Stats.component3() = coherenceDetail()
operator fun Synth.Stats.component4() = ms()
