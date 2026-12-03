/// B1U for Dart and Flutter: dart:ffi over the flat C ABI (include/b1u/ffi.h) of libb1u.so,
/// with no package dependencies.
///
/// Same inputs, same pixels: `Engine.render(t)` after `prompt(p, seed)` is
/// `b1u render p --seed seed -t t` at the same size, byte for byte, with or without a corpus.
/// The library is opened from the B1U_LIB environment variable, else as `libb1u.so`.
library;

import 'dart:convert';
import 'dart:ffi';
import 'dart:io';
import 'dart:typed_data';

/// The C ABI version these bindings are written for.
const int abi = 1;

/// A failure reported by the library, carrying its message.
class B1UException implements Exception {
  final String message;
  B1UException(this.message);
  @override
  String toString() => 'B1UException: $message';
}

/// Statistics of an engine's last synthesised frame.
class SynthStats {
  final double meanPatchError, coherence, coherenceDetail, ms;
  const SynthStats(this.meanPatchError, this.coherence, this.coherenceDetail, this.ms);
}

final DynamicLibrary _lib = DynamicLibrary.open(Platform.environment['B1U_LIB'] ?? 'libb1u.so');

typedef _P = Pointer<Void>;
typedef _S = Pointer<Uint8>;

final _abi = _lib.lookupFunction<Int32 Function(), int Function()>('b1u_ffi_abi');
final _version = _lib.lookupFunction<_S Function(), _S Function()>('b1u_ffi_version');
final _alloc = _lib.lookupFunction<_S Function(Size), _S Function(int)>('b1u_ffi_alloc');
final _freeP = _lib.lookup<NativeFunction<Void Function(Pointer<Void>)>>('b1u_ffi_free');
final _free = _freeP.asFunction<void Function(Pointer<Void>)>();
final _engineNew = _lib.lookupFunction<_P Function(Int32, Int32, Int32, _S, Size), _P Function(int, int, int, _S, int)>('b1u_ffi_engine_new');
final _engineFreeP = _lib.lookup<NativeFunction<Void Function(_P)>>('b1u_ffi_engine_free');
final _engineFree = _engineFreeP.asFunction<void Function(_P)>();
final _prompt = _lib.lookupFunction<Int32 Function(_P, _S, Uint64, _S, Size), int Function(_P, _S, int, _S, int)>('b1u_ffi_engine_prompt');
final _scene = _lib.lookupFunction<Int32 Function(_P, _S, _S, Size), int Function(_P, _S, _S, int)>('b1u_ffi_engine_scene');
final _sceneText = _lib.lookupFunction<_S Function(_P), _S Function(_P)>('b1u_ffi_engine_scene_text');
final _frameAt = _lib.lookupFunction<Int32 Function(_P, Float), int Function(_P, double)>('b1u_ffi_engine_frame_at');
final _render = _lib.lookupFunction<Int32 Function(_P, Float, Int32, _S, Size, _S, Size), int Function(_P, double, int, _S, int, _S, int)>(
    'b1u_ffi_engine_render');
final _videoFrames = _lib.lookupFunction<Int32 Function(Float, Float), int Function(double, double)>('b1u_ffi_video_frames');
final _videoTime = _lib.lookupFunction<Float Function(Int32, Float), double Function(int, double)>('b1u_ffi_video_time');
final _corpusLoad = _lib.lookupFunction<_P Function(_S, _S, _S, Size), _P Function(_S, _S, _S, int)>('b1u_ffi_corpus_load');
final _corpusReleaseP = _lib.lookup<NativeFunction<Void Function(_P)>>('b1u_ffi_corpus_release');
final _corpusRelease = _corpusReleaseP.asFunction<void Function(_P)>();
final _attach = _lib.lookupFunction<Int32 Function(_P, _P, _S, Size), int Function(_P, _P, _S, int)>('b1u_ffi_engine_attach');
final _detach = _lib.lookupFunction<Void Function(_P), void Function(_P)>('b1u_ffi_engine_detach');
final _stats = _lib.lookupFunction<Int32 Function(_P, Pointer<Double>), int Function(_P, Pointer<Double>)>('b1u_ffi_engine_synth_stats');
final _png = _lib.lookupFunction<Int32 Function(_S, Int32, Int32, Pointer<_S>, Pointer<Size>, _S, Size),
    int Function(_S, int, int, Pointer<_S>, Pointer<Size>, _S, int)>('b1u_ffi_png');

const int _errN = 512;

/// NUL-terminated UTF-8 in library memory; the caller frees it
_S _utf8(String s) {
  final b = utf8.encode(s);
  if (b.contains(0)) throw ArgumentError('text contains a NUL character');
  final p = _alloc(b.length + 1);
  p.asTypedList(b.length + 1).setAll(0, b);
  return p;
}

String _text(_S p) {
  var n = 0;
  while (p[n] != 0) {
    n++;
  }
  return utf8.decode(p.asTypedList(n));
}

/// run f with a fresh error buffer; throws the library's message if f returns nonzero
void _call(int Function(_S err) f) {
  final err = _alloc(_errN);
  try {
    if (f(err) != 0) throw B1UException(_text(err));
  } finally {
    _free(err.cast());
  }
}

T _with<T>(String s, T Function(_S p) f) {
  final p = _utf8(s);
  try {
    return f(p);
  } finally {
    _free(p.cast());
  }
}

void _checkAbi() {
  final a = _abi();
  if (a != abi) throw B1UException('libb1u has C ABI $a; these bindings need $abi');
}

/// What `b1u version` prints after "b1u ".
String get version => _text(_version());

/// Frames in a video of this duration, as `b1u video -d duration --fps fps` makes it.
int videoFrames(double duration, double fps) => _videoFrames(duration, fps);

/// The time of video frame [frame], in single precision as the CLI computes it.
double videoTime(int frame, double fps) => _videoTime(frame, fps);

/// RGB8 pixels (width*height*3 bytes) as a PNG file's bytes.
Uint8List png(Uint8List rgb, int width, int height) {
  if (rgb.length != width * height * 3) throw ArgumentError('rgb is not width*height*3 bytes');
  final px = _alloc(rgb.length), out = _alloc(sizeOf<Pointer>()).cast<_S>(), len = _alloc(sizeOf<Size>()).cast<Size>();
  try {
    px.asTypedList(rgb.length).setAll(0, rgb);
    _call((err) => _png(px, width, height, out, len, err, _errN));
    final bytes = Uint8List.fromList(out.value.asTypedList(len.value));
    _free(out.value.cast());
    return bytes;
  } finally {
    _free(px.cast());
    _free(out.cast());
    _free(len.cast());
  }
}

/// A learned corpus (.b1w) and its synth options. It is read-only and may be shared by any
/// number of engines, in any isolates. [close] drops this reference; engines attached to it
/// keep it alive until they detach. An unclosed corpus is released when it is collected.
class Corpus implements Finalizable {
  static final _finalizer = NativeFinalizer(_corpusReleaseP.cast());
  _P _h;

  Corpus._(this._h) {
    _finalizer.attach(this, _h, detach: this);
  }

  /// [options] as the CLI spells them, e.g. "--k 2 --grade 0 --fill-holes"; null for the defaults.
  factory Corpus.load(String path, [String? options]) {
    _checkAbi();
    final p = _utf8(path), o = options == null ? nullptr : _utf8(options), err = _alloc(_errN);
    try {
      final h = _corpusLoad(p, o, err, _errN);
      if (h == nullptr) throw B1UException(_text(err));
      return Corpus._(h);
    } finally {
      _free(p.cast());
      if (o != nullptr) _free(o.cast());
      _free(err.cast());
    }
  }

  /// The C handle, for an engine in another isolate ([Engine.attachAddress]). The corpus must
  /// stay open until such engines have attached.
  int get address => _h.address;

  bool get isClosed => _h == nullptr;

  void close() {
    if (_h == nullptr) return;
    _finalizer.detach(this);
    _corpusRelease(_h);
    _h = nullptr;
  }
}

/// A B1U engine: content (a prompt or a .b1s scene) rendered on the atom fabric, with its
/// final pixels optionally generated from a corpus. Engines are independent; an unclosed
/// engine is freed when it is collected.
class Engine implements Finalizable {
  static final _finalizer = NativeFinalizer(_engineFreeP.cast());
  _P _h;
  final int width, height;

  /// [threads]: fabric worker threads, 0 for all cores. The pixels do not depend on it.
  Engine(this.width, this.height, [int threads = 0]) : _h = nullptr {
    _checkAbi();
    final err = _alloc(_errN);
    try {
      _h = _engineNew(width, height, threads, err, _errN);
      if (_h == nullptr) throw B1UException(_text(err));
    } finally {
      _free(err.cast());
    }
    _finalizer.attach(this, _h, detach: this);
  }

  _P get _live => _h != nullptr ? _h : throw StateError('engine is closed');

  /// Content from a prompt, as `b1u render "prompt" --seed seed`.
  Engine prompt(String prompt, [int seed = 0]) {
    final h = _live;
    _with(prompt, (p) => _call((err) => _prompt(h, p, seed, err, _errN)));
    return this;
  }

  /// Content from .b1s text, as `b1u render --scene file.b1s`.
  Engine scene(String b1s) {
    final h = _live;
    _with(b1s, (s) => _call((err) => _scene(h, s, err, _errN)));
    return this;
  }

  /// The engine's scene as .b1s text (what `b1u scene` prints), or null before any content.
  String? get sceneText {
    final p = _sceneText(_live);
    if (p == nullptr) return null;
    try {
      return _text(p);
    } finally {
      _free(p.cast());
    }
  }

  /// The frame number of the still at time [t].
  int frameAt(double t) => _frameAt(_live, t);

  /// Frame [frame] at time [t] as RGB8. Consecutive frame numbers continue a video.
  Uint8List renderFrame(double t, int frame) {
    final h = _live, n = width * height * 3, buf = _alloc(n);
    try {
      _call((err) => _render(h, t, frame, buf, n, err, _errN));
      return Uint8List.fromList(buf.asTypedList(n));
    } finally {
      _free(buf.cast());
    }
  }

  /// The still at time [t]: `b1u render ... -t t`.
  Uint8List render(double t) => renderFrame(t, frameAt(t));

  /// The frames of `b1u video ... -d duration --fps fps`, in order, rendered as they are iterated.
  Iterable<Uint8List> video(double duration, double fps) sync* {
    final n = videoFrames(duration, fps);
    for (var i = 0; i < n; i++) {
      yield renderFrame(videoTime(i, fps), i);
    }
  }

  /// Generate the final pixels from [corpus], as --corpus does, ranked and seeded for this
  /// engine's content.
  Engine attach(Corpus corpus) {
    if (corpus.isClosed) throw StateError('corpus is closed');
    return attachAddress(corpus.address);
  }

  /// [attach] by a corpus's [Corpus.address], from another isolate.
  Engine attachAddress(int corpus) {
    final h = _live;
    _call((err) => _attach(h, Pointer.fromAddress(corpus), err, _errN));
    return this;
  }

  Engine detach() {
    _detach(_live);
    return this;
  }

  /// Statistics of the last synthesised frame, or null without a corpus.
  SynthStats? get stats {
    final v = _alloc(4 * sizeOf<Double>()).cast<Double>();
    try {
      if (_stats(_live, v) != 0) return null;
      return SynthStats(v[0], v[1], v[2], v[3]);
    } finally {
      _free(v.cast());
    }
  }

  void close() {
    if (_h == nullptr) return;
    _finalizer.detach(this);
    _engineFree(_h);
    _h = nullptr;
  }
}
