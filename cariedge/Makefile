# cariedge - the edge: token check, cache, HTTPS
# Copyright (c) 2026 CariTech Solutions
#
#   make            optimised build        -> ./cariedge
#   make debug      AddressSanitizer build -> ./cariedge-asan
#   make test       build both and run the tests
#
# Needs OpenSSL (apt install libssl-dev). Shares the small HTTP server, JSON
# reader and logging of caricoder3 (../caricoder3/src).

CC      ?= gcc
PREFIX  ?= /usr/local
CFLAGS  ?= -O2 -g
WARN     = -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CPPFLAGS += -D_GNU_SOURCE -I../caricoder3/src
LDLIBS   = -lssl -lcrypto -lpthread -lm

C3  = ../caricoder3/src
SRC = src/main.c src/serve.c src/cache.c src/fetch.c src/token.c src/report.c \
      $(C3)/log.c $(C3)/clock.c $(C3)/http.c $(C3)/json.c
HDR = src/edge.h src/page.inc

all: cariedge

cariedge: $(SRC) $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -o $@ $(SRC) $(LDLIBS)

debug: cariedge-asan
cariedge-asan: $(SRC) $(HDR)
	$(CC) $(CPPFLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer $(WARN) -o $@ $(SRC) $(LDLIBS)

test: cariedge cariedge-asan
	python3 tests/run_tests.py

install: cariedge
	install -D -m 0755 cariedge $(DESTDIR)$(PREFIX)/bin/cariedge

clean:
	rm -f cariedge cariedge-asan

.PHONY: all debug test install clean
