# utxtrelay

`utxtrelay` is a small UDP text relay/chat experiment written in C.

It supports two delivery modes:

1. **VPS relay mode** — clients send UDP packets to a VPS relay server, which forwards packets to currently connected peers.
2. **LAN multicast mode** — clients send directly to an IPv4 multicast group on the local network, without a server component.

The project is intentionally simple:

- no message history
- no user database
- no encryption in the initial design
- no persistent server-side storage
- minimal dependencies
- plain terminal UI by default
- optional ncurses full-screen UI

> This is not private or secure messaging. In relay mode, the relay can technically inspect traffic. In multicast mode, every host that joins or observes the multicast traffic can technically receive packets.

---

## Components

```text
utxtrelay-server   UDP relay server for VPS/global reach
utxtrelay-client   UDP client with plain and optional ncurses UI
```

The server keeps only short-lived in-memory state for active peers:

```text
room
nickname
session id
last source IP:port
last seen timestamp
```

No chat history is stored by the server.

---

## Building

### Plain build

```sh
make clean
make
```

This builds the plain terminal client and server without ncurses.

### Build with ncurses UI support

Install wide ncurses development headers first.

Debian/Ubuntu:

```sh
sudo apt install libncursesw5-dev
```

Then build:

```sh
make clean
make WITH_CURSES=1
```

The curses build should link with wide ncurses:

```text
-lncursesw
```

This is needed for UTF-8 input such as `ä`, `ö`, and `å`.

---

## VPS relay mode

Start the relay server on a VPS:

```sh
./utxtrelay-server -l 0.0.0.0 -p 5555 -v
```

Start clients:

```sh
./utxtrelay-client -s your.vps.example -p 5555 -n alice -r test
./utxtrelay-client -s your.vps.example -p 5555 -n bob   -r test
```

With ncurses UI:

```sh
./utxtrelay-client -s your.vps.example -p 5555 -n alice -r test -C
```

or:

```sh
./utxtrelay-client -s your.vps.example -p 5555 -n alice -r test --curses
```

### VPS firewall

On the VPS, allow inbound UDP to the relay port.

With UFW:

```sh
sudo ufw allow 5555/udp
```

Or restrict it to known source networks if appropriate.

---

## LAN multicast mode

LAN multicast mode does not use `utxtrelay-server`.

Each client joins an IPv4 multicast group and sends packets directly to that group.

Example:

```sh
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n alice -r test
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n bob   -r test
```

With ncurses UI:

```sh
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n alice -r test -C
```

Options:

```text
-L              enable LAN multicast mode
-g ADDRESS      IPv4 multicast group, default example: 239.192.42.42
-p PORT         UDP port, for example 5555
-n NAME         local nickname
-r ROOM         room name
-C              use ncurses UI, if built with WITH_CURSES=1
```

Recommended multicast group range for private/local use:

```text
239.0.0.0/8
```

A practical default is:

```text
239.192.42.42:5555
```

The client sets multicast TTL to `1`, so packets should stay on the local LAN.

### LAN multicast firewall / UFW note

In multicast mode, every client must receive inbound UDP packets on the chosen port.

If UFW is enabled, allow UDP port `5555` on each participating machine:

```sh
sudo ufw allow 5555/udp
```

A more restrictive LAN-only rule is usually better. For example, if your LAN is `192.168.1.0/24`:

```sh
sudo ufw allow from 192.168.1.0/24 to any port 5555 proto udp
```

Check UFW status:

```sh
sudo ufw status verbose
```

Relay/VPS mode usually only needs outbound UDP from the client to the VPS. Multicast mode is different: every participant both sends and receives on the multicast UDP port, so local inbound UDP must be allowed.

### Multicast caveats

LAN multicast is simple, but network equipment can interfere with it:

- some Wi-Fi access points filter or throttle multicast
- guest Wi-Fi/client isolation usually breaks peer discovery
- VLANs usually block multicast unless configured otherwise
- multicast normally does not cross subnets
- local firewalls may block inbound UDP

For same-LAN use, multicast is usually the best serverless option.

---

## Client commands

In both relay and multicast modes:

```text
text              send room message
/msg NAME text    send direct message
/who              list visible peers
/quit             exit
```

In multicast mode, direct messages are only UI-filtered. They are not private; other clients on the multicast group may still receive the packet.

---

## Unicode / Scandinavian characters

For curses mode, use a UTF-8 locale and wide ncurses.

Example:

```sh
export LANG=fi_FI.UTF-8
```

or:

```sh
export LANG=en_US.UTF-8
```

Then build with:

```sh
make clean
make WITH_CURSES=1
```

The curses client keeps its input line as wide characters internally and converts to UTF-8 when sending messages. This is needed so characters such as `ä`, `ö`, and `å` behave correctly with cursor movement and backspace.

---

## Design notes

### Relay mode

```text
client A -> VPS relay -> client B
client B -> VPS relay -> client A
```

The server observes the UDP source IP and port from each client packet and uses that endpoint as the return path. Clients send periodic heartbeats to keep NAT mappings fresh.

### Multicast mode

```text
client A -> multicast group -> all clients in group
client B -> multicast group -> all clients in group
```

There is no central server. Presence is maintained locally by observing `HELLO`, `HEARTBEAT`, and `BYE` packets from other clients.

---

## Non-goals for the initial version

- no encryption
- no authentication beyond optional deployment-level filtering
- no offline messages
- no guaranteed delivery
- no message history
- no account system

Possible future additions:

- optional message acknowledgements
- retransmit buffer
- bridge between VPS relay and LAN multicast
- optional shared room token
- optional encryption layer
- nickname autocomplete
- scrollback navigation in curses UI
