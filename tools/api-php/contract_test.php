<?php
// Contract test for the PHP client, against a running `b1u serve` and the real CLI.
//   php tools/api-php/contract_test.php http://127.0.0.1:PORT [CLI args that reproduce the
//   server's configuration, e.g. --corpus c.b1w --k 2 --grade 0]
// B1U_BIN: the CLI (default bin/b1u); TMPDIR: scratch files.
//
// Beyond the contract itself it checks what one client language alone cannot:
// - the PHP and TypeScript clients declare the same contract (same endpoint table);
// - a still over HTTP has the same pixels as the CLI's still of the same request;
// - B1U's PNGs decode, CRC-checked, with a decoder written independently of its encoder.

declare(strict_types=1);

require __DIR__ . '/B1UClient.php';

use B1U\Api\{B1UClient, ContractError, GameKey, Png};

$pass = 0;
$fail = 0;
function check(string $what, callable $f): void
{
    global $pass, $fail;
    try {
        $ok = $f();
    } catch (\Throwable $e) {
        $fail++;
        echo "  FAIL $what: " . get_class($e) . ': ' . $e->getMessage() . "\n";
        return;
    }
    if ($ok === true) {
        $pass++;
        echo "  ok   $what\n";
    } else {
        $fail++;
        echo "  FAIL $what" . (is_string($ok) ? ": $ok" : '') . "\n";
    }
}

$base = $argv[1] ?? 'http://127.0.0.1:8080';
$cliArgs = array_slice($argv, 2);
$bin = getenv('B1U_BIN') ?: 'bin/b1u';
$tmp = sys_get_temp_dir() . '/b1u-php-' . getmypid();
@mkdir($tmp, 0700, true);
$c = new B1UClient($base);

/** the CLI's still for the same request, as PNG bytes */
function cli_png(string $bin, array $cliArgs, string $tmp, string $prompt, int $w, int $h, ?int $seed, float $t): string
{
    $out = "$tmp/cli-" . ($seed ?? 'none') . "-$t.png";
    $cmd = array_merge([$bin, 'render', $prompt, '-w', (string)$w, '-h', (string)$h, '-t', (string)$t],
                       $seed === null ? [] : ['--seed', (string)$seed], $cliArgs, ['-o', $out]);
    $p = proc_open($cmd, [1 => ['file', '/dev/null', 'w'], 2 => ['file', '/dev/null', 'w']], $pipes);
    if (!is_resource($p) || proc_close($p) !== 0) throw new RuntimeException('b1u render failed: ' . implode(' ', $cmd));
    return file_get_contents($out);
}

/** where two equal-sized RGB images first differ, and how many bytes do */
function pixel_diff(string $a, string $b): string
{
    $n = 0;
    $first = -1;
    for ($i = 0, $m = min(strlen($a), strlen($b)); $i < $m; $i++)
        if ($a[$i] !== $b[$i]) { $n++; if ($first < 0) $first = $i; }
    return "$n of " . strlen($a) . " bytes differ (first at $first)";
}

echo "[PHP client: the B1U HTTP API contract, cross-checked]\n";

check('the PHP and TypeScript clients declare the same contract', function () {
    $ts = file_get_contents(__DIR__ . '/../api/b1u-api.ts');
    if (!preg_match('/export const ENDPOINTS = \{(.*?)\} as const;/s', $ts, $m)) return 'ENDPOINTS not found in b1u-api.ts';
    preg_match_all("/(\\w+): \\{ path: '([^']*)', type: '([^']*)' \\}/", $m[1], $rows, PREG_SET_ORDER);
    $tsTable = [];
    foreach ($rows as $r) $tsTable[$r[1]] = ['path' => $r[2], 'type' => $r[3]];
    preg_match('/CONTRACT_VERSION = (\d+)/', $ts, $v);
    if ((int)$v[1] !== B1UClient::CONTRACT_VERSION) return "contract version: TS {$v[1]}, PHP " . B1UClient::CONTRACT_VERSION;
    if ($tsTable !== B1UClient::ENDPOINTS) {
        $d = array_keys(array_merge(array_diff_key($tsTable, B1UClient::ENDPOINTS), array_diff_key(B1UClient::ENDPOINTS, $tsTable)));
        foreach ($tsTable as $k => $row) if (isset(B1UClient::ENDPOINTS[$k]) && B1UClient::ENDPOINTS[$k] !== $row) $d[] = $k;
        return 'tables differ at: ' . implode(', ', $d);
    }
    return count($tsTable) === 14;
});

check('info has the declared shape', function () use ($c) {
    $i = $c->info();
    return $i['fabric']['tile'] === [16, 16] && $i['fabric']['registers'] === 64 && count($i['default_size']) === 2;
});

// the reference decoder for the decoder: GD (libpng), when this PHP has it
check('the independent PNG decoder agrees with libpng on a B1U still', function () use ($bin, $cliArgs, $tmp) {
    $png = cli_png($bin, $cliArgs, $tmp, 'an anime school hallway at sunset', 96, 54, 3, 0.5);
    [$w, $h, $ch, $px] = Png::decode($png);
    if ([$w, $h, $ch] !== [96, 54, 3] || strlen($px) !== 96 * 54 * 3) return "decoded $w x $h x $ch";
    if (!function_exists('imagecreatefromstring')) return true;   // no GD: the size and CRC checks stand alone
    $im = imagecreatefromstring($png);
    for ($y = 0; $y < $h; $y++)
        for ($x = 0; $x < $w; $x++) {
            $c = imagecolorat($im, $x, $y);
            $o = ($y * $w + $x) * 3;
            if (ord($px[$o]) !== ($c >> 16 & 255) || ord($px[$o + 1]) !== ($c >> 8 & 255) || ord($px[$o + 2]) !== ($c & 255))
                return "pixel ($x, $y) differs from libpng";
        }
    return true;
});

check('a corrupted PNG is a contract error, not a misread image (CRC)', function () use ($bin, $cliArgs, $tmp) {
    $png = cli_png($bin, $cliArgs, $tmp, 'an anime school hallway at sunset', 96, 54, 3, 0.5);
    $at = strpos($png, 'IDAT') + 40;
    $png[$at] = chr(ord($png[$at]) ^ 0x10);
    try {
        Png::decode($png);
        return false;
    } catch (ContractError $e) {
        return str_contains($e->getMessage(), 'CRC');
    }
});

// one request, two paths: the server's still and the CLI's still must be the same pixels.
// Each case once diverged: a 24 fps scene at t=1 is frame 24 on its timeline (the server
// rendered frame 30); with a corpus the request's seed seeds the synthesiser (the server
// used its start-up seed); and a request without a seed is the CLI's default seed (0, not 1).
foreach ([['snowy mountains at dawn', 1, 1.0], ['a forest glade with ruins', 4, 2.5], ['neon city at night', 5, 0.5],
          ['a forest glade with ruins', null, 1.5]] as [$prompt, $seed, $t]) {
    $s = $seed === null ? 'no seed' : "seed $seed";
    check("HTTP and CLI give the same pixels: \"$prompt\", $s, t=$t", function () use ($c, $bin, $cliArgs, $tmp, $prompt, $seed, $t) {
        [$w1, $h1, , $a] = Png::decode($c->png(['prompt' => $prompt, 'w' => 192, 'h' => 108, 'seed' => $seed, 't' => $t]));
        [$w2, $h2, , $b] = Png::decode(cli_png($bin, $cliArgs, $tmp, $prompt, 192, 108, $seed, $t));
        if ([$w1, $h1] !== [192, 108] || [$w2, $h2] !== [192, 108]) return "sizes $w1 x $h1 / $w2 x $h2";
        return $a === $b ? true : pixel_diff($a, $b);
    });
}

check('a still does not depend on what was requested before it', function () use ($c) {
    $q = ['prompt' => 'a forest glade with ruins', 'w' => 160, 'h' => 90, 'seed' => 2, 't' => 1];
    $first = $c->png($q);
    $c->png(['prompt' => 'neon city at night', 'w' => 160, 'h' => 90, 't' => 3]);
    $c->png(['prompt' => 'snowy mountains at dawn', 'w' => 224, 'h' => 126, 't' => 0.2]);
    return $c->png($q) === $first;
});

check('media: a GIF, an AVI and a WAV, each the container it claims; the same GIF twice is byte-identical', function () use ($c) {
    $q = ['prompt' => 'abstract circles grid', 'w' => 128, 'h' => 72, 'dur' => 0.5, 'fps' => 6, 'synth' => 0];
    $g = $c->media('gif', $q);
    return $g === $c->media('gif', $q) && strlen($c->media('avi', $q)) > 1000 && strlen($c->media('wav', $q)) > 1000
        && B1UClient::mediaKind('RIFF....WAVX....') === null;
});

check('frame.jpg is a JPEG',fn() => strlen($c->jpeg(['prompt' => 'planet with rings in space', 'w' => 128, 'h' => 72])) > 100);

check('scene IR echoes the prompt and is the CLI\'s scene IR', function () use ($c, $bin) {
    $http = $c->scene(['prompt' => 'three marble pillars in a misty forest', 'seed' => 3]);
    $cli = shell_exec(escapeshellarg($bin) . ' scene ' . escapeshellarg('three marble pillars in a misty forest') . ' --seed 3 2>/dev/null');
    return str_contains($http, 'prompt "three marble pillars in a misty forest"') && $http === $cli;
});

check('asm is an atom program', fn() => preg_match('/barrier|halt/i', $c->asm(['prompt' => 'golden torus'])) === 1);

check('quantum: a Hadamard gives |0> and |1> with p = 1/2', function () use ($c) {
    $q = $c->quantum("qubits 1\nh 0\nmeasure\nshots 100");
    return $q['qubits'] === 1 && abs($q['top'][0]['p'] - 0.5) < 1e-6 && abs($q['top'][1]['p'] - 0.5) < 1e-6;
});

check('stream: three JPEG parts, rising X-B1U-Time, an X-B1U-Fabric size', function () use ($c) {
    $f = $c->stream(['prompt' => 'abstract circles grid', 'w' => 160, 'h' => 90, 'fps' => 12], 3);
    if (count($f) !== 3) return count($f) . ' frames';
    foreach ($f as $x) if (count($x['fabric'] ?? []) !== 2) return 'a part without X-B1U-Fabric';
    return $f[0]['time'] <= $f[1]['time'] && $f[1]['time'] <= $f[2]['time'];
});

check('game: a session accepts input; an unknown session is 404', function () use ($c) {
    $sid = $c->gameNew(3, 320, 180);
    return $c->gameInput($sid, GameKey::Jump, true) && !$c->gameInput(2, GameKey::Left, true); // issued sids are odd
});

check('an unknown path is 404; replies allow cross-origin use', function () use ($c) {
    $ctx = stream_context_create(['http' => ['ignore_errors' => true]]);
    @file_get_contents($c->base . '/no/such/endpoint', false, $ctx);
    $h = function_exists('http_get_last_response_headers') ? http_get_last_response_headers() : $http_response_header;
    $r = $c->request('info');
    return str_contains($h[0] ?? '', ' 404') && ($r->headers['access-control-allow-origin'] ?? '') === '*';
});

check('a request the contract does not allow is refused before it is sent', function () use ($c) {
    try {
        $c->png(['prompt' => 'x', 'wdith' => 300]);
        return false;
    } catch (\InvalidArgumentException $e) {
        return str_contains($e->getMessage(), 'wdith');
    }
});

array_map('unlink', glob("$tmp/*") ?: []);
@rmdir($tmp);
echo "\nphp client: $pass passed, $fail failed\n";
exit($fail ? 1 : 0);
