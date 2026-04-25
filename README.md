# utxtrelay

`utxtrelay` is a tiny UDP text relay prototype inspired by UDP push-to-talk NAT return-channel behavior.

It has two binaries:

- `utxtrelay-server`: UDP listener/relay for a VPS
- `utxtrelay-client`: interactive terminal client

The server keeps only short-lived in-memory endpoint state:

- room
- nickname
- random session id
- last seen source IP/UDP port
- last seen timestamp

It does not store history, accounts, messages, or persistent identity data.

## Security model

This prototype intentionally has **no encryption** and no strong authentication.

Anyone who can observe traffic or operate the relay can read message contents. The server also has to see UDP source addresses and ports to relay packets.

This is suitable only as a minimal transport prototype.

## Build

```sh
make
```

This produces:

```sh
./utxtrelay-server
./utxtrelay-client
```

Install optionally:

```sh
sudo make install
```

## Run locally

Terminal 1:

```sh
./utxtrelay-server -l 127.0.0.1 -p 5555 -v
```

Terminal 2:

```sh
./utxtrelay-client -s 127.0.0.1 -p 5555 -n alice -r test
```

Terminal 3:

```sh
./utxtrelay-client -s 127.0.0.1 -p 5555 -n bob -r test
```

Type text in Alice's client. Bob should see it.

## Run on VPS

On VPS:

```sh
./utxtrelay-server -l 0.0.0.0 -p 5555
```

On clients:

```sh
./utxtrelay-client -s your.vps.example -p 5555 -n alice -r test
./utxtrelay-client -s your.vps.example -p 5555 -n bob -r test
```

## Client commands

```text
text              send a room message
/msg NAME text    send a direct message
/who              request visible names in the current room
/quit             send BYE and exit
```

## Protocol summary

Binary packet format:

```text
magic       4 bytes   "UTXT"
version     1 byte    1
type        1 byte
flags       2 bytes
seq         4 bytes
session     8 bytes
room_len    1 byte
name_len    1 byte
target_len  1 byte
body_len    2 bytes
payload     variable: room, name, target, body
```

Limits:

```text
packet <= 1200 bytes
room   <= 64 bytes
name   <= 32 bytes
target <= 32 bytes
body   <= 900 bytes
```

Packet types:

```text
1 HELLO
2 HEARTBEAT
3 ROOM_MSG
4 DIRECT_MSG
5 BYE
6 WHO
7 WHO_REPLY
8 ERROR
```

## NAT behavior

The client sends `HELLO` and periodic `HEARTBEAT` packets. The server records the source IP and UDP port from the latest packet. Replies and relayed messages are sent to that endpoint.

Default heartbeat: 20 seconds.
Default server peer timeout: 90 seconds.

## Notes

- UDP delivery is best-effort.
- There is no retransmission.
- There is no ordering guarantee.
- There is no offline delivery.
- Duplicate nicknames are not fully solved in user-facing output; internally the random session id prevents endpoint collisions.
