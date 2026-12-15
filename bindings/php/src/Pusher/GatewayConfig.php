<?php
// SPDX-License-Identifier: Apache-2.0

declare(strict_types=1);

namespace Wsrv\Pusher;

/**
 * The app key and secret (the same two values Laravel's broadcasting configuration holds) and the
 * bounds the gateway keeps. Every bound has a default that is safe for a public site; each is
 * validated, and none can be zero or unlimited.
 *
 * The secret is only ever used inside this class (authorize() and verify()), is hidden from
 * print_r and var_dump, marked sensitive in stack traces, and cannot be serialized.
 */
final class GatewayConfig
{
    private const MIN_SECRET_BYTES = 16;
    /** Frames besides the subscribes that fit in the burst: pings, a whisper or two, a leave. */
    private const BURST_HEADROOM_MIN = 16;
    private const BURST_HEADROOM_DEFAULT = 64;
    private const MAX_BURST = 1_000_000;
    /** At most this many entries in publicChannels: each join is matched against them. */
    private const MAX_PUBLIC_CHANNEL_ENTRIES = 1000;

    /** How many frames one connection may send at once; see the constructor. */
    public readonly int $messageBurst;
    /** How many of the maxPublicChannels names only a connection that has proved who it is may take; see the constructor. */
    public readonly int $publicChannelsReserved;
    /** @var array<string, true> the exact names of publicChannels */
    private readonly array $publicExact;
    /** @var list<string> the prefixes of publicChannels (the entries that ended in a star, without it) */
    private readonly array $publicPrefixes;

    /**
     * @param int $activityTimeout     seconds of silence after which pusher-js pings; sent to every browser
     * @param int $maxFrameBytes       a frame from a browser larger than this is refused (the daemon's
     *                                 max_message_size should be about the same, section "Deploying" of docs/LARAVEL.md)
     * @param int $maxChannelsPerConnection  also set the daemon's broker_max_topics_per_connection to at least this
     * @param int $maxPresenceMembers  members (users, not connections) of one presence channel
     * @param int $maxChannelDataBytes the signed channel_data of a presence member
     * @param bool $clientEvents       allow `client-*` events (whispers) between members of a private or presence channel
     * @param int $clientEventsPerSecond  whispers per connection per second
     * @param int $messagesPerSecond   all frames per connection, sustained: the rate at which the limiter's bucket refills
     * @param int|null $messageBurst   the bucket's size, the frames one connection may send at once. A page subscribes to
     *                                 every channel it uses in one burst, on load and again after each reconnect, before
     *                                 the daemon has answered any, so this cannot be below maxChannelsPerConnection + 16;
     *                                 null means maxChannelsPerConnection + 64
     * @param int $maxStrikes          protocol violations (a frame over the rate counts as one) before the connection is closed
     * @param int $maxPublicChannels   how many distinct public channel names the gateway holds at once (joined or waiting for the
     *                                 daemon). A public channel needs no signature and each name is a room in the daemon's broker, whose
     *                                 table is `broker_max_topics` (1024 by default): keep this below it, leaving room for the private
     *                                 and presence channels of your users (ADR-0042 A3). A join of a name somebody holds is never refused
     * @param list<string>|null $publicChannels the public channels the site has: exact names, or a prefix ending in one star
     *                                 (`orders.*`). null (the default) means any name, [] means none. Private and presence channels
     *                                 are not listed: a signature decides those
     * @param int|null $publicChannelsReserved the top of the maxPublicChannels budget that is kept for connections that have proved
     *                                 who they are: a connection whose signature for a private or presence channel verified. A new public
     *                                 name takes one of these only for such a connection, so anonymous visitors can use up
     *                                 `maxPublicChannels - publicChannelsReserved` names and no more, and a signed-in user can still open a new
     *                                 one. 0 keeps the rule of 1.1.0 (anonymous visitors may use the whole budget); at most
     *                                 maxPublicChannels - 1; null means a quarter of maxPublicChannels (ADR-0042 A4). A public join that
     *                                 comes first (pusher-js sends it before the private one, which waits for the auth route) waits about
     *                                 5 seconds (5 to 6) for the signature before it is refused. It does not help a site where nobody joins a
     *                                 private or presence channel: list its public channels (publicChannels) instead
     */
    public function __construct(
        public readonly string $appKey,
        #[\SensitiveParameter] private readonly string $appSecret,
        public readonly int $activityTimeout = 30,
        public readonly int $maxFrameBytes = 16384,
        public readonly int $maxChannelsPerConnection = 64,
        public readonly int $maxPresenceMembers = 100,
        public readonly int $maxChannelDataBytes = 2048,
        public readonly bool $clientEvents = true,
        public readonly int $clientEventsPerSecond = 10,
        public readonly int $messagesPerSecond = 30,
        ?int $messageBurst = null,
        public readonly int $maxStrikes = 8,
        public readonly int $maxPublicChannels = 512,
        public readonly ?array $publicChannels = null,
        ?int $publicChannelsReserved = null,
    ) {
        if (preg_match('/\A[A-Za-z0-9._-]{1,64}\z/', $appKey) !== 1) {
            throw new \InvalidArgumentException('appKey must be 1 to 64 letters, digits, dots, dashes or underscores');
        }
        if (strlen($appSecret) < self::MIN_SECRET_BYTES) {
            throw new \InvalidArgumentException('appSecret must be at least ' . self::MIN_SECRET_BYTES . ' bytes');
        }
        foreach ([
            'activityTimeout' => [$activityTimeout, 10, 3600],
            'maxFrameBytes' => [$maxFrameBytes, 64, 1 << 20],
            'maxChannelsPerConnection' => [$maxChannelsPerConnection, 1, 1024],
            'maxPresenceMembers' => [$maxPresenceMembers, 1, 100_000],
            'maxChannelDataBytes' => [$maxChannelDataBytes, 16, 65536],
            'clientEventsPerSecond' => [$clientEventsPerSecond, 1, 100_000],
            'messagesPerSecond' => [$messagesPerSecond, 1, 1_000_000],
            'maxStrikes' => [$maxStrikes, 1, 1_000_000],
            'maxPublicChannels' => [$maxPublicChannels, 1, 1_000_000],
        ] as $name => [$value, $min, $max]) {
            if ($value < $min || $value > $max) {
                throw new \InvalidArgumentException("$name must be between $min and $max");
            }
        }
        // Joins in progress need no cap of their own: each counts against the channel quota, so a connection
        // never has more than maxChannelsPerConnection of them. The burst has a floor for the same reason: a
        // page that joins all its channels at once must not be told off for it.
        $burst = $messageBurst ?? $maxChannelsPerConnection + self::BURST_HEADROOM_DEFAULT;
        $least = $maxChannelsPerConnection + self::BURST_HEADROOM_MIN;
        if ($burst < $least || $burst > self::MAX_BURST) {
            throw new \InvalidArgumentException(
                'messageBurst must be between ' . $least . ' (maxChannelsPerConnection + ' . self::BURST_HEADROOM_MIN . ') and ' . self::MAX_BURST,
            );
        }
        $this->messageBurst = $burst;
        // A quarter of the budget by default, never all of it: anonymous visitors must keep some names, or a site whose users
        // are all anonymous would have none.
        $reserved = $publicChannelsReserved ?? intdiv($maxPublicChannels, 4);
        if ($reserved < 0 || $reserved >= $maxPublicChannels) {
            throw new \InvalidArgumentException('publicChannelsReserved must be between 0 and maxPublicChannels - 1');
        }
        $this->publicChannelsReserved = $reserved;
        [$this->publicExact, $this->publicPrefixes] = self::parsePublicChannels($publicChannels);
    }

    /** Whether the site lists this public channel: any name when publicChannels is null, an exact name or a listed prefix otherwise. */
    public function allowsPublicChannel(string $name): bool
    {
        if ($this->publicChannels === null || isset($this->publicExact[$name])) {
            return true;
        }
        foreach ($this->publicPrefixes as $prefix) {
            if (str_starts_with($name, $prefix)) {
                return true;
            }
        }
        return false;
    }

    /**
     * @param list<mixed>|null $list
     * @return array{0: array<string, true>, 1: list<string>} the exact names and the prefixes
     */
    private static function parsePublicChannels(?array $list): array
    {
        if ($list === null) {
            return [[], []];
        }
        if (!array_is_list($list)) {
            throw new \InvalidArgumentException('publicChannels must be a list of channel names, or null');
        }
        if (count($list) > self::MAX_PUBLIC_CHANNEL_ENTRIES) {
            throw new \InvalidArgumentException('publicChannels may have at most ' . self::MAX_PUBLIC_CHANNEL_ENTRIES . ' entries');
        }
        $exact = [];
        $prefixes = [];
        foreach ($list as $i => $entry) {
            if (!is_string($entry)) {
                throw new \InvalidArgumentException("publicChannels[$i] must be a string");
            }
            $isPrefix = str_ends_with($entry, '*');
            $name = $isPrefix ? substr($entry, 0, -1) : $entry;
            if ($isPrefix && $name === '') {
                throw new \InvalidArgumentException("publicChannels[$i]: '*' alone would allow every channel; use null for that");
            }
            // Usable as a channel name, one character longer for a prefix (a prefix is the start of names). A star anywhere
            // else is not a channel name character, so this refuses it.
            $probe = $isPrefix ? $name . 'x' : $name;
            $problem = ChannelName::problem($probe);
            if ($problem !== null) {
                throw new \InvalidArgumentException("publicChannels[$i]: $problem");
            }
            if (ChannelName::kind($probe) !== ChannelKind::Public) {
                throw new \InvalidArgumentException("publicChannels[$i] is a private or presence channel: those are protected by a signature, not listed");
            }
            if ($isPrefix) {
                $prefixes[] = $name;
            } else {
                $exact[$name] = true;
            }
        }
        return [$exact, $prefixes];
    }

    /** `<key>:<signature>` for a private or presence subscription; what Laravel's auth endpoint returns. */
    public function authorize(string $socketId, string $channel, ?string $channelData = null): string
    {
        return Signature::authorize($this->appKey, $this->appSecret, $socketId, $channel, $channelData);
    }

    public function verify(string $socketId, string $channel, ?string $channelData, string $auth): bool
    {
        return Signature::verify($this->appKey, $this->appSecret, $socketId, $channel, $channelData, $auth);
    }

    /** The socket id the gateway gives a new connection: tagged with the app secret (see SocketId). */
    public function newSocketId(int $connection): string
    {
        return SocketId::generate($connection, $this->appSecret);
    }

    /**
     * The connection a socket id from a browser's header names, or null if the gateway did not make it. Used for
     * `toOthers()`; a null leaves nobody out, which is the safe way to be wrong (SocketId, audit finding F1).
     */
    public function connectionOfSocketId(string $socketId): ?int
    {
        return SocketId::connection($socketId, $this->appSecret);
    }

    /** @return array<string, mixed> */
    public function __debugInfo(): array
    {
        return ['appKey' => $this->appKey, 'appSecret' => '(hidden)'];
    }

    public function __serialize(): array
    {
        throw new \LogicException('a GatewayConfig holds the app secret and cannot be serialized');
    }
}
