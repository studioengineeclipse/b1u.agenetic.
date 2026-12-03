// B1U for Swift: the flat C ABI (include/b1u/ffi.h) of libb1u.so, imported natively (module
// CB1U) and wrapped with ARC-owned handles and Swift errors.
//
// Same inputs, same pixels: Engine.render(t:) after prompt(_:seed:) is
// `b1u render p --seed seed -t t` at the same size, byte for byte, with or without a corpus.
import CB1U

/// A failure reported by the library, carrying its message.
public struct B1UError: Error, CustomStringConvertible, Sendable {
    public let message: String
    public var description: String { message }
}

/// Statistics of an engine's last synthesised frame.
public struct SynthStats: Sendable {
    public let meanPatchError, coherence, coherenceDetail, ms: Double
}

/// run f with an error buffer; throws the library's message if f returns nonzero
private func call(_ f: (UnsafeMutablePointer<CChar>, Int) -> Int32) throws {
    var err = [CChar](repeating: 0, count: 512)
    let rc = err.withUnsafeMutableBufferPointer { f($0.baseAddress!, $0.count) }
    if rc != 0 { throw B1UError(message: message(err)) }
}

private func message(_ err: [CChar]) -> String {
    let bytes = err.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }
    return bytes.isEmpty ? "b1u: unknown error" : String(decoding: bytes, as: UTF8.self)
}

private func checkText(_ s: String) throws {
    if s.utf8.contains(0) { throw B1UError(message: "text contains a NUL character") }
}

public enum B1U {
    /// The C ABI version these bindings are written for.
    public static let abi: Int32 = 1

    /// What `b1u version` prints after "b1u ".
    public static var version: String { String(cString: b1u_ffi_version()) }

    static func checkABI() throws {
        let a = b1u_ffi_abi()
        if a != abi { throw B1UError(message: "libb1u has C ABI \(a); these bindings need \(abi)") }
    }

    /// Frames in a video of this duration, as `b1u video -d duration --fps fps` makes it.
    public static func videoFrames(duration: Float, fps: Float) -> Int { Int(b1u_ffi_video_frames(duration, fps)) }

    /// The time of video frame `frame`.
    public static func videoTime(frame: Int, fps: Float) -> Float { b1u_ffi_video_time(Int32(frame), fps) }

    /// RGB8 pixels (width*height*3 bytes) as a PNG file's bytes.
    public static func png(_ rgb: [UInt8], width: Int, height: Int) throws -> [UInt8] {
        guard rgb.count == width * height * 3 else { throw B1UError(message: "rgb is not width*height*3 bytes") }
        var out: UnsafeMutablePointer<UInt8>? = nil
        var len = 0
        try call { b1u_ffi_png(rgb, Int32(width), Int32(height), &out, &len, $0, $1) }
        defer { b1u_ffi_free(out) }
        return Array(UnsafeBufferPointer(start: out, count: len))
    }
}

/// A learned corpus (.b1w) and its synth options. It is read-only and may be shared by any
/// number of engines on any threads. Its reference is dropped when the object goes away;
/// engines attached to it keep the corpus alive until they detach.
public final class Corpus: @unchecked Sendable {
    let handle: OpaquePointer

    /// `options` as the CLI spells them, e.g. "--k 2 --grade 0 --fill-holes"; nil for the defaults.
    public init(path: String, options: String? = nil) throws {
        try B1U.checkABI()
        try checkText(path)
        if let o = options { try checkText(o) }
        var err = [CChar](repeating: 0, count: 512)
        let h = err.withUnsafeMutableBufferPointer { e in
            options.map { b1u_ffi_corpus_load(path, $0, e.baseAddress, e.count) } ?? b1u_ffi_corpus_load(path, nil, e.baseAddress, e.count)
        }
        guard let h else { throw B1UError(message: message(err)) }
        handle = h
    }

    deinit { b1u_ffi_corpus_release(handle) }
}

/// A B1U engine: content (a prompt or a .b1s scene) rendered on the atom fabric, with its final
/// pixels optionally generated from a corpus. An engine belongs to one thread at a time;
/// engines are independent. It is freed when the object goes away.
public final class Engine {
    let handle: OpaquePointer
    public let width: Int, height: Int

    /// `threads`: fabric worker threads, 0 for all cores. The pixels do not depend on it.
    public init(width: Int, height: Int, threads: Int = 0) throws {
        try B1U.checkABI()
        var err = [CChar](repeating: 0, count: 512)
        let h = err.withUnsafeMutableBufferPointer { b1u_ffi_engine_new(Int32(width), Int32(height), Int32(threads), $0.baseAddress, $0.count) }
        guard let h else { throw B1UError(message: message(err)) }
        handle = h
        self.width = width
        self.height = height
    }

    deinit { b1u_ffi_engine_free(handle) }

    /// Content from a prompt, as `b1u render "prompt" --seed seed`.
    @discardableResult
    public func prompt(_ prompt: String, seed: UInt64 = 0) throws -> Engine {
        try checkText(prompt)
        try call { b1u_ffi_engine_prompt(handle, prompt, seed, $0, $1) }
        return self
    }

    /// Content from .b1s text, as `b1u render --scene file.b1s`.
    @discardableResult
    public func scene(_ b1s: String) throws -> Engine {
        try checkText(b1s)
        try call { b1u_ffi_engine_scene(handle, b1s, $0, $1) }
        return self
    }

    /// The engine's scene as .b1s text (what `b1u scene` prints), or nil before any content.
    public var sceneText: String? {
        guard let p = b1u_ffi_engine_scene_text(handle) else { return nil }
        defer { b1u_ffi_free(p) }
        return String(cString: p)
    }

    /// The frame number of the still at time t.
    public func frameAt(_ t: Float) -> Int { Int(b1u_ffi_engine_frame_at(handle, t)) }

    /// Frame `frame` at time t as RGB8. Consecutive frame numbers continue a video.
    public func render(t: Float, frame: Int) throws -> [UInt8] {
        var rgb = [UInt8](repeating: 0, count: width * height * 3)
        try rgb.withUnsafeMutableBufferPointer { px in
            try call { b1u_ffi_engine_render(handle, t, Int32(frame), px.baseAddress, px.count, $0, $1) }
        }
        return rgb
    }

    /// The still at time t: `b1u render ... -t t`.
    public func render(t: Float) throws -> [UInt8] { try render(t: t, frame: frameAt(t)) }

    /// The frames of `b1u video ... -d duration --fps fps`, in order, each handed to `body`
    /// as it is rendered.
    public func video(duration: Float, fps: Float, _ body: (_ frame: Int, _ rgb: [UInt8]) throws -> Void) throws {
        for i in 0..<B1U.videoFrames(duration: duration, fps: fps) {
            try body(i, render(t: B1U.videoTime(frame: i, fps: fps), frame: i))
        }
    }

    /// Generate the final pixels from a corpus, as --corpus does, ranked and seeded for this
    /// engine's content.
    @discardableResult
    public func attach(_ corpus: Corpus) throws -> Engine {
        try withExtendedLifetime(corpus) { try call { b1u_ffi_engine_attach(handle, corpus.handle, $0, $1) } }
        return self
    }

    @discardableResult
    public func detach() -> Engine {
        b1u_ffi_engine_detach(handle)
        return self
    }

    /// Statistics of the last synthesised frame, or nil without a corpus.
    public var stats: SynthStats? {
        var v = [Double](repeating: 0, count: 4)
        guard b1u_ffi_engine_synth_stats(handle, &v) == 0 else { return nil }
        return SynthStats(meanPatchError: v[0], coherence: v[1], coherenceDetail: v[2], ms: v[3])
    }
}
