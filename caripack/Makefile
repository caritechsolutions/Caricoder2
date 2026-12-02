# caripack - CMAF packager and timeshift recorder
# Copyright (c) 2026 CariTech Solutions
#
#   make            optimised build        -> ./caripack
#   make debug      AddressSanitizer build -> ./caripack-asan
#   make test       build both and run the tests
#   make install    copy the binary to $(PREFIX)/bin
#
# Needs OpenSSL (apt install libssl-dev). Shares the transport-stream,
# UDP, HTTP and logging code of caricoder3 (../caricoder3/src).

CC      ?= gcc
PREFIX  ?= /usr/local
CFLAGS  ?= -O2 -g
WARN     = -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CPPFLAGS += -D_GNU_SOURCE -I../caricoder3/src
LDLIBS   = -lcrypto -lpthread -lm

C3  = ../caricoder3/src
SRC = src/main.c src/chan.c src/web.c src/fmp4.c src/codec.c src/announce.c \
      $(C3)/psi.c $(C3)/crc32.c $(C3)/udp.c $(C3)/log.c $(C3)/clock.c $(C3)/http.c
HDR = src/pack.h src/page.inc

all: caripack

caripack: $(SRC) $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -o $@ $(SRC) $(LDLIBS)

debug: caripack-asan
caripack-asan: $(SRC) $(HDR)
	$(CC) $(CPPFLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer $(WARN) -o $@ $(SRC) $(LDLIBS)

test: caripack caripack-asan
	python3 tests/run_tests.py

install: caripack
	install -D -m 0755 caripack $(DESTDIR)$(PREFIX)/bin/caripack

clean:
	rm -f caripack caripack-asan

.PHONY: all debug test install clean
