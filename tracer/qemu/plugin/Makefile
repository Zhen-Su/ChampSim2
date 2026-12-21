# Makefile for QEMU TCG tracing plugin and trace inspector
#
# Dependencies:
#   - QEMU install or source tree (for qemu-plugin.h header)
#   - libzstd-dev (for zstd headers and trace_inspector linking)
#   - glib-2.0 (for plugin build)
#
# Usage:
#   make                                     # build both plugin and inspector
#   make QEMU_PREFIX=/usr/local              # QEMU install prefix (default: /usr)
#   make QEMU_PREFIX=~/qemu-9.2.4            # or a QEMU source directory
#   make plugin                              # build only the TCG plugin
#   make inspector                           # build only the trace inspector
#   make clean

CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Wno-unused-parameter

# Where to find qemu-plugin.h. Works with both:
#   - QEMU install prefix (header at $QEMU_PREFIX/include/qemu-plugin.h)
#   - QEMU source tree    (header at $QEMU_PREFIX/include/qemu/qemu-plugin.h)
QEMU_PREFIX ?= /usr

# Targets
PLUGIN    = champsim_tracer.so
INSPECTOR = trace_inspector

# pkg-config flags
GLIB_CFLAGS  := $(shell pkg-config --cflags glib-2.0 2>/dev/null)
GLIB_LDFLAGS := $(shell pkg-config --libs glib-2.0 2>/dev/null)
ZSTD_CFLAGS  := $(shell pkg-config --cflags libzstd 2>/dev/null)
ZSTD_LDFLAGS := $(shell pkg-config --libs libzstd 2>/dev/null || echo "-lzstd")

# Auto-detect qemu-plugin.h location
QEMU_PLUGIN_HEADER := $(firstword $(wildcard $(QEMU_PREFIX)/include/qemu-plugin.h \
	$(QEMU_PREFIX)/include/qemu/qemu-plugin.h $(QEMU_PREFIX)/include/plugins/qemu-plugin.h))

# ─────────────────────────────────────────────

GIT_COMMIT := $(shell git rev-parse --short=12 HEAD 2>/dev/null || echo unknown)
GIT_DIRTY  := $(shell git diff --quiet HEAD -- . 2>/dev/null || echo -dirty)

.PHONY: all plugin inspector clean check-deps test-asid test-roi

all: plugin inspector

plugin: $(PLUGIN)

inspector: $(INSPECTOR)

test-asid: plugin
	$(MAKE) -C ../converter
	python3 tests/test_asid.py

test-roi: plugin
	$(MAKE) -C ../converter
	python3 tests/test_roi.py

$(PLUGIN): champsim_tracer.c $(QEMU_PLUGIN_HEADER) | check-deps
	@if [ -z "$(QEMU_PLUGIN_HEADER)" ]; then \
		echo "ERROR: Cannot find qemu-plugin.h under $(QEMU_PREFIX)"; \
		echo "Searched:"; \
		echo "  $(QEMU_PREFIX)/include/qemu-plugin.h"; \
		echo "  $(QEMU_PREFIX)/include/qemu/qemu-plugin.h"; \
		echo "  $(QEMU_PREFIX)/include/plugins/qemu-plugin.h"; \
		echo ""; \
		echo "Set QEMU_PREFIX to your QEMU install or source tree:"; \
		echo "  make QEMU_PREFIX=~/qemu-custom"; \
		exit 1; \
	fi
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared -fPIC \
		-I$(dir $(QEMU_PLUGIN_HEADER)) \
		$(GLIB_CFLAGS) $(ZSTD_CFLAGS) \
		-DCSTF_COMMIT_STR='"CSTF_COMMIT=$(GIT_COMMIT)$(GIT_DIRTY)"' \
		$(LDFLAGS) -o $@ $< \
		$(GLIB_LDFLAGS) $(ZSTD_LDFLAGS)
	@echo "Built: $@"

$(INSPECTOR): trace_inspector.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ZSTD_CFLAGS) $(LDFLAGS) -o $@ $< $(ZSTD_LDFLAGS)
	@echo "Built: $@"

check-deps:
	@pkg-config --exists glib-2.0 2>/dev/null || \
		(echo "ERROR: glib-2.0 not found. Install: sudo apt install libglib2.0-dev" && exit 1)
	@pkg-config --exists libzstd 2>/dev/null || \
		(echo "ERROR: libzstd not found. Install: sudo apt install libzstd-dev" && exit 1)

clean:
	rm -f $(PLUGIN) $(INSPECTOR)
