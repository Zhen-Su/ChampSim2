#!/bin/bash
#
# Build the ChampSim raw tracer plugin for QEMU 9.2 TCG
# Requires: libzstd-dev, libglib2.0-dev, pkg-config, make
#
# Usage:
#   ./build_plugin.sh [path-to-qemu-source-or-install-prefix]
#
set -eu
PLUGIN_DIR="$(cd -- "$(dirname -- "$0")" && pwd)"
QEMU_SRC="$(realpath -- "${1:-${QEMU_PREFIX:-/usr}}")"

# Keep library flags and the embedded commit identical to the Makefile build.
make -C "$PLUGIN_DIR" -B plugin QEMU_PREFIX="$QEMU_SRC"
echo "Built successfully: $PLUGIN_DIR/champsim_tracer.so"
echo "Usage: -plugin $PLUGIN_DIR/champsim_tracer.so,outdir=traces,vcpus=0,limit=200000000"
