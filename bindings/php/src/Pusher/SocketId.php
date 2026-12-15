<?php
// SPDX-License-Identifier: Apache-2.0

declare(strict_types=1);

namespace Wsrv\Pusher;

/**
 * `<connection id>.<second number>`: the shape pusher-js and Laravel expect (two numbers and a dot).
 * The gateway builds it, so a browser never chooses it. Laravel hands it back as `X-Socket-ID` when a
 * request should not be echoed to its own sender (`toOthers()`), and the connection id in front is
 * what lets the broadcaster say "except this connection". Every signature is bound to the real
 * socket id of the connection that subscribes.
 *
 * The header is written by the browser, and the connection id is a small counter. Read on its own it
 * would let any signed-in user name somebody else's connection and so hide from that person the
 * broadcasts the user causes (audit finding F1). Pusher itself is safe from this because its socket
 * id is two large random numbers and the whole id has to match. wsrv excludes by connection id only
 * (that is all the daemon knows), so with the app secret the second number is made of two parts:
 *
 *     second = salt (12 bits) << 21 | tag (21 bits)       at most 33 bits, so at most 10 digits
 *     tag    = 21 bits taken from the first four bytes of HMAC-SHA256(secret, "wsrv-socket-id-v1\0" . connection . "." . salt)
 *
 * The salt separates two connections that get the same number; the tag is what the broadcaster
 * checks. The salt is short because the tag needs the rest of the ten digits (an older Laravel
 * broadcaster refuses more), so it does **not** protect against a signature being replayed on a
 * later connection that gets the same number: signatures never expire. What does is that the
 * daemon does not hand out the same number twice, not within a run and, since ADR-0044, not in
 * the next run either (the embedded server starts its count at a random point). A browser that has not been given an id by the
 * gateway can guess a tag with probability 2^-21 per request, and cannot tell whether it did.
 * Without a secret (an old gateway, or code that only wants the shape) the second number is a plain
 * random one and `connection()` reads the shape only, as it always did.
 */
final class SocketId
{
    private const SALT_BITS = 12;
    private const TAG_BITS = 21;
    private const TAG_MASK = (1 << self::TAG_BITS) - 1;
    private const CONTEXT = "wsrv-socket-id-v1\0";

    public static function generate(int $connection, ?string $secret = null): string
    {
        if ($secret === null) {
            return $connection . '.' . random_int(1, 1_000_000_000);
        }
        $salt = random_int(0, (1 << self::SALT_BITS) - 1);
        return $connection . '.' . (($salt << self::TAG_BITS) | self::tag($secret, $connection, $salt));
    }

    /**
     * @param string|null $secret when given, the tag must be the one `generate()` made for this connection
     * @return int|null the connection id, or null if $socketId is not a well-formed one (or its tag is wrong)
     */
    public static function connection(string $socketId, ?string $secret = null): ?int
    {
        if (preg_match('/\A([1-9][0-9]{0,18})\.([0-9]{1,10})\z/', $socketId, $m) !== 1) {
            return null;
        }
        $id = (int) $m[1];
        if ((string) $id !== $m[1]) {   // more than PHP_INT_MAX saturates, and then differs
            return null;
        }
        if ($secret === null) {
            return $id;
        }
        $second = (int) $m[2];
        $salt = $second >> self::TAG_BITS;
        if ($salt >= (1 << self::SALT_BITS) || (string) $second !== $m[2]) {   // not a number this scheme makes
            return null;
        }
        return hash_equals((string) self::tag($secret, $id, $salt), (string) ($second & self::TAG_MASK)) ? $id : null;
    }

    private static function tag(string $secret, int $connection, int $salt): int
    {
        $mac = hash_hmac('sha256', self::CONTEXT . $connection . '.' . $salt, $secret, true);
        return (int) (unpack('N', $mac)[1] & self::TAG_MASK);   // the first 32 bits, of which 21 are kept
    }
}
