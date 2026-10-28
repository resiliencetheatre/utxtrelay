# utxtrelay

`utxtrelay` is a small C text messaging experiment with three transports:

1. **VPS relay mode** using UDP and a small relay server.
2. **LAN multicast mode** using IPv4 UDP multicast with no server.
3. **Blackfiber mode** using raw Ethernet frames with no IP address, no DHCP, no router, and no server.

The project is intentionally simple. It supports optional client-side shared-secret
message encryption, but does not provide individual identity authentication,
offline storage, or message history. Messages are live, best-effort packets.

## Build

Client with ncurses support and server (the default):

```sh
make clean
make
```

Without ncurses UI support:

```sh
make clean
make WITH_CURSES=0
```

The curses build should link against wide-character ncurses:

```make
-lncursesw
```

On Debian/Ubuntu:

```sh
sudo apt install build-essential libncursesw5-dev
```

The client also requires libsodium. On Debian/Ubuntu:

```sh
sudo apt install libsodium-dev
```

## Programs

Typical build outputs:

```text
utxtrelay-server
utxtrelay-client
utxtrelay-console-client
```

The client defaults to plain terminal mode. Add `-C` to use the ncurses UI.

## Common client options

```text
-n NAME       local nickname
-r ROOM       room name
-C            use ncurses interface
```

The curses interface has:

```text
chat view         main area
participants     right column
text entry        bottom line
```

UTF-8 input such as `ä`, `ö`, and `å` requires a UTF-8 locale, for example:

```sh
export LANG=fi_FI.UTF-8
```

or:

```sh
export LANG=en_US.UTF-8
```

## Client commands

Inside the client:

```text
text              send a room message
/msg NAME text    send a direct message
/secret STRING    derive and enable a room encryption key from STRING
/secret           show local encryption status
/secret off       disable encryption and erase the local key
/who              request/show participants where supported
/quit             exit
```

In multicast and blackfiber modes, direct messages are only UI/protocol filtered. They are not private, because every peer on the same local medium can technically receive the packet.

## Shared-secret encryption

Encryption is configured locally from inside each client. For example, every
participant who should exchange encrypted messages enters:

```text
/secret correct horse battery staple
```

Subsequent room and direct-message bodies are encrypted and authenticated with
XChaCha20-Poly1305. Argon2id derives the key from the secret and room name. The
secret is never sent to the relay or other clients. The curses interface masks
the secret while it is typed; a plain terminal may still echo terminal input.

Encrypted and clear messages can coexist. The UI labels every message as
`[encrypted]` or `[clear]`. A client without the correct secret displays an
unable-to-decrypt notice. Use `/secret off` to return to clear messages.

Encryption reduces the maximum message body from 900 bytes to the limit reported
by `/secret`, because each message carries a nonce, authentication tag, and Base64
encoding.

The server requires no encryption support and remains unchanged. It can still
see metadata including room names, nicknames, direct-message targets, packet
sizes, and timing. Anyone who knows the shared secret can produce a valid message
under any nickname, and weak secrets can be tested offline from captured traffic.
Use a long random secret or a strong multiword passphrase.

---

# 1. VPS relay mode

Relay mode uses a VPS running `utxtrelay-server`. Clients send UDP packets to the server. The server remembers the source IP/UDP port of active clients and forwards packets to peers in the same room.

Start server:

```sh
./utxtrelay-server -l 0.0.0.0 -p 5555 -v
```

Client:

```sh
./utxtrelay-client -s vps.example.net -p 5555 -n alice -r test
```

With curses:

```sh
./utxtrelay-client -s vps.example.net -p 5555 -n alice -r test -C
```

Relay mode is useful when users are behind NAT and need global reachability through a small VPS.

---

# 2. LAN multicast mode

LAN multicast mode uses IPv4 UDP multicast. There is no server. Each client joins the same multicast group and sends/receives packets directly on the LAN.

Example:

```sh
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n alice -r test
```

With curses:

```sh
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n alice -r test -C
```

Options:

```text
-L              enable LAN multicast mode
-g ADDRESS      multicast group, default example: 239.192.42.42
-p PORT         UDP port, for example 5555
-I IFACE        IPv4 interface to join and send on, for example eth0 or wlan0
```

When `-I` is omitted, the operating system selects the multicast interface.
The client monitors traffic from other peers and refreshes its multicast group
membership after a prolonged quiet period, then announces itself again.

The multicast TTL is intended to be `1`, keeping packets on the local LAN.

## UFW note for multicast

Because multicast mode is serverless, each client must receive inbound UDP on the chosen port.

Allow UDP port 5555:

```sh
sudo ufw allow 5555/udp
```

Or restrict it to your LAN subnet:

```sh
sudo ufw allow from 192.168.1.0/24 to any port 5555 proto udp
```

Check UFW status:

```sh
sudo ufw status verbose
```

---

# 3. Blackfiber mode

Blackfiber mode sends UTXT packets directly inside Ethernet frames. It does not use IP, UDP, DHCP, routing, or a server.

This is intended for point-to-point or isolated layer-2 connectivity such as:

```text
computer A NIC  <── Ethernet cable / fiber / media converters / switch ──>  computer B NIC
```

It can be used over a plain Ethernet cable or over a black fiber path carrying Ethernet frames.

## Important properties

Blackfiber mode:

```text
- is Linux-specific
- uses AF_PACKET raw sockets
- uses custom EtherType 0x88B5
- sends to Ethernet broadcast MAC ff:ff:ff:ff:ff:ff
- reuses the normal UTXT packet format
- keeps participant state locally from HELLO/HEARTBEAT/BYE packets
- requires root or cap_net_raw
- does not require an IP address on the interface
```

## Run blackfiber mode

Bring the interface up:

```sh
sudo ip link set enp0s31f6 up
```

Run client:

```sh
sudo ./utxtrelay-client -B -I enp0s31f6 -n alice -r test
```

With curses:

```sh
sudo ./utxtrelay-client -B -I enp0s31f6 -n alice -r test -C
```

On the other computer, use its own interface name:

```sh
sudo ip link set <iface> up
sudo ./utxtrelay-client -B -I <iface> -n bob -r test
```

Options:

```text
-B              enable blackfiber/raw Ethernet mode
-I IFACE        network interface, for example eth0, enp0s31f6, enx...
```

The `-I` option is uppercase `I`.

## No IP address required

Blackfiber mode ignores IP configuration. The interface may have an IP address, but it is not used.

For a clean isolated test, you can remove IP addresses from the interface:

```sh
sudo ip addr flush dev enp0s31f6
sudo ip link set enp0s31f6 up
```

Then run:

```sh
sudo ./utxtrelay-client -B -I enp0s31f6 -n alice -r test -C
```

## Running without sudo

Raw Ethernet sockets need privileges. You can either run with `sudo`, or give the binary the needed capability:

```sh
sudo setcap cap_net_raw=eip ./utxtrelay-client
```

Then run as a normal user:

```sh
./utxtrelay-client -B -I enp0s31f6 -n alice -r test
```

If this fails on your system, use `sudo` for testing first.

## Testing with tcpdump

On each host, you can verify that blackfiber frames are visible:

```sh
sudo tcpdump -i enp0s31f6 -e ether proto 0x88b5
```

Expected frames look like custom Ethernet frames with EtherType `0x88b5` and payload beginning with:

```text
UTXT
```

Example decoded payload beginning:

```text
5554 5854 ...
```

which is ASCII `UTXT`.

## Ethernet padding note

Ethernet has a minimum frame size. Very small UTXT packets may be padded with trailing zero bytes by the Ethernet layer.

The protocol parser must therefore accept packets where:

```text
received_length > declared_utxt_length
```

as long as all extra trailing bytes are zero padding.

If you see errors like:

```text
length mismatch
```

in blackfiber mode, make sure your `protocol.c` includes the padding-tolerant parser fix. UDP mode receives exact datagram lengths, but raw Ethernet mode may expose padded frames.

The parser should reject:

```text
- packets shorter than declared length
- packets with non-zero bytes after declared length
```

but accept:

```text
- packets with trailing NUL padding after the declared UTXT packet
```

## Same-host testing caveat

Do not rely on testing blackfiber mode by running two clients on the same host and same NIC. Many NICs/drivers do not loop transmitted raw Ethernet frames back to another local process on the same physical interface.

Use two computers connected by:

```text
- direct Ethernet cable
- isolated switch
- media converters
- black fiber Ethernet path
```

## Switches and networks

Blackfiber mode should work over simple layer-2 Ethernet paths.

It should work over:

```text
- direct copper Ethernet cable
- simple unmanaged switch
- dedicated VLAN that passes unknown EtherTypes
- Ethernet media converters
- black fiber carrying Ethernet
```

It will not work over:

```text
- IP routers
- the Internet
- tunnels that only carry IP packets
- networks that filter unknown EtherTypes
- guest Wi-Fi/client-isolated networks
```

Some managed switches may filter unknown EtherTypes. If tcpdump shows transmitted frames on one side but not the other, check switch/VLAN filtering.

---

# Mode examples

VPS relay, plain UI:

```sh
./utxtrelay-client -s vps.example.net -p 5555 -n alice -r test
```

VPS relay, curses UI:

```sh
./utxtrelay-client -s vps.example.net -p 5555 -n alice -r test -C
```

LAN multicast, plain UI:

```sh
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n alice -r test
```

LAN multicast, curses UI:

```sh
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n alice -r test -C
```

Blackfiber, plain UI:

```sh
sudo ./utxtrelay-client -B -I enp0s31f6 -n alice -r test
```

Blackfiber, curses UI:

```sh
sudo ./utxtrelay-client -B -I enp0s31f6 -n alice -r test -C
```

---

# Privacy and security notes

Shared-secret encryption is optional and disabled initially. Without it, the
relay and local-medium peers can read message bodies. With it, room/nickname/
target metadata remains visible and individual identities are not authenticated.
See the shared-secret section above for the actual encryption behavior.

## LVGL console connector

`utxtrelay-console-client` provides a headless UDP relay client and a local
Unix-domain `SOCK_SEQPACKET` API for the LVGL Messaging tab. It requires libsodium
but not ncurses. For a native build:

```sh
make WITH_CURSES=0
mkdir -m 700 /tmp/my-utxtrelay
./utxtrelay-console-client -s 127.0.0.1 -p 5555 -n alice -r test \
    --socket /tmp/my-utxtrelay/console.sock
# In another terminal, with a relay server running at the configured address:
UTXTRELAY_SOCKET=/tmp/my-utxtrelay/console.sock /usr/bin/lvgl-console-launcher
```

Use plain text for room chat, `/msg NAME text` for direct messages, `/who` for
participants, `/secret STRING` or `/secret off` for encryption, and `/status`
(or `/secret` alone) for state. An accepted send is labelled submitted, not
delivered. Incoming messages are delivered live only while the UI is attached;
there is no retained backlog or replay after reconnecting. No messages or keys are saved to disk.

The API, byte limits, reconnection semantics and service setup are described in
[CONSOLE-IPC.md](CONSOLE-IPC.md). The Buildroot external tree supplies a local-source
`utxtrelay` package and PocketTerm startup services. Configure
`/etc/default/utxtrelay` on the device; the shipped loopback address is a
placeholder, and no relay server is automatically started.

Validation:

```sh
make test          # protocol/crypto/ephemeral-delivery tests using local socket pairs
make test-network  # real loopback relay + two connectors; needs socket permission
```
