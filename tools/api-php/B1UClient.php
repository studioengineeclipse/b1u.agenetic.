<?php
// The B1U HTTP API client for PHP. The contract is tools/api/b1u-api.ts (contract version 1):
// this client speaks the same endpoints and checks every response the same way (status,
// content type, format markers), so it fails loudly on drift instead of misreading a reply.
// tools/api-php/contract_test.php checks that this file's endpoint table equals the
// TypeScript one, so the two clients cannot drift apart silently.
//
// PHP core only: streams (allow_url_fopen), zlib and json; no extensions, no Composer.
//
//   require 'tools/api-php/B1UClient.php';
//   $c = new B1U\Api\B1UClient('http://127.0.0.1:8080');
//   file_put_contents('dawn.png', $c->png(['prompt' => 'snowy mountains at dawn', 'w' => 640, 'h' => 360, 't' => 1]));
//   [$w, $h, $ch, $pixels] = B1U\Api\Png::decode($c->png([...]));   // raw RGB8, row-major

declare(strict_types=1);

namespace B1U\Api;

final class ContractError extends \RuntimeException {}

enum GameKey: string
{
    case Left = 'left';
    case Right = 'right';
    case Jump = 'jump';
    case Restart = 'restart';
}

/** an HTTP reply: status, lower-cased headers, body */
final class Reply
{
    public function __construct(public readonly int $status, public readonly array $headers, public readonly string $body) {}

    public function type(): string { return $this->headers['content-type'] ?? ''; }
}

/**
 * A PNG decoder written against the PNG specification, independent of B1U's encoder: it
 * checks the signature and every chunk's CRC, inflates IDAT and undoes all five row filters.
 * 8-bit grey, RGB and RGBA, non-interlaced: what B1U writes. Anything else is a ContractError.
 */
final class Png
{
    private const SIG = "\x89PNG\r\n\x1a\n";

    /** @return array{0:int,1:int,2:int,3:string} width, height, channels, pixels (row-major) */
    public static function decode(string $b): array
    {
        if (strlen($b) < 33 || substr($b, 0, 8) !== self::SIG) throw new ContractError('not a PNG');
        $pos = 8;
        $idat = '';
        $w = $h = $ch = 0;
        $end = false;
        while ($pos + 12 <= strlen($b)) {
            $n = unpack('N', $b, $pos)[1];
            $type = substr($b, $pos + 4, 4);
            if ($pos + 12 + $n > strlen($b)) throw new ContractError("PNG: chunk $type runs past the end");
            $data = substr($b, $pos + 8, $n);
            $crc = unpack('N', $b, $pos + 8 + $n)[1];
            if ((crc32($type . $data) & 0xffffffff) !== $crc) throw new ContractError("PNG: bad CRC in $type");
            $pos += 12 + $n;
            if ($type === 'IHDR') {
                if ($n !== 13) throw new ContractError('PNG: IHDR is not 13 bytes');
                $hdr = unpack('Nw/Nh/Cdepth/Ccolor/Ccomp/Cfilt/Clace', $data);
                [$w, $h] = [$hdr['w'], $hdr['h']];
                $ch = [0 => 1, 2 => 3, 6 => 4][$hdr['color']] ?? 0;
                if ($hdr['depth'] !== 8 || $ch === 0 || $hdr['comp'] || $hdr['filt'] || $hdr['lace'])
                    throw new ContractError('PNG: only 8-bit, non-interlaced grey/RGB/RGBA is expected');
            } elseif ($type === 'IDAT') {
                $idat .= $data;
            } elseif ($type === 'IEND') {
                $end = true;
                break;
            }
        }
        if (!$end || $w <= 0 || $h <= 0) throw new ContractError('PNG: missing IHDR or IEND');
        $raw = @gzuncompress($idat);
        $stride = $w * $ch;
        if ($raw === false || strlen($raw) !== $h * ($stride + 1)) throw new ContractError('PNG: IDAT does not inflate to the image');
        $out = [];
        $prev = array_fill(0, $stride, 0);
        for ($y = 0; $y < $h; $y++) {
            $off = $y * ($stride + 1);
            $f = ord($raw[$off]);
            $cur = array_values(unpack('C*', substr($raw, $off + 1, $stride)));
            for ($i = 0; $i < $stride; $i++) {
                $a = $i >= $ch ? $cur[$i - $ch] : 0;
                $up = $prev[$i];
                $c = $i >= $ch ? $prev[$i - $ch] : 0;
                $cur[$i] = ($cur[$i] + match ($f) {
                    0 => 0,
                    1 => $a,
                    2 => $up,
                    3 => ($a + $up) >> 1,
                    4 => self::paeth($a, $up, $c),
                    default => throw new ContractError("PNG: unknown row filter $f"),
                }) & 0xff;
            }
            $out[] = pack('C*', ...$cur);
            $prev = $cur;
        }
        return [$w, $h, $ch, implode('', $out)];
    }

    private static function paeth(int $a, int $b, int $c): int
    {
        $p = $a + $b - $c;
        $pa = abs($p - $a);
        $pb = abs($p - $b);
        $pc = abs($p - $c);
        return $pa <= $pb && $pa <= $pc ? $a : ($pb <= $pc ? $b : $c);
    }

    /** width and height from IHDR without decoding */
    public static function size(string $b): array
    {
        if (strlen($b) < 24 || substr($b, 0, 8) !== self::SIG) throw new ContractError('not a PNG');
        return array_values(unpack('Nw/Nh', $b, 16));
    }
}

final class B1UClient
{
    public const CONTRACT_VERSION = 1;

    /** path and content type of every endpoint: must equal ENDPOINTS in tools/api/b1u-api.ts */
    public const ENDPOINTS = [
        'studio' => ['path' => '/', 'type' => 'text/html'],
        'info' => ['path' => '/api/info', 'type' => 'application/json'],
        'png' => ['path' => '/frame.png', 'type' => 'image/png'],
        'jpeg' => ['path' => '/frame.jpg', 'type' => 'image/jpeg'],
        'stream' => ['path' => '/stream', 'type' => 'multipart/x-mixed-replace; boundary=b1uframe'],
        'gif' => ['path' => '/video.gif', 'type' => 'image/gif'],
        'avi' => ['path' => '/video.avi', 'type' => 'video/x-msvideo'],
        'wav' => ['path' => '/audio.wav', 'type' => 'audio/wav'],
        'scene' => ['path' => '/scene', 'type' => 'text/plain'],
        'asm' => ['path' => '/asm', 'type' => 'text/plain'],
        'quantum' => ['path' => '/quantum', 'type' => 'text/plain | application/json'],
        'gameNew' => ['path' => '/game/new', 'type' => 'application/json'],
        'gameInput' => ['path' => '/game/input', 'type' => 'text/plain'],
        'gameStream' => ['path' => '/game/stream', 'type' => 'multipart/x-mixed-replace; boundary=b1uframe'],
    ];

    private const RENDER_KEYS = ['prompt', 'seed', 'w', 'h', 'quality', 'dur', 'synth', 't', 'fps'];

    public function __construct(public readonly string $base, private readonly float $timeout = 300) {}

    public function info(): array
    {
        $j = $this->json($this->request('info'), 'info');
        if (($j['engine'] ?? null) !== 'B1U' || !is_string($j['version'] ?? null) || count($j['fabric']['tile'] ?? []) !== 2)
            throw new ContractError('info: unexpected shape');
        return $j;
    }

    /** a still as PNG bytes. $p: prompt (required), seed, w, h, quality, dur, synth, t */
    public function png(array $p): string
    {
        $r = $this->request('png', self::render($p));
        $this->expect($r, 'image/png', 'frame.png');
        Png::size($r->body);
        return $r->body;
    }

    public function jpeg(array $p): string
    {
        $r = $this->request('jpeg', self::render($p));
        $this->expect($r, 'image/jpeg', 'frame.jpg');
        if (!self::isJpeg($r->body)) throw new ContractError('frame.jpg: not a JPEG');
        return $r->body;
    }

    /** a rendered video ('gif', or 'avi': MJPEG + PCM) or the scene's audio ('wav'), as bytes */
    public function media(string $kind, array $p): string
    {
        if (!in_array($kind, ['gif', 'avi', 'wav'], true)) throw new \InvalidArgumentException("media: '$kind' is not gif, avi or wav");
        $r = $this->request($kind, self::render($p));
        $this->expect($r, self::ENDPOINTS[$kind]['type'], self::ENDPOINTS[$kind]['path']);
        if (self::mediaKind($r->body) !== $kind) throw new ContractError(self::ENDPOINTS[$kind]['path'] . ": not a $kind file");
        return $r->body;
    }

    /** the container bytes are: GIF89a, or RIFF with form type AVI / WAVE (null: neither) */
    public static function mediaKind(string $b): ?string
    {
        if (strlen($b) > 13 && str_starts_with($b, 'GIF89a')) return 'gif';
        if (strlen($b) > 12 && str_starts_with($b, 'RIFF'))
            return ['AVI ' => 'avi', 'WAVE' => 'wav'][substr($b, 8, 4)] ?? null;
        return null;
    }

    public function scene(array $p): string
    {
        $r = $this->request('scene', self::render($p));
        $this->expect($r, 'text/plain', 'scene');
        if (!str_starts_with($r->body, 'b1u-scene ')) throw new ContractError('scene: missing "b1u-scene" header');
        return $r->body;
    }

    public function asm(array $p): string
    {
        $r = $this->request('asm', self::render($p));
        $this->expect($r, 'text/plain', 'asm');
        return $r->body;
    }

    public function quantum(string $src, int $seed = 0): array
    {
        $j = $this->json($this->request('quantum', ['json' => 1, 'seed' => $seed], $src), 'quantum');
        if (!is_array($j['top'] ?? null) || !is_int($j['qubits'] ?? null)) throw new ContractError('quantum: unexpected shape');
        return $j;
    }

    public function gameNew(int $seed = 1, int $w = 640, int $h = 360): int
    {
        $j = $this->json($this->request('gameNew', ['seed' => $seed, 'w' => $w, 'h' => $h]), 'game/new');
        if (!is_int($j['sid'] ?? null) || $j['sid'] <= 0) throw new ContractError('game/new: bad sid');
        return $j['sid'];
    }

    /** true if the session exists (HTTP 200), false for an unknown session (HTTP 404) */
    public function gameInput(int $sid, GameKey $key, bool $down): bool
    {
        $r = $this->request('gameInput', ['sid' => $sid, 'key' => $key->value, 'down' => $down ? 1 : 0]);
        if ($r->status === 404) return false;
        $this->expect($r, 'text/plain', 'game/input');
        return true;
    }

    /**
     * read $n frames of a live render stream (multipart MJPEG), then hang up
     * @return list<array{jpeg:string,time:?float,fabric:?array}>
     */
    public function stream(array $p, int $n): array
    {
        $fp = @fopen($this->url('stream', self::render($p)), 'rb', false, $this->context());
        if ($fp === false) throw new ContractError('stream: cannot connect to ' . $this->base);
        try {
            $r = new Reply(...self::status(stream_get_meta_data($fp)['wrapper_data'] ?? []), body: '');
            $this->expect($r, 'multipart/x-mixed-replace', 'stream');
            if (!str_contains($r->type(), 'boundary=b1uframe')) throw new ContractError('stream: boundary');
            $buf = '';
            $frames = [];
            while (count($frames) < $n && !feof($fp)) {
                $chunk = fread($fp, 65536);
                if ($chunk === false) break;
                $buf .= $chunk;
                // part = "--b1uframe\r\n" headers "\r\n\r\n" body (Content-Length bytes) "\r\n"
                while (count($frames) < $n && str_starts_with($buf, "--b1uframe\r\n") && ($he = strpos($buf, "\r\n\r\n")) !== false) {
                    $heads = [];
                    foreach (array_slice(explode("\r\n", substr($buf, 0, $he)), 1) as $line) {
                        [$k, $v] = array_map('trim', explode(':', $line, 2)) + [1 => ''];
                        $heads[strtolower($k)] = $v;
                    }
                    $len = filter_var($heads['content-length'] ?? '', FILTER_VALIDATE_INT);
                    if ($len === false) throw new ContractError('stream: a part has no Content-Length');
                    if (strlen($buf) < $he + 4 + $len + 2) break;
                    $jpeg = substr($buf, $he + 4, $len);
                    if (!self::isJpeg($jpeg)) throw new ContractError('stream: a part is not a JPEG');
                    $fab = $heads['x-b1u-fabric'] ?? null;
                    $frames[] = ['jpeg' => $jpeg, 'time' => isset($heads['x-b1u-time']) ? (float)$heads['x-b1u-time'] : null,
                                 'fabric' => $fab !== null ? array_map('intval', explode('x', $fab)) : null];
                    $buf = substr($buf, $he + 4 + $len + 2);
                }
            }
            return $frames;
        } finally {
            fclose($fp);
        }
    }

    public static function isJpeg(string $b): bool
    {
        return strlen($b) > 4 && str_starts_with($b, "\xff\xd8") && str_ends_with($b, "\xff\xd9");
    }

    // ---- transport ----

    private static function render(array $p): array
    {
        if (!is_string($p['prompt'] ?? null)) throw new \InvalidArgumentException('a render request needs a prompt');
        $bad = array_diff(array_keys($p), self::RENDER_KEYS);
        if ($bad) throw new \InvalidArgumentException('unknown render parameter(s): ' . implode(', ', $bad));
        return $p;
    }

    private function url(string $ep, array $q): string
    {
        $q = array_filter($q, fn($v) => $v !== null);
        return $this->base . self::ENDPOINTS[$ep]['path'] . ($q ? '?' . http_build_query($q, '', '&', PHP_QUERY_RFC3986) : '');
    }

    private function context(?string $body = null)
    {
        return stream_context_create(['http' => [
            'method' => $body === null ? 'GET' : 'POST',
            'content' => $body ?? '',
            'header' => $body === null ? '' : "Content-Type: text/plain\r\n",
            'ignore_errors' => true,     // a 404 is an answer, not a transport failure
            'timeout' => $this->timeout,
            'protocol_version' => 1.0,
        ]]);
    }

    public function request(string $ep, array $q = [], ?string $body = null): Reply
    {
        $data = @file_get_contents($this->url($ep, $q), false, $this->context($body));
        if ($data === false) throw new ContractError("$ep: cannot connect to {$this->base}");
        $raw = function_exists('http_get_last_response_headers') ? http_get_last_response_headers() : $http_response_header;
        return new Reply(...self::status($raw ?? []), body: $data);
    }

    /** status code and lower-cased headers of the last response in a header list (after redirects) */
    private static function status(array $lines): array
    {
        $status = 0;
        $headers = [];
        foreach ($lines as $l) {
            if (preg_match('#^HTTP/\S+\s+(\d{3})#', $l, $m)) {
                $status = (int)$m[1];
                $headers = [];
            } elseif (str_contains($l, ':')) {
                [$k, $v] = explode(':', $l, 2);
                $headers[strtolower(trim($k))] = trim($v);
            }
        }
        return ['status' => $status, 'headers' => $headers];
    }

    private function expect(Reply $r, string $prefix, string $what): void
    {
        if ($r->status < 200 || $r->status >= 300) throw new ContractError("$what: HTTP {$r->status}");
        if (!str_starts_with($r->type(), $prefix)) throw new ContractError("$what: content-type '{$r->type()}', expected '$prefix'");
    }

    private function json(Reply $r, string $what): array
    {
        $this->expect($r, 'application/json', $what);
        $j = json_decode($r->body, true);
        if (!is_array($j)) throw new ContractError("$what: not JSON");
        return $j;
    }
}
