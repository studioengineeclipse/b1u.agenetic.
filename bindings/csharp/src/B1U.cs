// B1U for .NET (C#): P/Invoke over the flat C ABI (include/b1u/ffi.h) of libb1u.so.
//
// Same inputs, same pixels: Engine.Render(t) after Prompt(p, seed) is
// `b1u render p --seed seed -t t` at the same size, byte for byte, with or without a corpus.
// The library is found as "b1u" on the native search path (LD_LIBRARY_PATH), or at the path
// in the B1U_LIB environment variable.
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace B1U;

/// <summary>A failure reported by the library, carrying its message.</summary>
public sealed class B1UException : Exception
{
    public B1UException(string message) : base(message) { }
}

/// <summary>Statistics of an engine's last synthesised frame.</summary>
public readonly record struct SynthStats(double MeanPatchError, double Coherence, double CoherenceDetail, double Ms);

internal sealed class EngineHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    public EngineHandle() : base(true) { }
    protected override bool ReleaseHandle() { Native.b1u_ffi_engine_free(handle); return true; }
}

internal sealed class CorpusHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    public CorpusHandle() : base(true) { }
    protected override bool ReleaseHandle() { Native.b1u_ffi_corpus_release(handle); return true; }
}

internal static class Native
{
    const string Lib = "b1u";

    // runs before the first call into the library: B1U_LIB, if set, names the library file
    static Native() =>
        NativeLibrary.SetDllImportResolver(typeof(Native).Assembly, (name, asm, path) =>
            name == Lib && Environment.GetEnvironmentVariable("B1U_LIB") is string p ? NativeLibrary.Load(p) : IntPtr.Zero);

    [DllImport(Lib)] internal static extern int b1u_ffi_abi();
    [DllImport(Lib)] internal static extern IntPtr b1u_ffi_version();
    [DllImport(Lib)] internal static extern void b1u_ffi_free(IntPtr p);
    [DllImport(Lib)] internal static extern EngineHandle b1u_ffi_engine_new(int w, int h, int threads, byte[] err, nuint errn);
    [DllImport(Lib)] internal static extern void b1u_ffi_engine_free(IntPtr e);
    [DllImport(Lib)] internal static extern int b1u_ffi_engine_width(EngineHandle e);
    [DllImport(Lib)] internal static extern int b1u_ffi_engine_height(EngineHandle e);
    [DllImport(Lib)] internal static extern int b1u_ffi_engine_prompt(EngineHandle e, byte[] prompt, ulong seed, byte[] err, nuint errn);
    [DllImport(Lib)] internal static extern int b1u_ffi_engine_scene(EngineHandle e, byte[] b1s, byte[] err, nuint errn);
    [DllImport(Lib)] internal static extern IntPtr b1u_ffi_engine_scene_text(EngineHandle e);
    [DllImport(Lib)] internal static extern int b1u_ffi_engine_frame_at(EngineHandle e, float t);
    [DllImport(Lib)] internal static extern int b1u_ffi_engine_render(EngineHandle e, float t, int frame, byte[] rgb, nuint rgbLen, byte[] err, nuint errn);
    [DllImport(Lib)] internal static extern int b1u_ffi_video_frames(float duration, float fps);
    [DllImport(Lib)] internal static extern float b1u_ffi_video_time(int frame, float fps);
    [DllImport(Lib)] internal static extern CorpusHandle b1u_ffi_corpus_load(byte[] path, byte[]? options, byte[] err, nuint errn);
    [DllImport(Lib)] internal static extern void b1u_ffi_corpus_release(IntPtr c);
    [DllImport(Lib)] internal static extern int b1u_ffi_engine_attach(EngineHandle e, CorpusHandle c, byte[] err, nuint errn);
    [DllImport(Lib)] internal static extern void b1u_ffi_engine_detach(EngineHandle e);
    [DllImport(Lib)] internal static extern int b1u_ffi_engine_synth_stats(EngineHandle e, double[] out4);
    [DllImport(Lib)] internal static extern int b1u_ffi_png(byte[] rgb, int w, int h, out IntPtr png, out nuint len, byte[] err, nuint errn);

    /// text as the C library takes it: standard UTF-8, NUL-terminated
    internal static byte[] Utf8(string s)
    {
        if (s.Contains('\0')) throw new ArgumentException("text contains a NUL character");
        return Encoding.UTF8.GetBytes(s + "\0");
    }

    internal static byte[] ErrBuf() => new byte[512];

    internal static B1UException Error(byte[] err)
    {
        int n = Array.IndexOf(err, (byte)0);
        string m = Encoding.UTF8.GetString(err, 0, n < 0 ? err.Length : n);
        return new B1UException(m.Length > 0 ? m : "b1u: unknown error");
    }

    internal static string? TakeText(IntPtr p)
    {
        if (p == IntPtr.Zero) return null;
        try { return Marshal.PtrToStringUTF8(p); } finally { b1u_ffi_free(p); }
    }
}

/// <summary>The loaded library.</summary>
public static class Library
{
    /// <summary>The C ABI version these bindings are written for.</summary>
    public const int Abi = 1;

    /// <summary>What `b1u version` prints after "b1u ".</summary>
    public static string Version => Marshal.PtrToStringUTF8(Native.b1u_ffi_version())!;

    internal static void Check()
    {
        int abi = Native.b1u_ffi_abi();
        if (abi != Abi) throw new B1UException($"libb1u has C ABI {abi}; these bindings need {Abi}");
    }

    /// <summary>Frames in a video of this duration, as `b1u video -d duration --fps fps` makes it.</summary>
    public static int VideoFrames(float duration, float fps) => Native.b1u_ffi_video_frames(duration, fps);

    /// <summary>The time of video frame <paramref name="frame"/>.</summary>
    public static float VideoTime(int frame, float fps) => Native.b1u_ffi_video_time(frame, fps);

    /// <summary>RGB8 pixels (width*height*3 bytes) as a PNG file's bytes.</summary>
    public static byte[] Png(byte[] rgb, int width, int height)
    {
        if (rgb.Length != width * height * 3) throw new ArgumentException("rgb is not width*height*3 bytes");
        byte[] err = Native.ErrBuf();
        if (Native.b1u_ffi_png(rgb, width, height, out IntPtr p, out nuint n, err, (nuint)err.Length) != 0) throw Native.Error(err);
        try
        {
            byte[] png = new byte[checked((int)n)];
            Marshal.Copy(p, png, 0, png.Length);
            return png;
        }
        finally { Native.b1u_ffi_free(p); }
    }
}

/// <summary>
/// A learned corpus (.b1w) and its synth options. It is read-only and may be shared by any
/// number of engines on any threads. Disposing it drops this reference; engines attached to it
/// keep it alive until they detach.
/// </summary>
public sealed class Corpus : IDisposable
{
    internal readonly CorpusHandle Handle;

    Corpus(CorpusHandle h) => Handle = h;

    /// <param name="options">as the CLI spells them, e.g. "--k 2 --grade 0 --fill-holes"; null for the defaults</param>
    public static Corpus Load(string path, string? options = null)
    {
        Library.Check();
        byte[] err = Native.ErrBuf();
        CorpusHandle h = Native.b1u_ffi_corpus_load(Native.Utf8(path), options == null ? null : Native.Utf8(options), err, (nuint)err.Length);
        if (h.IsInvalid) throw Native.Error(err);
        return new Corpus(h);
    }

    public bool IsDisposed => Handle.IsClosed;

    public void Dispose() => Handle.Dispose();
}

/// <summary>
/// A B1U engine: content (a prompt or a .b1s scene) rendered on the atom fabric, with its final
/// pixels optionally generated from a corpus. An engine belongs to one thread at a time; its
/// methods lock it, so sharing one is safe but serial. Engines are independent.
/// </summary>
public sealed class Engine : IDisposable
{
    readonly EngineHandle h;
    readonly object gate = new();

    public int Width { get; }
    public int Height { get; }

    /// <param name="threads">fabric worker threads; 0 for all cores. The pixels do not depend on it.</param>
    public Engine(int width, int height, int threads = 0)
    {
        Library.Check();
        byte[] err = Native.ErrBuf();
        h = Native.b1u_ffi_engine_new(width, height, threads, err, (nuint)err.Length);
        if (h.IsInvalid) throw Native.Error(err);
        Width = width;
        Height = height;
    }

    void Call(Func<byte[], int> f)
    {
        byte[] err = Native.ErrBuf();
        if (f(err) != 0) throw Native.Error(err);
    }

    /// <summary>Content from a prompt, as `b1u render "prompt" --seed seed`.</summary>
    public Engine Prompt(string prompt, ulong seed = 0)
    {
        byte[] p = Native.Utf8(prompt);
        lock (gate) Call(err => Native.b1u_ffi_engine_prompt(h, p, seed, err, (nuint)err.Length));
        return this;
    }

    /// <summary>Content from .b1s text, as `b1u render --scene file.b1s`.</summary>
    public Engine Scene(string b1s)
    {
        byte[] s = Native.Utf8(b1s);
        lock (gate) Call(err => Native.b1u_ffi_engine_scene(h, s, err, (nuint)err.Length));
        return this;
    }

    /// <summary>The engine's scene as .b1s text (what `b1u scene` prints), or null before any content.</summary>
    public string? SceneText { get { lock (gate) return Native.TakeText(Native.b1u_ffi_engine_scene_text(h)); } }

    /// <summary>The frame number of the still at time t.</summary>
    public int FrameAt(float t) { lock (gate) return Native.b1u_ffi_engine_frame_at(h, t); }

    /// <summary>Frame <paramref name="frame"/> at time t as RGB8. Consecutive frame numbers continue a video.</summary>
    public byte[] Render(float t, int frame)
    {
        byte[] rgb = new byte[Width * Height * 3];
        lock (gate) Call(err => Native.b1u_ffi_engine_render(h, t, frame, rgb, (nuint)rgb.Length, err, (nuint)err.Length));
        return rgb;
    }

    /// <summary>The still at time t: `b1u render ... -t t`.</summary>
    public byte[] Render(float t) { lock (gate) return Render(t, Native.b1u_ffi_engine_frame_at(h, t)); }

    /// <summary>The frames of `b1u video ... -d duration --fps fps`, in order, rendered as they are enumerated.</summary>
    public IEnumerable<byte[]> Video(float duration, float fps)
    {
        int n = Library.VideoFrames(duration, fps);
        for (int i = 0; i < n; i++) yield return Render(Library.VideoTime(i, fps), i);
    }

    /// <summary>Generate the final pixels from a corpus, as --corpus does, ranked and seeded for this engine's content.</summary>
    public Engine Attach(Corpus corpus)
    {
        ObjectDisposedException.ThrowIf(corpus.IsDisposed, corpus);
        lock (gate) Call(err => Native.b1u_ffi_engine_attach(h, corpus.Handle, err, (nuint)err.Length));
        return this;
    }

    public Engine Detach()
    {
        lock (gate) Native.b1u_ffi_engine_detach(h);
        return this;
    }

    /// <summary>Statistics of the last synthesised frame, or null without a corpus.</summary>
    public SynthStats? Stats
    {
        get
        {
            double[] v = new double[4];
            lock (gate)
                if (Native.b1u_ffi_engine_synth_stats(h, v) != 0) return null;
            return new SynthStats(v[0], v[1], v[2], v[3]);
        }
    }

    public void Dispose() => h.Dispose();
}
