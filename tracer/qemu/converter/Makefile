# QEMU AArch64 raw v3 -> ChampSim v2. Requires libcapstone and libzstd.
CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra
PKG_CONFIG ?= pkg-config

ZSTD_CFLAGS := $(shell $(PKG_CONFIG) --cflags libzstd 2>/dev/null)
ZSTD_LIBS := $(shell $(PKG_CONFIG) --libs libzstd 2>/dev/null || echo -lzstd)
CAPSTONE_CFLAGS := $(shell $(PKG_CONFIG) --cflags capstone 2>/dev/null)
CAPSTONE_LIBS := $(shell $(PKG_CONFIG) --libs capstone 2>/dev/null || echo -lcapstone)

DECODE_TEST := tests/decode_aarch64_test

.PHONY: all decode_test test clean
all: raw2champsim

raw2champsim: raw2champsim.o decode_aarch64.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(ZSTD_LIBS) $(CAPSTONE_LIBS) $(LDLIBS)

raw2champsim.o: raw2champsim.c decode.h aarch64_context.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ZSTD_CFLAGS) -c -o $@ $<

decode_aarch64.o: decode_aarch64.c decode.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(CAPSTONE_CFLAGS) -c -o $@ $<

decode_test: $(DECODE_TEST)

$(DECODE_TEST): tests/decode_aarch64_test.c decode_aarch64.o decode.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(CAPSTONE_CFLAGS) $(LDFLAGS) -o $@ $< decode_aarch64.o $(CAPSTONE_LIBS) $(LDLIBS)

test: decode_test
	./$(DECODE_TEST)

clean:
	rm -f raw2champsim raw2champsim.o decode_aarch64.o $(DECODE_TEST)
