<?php
// SPDX-License-Identifier: Apache-2.0
// The conformance application (tests/conformance/README.md) written with the public API: a
// supervised Worker. Run by tests/conformance/run.py, which sets WSRV_CONF_SOCKET and _TOKEN.

declare(strict_types=1);

require __DIR__ . '/bootstrap.php';

use Wsrv\Connection;
use Wsrv\Supervisor;
use Wsrv\Upgrade;
use Wsrv\Worker;

$supervisor = Supervisor::forSocket((string) getenv('WSRV_CONF_SOCKET'), (string) getenv('WSRV_CONF_TOKEN'));
$supervisor->run(static function (Worker $worker): void {
    $worker->on('authenticate', static fn (Upgrade $upgrade) =>
        str_contains($upgrade->request->query, 'deny=1') ? 401 : true);
    $worker->on('message', static function (Connection $conn, string $data, bool $binary) use ($worker): void {
        if ($binary) {
            $conn->sendBinary($data);
            return;
        }
        [$word, $rest] = explode(' ', $data, 2) + [1 => ''];
        match ($word) {
            'close' => $conn->close(4000, 'bye'),
            'join' => $conn->subscribe($rest),
            'leave' => $conn->unsubscribe($rest),
            'publish' => $worker->publish(...[...explode(' ', $rest, 2), false, $conn->id]),
            default => $conn->send($data),
        };
    });
});
