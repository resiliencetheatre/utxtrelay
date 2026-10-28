# Console IPC v1

`utxtrelay-console-client` is a headless relay-mode client. It shares
`protocol.c` and `crypto.c` with the terminal client and speaks the existing
UTXT v1 UDP protocol without changing the server. It does not run ncurses or
parse terminal-client output. Multicast/raw Ethernet are currently available
only in the original terminal client.

## Process and socket

```
utxtrelay-console-client -s relay.example.net -p 5555 -n alice -r test \
    --socket /run/utxtrelay/console.sock
```

The parent directory must exist. The default socket path is shown above.
Use a directory owned by the service user and inaccessible to untrusted users.
The connector creates a mode-0700 Unix `SOCK_SEQPACKET` socket (umask 0077),
accepts one UI at a time, and closes additional connections. An adjacent
`.lock` file prevents competing connector instances. Stale sockets owned by
the service user are removed while holding the lock; other files are refused.
The lock file remains after shutdown. The socket is removed on clean shutdown.

The supplied service runs both connector and UI as root, with a mode-0700
`/run/utxtrelay` directory. For manual development, run both as the same user
with a socket in a private temporary directory. The UI uses `UTXTRELAY_SOCKET`
to override its socket path. Secrets cross this local socket, so its directory
permissions are part of the access boundary.

The connector signals systemd `READY=1` after listening, before resolving or
contacting the relay. Network failures do not prevent the UI from starting.
It sends HELLO on connection, HEARTBEAT and WHO every 20 seconds, and reports
relay responsiveness from received valid packets (60-second expiry). A UDP
connect alone is not proof of relay availability. DNS/socket failures retry
after five seconds; prolonged silence triggers address resolution again.
DNS resolution runs in the connector, never the UI thread.

## Framing

One record per sequenced packet, at most **2048 bytes**, without a terminating
NUL. Embedded NULs, oversized records and malformed headers disconnect the UI.
Each record has an ASCII header and a UTF-8 payload:

```
UX1 REQUEST EPOCH EVENT TYPE\nPAYLOAD
```

`REQUEST` is an unsigned 32-bit decimal request ID. `EPOCH` and `EVENT` are
unsigned 64-bit decimal numbers. `TYPE` is an uppercase command/event name.
The first LF separates the header from payload; body text can contain LF/tab.
No C structs, native-endian integers, JSON escaping or delimiter escaping are
used. Field size limits apply to UTF-8 **bytes**, not characters.

On every new connection, the UI first sends:

```
UX1 0 LAST_EPOCH LAST_EVENT RESUME\n
```

Use zero cursors for a fresh UI. The connector sends STATE and subscribes the
UI to live events only. Resume cursors are accepted for compatibility but do
not trigger replay. The epoch is a random nonzero value for this connector
process; CHAT/NOTICE event IDs increase within the epoch. No message backlog,
offline queue, or disk persistence exists. Messages arriving without a
subscribed UI are discarded.

A UI must send RESUME within five seconds. A second RESUME on the same
connection is invalid. Subsequent commands use nonzero request IDs and zero
epoch/event fields. The connector queues at most 128 outgoing records and
closes a slow UI when that queue fills; the UI can reconnect for future events.
Delivery queue entries are wiped after sending or disconnecting.

## Commands

| Type | Payload | Result |
|---|---|---|
| SEND | Message body | CHAT + OK, or ERROR |
| DIRECT | Target nickname, LF, message body | CHAT + OK, or ERROR |
| WHO | Empty | OK/ERROR; asynchronous PEERS when relay replies |
| STATE | Empty | STATE with matching request ID |
| SECRET | Secret; empty clears key | OK/ERROR followed by STATE |

Room/name are fixed by process arguments; names are at most 32 bytes, rooms
64, with no whitespace/control characters. DIRECT targets follow name rules.
Message bodies must be nonempty, valid UTF-8, and at most 900 bytes clear or
the smaller limit advertised in STATE when encrypted. Invalid/oversized input
is rejected rather than truncated. Secrets are at most 1024 bytes and are
never included in events, history or diagnostics. The connector wipes the
command buffer after processing. Secrets/keys are memory-only and must be
set again after a connector restart.

SEND/DIRECT are rejected while relay responsiveness is unconfirmed/expired.
WHO is allowed to probe an unconfirmed relay. There is no automatic retry of
chat messages, because the relay has no delivery acknowledgements.

## Events

All events carry the current connector epoch. Event ID is nonzero only for
live CHAT/NOTICE events. Replies carry the command request ID; spontaneous
events use request zero.

| Type | Payload |
|---|---|
| STATE | Display text: nickname, room, relay responsiveness, encryption, byte limit |
| PEERS | Space-separated participant snapshot from relay |
| CHAT | Display text with sender, clear/encrypted marker, direct target/type and body |
| NOTICE | Live asynchronous relay error, including original UTXT packet sequence |
| OK | Command result; SEND/DIRECT means submitted to the network, **not delivered** |
| ERROR | Command validation/submission failure |

CHAT/STATE are presentation strings in v1; consumers must not parse them to
infer transport or security guarantees. A future structured metadata format
will require a protocol version change. The UI renders received text as plain
LVGL label text, with no markup evaluation. UTXT names are not authenticated;
shared-secret encryption authenticates possession of the shared key, not the
individual nickname. Invalid/decryption-failed messages are shown explicitly.

The relay excludes the sender from room broadcasts, so the connector emits a
local CHAT marked `submitted #SEQUENCE` after a successful socket send. Later
relay errors are separate NOTICE events. A disconnect after a command was
written but before its reply makes the result unknown: the UI retains ordinary
input, reports uncertainty, and never automatically resends it.

The UI polls nonblocking every 100 ms (including other tabs and screen blanking),
processes at most 16 records per tick, reconnects once per second, and permits
one command in flight with a ten-second result timeout. UI memory is bounded
to 100 visible chat rows in RAM. CLEAR removes these rows and the draft entry;
closing the UI discards them. Reconnecting never restores cleared messages.
