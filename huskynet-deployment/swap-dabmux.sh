#!/bin/bash
#
# Swap the installed odr-dabmux binary between the live build and the test
# build (dynamic reconfiguration experiment).
#
# Usage:
#   sudo ./swap-dabmux.sh test     # odr-dabmux runs the test build
#   sudo ./swap-dabmux.sh live     # odr-dabmux runs the live build again
#   ./swap-dabmux.sh status        # show which build is installed
#
# How it works: /usr/local/bin/odr-dabmux becomes a symlink. On the first
# run, the live binary there is kept as /usr/local/bin/odr-dabmux.live; the
# symlink then points at either that or the test build. Nothing else is
# changed and nothing is restarted.
#
# Running muxes keep the binary they started with. Each one switches the
# next time it is restarted, and that applies to every mux on this host that
# runs /usr/local/bin/odr-dabmux, not only the test one.
#
# Build the test binary with its own prefix so `make install` does not
# overwrite the live one:
#   ./configure --prefix=/opt/odr-dabmux-dyn && make && sudo make install
#
# Override the paths if needed:
#   INSTALLED=... TEST_BIN=... sudo -E ./swap-dabmux.sh test

set -euo pipefail

INSTALLED="${INSTALLED:-/usr/local/bin/odr-dabmux}"
LIVE_BIN="${LIVE_BIN:-${INSTALLED}.live}"
TEST_BIN="${TEST_BIN:-/opt/odr-dabmux-dyn/bin/odr-dabmux}"

die() { echo "Error: $*" >&2; exit 1; }

usage() {
    sed -n '6,9p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
}

version() {
    "$1" --version 2>&1 | head -n1 || true
}

# Which build is installed: live, test, or unconverted (a plain file)
state() {
    if [ -L "$INSTALLED" ]; then
        case "$(readlink "$INSTALLED")" in
            "$LIVE_BIN") echo live ;;
            "$TEST_BIN") echo test ;;
            *)           echo "other: $(readlink "$INSTALLED")" ;;
        esac
    elif [ -f "$INSTALLED" ]; then
        echo "live (not yet converted to a symlink)"
    else
        echo missing
    fi
}

running() {
    local pids
    pids=$(pgrep -x odr-dabmux || true)
    if [ -z "$pids" ]; then
        echo "No odr-dabmux running."
        return
    fi
    echo "Running odr-dabmux processes (they keep their binary until restarted):"
    for pid in $pids; do
        printf '  %s  %s  (binary: %s)\n' "$pid" \
            "$(tr '\0' ' ' < /proc/$pid/cmdline 2>/dev/null)" \
            "$(readlink /proc/$pid/exe 2>/dev/null || echo '?')"
    done
}

# Point $INSTALLED at $1, atomically: running processes and anything
# starting at the same moment always find a complete binary.
point_at() {
    local tmp="${INSTALLED}.swap-tmp"
    ln -sfn "$1" "$tmp"
    mv -Tf "$tmp" "$INSTALLED"
}

[ $# -eq 1 ] || usage
ACTION="$1"

case "$ACTION" in
    status)
        echo "$INSTALLED: $(state)"
        [ -e "$INSTALLED" ] && echo "  $(version "$INSTALLED")"
        [ -x "$LIVE_BIN" ] && echo "live: $LIVE_BIN  $(version "$LIVE_BIN")"
        [ -x "$TEST_BIN" ] && echo "test: $TEST_BIN  $(version "$TEST_BIN")"
        running
        exit 0
        ;;
    test) TARGET="$TEST_BIN" ;;
    live) TARGET="$LIVE_BIN" ;;
    *) usage ;;
esac

[ "$(id -u)" -eq 0 ] || die "run with sudo (it changes $INSTALLED)"

# First run: keep the live binary, then make $INSTALLED a symlink
if [ ! -L "$INSTALLED" ]; then
    [ -f "$INSTALLED" ] || die "$INSTALLED not found"
    [ ! -e "$LIVE_BIN" ] || die "$LIVE_BIN already exists but $INSTALLED is not a symlink; check by hand"
    cp -p "$INSTALLED" "$LIVE_BIN"
    point_at "$LIVE_BIN"
    echo "Kept the live binary as $LIVE_BIN; $INSTALLED is now a symlink to it."
else
    case "$(readlink "$INSTALLED")" in
        "$LIVE_BIN"|"$TEST_BIN") ;;
        *) die "$INSTALLED points at $(readlink "$INSTALLED"), not set up by this script; check by hand" ;;
    esac
fi

[ -x "$TARGET" ] || die "$TARGET does not exist or is not executable"
"$TARGET" --version > /dev/null 2>&1 || die "$TARGET does not run (missing libraries?); not swapping"

if [ "$(readlink "$INSTALLED")" = "$TARGET" ]; then
    echo "Already on the $ACTION build: $(version "$TARGET")"
else
    point_at "$TARGET"
    echo "$INSTALLED -> $TARGET"
    echo "Now: $(version "$INSTALLED")"
fi

running
echo "Restart the mux(es) you want on this build; the others switch at their next restart."
