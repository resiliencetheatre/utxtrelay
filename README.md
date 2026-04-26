# utxtrelay

Small UDP text relay inspired by a push-to-talk UDP return-channel model.

The VPS server keeps only short-lived in-memory peer endpoint mappings. It does
not store message history or maintain accounts. Messages are not encrypted.

## Build

Plain client and server, no external dependencies beyond POSIX sockets:

```sh
make
```

Build the same client binary with ncurses UI support:

```sh
make clean
make WITH_CURSES=1
# or: make curses
```

The ncurses build links with `-lncurses`. On Debian/Ubuntu you may need:

```sh
sudo apt install libncurses-dev
```

## Server

```sh
./utxtrelay-server -l 0.0.0.0 -p 5555 -v
```

Options:

```text
-l addr       listen address, default 0.0.0.0
-p port       UDP port, default 5555
-t seconds    peer timeout, default 90
-m count      max peers, default 1024
-v            verbose, repeat for more detail
```

## Plain client

```sh
./utxtrelay-client -s vps.example.net -p 5555 -n alice -r test
```

Commands:

```text
text              send room message
/msg NAME text    send direct message
/who              list visible peers in room
/quit             exit
```

## Ncurses client

Build with ncurses support, then run the same binary with `-C` or `--curses`:

```sh
./utxtrelay-client -s vps.example.net -p 5555 -n alice -r test -C
```

Layout:

```text
chat history | participants
-------------+-------------
message entry at bottom
```

Keys and commands:

```text
Enter             send current input
/msg NAME text    direct message
/who              refresh participant list
/quit             exit
F5                refresh participant list
Esc               exit
Ctrl-U            clear input
Left/Right        move cursor
Home/End          move cursor
Backspace/Delete  edit input
```

The ncurses UI automatically sends `/who` every 30 seconds to refresh the
participants column.

## Notes

- UDP delivery is best-effort: no ordering or delivery guarantee.
- Clients send heartbeat packets to keep NAT mappings alive.
- Keep messages small. The protocol caps body size at 900 bytes and packet size
  at 1200 bytes.
- The server can technically inspect plaintext packets because encryption is not
  implemented in this version.
