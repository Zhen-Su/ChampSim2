#!/bin/bash
# configure_tracer.sh — run on the HOST. Turns a guest_config.txt (from
# probe_guest.sh) into a ready-to-run run_trace.sh plus a
# trace_metadata.txt provenance sidecar.
#
# Usage:
#   ./configure_tracer.sh <guest_config.txt> [outdir]
# Options via env:
#   QEMU=<path>       qemu-system-aarch64 binary   (default: from PATH)
#   PLUGIN=<path>     champsim_tracer.so           (default: ../../plugin/champsim_tracer.so)
#   VCPUS=<range>     vCPUs to trace               (default: 0)
#   LIMIT=<N>         insns per vCPU               (default: 1000000000)
#   ROTATE=<N>        raw chunk size in insns/vCPU (default: 100000000; 0=off)
#   CAPTURE_ASID=on   record EL0/EL1 ASID changes per chunk (default: off)
#   ROI=markers       use guest markers instead of a host trigger, or START:STOP hex PCs
#   EL=0|1|all        use PSTATE, optionally retaining only one exception level
#   ASID_FILTER=roi   select the ASID at ROI entry, or specify a decimal ID
set -eu
set -o noclobber
umask 077

GUEST_CFG="${1:?usage: configure_tracer.sh <guest_config.txt> [outdir]}"
OUTDIR="${2:-$PWD/traces_out}"
KIT_DIR="$(cd "$(dirname "$0")" && pwd)"
PLUGIN="${PLUGIN:-$KIT_DIR/../../plugin/champsim_tracer.so}"
QEMU="${QEMU:-$(command -v qemu-system-aarch64 || true)}"
VCPUS="${VCPUS:-0}"
LIMIT="${LIMIT:-1000000000}"
ROTATE="${ROTATE:-100000000}"
CAPTURE_ASID="${CAPTURE_ASID:-off}"
ROI="${ROI:-}"
EL="${EL:-}"
ASID_FILTER="${ASID_FILTER:-}"

die() { echo "ERROR: $*" >&2; exit 1; }
warn() { echo "WARNING: $*" >&2; }

[ -f "$GUEST_CFG" ] && [ -r "$GUEST_CFG" ] || die "cannot read $GUEST_CFG"
grep -Eq '^ARCH=(aarch64|arm64)[[:space:]]*$' -- "$GUEST_CFG" ||
    die "expected an AArch64 guest config from probe_guest.sh"
[[ $VCPUS =~ ^([0-9]|1[0-5])(-([0-9]|1[0-5]))?$ ]] &&
    (( ${VCPUS%%-*} <= ${VCPUS##*-} )) || die "VCPUS must be a vCPU or a range within 0-15"
[[ $LIMIT =~ ^[0-9]+$ && $ROTATE =~ ^[0-9]+$ ]] || die "LIMIT and ROTATE must be non-negative integers"

SCOPE_OPT=""
[[ $CAPTURE_ASID == on || $CAPTURE_ASID == off ]] || die "CAPTURE_ASID must be on or off"
if [[ -n $ROI ]]; then
    if [[ $ROI != markers ]]; then
        [[ $ROI =~ ^(0[xX])?([[:xdigit:]]{0,15}[048cC]):(0[xX])?([[:xdigit:]]{0,15}[048cC])$ ]] ||
            die "ROI must be markers or two aligned hex PCs START:STOP"
        (( 16#${BASH_REMATCH[2]} != 16#${BASH_REMATCH[4]} )) || die "ROI PCs must differ"
    fi
    SCOPE_OPT+=",roi=$ROI"
fi
if [[ -n $EL ]]; then
    [[ $EL == 0 || $EL == 1 || $EL == all ]] || die "EL must be 0, 1 or all"
    SCOPE_OPT+=",el=$EL"
fi
if [[ -n $ASID_FILTER ]]; then
    if [[ $ASID_FILTER == roi ]]; then
        [[ -n $ROI ]] || die "ASID_FILTER=roi requires ROI"
    elif ! [[ $ASID_FILTER =~ ^[0-9]{1,5}$ ]] || (( 10#$ASID_FILTER > 65535 )); then
        die "ASID_FILTER must be roi or a decimal ASID (0-65535)"
    fi
    SCOPE_OPT+=",asid_filter=$ASID_FILTER"
    CAPTURE_ASID=on
fi

if [[ $CAPTURE_ASID == on ]]; then
    SCOPE_OPT+=",capture_asid=on"
fi

# --- QEMU checks ---
[ -n "$QEMU" ] && [ -x "$QEMU" ] || die "qemu-system-aarch64 not found.
Set QEMU=/path/to/qemu-system-aarch64 (must be built with --enable-plugins)."
QEMU=$(realpath -- "$QEMU")
QV_RAW="$("$QEMU" --version 2>&1 | head -1)"
NOT_QEMU_MSG="could not confirm '$QEMU' is really qemu-system-aarch64
(its --version output was: '$QV_RAW'). Set QEMU=/path/to/qemu-system-aarch64."
# Reject anything whose --version output doesn't even claim to be QEMU.
# This also defeats the GNU-coreutils false-positive: '/bin/false --version'
# prints "false (GNU coreutils) 9.4", which contains a syntactically valid
# X.Y pair that would otherwise sail through the numeric check below.
case "$QV_RAW" in
    *QEMU*) : ;;
    *) die "$NOT_QEMU_MSG" ;;
esac
QV=$(echo "$QV_RAW" | grep -oE '[0-9]+\.[0-9]+' | head -1)
# Reject empty/unparseable version strings before doing arithmetic on them —
# `[ "$QMAJ" -lt 9 ]` with an empty or non-numeric operand is a bash "integer
# expression expected" ERROR (not a false condition), which used to let an
# unvalidated QEMU slip through silently.
case "$QV" in
    ''|*[!0-9.]*) die "$NOT_QEMU_MSG" ;;
esac
QMAJ=${QV%%.*}; QMIN=${QV##*.}
case "$QMAJ" in ''|*[!0-9]*) die "$NOT_QEMU_MSG" ;; esac
case "$QMIN" in ''|*[!0-9]*) die "$NOT_QEMU_MSG" ;; esac
if [ "$QMAJ" -lt 9 ] || { [ "$QMAJ" -eq 9 ] && [ "$QMIN" -lt 2 ]; }; then
    die "QEMU $QV is too old: the plugin's value capture needs >= 9.2
(qemu_plugin_mem_get_value). Upgrade QEMU or rebuild from source."
fi

# --- Plugin checks ---
[ -r "$PLUGIN" ] || die "plugin not found at $PLUGIN.
Build it first: cd <repo>/tracer/qemu/plugin && ./build_plugin.sh <qemu-source-tree>"
PLUGIN=$(realpath -- "$PLUGIN")
PLUGIN_COMMIT=$(grep -aoE 'CSTF_COMMIT=[a-zA-Z0-9_-]+' -- "$PLUGIN" | head -1 | cut -d= -f2)
PLUGIN_COMMIT="${PLUGIN_COMMIT:-UNKNOWN=no-embedded-commit-string}"

# --- Running-guest CPU/machine discovery (best effort) ---
MAPS=$(pgrep -a -f qemu-system-aarch64 2>/dev/null | grep -v configure_tracer || true)
NGUEST=$(echo "$MAPS" | grep -c . || true)
CPU_MODEL_QEMU="UNKNOWN=no-running-guest"
MACHINE_QEMU="UNKNOWN=no-running-guest"
if [ "${NGUEST:-0}" -ge 1 ]; then
    LINE=$(echo "$MAPS" | head -1)
    [ "$NGUEST" -gt 1 ] && warn "multiple qemu-system-aarch64 processes; using the first"
    CPU_MODEL_QEMU=$(echo "$LINE" | grep -oE '\-cpu [^ ]+' | cut -d' ' -f2)
    MACHINE_QEMU=$(echo "$LINE" | grep -oE '\-machine [^ ]+' | cut -d' ' -f2)
    CPU_MODEL_QEMU="${CPU_MODEL_QEMU:-UNKNOWN=no--cpu-flag-visible}"
    MACHINE_QEMU="${MACHINE_QEMU:-UNKNOWN=no--machine-flag-visible}"
fi

mkdir -p -- "$OUTDIR"
OUTDIR=$(realpath -- "$OUTDIR")
TRIGGER="$OUTDIR/trace_start"
[[ "$PLUGIN$OUTDIR" != *,* ]] || die "QEMU -plugin paths cannot contain commas"
RUN="$OUTDIR/run_trace.sh"
META="$OUTDIR/trace_metadata.txt"
for path in "$RUN" "$META" "$TRIGGER" "$OUTDIR"/trace_vcpu*; do
    if [[ -e "$path" || -L "$path" ]]; then
        die "refusing to overwrite $path; choose a fresh output directory"
    fi
done

# --- Sidecar ---
{
    # `sed -e '$a\'` (append an empty line after the last line) forces a
    # trailing newline even if $GUEST_CFG lacks one — plain `cat` would let
    # the next `echo` below get concatenated onto the guest config's last
    # KEY=VALUE line instead of starting its own.
    sed -e '$a\' -- "$GUEST_CFG"
    echo "QEMU_BIN=$QEMU"
    echo "QEMU_VERSION=$QV_RAW"
    echo "HOST_ARCH=$(uname -m)"
    echo "CPU_MODEL_QEMU=$CPU_MODEL_QEMU"
    echo "MACHINE_QEMU=$MACHINE_QEMU"
    echo "TRACE_ARCH=aarch64"
    echo "CAPTURE_PA=on"
    echo "CAPTURE_ASID=$CAPTURE_ASID"
    echo "ROI=$ROI"
    echo "EL=$EL"
    echo "ASID_FILTER=$ASID_FILTER"
    echo "VALUES=on"
    echo "VALUE_CAP=16"
    echo "LIMIT=$LIMIT"
    echo "ROTATE=$ROTATE"
    echo "VCPUS=$VCPUS"
    if [[ -z $ROI ]]; then echo "TRIGGER=$TRIGGER"; else echo "TRIGGER="; fi
    echo "OUTDIR=$OUTDIR"
    echo "PLUGIN_SO=$PLUGIN"
    echo "PLUGIN_COMMIT=$PLUGIN_COMMIT"
    echo "GENERATED_AT=$(date -Iseconds)"
} > "$META"

# --- run_trace.sh ---
# Use shell-quoted assignments and a literal template: a host path may contain
# spaces or shell metacharacters. Guest metadata is never sourced as code.
{
    printf '#!/bin/bash\n# Generated by configure_tracer.sh %s\n' "$(date -Iseconds)"
    printf 'QEMU=%q\nPLUGIN=%q\nOUTDIR=%q\n' "$QEMU" "$PLUGIN" "$OUTDIR"
    printf 'VCPUS=%q\nLIMIT=%q\nROTATE=%q\n' "$VCPUS" "$LIMIT" "$ROTATE"
    printf 'SCOPE_OPT=%q\nROI=%q\n' "$SCOPE_OPT" "$ROI"
    cat <<'RUNEOF'
set -eu
umask 077

# SNAPSHOT="name"  -> restore a KVM-taken snapshot under TCG (two-phase).
#                     Test the KVM -> TCG transition before a long run.
# SNAPSHOT=""      -> cold boot under TCG (single-phase).
SNAPSHOT="${SNAPSHOT:-}"
SMP="${SMP:-4}"
MEM="${MEM:-4G}"
TRIGGER="$OUTDIR/trace_start"

# Pass your boot flags to run_trace.sh, or edit this array. Include a named
# CPU model (e.g. -cpu cortex-a76), -drive, pflash firmware, -nic, etc.
# Do not repeat -accel/-machine/-smp/-m below. TCG cannot use -cpu host.
BOOT_FLAGS=("$@")
if (( ${#BOOT_FLAGS[@]} == 0 )); then
    echo 'Provide guest boot flags, e.g. run_trace.sh -cpu cortex-a76 -kernel ...' >&2
    exit 1
fi
if ! [[ $SMP =~ ^[1-9][0-9]*$ ]] || (( ${VCPUS##*-} >= SMP )); then
    echo "VCPUS=$VCPUS does not fit SMP=$SMP" >&2
    exit 1
fi
for path in "$TRIGGER" "$OUTDIR"/trace_vcpu*; do
    if [[ -e "$path" || -L "$path" ]]; then
        echo "Refusing to overwrite $path; configure a fresh output directory" >&2
        exit 1
    fi
done

LOADVM=()
[ -n "$SNAPSHOT" ] && LOADVM=(-loadvm "$SNAPSHOT")
if [[ -z $ROI ]]; then
    printf 'After the guest workload warms up, on the host run: touch %q\n' "$TRIGGER"
    SCOPE_OPT+=",trigger=$TRIGGER"
else
    printf 'Waiting for guest ROI %s on vCPUs %s\n' "$ROI" "$VCPUS"
fi
exec "$QEMU" \
    -machine virt \
    -accel tcg,thread=multi \
    -smp "$SMP" -m "$MEM" \
    -display none -serial mon:stdio \
    -plugin "$PLUGIN,outdir=$OUTDIR,vcpus=$VCPUS,limit=$LIMIT,capture_pa=on,values=on,rotate=$ROTATE$SCOPE_OPT" \
    "${LOADVM[@]}" "${BOOT_FLAGS[@]}"
RUNEOF
} > "$RUN"
chmod +x "$RUN"

echo "OK: wrote $RUN"
echo "OK: wrote $META"
echo "Next: run the generated script with your guest's boot flags."
