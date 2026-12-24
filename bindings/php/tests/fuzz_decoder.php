<?php
// SPDX-License-Identifier: Apache-2.0
// Mutation fuzzer for what the PHP client parses from bytes: the IPC FrameDecoder and the Handshake
// event blob (which carries what a browser sent). No dependency: seeds are mutated with a seeded
// generator, so a failure is reproduced by its seed.
//
//   php tests/fuzz_decoder.php              20000 inputs, seed 1 (the test suite)
//   php tests/fuzz_decoder.php 600 12345    run for 600 s from seed 12345 (the weekly job)
//
// Properties: only ProtocolError is ever thrown (bootstrap.php makes warnings and notices throw);
// splitting the stream differently changes nothing; the buffer stays bounded.

declare(strict_types=1);

require __DIR__ . '/bootstrap.php';

use Wsrv\Ipc\FrameDecoder;
use Wsrv\Ipc\HandshakeRequest;
use Wsrv\ProtocolError;

const LIMIT = 4096;

function frame(int $type, string $body): string
{
    return pack('NCC', 2 + strlen($body), $type, 0) . $body;
}

function mutate(string $bytes): string
{
    for ($i = mt_rand(0, 4); $i > 0; $i--) {
        $at = $bytes === '' ? 0 : mt_rand(0, strlen($bytes) - 1);
        $interesting = ["\x00", "\x01", "\xff", "\x7f\xff\xff\xff", "\x00\x00\x00\x02", pack('J', PHP_INT_MIN)];
        $bytes = match (mt_rand(0, 4)) {
            0 => substr_replace($bytes, chr(mt_rand(0, 255)), $at, 1),
            1 => substr($bytes, 0, $at),
            2 => substr_replace($bytes, $interesting[mt_rand(0, 5)], $at, mt_rand(0, 4)),
            3 => $bytes . substr($bytes, $at),
            4 => substr_replace($bytes, '', $at, mt_rand(1, 8)),
        };
    }
    return substr($bytes, 0, 4 * LIMIT);
}

/** What the decoder makes of the stream when it arrives in these pieces. */
function transcript(array $pieces): array
{
    $decoder = new FrameDecoder(LIMIT);
    $out = [];
    try {
        foreach ($pieces as $piece) {
            $decoder->feed($piece);
            while (($message = $decoder->next()) !== null) {
                $out[] = serialize($message);
            }
            if ($decoder->pending() > 4 + LIMIT) {
                fail('the decoder holds more than one frame of unfinished input');
            }
        }
    } catch (ProtocolError $e) {
        $out[] = 'error: ' . $e->getMessage();
    }
    return $out;
}

function check(string $stream, string $blob): void
{
    $pieces = [];
    for ($at = 0; $at < strlen($stream); $at += $size) {
        $size = mt_rand(1, mt_rand(0, 1) === 1 ? 7 : 600);
        $pieces[] = substr($stream, $at, $size);
    }
    if (transcript([$stream]) !== transcript($pieces)) {
        fail('splitting the stream changed the result');
    }
    try {
        HandshakeRequest::parse($blob);
    } catch (ProtocolError) {
        // refused: the only way it may fail
    }
}

$string = static fn (string $s): string => pack('N', strlen($s)) . $s;
$blob = $string('127.0.0.1:5') . $string('/chat') . $string('a=1') . $string('https://app.example.com')
    . $string('localhost') . $string('') . pack('n', 1) . $string('v1') . pack('n', 1) . $string('Cookie') . $string('s=1');
$seeds = [
    frame(2, pack('nnN', 0, 3, 1048576)),
    frame(9, pack('NC', 1, 0)),
    frame(7, ''),
    frame(8, pack('CJnC', 1, 7, 0, 0) . '127.0.0.1:5'),
    frame(8, pack('CJnC', 4, 7, 1000, 1) . 'bye'),
    frame(8, pack('CJnC', 6, 7, 0, 0) . $blob),
];

$seconds = (int) ($argv[1] ?? 0);
$seed = (int) ($argv[2] ?? 1);
mt_srand($seed);
$deadline = microtime(true) + $seconds;
$runs = 0;
while ($seconds > 0 ? microtime(true) < $deadline : $runs < 20000) {
    $stream = '';
    for ($i = mt_rand(1, 3); $i > 0; $i--) {
        $stream .= $seeds[mt_rand(0, count($seeds) - 1)];
    }
    $input = mutate($stream);
    $body = mutate($blob);
    try {
        check($input, $body);
    } catch (\Throwable $e) {
        fail(get_class($e) . ': ' . $e->getMessage() . "\nseed $seed, input $runs\nstream " . bin2hex($input)
            . "\nblob " . bin2hex($body) . "\n" . $e->getTraceAsString());
    }
    $runs++;
}
echo "fuzz_decoder: $runs inputs from seed $seed, no finding\n";
