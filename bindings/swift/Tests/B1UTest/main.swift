// Tests for the Swift binding, against the real CLI.
//   build/swift/b1u-swift-test bin/b1u <scratch dir>
// What they establish, beyond "it links":
// - the binding renders what the CLI renders: stills, scenes, corpus synthesis and whole videos,
//   with the CLI's PNGs decoded here by the system zlib, independently of B1U's decoder;
// - 8 threads, each with engines, over ONE shared corpus give the serial results;
// - ARC lifetimes are safe: a corpus dropped while an engine uses it lives until the engine
//   is done; a bad option fails with the CLI's own message.
import B1U
import CZlib
import Dispatch
import Foundation

let W = 192, H = 108
nonisolated(unsafe) var pass = 0, fail = 0
let args = CommandLine.arguments
let bin = args.count > 1 ? args[1] : "bin/b1u"
let tmp = URL(fileURLWithPath: args.count > 2 ? args[2] : NSTemporaryDirectory())
    .appendingPathComponent("b1u-swift-\(ProcessInfo.processInfo.processIdentifier)")
try! FileManager.default.createDirectory(at: tmp, withIntermediateDirectories: true)

enum Verdict { case ok, no(String) }

func check(_ what: String, _ f: () throws -> Verdict) {
    do {
        switch try f() {
        case .ok: pass += 1; print("  ok   \(what)")
        case .no(let why): fail += 1; print("  FAIL \(what): \(why)")
        }
    } catch {
        fail += 1
        print("  FAIL \(what): \(error)")
    }
}

/// run the CLI; returns (exit code, stdout, stderr)
func run(_ a: [String]) throws -> (Int32, String, String) {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: bin)
    p.arguments = a
    let out = Pipe(), err = Pipe()
    p.standardOutput = out
    p.standardError = err
    try p.run()
    let o = out.fileHandleForReading.readDataToEndOfFile(), e = err.fileHandleForReading.readDataToEndOfFile()
    p.waitUntilExit()
    return (p.terminationStatus, String(decoding: o, as: UTF8.self), String(decoding: e, as: UTF8.self))
}

struct CLIError: Error, CustomStringConvertible { let description: String }

@discardableResult
func cli(_ a: [String]) throws -> String {
    let (rc, o, e) = try run(a)
    if rc != 0 { throw CLIError(description: "b1u \(a.joined(separator: " ")) failed: \(e)") }
    return o
}

/// a PNG decoded with the system zlib (non-interlaced 8-bit RGB/RGBA), as RGB8
func decodePNG(_ png: [UInt8]) throws -> [UInt8] {
    guard png.starts(with: [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]) else { throw CLIError(description: "not a PNG") }
    func be(_ o: Int) -> Int { Int(png[o]) << 24 | Int(png[o + 1]) << 16 | Int(png[o + 2]) << 8 | Int(png[o + 3]) }
    var w = 0, h = 0, ch = 0, idat: [UInt8] = []
    var o = 8
    while o < png.count {
        let n = be(o), type = String(decoding: png[o + 4..<o + 8], as: UTF8.self)
        if type == "IHDR" {
            w = be(o + 8); h = be(o + 12)
            guard png[o + 16] == 8, png[o + 20] == 0, png[o + 17] == 2 || png[o + 17] == 6 else { throw CLIError(description: "unsupported PNG") }
            ch = png[o + 17] == 6 ? 4 : 3
        } else if type == "IDAT" {
            idat += png[o + 8..<o + 8 + n]
        }
        o += 12 + n
    }
    let stride = w * ch
    var d = [UInt8](repeating: 0, count: h * (stride + 1))
    var dlen = uLongf(d.count)
    guard uncompress(&d, &dlen, idat, uLong(idat.count)) == Z_OK, Int(dlen) == d.count else { throw CLIError(description: "inflate failed") }
    var cur = [Int](repeating: 0, count: stride), prev = cur, rgb = [UInt8](repeating: 0, count: w * h * 3)
    for y in 0..<h {
        let f = d[y * (stride + 1)]
        for i in 0..<stride {
            let x = Int(d[y * (stride + 1) + 1 + i]), a = i >= ch ? cur[i - ch] : 0, b = prev[i], c = i >= ch ? prev[i - ch] : 0
            let p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c)
            let pred: Int
            switch f {
            case 0: pred = 0
            case 1: pred = a
            case 2: pred = b
            case 3: pred = (a + b) >> 1
            case 4: pred = pa <= pb && pa <= pc ? a : pb <= pc ? b : c
            default: throw CLIError(description: "bad filter \(f)")
            }
            cur[i] = (x + pred) & 255
        }
        for px in 0..<w { for k in 0..<3 { rgb[(y * w + px) * 3 + k] = UInt8(cur[px * ch + k]) } }
        swap(&cur, &prev)
    }
    return rgb
}

func readPNG(_ path: String) throws -> [UInt8] { try decodePNG([UInt8](Data(contentsOf: URL(fileURLWithPath: path)))) }

nonisolated(unsafe) var nfile = 0
func cliPixels(_ prompt: String, _ seed: UInt64?, _ t: Float, _ extra: [String] = []) throws -> [UInt8] {
    nfile += 1
    let out = tmp.appendingPathComponent("cli-\(nfile).png").path
    var a = ["render", prompt, "-w", "\(W)", "-h", "\(H)", "-t", "\(t)"]
    if let s = seed { a += ["--seed", "\(s)"] }
    try cli(a + extra + ["-o", out])
    defer { try? FileManager.default.removeItem(atPath: out) }
    return try readPNG(out)
}

func same(_ a: [UInt8], _ b: [UInt8]) -> Verdict {
    if a.count != b.count { return .no("sizes \(a.count) / \(b.count)") }
    var n = 0, first = -1
    for i in 0..<a.count where a[i] != b[i] {
        n += 1
        if first < 0 { first = i }
    }
    return n == 0 ? .ok : .no("\(n) of \(a.count) bytes differ (first at \(first))")
}

func render(_ prompt: String, _ seed: UInt64, _ t: Float, _ threads: Int, _ c: Corpus?) throws -> [UInt8] {
    let e = try Engine(width: W, height: H, threads: threads).prompt(prompt, seed: seed)
    if let c { try e.attach(c) }
    return try e.render(t: t)
}

print("[Swift binding (native C import of the flat C ABI): the CLI's pixels, stills and videos, from 8 threads]")

check("version and C ABI are the CLI's library's") {
    try cli(["version"]).trimmingCharacters(in: .whitespacesAndNewlines) == "b1u " + B1U.version && B1U.abi == 1 ? .ok : .no("version")
}

for (p, s, t) in [("snowy mountains at dawn", UInt64(1), Float(1.0)), ("neon city at night", 5, 0.5)] {
    check("render = CLI render: \"\(p)\" seed \(s) t=\(t)") { same(try render(p, s, t, 2, nil), try cliPixels(p, s, t)) }
}

let emoji = "a forest glade 🌲 with ruins"
check("a prompt with an emoji renders as in the CLI (UTF-8 both ways)") {
    guard try cli(["scene", emoji]).contains("prompt \"\(emoji)\"") else { return .no("the CLI did not receive the emoji intact") }
    return same(try render(emoji, 3, 0.5, 2, nil), try cliPixels(emoji, 3, 0.5))
}

check("1 and 4 fabric threads give identical frames") {
    same(try render("a lighthouse on islands by the ocean at sunset", 9, 1.5, 1, nil),
         try render("a lighthouse on islands by the ocean at sunset", 9, 1.5, 4, nil))
}

check("a .b1s scene from `b1u scene` renders as its prompt and reads back identically") {
    let b1s = try cli(["scene", "three marble pillars in a misty forest", "--seed", "3"])
    let a = try Engine(width: W, height: H, threads: 2).scene(b1s)
    let b = try Engine(width: W, height: H, threads: 2).prompt("three marble pillars in a misty forest", seed: 3)
    guard a.sceneText == b1s else { return .no("scene text does not round-trip") }
    return same(try a.render(t: 0.5), try b.render(t: 0.5))
}

// a corpus, learned by the CLI
let corpus = tmp.appendingPathComponent("c.b1w").path
let fpng = tmp.appendingPathComponent("f.png").path, mpng = tmp.appendingPathComponent("m.png").path
try cli(["render", "a forest path with stone ruins anime", "-w", "320", "-h", "180", "-o", fpng])
try cli(["render", "snowy mountains at dawn", "-w", "320", "-h", "180", "-o", mpng])
try cli(["learn", fpng, "--tags", "forest ruins path", mpng, "--tags", "mountains snow", "-w", "320", "-h", "180", "-o", corpus])
let copts = ["--corpus", corpus, "--k", "2", "--grade", "0"]
let c = try Corpus(path: corpus, options: "--k 2 --grade 0 --threads 2")

for (p, s, t) in [("a forest glade with ruins", UInt64(4), Float(2.5)), ("neon city at night", 0, 0.5)] {
    check("synth render = CLI --corpus render: \"\(p)\" seed \(s)") {
        same(try render(p, s, t, 2, c), try cliPixels(p, s == 0 ? nil : s, t, copts))
    }
}

check("a video = `b1u video` frame by frame (6 frames, the synth field carried between them)") {
    let prefix = tmp.appendingPathComponent("v").path
    try cli(["video", "a forest glade with ruins", "-w", "\(W)", "-h", "\(H)", "--seed", "4", "-d", "1", "--fps", "6", "--no-audio", "-o", prefix] + copts)
    let e = try Engine(width: W, height: H, threads: 2).prompt("a forest glade with ruins", seed: 4).attach(c)
    var bad: String? = nil, n = 0
    try e.video(duration: 1, fps: 6) { i, rgb in
        n += 1
        let file = String(format: "%@_%05d.png", prefix, i)
        guard bad == nil else { return }
        guard FileManager.default.fileExists(atPath: file) else { bad = "the CLI wrote no frame \(i)"; return }
        if case .no(let d) = same(rgb, try readPNG(file)) { bad = "frame \(i): \(d)" }
    }
    if let bad { return .no(bad) }
    return n == 6 && !FileManager.default.fileExists(atPath: String(format: "%@_%05d.png", prefix, 6)) ? .ok : .no("\(n) frames")
}

check("re-targeting an attached engine (new prompt and seed) = a fresh engine") {
    let e = try Engine(width: W, height: H, threads: 2).prompt("neon city at night", seed: 2).attach(c)
    _ = try e.render(t: 0.5)
    try e.prompt("a forest glade with ruins", seed: 4)
    return same(try e.render(t: 2.5), try render("a forest glade with ruins", 4, 2.5, 2, c))
}

check("synth statistics are reported, and absent without a corpus") {
    let e = try Engine(width: W, height: H, threads: 2).prompt("a forest glade with ruins", seed: 4)
    guard e.stats == nil else { return .no("statistics without a corpus") }
    _ = try e.attach(c).render(t: 1)
    guard let st = e.stats else { return .no("no statistics") }
    return st.meanPatchError >= 0 && st.coherence > 0 && st.ms > 0 ? .ok : .no("\(st)")
}

let prompts = ["a forest glade with ruins", "snowy mountains at dawn", "neon city at night", "an anime school hallway at sunset"]
let serial = try prompts.indices.map { try render(prompts[$0], UInt64(10 + $0), 0.25 * Float($0 + 1), 2, c) }

final class Results: @unchecked Sendable {
    private let lock = NSLock()
    private var v: [Int: Verdict] = [:]
    func set(_ j: Int, _ r: Verdict) { lock.lock(); v[j] = r; lock.unlock() }
    func get(_ j: Int) -> Verdict? { lock.lock(); defer { lock.unlock() }; return v[j] }
}

check("8 threads x 3 renders over one shared corpus = the serial renders") {
    let results = Results()
    let ps = prompts, ser = serial, corp = c
    let group = DispatchGroup()
    for k in 0..<8 {
        group.enter()
        Thread.detachNewThread {
            for j in 0..<3 {
                let job = k * 3 + j, i = job % ps.count
                do { results.set(job, same(try render(ps[i], UInt64(10 + i), 0.25 * Float(i + 1), 2, corp), ser[i])) }
                catch { results.set(job, .no("\(error)")) }
            }
            group.leave()
        }
    }
    group.wait()
    for j in 0..<24 {
        guard let r = results.get(j) else { return .no("job \(j) did not finish") }
        if case .no(let d) = r { return .no("job \(j): \(d)") }
    }
    return .ok
}

check("a corpus dropped while an engine uses it lives until the engine is done") {
    var c2: Corpus? = try Corpus(path: corpus, options: "--k 2 --grade 0")
    let e = try Engine(width: W, height: H, threads: 2).prompt(prompts[0], seed: 10).attach(c2!)
    c2 = nil // the last Swift reference: the corpus's own reference is released here
    return same(try e.render(t: 0.25), serial[0])
}

check("a bad option fails with the CLI's own message (one parser, in the library)") {
    let (rc, _, cliErr) = try run(["render", "x", "-w", "64", "-h", "36"] + copts + ["--k", "0", "-o", tmp.appendingPathComponent("x.png").path])
    do {
        _ = try Corpus(path: corpus, options: "--k 0")
        return .no("accepted --k 0")
    } catch let e as B1UError {
        let ce = cliErr.trimmingCharacters(in: .whitespacesAndNewlines)
        return rc == 2 && ce == "b1u: " + e.message ? .ok : .no("CLI '\(ce)' / binding '\(e.message)'")
    }
}

check("failures are errors with the library's message") {
    do {
        _ = try Corpus(path: tmp.appendingPathComponent("missing.b1w").path)
        return .no("loaded a missing corpus")
    } catch let e as B1UError {
        if !e.message.contains("missing.b1w") { return .no("message: \(e.message)") }
    }
    do {
        try Engine(width: W, height: H, threads: 1).scene("b1u-scene 1\nno_such_field 3\n")
        return .no("accepted a bad scene")
    } catch let e as B1UError {
        if e.message.isEmpty { return .no("empty message") }
    }
    do {
        _ = try Engine(width: 0, height: 10)
        return .no("accepted a 0-wide engine")
    } catch is B1UError {}
    do {
        try Engine(width: W, height: H, threads: 1).prompt("a\u{0}b")
        return .no("accepted a NUL in a prompt")
    } catch is B1UError { return .ok }
}

check("B1U.png encodes pixels that the system zlib decodes back") {
    same(try decodePNG(try B1U.png(serial[2], width: W, height: H)), serial[2])
}

try? FileManager.default.removeItem(at: tmp)
print("\nswift binding: \(pass) passed, \(fail) failed")
exit(fail == 0 ? 0 : 1)
