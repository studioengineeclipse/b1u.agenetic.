// b1u-farm: render one B1U video across many worker processes, deterministically.
//
// B1U frames are a pure function of (prompt, seed, size, time, frame number), so a timeline
// can be split into contiguous shards rendered in parallel -- on one machine's cores or, by
// pointing -b1u at a wrapper, on many machines -- and the result is the same, bit for bit,
// as a single run. The farm does not take that on faith: it writes a manifest with every
// frame's SHA-256, and -check re-renders sample frames under a different sharding and
// compares them.
//
// With a learned corpus (--corpus in -args), synthesis carries state from frame to frame, so a
// shard boundary starts a new shot and its frames differ from a single run's; the farm refuses
// that unless -allow-shots is given.
//
//	b1u-farm -b1u bin/b1u -prompt "neon city at night" -w 640 -h 360 -d 10 -fps 24 -workers 4 -o out/f
package main

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

type shard struct {
	From, To int
	Seconds  float64
	Err      string `json:",omitempty"`
}

type manifest struct {
	Prompt  string
	Seed    string
	W, H    int
	Seconds float64
	FPS     float64
	Frames  int
	Workers int
	Shards  []shard
	SHA256  []string // per frame, in order
	Wall    float64
	Checked []int `json:",omitempty"` // frames re-rendered under another sharding
}

func renderRange(bin string, base []string, prefix string, from, to int) error {
	args := append(append([]string{}, base...), "--from", fmt.Sprint(from), "--to", fmt.Sprint(to), "-o", prefix)
	cmd := exec.Command(bin, args...)
	out, err := cmd.CombinedOutput()
	if err != nil {
		return fmt.Errorf("%v: %s", err, strings.TrimSpace(lastLine(string(out))))
	}
	return nil
}

func lastLine(s string) string {
	s = strings.TrimSpace(s)
	if i := strings.LastIndex(s, "\n"); i >= 0 {
		return s[i+1:]
	}
	return s
}

func frameSHA(prefix string, n int) (string, error) {
	b, err := os.ReadFile(fmt.Sprintf("%s_%05d.png", prefix, n))
	if err != nil {
		return "", err
	}
	h := sha256.Sum256(b)
	return hex.EncodeToString(h[:]), nil
}

func main() {
	bin := flag.String("b1u", "bin/b1u", "the b1u binary (or a wrapper that runs it elsewhere)")
	prompt := flag.String("prompt", "", "prompt")
	w := flag.Int("w", 640, "width")
	h := flag.Int("h", 360, "height")
	dur := flag.Float64("d", 4, "duration (s)")
	fps := flag.Float64("fps", 24, "frames per second")
	seed := flag.String("seed", "", "seed (default: b1u's)")
	workers := flag.Int("workers", 4, "parallel shards")
	out := flag.String("o", "", "output prefix: frames are written as PREFIX_NNNNN.png, the manifest as PREFIX.json")
	extra := flag.String("args", "", "extra b1u video arguments (space-separated)")
	check := flag.Int("check", 3, "re-render this many frames under a different sharding and compare (0: off)")
	allowShots := flag.Bool("allow-shots", false, "allow --corpus (shard boundaries become shot boundaries)")
	flag.Parse()
	if *prompt == "" || *out == "" || *workers < 1 {
		fmt.Fprintln(os.Stderr, "usage: b1u-farm -prompt P -o PREFIX [-b1u bin] [-w W -h H -d S -fps F -workers N -seed S -args '...' -check N]")
		os.Exit(2)
	}
	if strings.Contains(*extra, "--corpus") && !*allowShots {
		fmt.Fprintln(os.Stderr, "b1u-farm: --corpus synthesis carries state across frames; shards would start new shots. Use -allow-shots to accept that.")
		os.Exit(2)
	}
	nframes := int(math.Floor(*dur**fps + 0.5))
	if nframes < 1 {
		nframes = 1
	}
	if *workers > nframes {
		*workers = nframes
	}
	base := []string{"video", *prompt, "-w", fmt.Sprint(*w), "-h", fmt.Sprint(*h), "-d", fmt.Sprint(*dur), "--fps", fmt.Sprint(*fps), "--no-audio"}
	if *seed != "" {
		base = append(base, "--seed", *seed)
	}
	if *extra != "" {
		base = append(base, strings.Fields(*extra)...)
	}
	if err := os.MkdirAll(filepath.Dir(*out), 0o755); err != nil {
		fmt.Fprintln(os.Stderr, "b1u-farm:", err)
		os.Exit(1)
	}

	t0 := time.Now()
	m := manifest{Prompt: *prompt, Seed: *seed, W: *w, H: *h, Seconds: *dur, FPS: *fps, Frames: nframes, Workers: *workers}
	m.Shards = make([]shard, *workers)
	var wg sync.WaitGroup
	for i := 0; i < *workers; i++ {
		from, to := i*nframes / *workers, (i+1)*nframes / *workers
		m.Shards[i] = shard{From: from, To: to}
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			s := time.Now()
			if err := renderRange(*bin, base, *out, m.Shards[i].From, m.Shards[i].To); err != nil {
				m.Shards[i].Err = err.Error()
			}
			m.Shards[i].Seconds = time.Since(s).Seconds()
		}(i)
	}
	wg.Wait()
	failed := false
	for _, s := range m.Shards {
		if s.Err != "" {
			fmt.Fprintf(os.Stderr, "b1u-farm: shard [%d,%d): %s\n", s.From, s.To, s.Err)
			failed = true
		}
	}
	m.SHA256 = make([]string, nframes)
	for n := 0; n < nframes && !failed; n++ {
		d, err := frameSHA(*out, n)
		if err != nil {
			fmt.Fprintln(os.Stderr, "b1u-farm: missing frame:", err)
			failed = true
			break
		}
		m.SHA256[n] = d
	}
	m.Wall = time.Since(t0).Seconds()

	// self-check: sample frames rendered alone (a different sharding) must match
	mismatch := 0
	if !failed && *check > 0 {
		tmp, err := os.MkdirTemp(filepath.Dir(*out), "farm-check-")
		if err == nil {
			defer os.RemoveAll(tmp)
			for k := 0; k < *check && k < nframes; k++ {
				n := (k*2 + 1) * nframes / (2 * *check) // spread across the timeline, off the shard edges
				p := filepath.Join(tmp, "c")
				if err := renderRange(*bin, base, p, n, n+1); err != nil {
					fmt.Fprintln(os.Stderr, "b1u-farm: check render:", err)
					mismatch++
					continue
				}
				d, err := frameSHA(p, n)
				if err != nil || d != m.SHA256[n] {
					fmt.Fprintf(os.Stderr, "b1u-farm: frame %d differs when rendered alone\n", n)
					mismatch++
				}
				m.Checked = append(m.Checked, n)
			}
		}
	}
	js, _ := json.MarshalIndent(m, "", " ")
	if err := os.WriteFile(*out+".json", js, 0o644); err != nil {
		fmt.Fprintln(os.Stderr, "b1u-farm:", err)
		failed = true
	}
	if failed || mismatch > 0 {
		os.Exit(1)
	}
	fmt.Printf("b1u-farm: %d frames in %d shards, %.1f s wall; %d checked frames identical; manifest %s.json\n",
		nframes, *workers, m.Wall, len(m.Checked), *out)
}
