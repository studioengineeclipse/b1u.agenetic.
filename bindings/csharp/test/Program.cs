// Tests for the C# binding, against the real CLI.
//   B1U_LIB=build/libb1u.so dotnet run --project bindings/csharp/test -- bin/b1u <scratch dir>
// What they establish, beyond "it links":
// - the binding renders what the CLI renders: stills, scenes, corpus synthesis and whole videos,
//   with the CLI's PNGs decoded here by .NET's own zlib, independently of B1U's decoder;
// - many .NET threads, each with an engine, over ONE shared corpus give the serial results;
// - lifetimes are safe: a corpus disposed while engines use it lives until they are done;
// - a bad option fails with the CLI's own message, because both parse it in the library.
using System.Diagnostics;
using System.Globalization;
using System.IO.Compression;
using System.Text;
using B1U;

static class Program
{
    const int W = 192, H = 108;
    static int pass, fail;
    static string bin = "bin/b1u", tmp = "";

    static void Check(string what, Func<object> f)
    {
        object r;
        try { r = f(); }
        catch (Exception e) { fail++; Console.WriteLine($"  FAIL {what}: {e.GetType().Name}: {e.Message}"); return; }
        if (r is true) { pass++; Console.WriteLine($"  ok   {what}"); }
        else { fail++; Console.WriteLine($"  FAIL {what}{(r is string s ? ": " + s : "")}"); }
    }

    static string F(float x) => x.ToString("R", CultureInfo.InvariantCulture);

    /// run the CLI (argv is UTF-8 on Unix); returns (exit code, stdout, stderr)
    static (int, string, string) Run(params string[] args)
    {
        var psi = new ProcessStartInfo(bin) { RedirectStandardOutput = true, RedirectStandardError = true, UseShellExecute = false };
        foreach (string a in args) psi.ArgumentList.Add(a);
        using var p = Process.Start(psi)!;
        Task<string> err = p.StandardError.ReadToEndAsync();
        string o = p.StandardOutput.ReadToEnd();
        p.WaitForExit();
        return (p.ExitCode, o, err.Result);
    }

    static string Cli(params string[] args)
    {
        var (rc, o, e) = Run(args);
        if (rc != 0) throw new Exception($"b1u {string.Join(' ', args)} failed: {e.Trim()}");
        return o;
    }

    /// a PNG decoded with .NET's zlib (non-interlaced 8-bit RGB/RGBA), as RGB8
    static byte[] DecodePng(byte[] png, out int w, out int h)
    {
        byte[] sig = { 0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a };
        if (!png.AsSpan(0, 8).SequenceEqual(sig)) throw new Exception("not a PNG");
        int Be(int o) => png[o] << 24 | png[o + 1] << 16 | png[o + 2] << 8 | png[o + 3];
        w = h = 0;
        int ch = 0;
        var idat = new MemoryStream();
        for (int o = 8; o < png.Length;)
        {
            int n = Be(o);
            string type = Encoding.ASCII.GetString(png, o + 4, 4);
            if (type == "IHDR")
            {
                w = Be(o + 8); h = Be(o + 12);
                if (png[o + 16] != 8 || png[o + 20] != 0 || (png[o + 17] != 2 && png[o + 17] != 6)) throw new Exception("unsupported PNG");
                ch = png[o + 17] == 6 ? 4 : 3;
            }
            else if (type == "IDAT") idat.Write(png, o + 8, n);
            o += 12 + n;
        }
        idat.Position = 0;
        var raw = new MemoryStream();
        using (var z = new ZLibStream(idat, CompressionMode.Decompress)) z.CopyTo(raw);
        byte[] d = raw.ToArray();
        int stride = w * ch;
        byte[] cur = new byte[stride], prev = new byte[stride], rgb = new byte[w * h * 3];
        for (int y = 0; y < h; y++)
        {
            int f = d[y * (stride + 1)];
            for (int i = 0; i < stride; i++)
            {
                int x = d[y * (stride + 1) + 1 + i], a = i >= ch ? cur[i - ch] : 0, b = prev[i], c = i >= ch ? prev[i - ch] : 0;
                int pr = a + b - c, pa = Math.Abs(pr - a), pb = Math.Abs(pr - b), pc = Math.Abs(pr - c);
                int pred = f switch { 0 => 0, 1 => a, 2 => b, 3 => (a + b) >> 1, 4 => pa <= pb && pa <= pc ? a : pb <= pc ? b : c, _ => throw new Exception("bad filter") };
                cur[i] = (byte)(x + pred);
            }
            for (int px = 0; px < w; px++) Array.Copy(cur, px * ch, rgb, (y * w + px) * 3, 3);
            (cur, prev) = (prev, cur);
        }
        return rgb;
    }

    static byte[] CliPixels(string prompt, ulong? seed, float t, params string[] extra)
    {
        string png = Path.Combine(tmp, $"cli-{Guid.NewGuid():N}.png");
        var a = new List<string> { "render", prompt, "-w", $"{W}", "-h", $"{H}", "-t", F(t) };
        if (seed is ulong s) a.AddRange(new[] { "--seed", $"{s}" });
        a.AddRange(extra);
        a.AddRange(new[] { "-o", png });
        Cli(a.ToArray());
        byte[] rgb = DecodePng(File.ReadAllBytes(png), out _, out _);
        File.Delete(png);
        return rgb;
    }

    static object Same(byte[] a, byte[] b)
    {
        if (a.Length != b.Length) return $"sizes {a.Length} / {b.Length}";
        int n = 0, first = -1;
        for (int i = 0; i < a.Length; i++) if (a[i] != b[i]) { n++; if (first < 0) first = i; }
        return n == 0 ? true : $"{n} of {a.Length} bytes differ (first at {first})";
    }

    static byte[] Render(string prompt, ulong seed, float t, int threads, Corpus? c)
    {
        using var e = new Engine(W, H, threads);
        e.Prompt(prompt, seed);
        if (c != null) e.Attach(c);
        return e.Render(t);
    }

    static int Main(string[] args)
    {
        if (args.Length > 0) bin = args[0];
        tmp = args.Length > 1 ? Directory.CreateDirectory(Path.Combine(args[1], $"b1u-cs-{Environment.ProcessId}")).FullName
                              : Directory.CreateTempSubdirectory("b1u-cs").FullName;
        Console.WriteLine("[C# binding (P/Invoke over the flat C ABI): the CLI's pixels, stills and videos, from any thread]");

        Check("version and C ABI are the CLI's library's", () => Cli("version").Trim() == "b1u " + Library.Version && Library.Abi == 1);

        foreach (var (p, s, t) in new[] { ("snowy mountains at dawn", 1UL, 1.0f), ("neon city at night", 5UL, 0.5f) })
            Check($"render = CLI render: \"{p}\" seed {s} t={F(t)}", () => Same(Render(p, s, t, 2, null), CliPixels(p, s, t)));

        string emoji = "a forest glade 🌲 with ruins";
        Check("a prompt with an emoji renders as in the CLI (UTF-8 both ways)", () =>
        {
            if (!Cli("scene", emoji).Contains($"prompt \"{emoji}\"")) return "the CLI did not receive the emoji intact";
            return Same(Render(emoji, 3, 0.5f, 2, null), CliPixels(emoji, 3, 0.5f));
        });

        Check("1 and 4 fabric threads give identical frames", () =>
            Same(Render("a lighthouse on islands by the ocean at sunset", 9, 1.5f, 1, null),
                 Render("a lighthouse on islands by the ocean at sunset", 9, 1.5f, 4, null)));

        Check("a .b1s scene from `b1u scene` renders as its prompt and reads back identically", () =>
        {
            string b1s = Cli("scene", "three marble pillars in a misty forest", "--seed", "3");
            using Engine a = new(W, H, 2), b = new(W, H, 2);
            a.Scene(b1s);
            b.Prompt("three marble pillars in a misty forest", 3);
            if (a.SceneText != b1s) return "scene text does not round-trip";
            return Same(a.Render(0.5f), b.Render(0.5f));
        });

        // a corpus, learned by the CLI
        string corpus = Path.Combine(tmp, "c.b1w"), f = Path.Combine(tmp, "f.png"), m = Path.Combine(tmp, "m.png");
        Cli("render", "a forest path with stone ruins anime", "-w", "320", "-h", "180", "-o", f);
        Cli("render", "snowy mountains at dawn", "-w", "320", "-h", "180", "-o", m);
        Cli("learn", f, "--tags", "forest ruins path", m, "--tags", "mountains snow", "-w", "320", "-h", "180", "-o", corpus);
        string[] copts = { "--corpus", corpus, "--k", "2", "--grade", "0" };

        using (Corpus c = Corpus.Load(corpus, "--k 2 --grade 0 --threads 2"))
        {
            foreach (var (p, s, t) in new[] { ("a forest glade with ruins", 4UL, 2.5f), ("neon city at night", 0UL, 0.5f) })
                Check($"synth render = CLI --corpus render: \"{p}\" seed {s}", () =>
                    Same(Render(p, s, t, 2, c), CliPixels(p, s == 0 ? null : s, t, copts)));

            Check("a video = `b1u video` frame by frame (6 frames, the synth field carried between them)", () =>
            {
                string prefix = Path.Combine(tmp, "v");
                Cli(new[] { "video", "a forest glade with ruins", "-w", $"{W}", "-h", $"{H}", "--seed", "4", "-d", "1", "--fps", "6", "--no-audio", "-o", prefix }.Concat(copts).ToArray());
                using var e = new Engine(W, H, 2);
                e.Prompt("a forest glade with ruins", 4).Attach(c);
                int i = 0;
                foreach (byte[] fr in e.Video(1, 6))
                {
                    string file = $"{prefix}_{i:D5}.png";
                    if (!File.Exists(file)) return $"the CLI wrote no frame {i}";
                    if (Same(fr, DecodePng(File.ReadAllBytes(file), out _, out _)) is string d) return $"frame {i}: {d}";
                    i++;
                }
                return i == 6 && !File.Exists($"{prefix}_{i:D5}.png") ? true : $"{i} frames";
            });

            Check("re-targeting an attached engine (new prompt and seed) = a fresh engine", () =>
            {
                using var e = new Engine(W, H, 2);
                e.Prompt("neon city at night", 2).Attach(c).Render(0.5f);
                e.Prompt("a forest glade with ruins", 4);
                return Same(e.Render(2.5f), Render("a forest glade with ruins", 4, 2.5f, 2, c));
            });

            Check("synth statistics are reported, and absent without a corpus", () =>
            {
                using var e = new Engine(W, H, 2);
                e.Prompt("a forest glade with ruins", 4);
                if (e.Stats != null) return "statistics without a corpus";
                e.Attach(c).Render(1f);
                return e.Stats is SynthStats st && st.MeanPatchError >= 0 && st.Coherence > 0 && st.Ms > 0;
            });

            string[] prompts = { "a forest glade with ruins", "snowy mountains at dawn", "neon city at night", "an anime school hallway at sunset" };
            byte[][] serial = prompts.Select((p, i) => Render(p, (ulong)(10 + i), 0.25f * (i + 1), 2, c)).ToArray();
            Check("8 threads x 3 renders over one shared corpus = the serial renders", () =>
            {
                var jobs = Enumerable.Range(0, 24).Select(j => Task.Factory.StartNew(() =>
                {
                    int i = j % prompts.Length;
                    return Same(Render(prompts[i], (ulong)(10 + i), 0.25f * (i + 1), 2, c), serial[i]);
                }, TaskCreationOptions.LongRunning)).ToArray();
                Task.WaitAll(jobs);
                for (int j = 0; j < jobs.Length; j++) if (jobs[j].Result is string d) return $"job {j}: {d}";
                return true;
            });

            Check("a corpus disposed while an engine uses it lives until the engine is done", () =>
            {
                var c2 = Corpus.Load(corpus, "--k 2 --grade 0");
                using var e = new Engine(W, H, 2);
                e.Prompt(prompts[0], 10).Attach(c2);
                c2.Dispose();
                object r = Same(e.Render(0.25f), serial[0]);
                try { new Engine(W, H, 1).Attach(c2); return "attached a disposed corpus"; }
                catch (ObjectDisposedException) { return r; }
            });
        }

        Check("a bad option fails with the CLI's own message (one parser, in the library)", () =>
        {
            var (rc, _, cliErr) = Run("render", "x", "-w", "64", "-h", "36", "--corpus", corpus, "--k", "0", "-o", Path.Combine(tmp, "x.png"));
            try { Corpus.Load(corpus, "--k 0"); return "accepted --k 0"; }
            catch (B1UException e) { return rc == 2 && cliErr.Trim() == "b1u: " + e.Message ? true : $"CLI '{cliErr.Trim()}' / binding '{e.Message}'"; }
        });

        Check("failures are exceptions with the library's message", () =>
        {
            try { Corpus.Load(Path.Combine(tmp, "missing.b1w")); return "loaded a missing corpus"; }
            catch (B1UException e) { if (!e.Message.Contains("missing.b1w")) return "message: " + e.Message; }
            try { using var e = new Engine(W, H, 1); e.Scene("b1u-scene 1\nno_such_field 3\n"); return "accepted a bad scene"; }
            catch (B1UException e) { if (e.Message.Length == 0) return "empty message"; }
            try { new Engine(0, 10); return "accepted a 0-wide engine"; }
            catch (B1UException) { }
            var d = new Engine(W, H, 1);
            d.Dispose();
            try { d.Render(0); return "rendered on a disposed engine"; }
            catch (ObjectDisposedException) { return true; }
        });

        Check("Library.Png encodes pixels that .NET's zlib decodes back", () =>
        {
            byte[] rgb = Render("neon city at night", 5, 0.5f, 2, null);
            byte[] back = DecodePng(Library.Png(rgb, W, H), out int w, out int h);
            return w == W && h == H ? Same(rgb, back) : $"{w}x{h}";
        });

        Directory.Delete(tmp, true);
        Console.WriteLine($"\nc# binding: {pass} passed, {fail} failed");
        return fail == 0 ? 0 : 1;
    }
}
