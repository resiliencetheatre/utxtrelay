CC ?= cc
CFLAGS ?= -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -D_XOPEN_SOURCE_EXTENDED=1 -O1 -Wall -Wextra -pedantic -std=c99
LDFLAGS ?=
PREFIX ?= /usr/local
WITH_CURSES ?= 1

SRC_DIR := src
COMMON := $(SRC_DIR)/protocol.c
SERVER_SRC := $(SRC_DIR)/server.c $(COMMON)
CLIENT_SRC := $(SRC_DIR)/client.c $(SRC_DIR)/crypto.c $(COMMON)

SERVER_BIN := utxtrelay-server
CLIENT_BIN := utxtrelay-client

ifeq ($(WITH_CURSES),1)
CLIENT_CFLAGS := -DHAVE_NCURSES
CLIENT_LDLIBS := -lncursesw -lsodium
else
CLIENT_CFLAGS :=
CLIENT_LDLIBS := -lsodium
endif

.PHONY: all curses clean install uninstall

all: $(SERVER_BIN) $(CLIENT_BIN) utxtrelay-console-client

curses:
	$(MAKE) WITH_CURSES=1 all

$(SERVER_BIN): $(SERVER_SRC) $(SRC_DIR)/protocol.h
	$(CC) $(CFLAGS) -o $@ $(SERVER_SRC) $(LDFLAGS)

$(CLIENT_BIN): $(CLIENT_SRC) $(SRC_DIR)/protocol.h $(SRC_DIR)/crypto.h
	$(CC) $(CFLAGS) $(CLIENT_CFLAGS) -o $@ $(CLIENT_SRC) $(LDFLAGS) $(CLIENT_LDLIBS)

utxtrelay-console-client: $(SRC_DIR)/console_client.c $(COMMON) $(SRC_DIR)/crypto.c $(SRC_DIR)/protocol.h $(SRC_DIR)/crypto.h
	$(CC) $(CFLAGS) -o $@ $(SRC_DIR)/console_client.c $(COMMON) $(SRC_DIR)/crypto.c $(LDFLAGS) -lsodium

install: all
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 0755 $(SERVER_BIN) $(DESTDIR)$(PREFIX)/bin/$(SERVER_BIN)
	install -m 0755 $(CLIENT_BIN) $(DESTDIR)$(PREFIX)/bin/$(CLIENT_BIN)
	install -m 0755 utxtrelay-console-client $(DESTDIR)$(PREFIX)/bin/utxtrelay-console-client

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/utxtrelay-console-client
	rm -f $(DESTDIR)$(PREFIX)/bin/$(SERVER_BIN)
	rm -f $(DESTDIR)$(PREFIX)/bin/$(CLIENT_BIN)

clean:
	rm -f $(SERVER_BIN) $(CLIENT_BIN) utxtrelay-console-client tests/test_console_unit

.PHONY: test test-network

tests/test_console_unit: tests/socket_io.c tests/test_console_unit.c src/console_client.c $(COMMON) src/crypto.c src/protocol.h src/crypto.h
	$(CC) $(CFLAGS) -o $@ tests/test_console_unit.c tests/socket_io.c -Wl,--wrap=send $(COMMON) src/crypto.c $(LDFLAGS) -lsodium

test: tests/test_console_unit
	./tests/test_console_unit

test-network: all
	python3 tests/test_console.py
