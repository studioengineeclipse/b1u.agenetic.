// Tests for the Dart binding, against the real CLI.
//   B1U_LIB=build/libb1u.so dart run bindings/dart/test/b1u_test.dart bin/b1u <scratch dir>
// What they establish, beyond "it links":
// - the binding renders what the CLI renders: stills, scenes, corpus synthesis and whole videos,
//   with the CLI's PNGs decoded here by dart:io's zlib, independently of B1U's decoder;
// - 8 isolates (separate OS threads), each with engines, over ONE shared corpus give the
//   serial results;
// - lifetimes are safe, and a bad option fails with the CLI's own message.
import 'dart:io';
import 'dart:isolate';
import 'dart:typed_data';

import '../lib/b1u.dart' as b1u;

const w = 192, h = 108;
var pass = 0, fail = 0;
var bin = 'bin/b1u';
late Directory tmp;

Future<void> check(String what, Future<Object?> Function() f) async {
  Object? r;
  try {
    r = await f();
  } catch (e) {
    fail++;
    print('  FAIL $what: $e');
    return;
  }
  if (r == true) {
    pass++;
    print('  ok   $what');
  } else {
    fail++;
    print('  FAIL $what${r is String ? ': $r' : ''}');
  }
}

Future<ProcessResult> run(List<String> args) => Process.run(bin, args);

Future<String> cli(List<String> args) async {
  final r = await run(args);
  if (r.exitCode != 0) throw Exception('b1u ${args.join(' ')} failed: ${r.stderr}');
  return r.stdout as String;
}

/// a PNG decoded with dart:io's zlib (non-interlaced 8-bit RGB/RGBA), as RGB8
Uint8List decodePng(Uint8List png) {
  const sig = [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a];
  for (var i = 0; i < 8; i++) {
    if (png[i] != sig[i]) throw Exception('not a PNG');
  }
  final bd = ByteData.sublistView(png);
  var pw = 0, ph = 0, ch = 0;
  final idat = BytesBuilder();
  for (var o = 8; o < png.length;) {
    final n = bd.getUint32(o), type = String.fromCharCodes(png.sublist(o + 4, o + 8));
    if (type == 'IHDR') {
      pw = bd.getUint32(o + 8);
      ph = bd.getUint32(o + 12);
      if (png[o + 16] != 8 || png[o + 20] != 0 || (png[o + 17] != 2 && png[o + 17] != 6)) throw Exception('unsupported PNG');
      ch = png[o + 17] == 6 ? 4 : 3;
    } else if (type == 'IDAT') {
      idat.add(png.sublist(o + 8, o + 8 + n));
    }
    o += 12 + n;
  }
  final d = ZLibDecoder().convert(idat.takeBytes());
  final stride = pw * ch, rgb = Uint8List(pw * ph * 3);
  var cur = Uint8List(stride), prev = Uint8List(stride);
  for (var y = 0; y < ph; y++) {
    final f = d[y * (stride + 1)];
    for (var i = 0; i < stride; i++) {
      final x = d[y * (stride + 1) + 1 + i], a = i >= ch ? cur[i - ch] : 0, b = prev[i], c = i >= ch ? prev[i - ch] : 0;
      final p = a + b - c, pa = (p - a).abs(), pb = (p - b).abs(), pc = (p - c).abs();
      final pred = switch (f) {
        0 => 0,
        1 => a,
        2 => b,
        3 => (a + b) >> 1,
        4 => pa <= pb && pa <= pc ? a : (pb <= pc ? b : c),
        _ => throw Exception('bad filter $f'),
      };
      cur[i] = (x + pred) & 255;
    }
    for (var px = 0; px < pw; px++) {
      rgb.setRange((y * pw + px) * 3, (y * pw + px) * 3 + 3, cur, px * ch);
    }
    final t = cur;
    cur = prev;
    prev = t;
  }
  return rgb;
}

var _n = 0;
Future<Uint8List> cliPixels(String prompt, int? seed, double t, [List<String> extra = const []]) async {
  final out = '${tmp.path}/cli-${_n++}.png';
  await cli(['render', prompt, '-w', '$w', '-h', '$h', '-t', '$t', if (seed != null) ...['--seed', '$seed'], ...extra, '-o', out]);
  final rgb = decodePng(await File(out).readAsBytes());
  await File(out).delete();
  return rgb;
}

Object same(Uint8List a, Uint8List b) {
  if (a.length != b.length) return 'sizes ${a.length} / ${b.length}';
  var n = 0, first = -1;
  for (var i = 0; i < a.length; i++) {
    if (a[i] != b[i]) {
      n++;
      if (first < 0) first = i;
    }
  }
  return n == 0 ? true : '$n of ${a.length} bytes differ (first at $first)';
}

Uint8List render(String prompt, int seed, double t, int threads, b1u.Corpus? c) {
  final e = b1u.Engine(w, h, threads);
  try {
    e.prompt(prompt, seed);
    if (c != null) e.attach(c);
    return e.render(t);
  } finally {
    e.close();
  }
}

const prompts = ['a forest glade with ruins', 'snowy mountains at dawn', 'neon city at night', 'an anime school hallway at sunset'];

/// isolate k's three renders, on engines attached to the corpus at [addr]. A top-level function,
/// so the isolate's closure captures only these two integers.
Future<List<Uint8List>> isolateJobs(int k, int addr) => Isolate.run(() {
      final out = <Uint8List>[];
      for (var j = 0; j < 3; j++) {
        final i = (k * 3 + j) % prompts.length;
        final e = b1u.Engine(w, h, 2).prompt(prompts[i], 10 + i).attachAddress(addr);
        out.add(e.render(0.25 * (i + 1)));
        e.close();
      }
      return out;
    });

Future<void> main(List<String> args) async {
  if (args.isNotEmpty) bin = args[0];
  tmp = await Directory(args.length > 1 ? args[1] : Directory.systemTemp.path).createTemp('b1u-dart');
  print('[Dart binding (dart:ffi over the flat C ABI): the CLI\'s pixels, stills and videos, from 8 isolates]');

  await check('version and C ABI are the CLI\'s library\'s', () async => (await cli(['version'])).trim() == 'b1u ${b1u.version}');

  for (final (p, s, t) in [('snowy mountains at dawn', 1, 1.0), ('neon city at night', 5, 0.5)]) {
    await check('render = CLI render: "$p" seed $s t=$t', () async => same(render(p, s, t, 2, null), await cliPixels(p, s, t)));
  }

  const emoji = 'a forest glade 🌲 with ruins';
  await check('a prompt with an emoji renders as in the CLI (UTF-8 both ways)', () async {
    if (!(await cli(['scene', emoji])).contains('prompt "$emoji"')) return 'the CLI did not receive the emoji intact';
    return same(render(emoji, 3, 0.5, 2, null), await cliPixels(emoji, 3, 0.5));
  });

  await check('1 and 4 fabric threads give identical frames', () async =>
      same(render('a lighthouse on islands by the ocean at sunset', 9, 1.5, 1, null),
          render('a lighthouse on islands by the ocean at sunset', 9, 1.5, 4, null)));

  await check('a .b1s scene from `b1u scene` renders as its prompt and reads back identically', () async {
    final b1s = await cli(['scene', 'three marble pillars in a misty forest', '--seed', '3']);
    final a = b1u.Engine(w, h, 2).scene(b1s), b = b1u.Engine(w, h, 2).prompt('three marble pillars in a misty forest', 3);
    try {
      if (a.sceneText != b1s) return 'scene text does not round-trip';
      return same(a.render(0.5), b.render(0.5));
    } finally {
      a.close();
      b.close();
    }
  });

  // a corpus, learned by the CLI
  final corpus = '${tmp.path}/c.b1w', f = '${tmp.path}/f.png', m = '${tmp.path}/m.png';
  await cli(['render', 'a forest path with stone ruins anime', '-w', '320', '-h', '180', '-o', f]);
  await cli(['render', 'snowy mountains at dawn', '-w', '320', '-h', '180', '-o', m]);
  await cli(['learn', f, '--tags', 'forest ruins path', m, '--tags', 'mountains snow', '-w', '320', '-h', '180', '-o', corpus]);
  final copts = ['--corpus', corpus, '--k', '2', '--grade', '0'];

  final c = b1u.Corpus.load(corpus, '--k 2 --grade 0 --threads 2');
  for (final (p, s, t) in [('a forest glade with ruins', 4, 2.5), ('neon city at night', 0, 0.5)]) {
    await check('synth render = CLI --corpus render: "$p" seed $s', () async =>
        same(render(p, s, t, 2, c), await cliPixels(p, s == 0 ? null : s, t, copts)));
  }

  await check('a video = `b1u video` frame by frame (6 frames, the synth field carried between them)', () async {
    final prefix = '${tmp.path}/v';
    await cli(['video', 'a forest glade with ruins', '-w', '$w', '-h', '$h', '--seed', '4', '-d', '1', '--fps', '6', '--no-audio', '-o', prefix, ...copts]);
    final e = b1u.Engine(w, h, 2).prompt('a forest glade with ruins', 4).attach(c);
    try {
      var i = 0;
      for (final fr in e.video(1, 6)) {
        final file = File('${prefix}_${i.toString().padLeft(5, '0')}.png');
        if (!file.existsSync()) return 'the CLI wrote no frame $i';
        final d = same(fr, decodePng(file.readAsBytesSync()));
        if (d != true) return 'frame $i: $d';
        i++;
      }
      return i == 6 && !File('${prefix}_${i.toString().padLeft(5, '0')}.png').existsSync() ? true : '$i frames';
    } finally {
      e.close();
    }
  });

  await check('re-targeting an attached engine (new prompt and seed) = a fresh engine', () async {
    final e = b1u.Engine(w, h, 2).prompt('neon city at night', 2).attach(c);
    try {
      e.render(0.5);
      e.prompt('a forest glade with ruins', 4);
      return same(e.render(2.5), render('a forest glade with ruins', 4, 2.5, 2, c));
    } finally {
      e.close();
    }
  });

  await check('synth statistics are reported, and absent without a corpus', () async {
    final e = b1u.Engine(w, h, 2).prompt('a forest glade with ruins', 4);
    try {
      if (e.stats != null) return 'statistics without a corpus';
      e.attach(c).render(1);
      final st = e.stats!;
      return st.meanPatchError >= 0 && st.coherence > 0 && st.ms > 0;
    } finally {
      e.close();
    }
  });

  final serial = [for (var i = 0; i < prompts.length; i++) render(prompts[i], 10 + i, 0.25 * (i + 1), 2, null)];
  final serialSynth = [for (var i = 0; i < prompts.length; i++) render(prompts[i], 10 + i, 0.25 * (i + 1), 2, c)];
  await check('8 isolates x 3 renders over one shared corpus = the serial renders', () async {
    final addr = c.address;
    final jobs = [for (var k = 0; k < 8; k++) isolateJobs(k, addr)];
    final results = await Future.wait(jobs);
    for (var k = 0; k < 8; k++) {
      for (var j = 0; j < 3; j++) {
        final i = (k * 3 + j) % prompts.length, d = same(results[k][j], serialSynth[i]);
        if (d != true) return 'isolate $k job $j: $d';
      }
    }
    return true;
  });

  await check('a corpus closed while an engine uses it lives until the engine is done', () async {
    final c2 = b1u.Corpus.load(corpus, '--k 2 --grade 0');
    final e = b1u.Engine(w, h, 2).prompt(prompts[0], 10).attach(c2);
    c2.close();
    final r = same(e.render(0.25), serialSynth[0]);
    e.close();
    try {
      b1u.Engine(w, h, 1).attach(c2);
      return 'attached a closed corpus';
    } on StateError {
      return r;
    }
  });
  c.close();

  await check('a bad option fails with the CLI\'s own message (one parser, in the library)', () async {
    final r = await run(['render', 'x', '-w', '64', '-h', '36', ...copts, '--k', '0', '-o', '${tmp.path}/x.png']);
    try {
      b1u.Corpus.load(corpus, '--k 0');
      return 'accepted --k 0';
    } on b1u.B1UException catch (e) {
      final cliErr = (r.stderr as String).trim();
      return r.exitCode == 2 && cliErr == 'b1u: ${e.message}' ? true : "CLI '$cliErr' / binding '${e.message}'";
    }
  });

  await check('failures are exceptions with the library\'s message', () async {
    try {
      b1u.Corpus.load('${tmp.path}/missing.b1w');
      return 'loaded a missing corpus';
    } on b1u.B1UException catch (e) {
      if (!e.message.contains('missing.b1w')) return 'message: ${e.message}';
    }
    final e = b1u.Engine(w, h, 1);
    try {
      e.scene('b1u-scene 1\nno_such_field 3\n');
      return 'accepted a bad scene';
    } on b1u.B1UException catch (x) {
      if (x.message.isEmpty) return 'empty message';
    }
    e.close();
    try {
      b1u.Engine(0, 10);
      return 'accepted a 0-wide engine';
    } on b1u.B1UException {
      // expected
    }
    try {
      e.render(0);
      return 'rendered on a closed engine';
    } on StateError {
      return true;
    }
  });

  await check('png() encodes pixels that dart:io\'s zlib decodes back', () async => same(serial[2], decodePng(b1u.png(serial[2], w, h))));

  await tmp.delete(recursive: true);
  print('\ndart binding: $pass passed, $fail failed');
  exit(fail == 0 ? 0 : 1);
}
