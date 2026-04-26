# utxtrelay

`utxtrelay` is a small C-based text messaging experiment built around simple live packet delivery.

It supports three transport modes:

1. **VPS relay mode** — clients send UDP packets to a public relay server.
2. **LAN multicast mode** — clients exchange UDP multicast packets directly on a local network.
3. **Black fiber mode** — clients exchange raw Ethernet frames directly on an interface, without IP addresses, DHCP, routers, or a server.

The project intentionally keeps state minimal. The server, when used, keeps only short-lived in-memory endpoint information needed to relay packets. It does not store messages.

> This project does not provide encryption. Anyone able to observe the transport can read messages.

---

## Build

Plain build:

```sh
make clean
make
```

Build with ncurses UI support:

```sh
make clean
make WITH_CURSES=1
```

The ncurses build should link against wide ncurses:

```make
-lncursesw
```

On Debian/Ubuntu:

```sh
sudo apt install build-essential libncursesw5-dev
```

---

## Binaries

Typical outputs:

```text
utxtrelay-server
utxtrelay-client
```

The same client supports plain terminal mode and optional ncurses mode.

Plain terminal mode is the default.

Ncurses mode is enabled with:

```sh
-C
```

or:

```sh
--curses
```

---

# 1. VPS relay mode

Relay mode is useful when participants are behind NAT or are not on the same LAN.

## Start server on VPS

```sh
./utxtrelay-server -l 0.0.0.0 -p 5555 -v
```

## Connect clients

```sh
./utxtrelay-client -s your.vps.example -p 5555 -n alice -r test
```

```sh
./utxtrelay-client -s your.vps.example -p 5555 -n bob -r test
```

## Curses UI with relay mode

```sh
./utxtrelay-client -s your.vps.example -p 5555 -n alice -r test -C
```

## Server firewall

On the VPS, allow inbound UDP on the relay port:

```sh
sudo ufw allow 5555/udp
```

Relay clients usually need only outbound UDP access to the VPS.

---

# 2. LAN multicast mode

LAN multicast mode is serverless. Each client joins an IPv4 multicast group and receives messages from other clients on the same LAN.

Default suggested multicast group:

```text
239.192.42.42
```

Default suggested UDP port:

```text
5555
```

## Run multicast clients

```sh
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n alice -r test
```

```sh
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n bob -r test
```

## Curses UI with multicast mode

```sh
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n alice -r test -C
```

## Multicast firewall note

In multicast mode, each client must allow inbound UDP on the multicast port because there is no relay server connection keeping state.

Open UDP 5555:

```sh
sudo ufw allow 5555/udp
```

Or restrict it to your LAN subnet, for example:

```sh
sudo ufw allow from 192.168.1.0/24 to any port 5555 proto udp
```

Check UFW status:

```sh
sudo ufw status verbose
```

## Multicast limitations

LAN multicast may be blocked or degraded by:

```text
- guest Wi-Fi client isolation
- some wireless access points
- VLAN boundaries
- local firewalls
- routed networks
- multicast filtering / IGMP snooping misconfiguration
```

Multicast is intended for same-LAN use.

---

# 3. Black fiber mode

Black fiber mode uses raw Ethernet frames directly on a network interface.

It does not use:

```text
- IP addresses
- UDP
- DHCP
- DNS
- routers
- the VPS relay server
```

It is intended for direct physical connectivity such as:

```text
- plain Ethernet cable between two hosts
- dedicated switch/VLAN
- media converters
- point-to-point Ethernet over dark/black fiber
```

This mode is Linux-specific and uses `AF_PACKET` raw packet sockets.

## Basic usage

Bring the interface up:

```sh
sudo ip link set eth0 up
```

Run client A:

```sh
sudo ./utxtrelay-client -B -I eth0 -n alice -r test
```

Run client B on the other endpoint:

```sh
sudo ./utxtrelay-client -B -I eth0 -n bob -r test
```

## Curses UI with black fiber mode

```sh
sudo ./utxtrelay-client -B -I eth0 -n alice -r test -C
```

## No IP address required

You may remove all IP configuration from the interface:

```sh
sudo ip addr flush dev eth0
sudo ip link set eth0 up
```

Then run:

```sh
sudo ./utxtrelay-client -B -I eth0 -n alice -r test
```

## Required privileges

Raw Ethernet sockets require root or Linux capabilities.

Run with sudo:

```sh
sudo ./utxtrelay-client -B -I eth0 -n alice -r test
```

Or grant the binary raw socket capability:

```sh
sudo setcap cap_net_raw=eip ./utxtrelay-client
```

Then run without sudo:

```sh
./utxtrelay-client -B -I eth0 -n alice -r test
```

Depending on your system and how you manage interfaces, you may still need privileges to bring the interface up:

```sh
sudo ip link set eth0 up
```

## How black fiber mode works

Black fiber mode sends the normal UTXT packet payload inside Ethernet frames.

Frame model:

```text
Ethernet destination: ff:ff:ff:ff:ff:ff
Ethernet source:      local interface MAC
EtherType:            0x88B5
Payload:              UTXT packet
```

The client maintains participants locally by observing:

```text
HELLO
HEARTBEAT
BYE
ROOM messages
DIRECT messages
```

No server is involved.

## Black fiber limitations

Black fiber mode works only across the same Layer-2 Ethernet segment.

It should work over:

```text
- direct copper Ethernet cable
- unmanaged switch
- dedicated VLAN
- Ethernet media converters
- point-to-point fiber Ethernet link
```

It will not cross:

```text
- IP routers
- the Internet
- normal routed networks
- tunnels that carry only IP
```

Some managed switches may filter unknown EtherTypes. If black fiber mode does not work across a switch, test first with a direct cable or check switch filtering/VLAN settings.

---

# Client commands

Inside the client:

```text
text              send room message
/msg NAME text    send direct message
/who              show visible participants
/quit             exit
```

In multicast and black fiber modes, `/who` is based on locally observed peers.

In relay mode, `/who` asks the server.

---

# Transport mode summary

## VPS relay

```sh
./utxtrelay-client -s vps.example.net -p 5555 -n alice -r test
```

Use when participants are not on the same LAN or are behind NAT.

## LAN multicast

```sh
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n alice -r test
```

Use for serverless local LAN chat using UDP multicast.

## Black fiber

```sh
sudo ./utxtrelay-client -B -I eth0 -n alice -r test
```

Use for direct Layer-2 Ethernet communication without IP infrastructure.

---

# Notes on privacy

This project currently has no encryption.

In all modes:

```text
- relay server operators may inspect relay traffic
- LAN users may inspect multicast traffic
- Layer-2 observers may inspect black fiber traffic
```

Direct messages are routing/UI-level direct messages, not cryptographic private messages.

---

# Notes on Unicode and ncurses

The curses UI should be built with wide ncurses:

```text
ncursesw
```

The client uses a wide-character input buffer in curses mode and converts to UTF-8 when sending.

Make sure your terminal locale is UTF-8, for example:

```sh
export LANG=en_US.UTF-8
```

or:

```sh
export LANG=fi_FI.UTF-8
```

This is needed for characters such as:

```text
ä ö å Ä Ö Å
```

---

# Suggested testing

## Relay mode test

On VPS:

```sh
./utxtrelay-server -p 5555 -v
```

On two clients:

```sh
./utxtrelay-client -s VPS_HOST -p 5555 -n alice -r test
./utxtrelay-client -s VPS_HOST -p 5555 -n bob -r test
```

## Multicast mode test

On two LAN clients:

```sh
sudo ufw allow 5555/udp
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n alice -r test
./utxtrelay-client -L -g 239.192.42.42 -p 5555 -n bob -r test
```

## Black fiber mode test

On both machines, connected by cable/fiber:

```sh
sudo ip addr flush dev eth0
sudo ip link set eth0 up
```

Machine A:

```sh
sudo ./utxtrelay-client -B -I eth0 -n alice -r test
```

Machine B:

```sh
sudo ./utxtrelay-client -B -I eth0 -n bob -r test
```

