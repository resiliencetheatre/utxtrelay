CC ?= cc
CFLAGS ?= -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -O1 -Wall -Wextra -pedantic -std=c99
LDFLAGS ?=
PREFIX ?= /usr/local

SRC_DIR := src
BUILD_DIR := build

COMMON := $(SRC_DIR)/protocol.c
SERVER_SRC := $(SRC_DIR)/server.c $(COMMON)
CLIENT_SRC := $(SRC_DIR)/client.c $(COMMON)

SERVER_BIN := utxtrelay-server
CLIENT_BIN := utxtrelay-client

.PHONY: all clean install uninstall

all: $(SERVER_BIN) $(CLIENT_BIN)

$(SERVER_BIN): $(SERVER_SRC) $(SRC_DIR)/protocol.h
	$(CC) $(CFLAGS) -o $@ $(SERVER_SRC) $(LDFLAGS)

$(CLIENT_BIN): $(CLIENT_SRC) $(SRC_DIR)/protocol.h
	$(CC) $(CFLAGS) -o $@ $(CLIENT_SRC) $(LDFLAGS)

install: all
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 0755 $(SERVER_BIN) $(DESTDIR)$(PREFIX)/bin/$(SERVER_BIN)
	install -m 0755 $(CLIENT_BIN) $(DESTDIR)$(PREFIX)/bin/$(CLIENT_BIN)

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(SERVER_BIN)
	rm -f $(DESTDIR)$(PREFIX)/bin/$(CLIENT_BIN)

clean:
	rm -f $(SERVER_BIN) $(CLIENT_BIN)
