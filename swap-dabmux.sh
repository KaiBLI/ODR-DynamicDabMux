#!/bin/bash
# Swap the odr-dabmux that ODCC runs between the installed build and this
# branch (dynamic-reconfig-experiment). Run it from this repository's checkout
# on the mux host.
#
#   sudo ./swap-dabmux.sh experimental   build and install this branch if it is not
#                                        installed yet, then run it as odr-dabmux
#   sudo ./swap-dabmux.sh stock          back to the installed (packaged) odr-dabmux
#   sudo ./swap-dabmux.sh install        rebuild and reinstall this branch (after a
#                                        git pull); does not swap
#   ./swap-dabmux.sh status              which build is in place
#
# Options:
#   --restart    after swapping, restart the odr-dabmux* supervisor programs
#                (a short outage on every ensemble). Without it, nothing is
#                restarted: each mux runs the new build from its next restart.
#
# How it works: ODCC starts every ensemble as /usr/bin/odr-dabmux. A dpkg
# diversion moves the installed binary to /usr/bin/odr-dabmux.distrib (apt
# upgrades keep going there) and /usr/bin/odr-dabmux becomes a symlink to this
# branch, installed in /opt/odr-dabmux-dyn. ODCC, its configs and its supervisor
# programs are not changed. This is the same diversion as ODCC's own
# swap-dabmux.sh, so either script can undo the other.
set -Eeuo pipefail

BIN="${BIN:-/usr/bin/odr-dabmux}"
DISTRIB="${DISTRIB:-${BIN}.distrib}"
PREFIX="${PREFIX:-/opt/odr-dabmux-dyn}"
EXPERIMENTAL="$PREFIX/bin/odr-dabmux"
COMMIT_FILE="$PREFIX/COMMIT"
BRANCH=dynamic-reconfig-experiment
RUN_AS=odr        # the user ODCC runs the muxes as
BUILD_DEPS="build-essential automake autoconf libtool pkg-config libzmq3-dev libboost-dev libcurl4-openssl-dev"

REPO="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"

die()  { echo "Error: $*" >&2; exit 1; }
note() { echo "==> $*"; }

usage() { sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-2}"; }

need_root() { [ "$(id -u)" -eq 0 ] || die "run with sudo"; }

version_of() { "$1" --version 2>&1 | head -n1 || true; }

# The user who owns the checkout builds it, so no root-owned files are left in it
as_builder() {
    if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
        sudo -u "$SUDO_USER" -- "$@"
    else
        "$@"
    fi
}

repo_head() { git -C "$REPO" rev-parse --short HEAD 2>/dev/null || echo unknown; }

installed_commit() { cat "$COMMIT_FILE" 2>/dev/null || echo unknown; }

# 0: not diverted; 1: diverted to $DISTRIB by us or ODCC's script
diverted() {
    local true_name
    true_name=$(dpkg-divert --truename "$BIN")
    if [ "$true_name" = "$BIN" ]; then return 1; fi
    [ "$true_name" = "$DISTRIB" ] || die "$BIN is diverted to $true_name, not $DISTRIB; check by hand"
    return 0
}

running_muxes() {
    local pids pid
    pids=$(pgrep -x odr-dabmux || true)
    if [ -z "$pids" ]; then echo "No odr-dabmux running."; return; fi
    echo "Running odr-dabmux (each keeps its binary until restarted):"
    for pid in $pids; do
        printf '  pid %s: %s\n' "$pid" "$(readlink "/proc/$pid/exe" 2>/dev/null || echo '?')"
    done
}

restart_muxes() {
    local progs
    progs=$(supervisorctl status 2>/dev/null | awk '$1 ~ /^odr-dabmux/ {print $1}' || true)
    if [ -z "$progs" ]; then
        echo "No odr-dabmux programs in supervisor; nothing restarted."
        return
    fi
    note "Restarting:" $progs
    # shellcheck disable=SC2086
    supervisorctl restart $progs
    sleep 3
    # shellcheck disable=SC2086
    supervisorctl status $progs || true
}

install_deps() {
    local missing=() p
    for p in $BUILD_DEPS; do
        dpkg -s "$p" > /dev/null 2>&1 || missing+=("$p")
    done
    if [ ${#missing[@]} -gt 0 ]; then
        note "Installing build dependencies: ${missing[*]}"
        apt-get update
        apt-get install -y "${missing[@]}"
    fi
}

build_and_install() {
    need_root
    git -C "$REPO" rev-parse --git-dir > /dev/null 2>&1 || die "$REPO is not a git checkout"
    [ -f "$REPO/bootstrap.sh" ] && [ -f "$REPO/src/DabMux.cpp" ] || die "$REPO does not look like ODR-DabMux"

    local branch
    branch=$(git -C "$REPO" rev-parse --abbrev-ref HEAD)
    [ "$branch" = "$BRANCH" ] || echo "Warning: the checkout is on '$branch', not '$BRANCH'."
    [ -z "$(git -C "$REPO" status --porcelain --untracked-files=no)" ] ||
        echo "Warning: the checkout has uncommitted changes; they are built too."

    install_deps

    note "Building $(repo_head) in $REPO"
    cd "$REPO"
    as_builder ./bootstrap.sh
    as_builder ./configure --prefix="$PREFIX"
    as_builder make -j"$(nproc)"

    note "Installing to $PREFIX"
    make install
    repo_head > "$COMMIT_FILE"
    note "Installed: $(version_of "$EXPERIMENTAL") ($(installed_commit))"
}

check_runnable() {
    local missing
    [ -x "$EXPERIMENTAL" ] || die "$EXPERIMENTAL is not executable"
    missing=$(ldd "$EXPERIMENTAL" 2>/dev/null | grep 'not found' || true)
    [ -z "$missing" ] || die "$EXPERIMENTAL is missing libraries:
$missing"
    if id "$RUN_AS" > /dev/null 2>&1; then
        sudo -u "$RUN_AS" test -x "$EXPERIMENTAL" ||
            die "user $RUN_AS cannot run $EXPERIMENTAL (check the permissions on $PREFIX)"
    fi
    "$EXPERIMENTAL" --version > /dev/null 2>&1 || die "$EXPERIMENTAL does not run"
}

# Replace $BIN with a symlink to $1 in one step
link_bin() {
    ln -sfn "$1" "$BIN.swap-tmp"
    mv -Tf "$BIN.swap-tmp" "$BIN"
}

do_status() {
    if diverted; then
        echo "In use:       experimental ($BIN -> $(readlink "$BIN"))"
        echo "Stock build:  $DISTRIB  $(version_of "$DISTRIB")"
    else
        echo "In use:       stock ($BIN)  $( [ -e "$BIN" ] && version_of "$BIN" || echo missing)"
    fi
    if [ -x "$EXPERIMENTAL" ]; then
        echo "Experimental: $EXPERIMENTAL  $(version_of "$EXPERIMENTAL")"
        echo "              installed from $(installed_commit); checkout is at $(repo_head)"
    else
        echo "Experimental: not installed ($EXPERIMENTAL)"
    fi
    running_muxes
}

do_experimental() {
    need_root
    if [ ! -x "$EXPERIMENTAL" ]; then
        note "$EXPERIMENTAL is not installed; building this branch first."
        build_and_install
    elif [ "$(installed_commit)" != "$(repo_head)" ]; then
        echo "Note: installed build is $(installed_commit), the checkout is at $(repo_head)."
        echo "      Run 'sudo $0 install' to rebuild it."
    fi
    check_runnable

    if diverted; then
        [ ! -e "$BIN" ] || [ -L "$BIN" ] ||
            die "$BIN is a regular file although it is diverted; check by hand"
        if [ "$(readlink "$BIN" 2>/dev/null)" = "$EXPERIMENTAL" ]; then
            echo "Already on the experimental build."
            running_muxes
            return
        fi
    else
        [ -e "$BIN" ] || die "$BIN does not exist: install the packaged odr-dabmux first"
        dpkg-divert --local --rename --divert "$DISTRIB" --add "$BIN"
    fi
    link_bin "$EXPERIMENTAL"
    note "$BIN -> $EXPERIMENTAL ($(version_of "$BIN"))"
    after_swap
}

do_stock() {
    need_root
    if ! diverted; then
        echo "Already on the stock build."
        running_muxes
        return
    fi
    if [ -e "$BIN" ] || [ -L "$BIN" ]; then
        [ -L "$BIN" ] || die "$BIN is a regular file, not the swap symlink; check by hand"
        rm "$BIN"
    fi
    dpkg-divert --rename --remove "$BIN"
    note "$BIN is the stock build again ($(version_of "$BIN"))"
    after_swap
}

after_swap() {
    if [ "$RESTART" -eq 1 ]; then
        restart_muxes
    else
        running_muxes
        echo "Restart the muxes to use it (for example from ODCC, or with --restart)."
    fi
}

ACTION=""
RESTART=0
for arg in "$@"; do
    case "$arg" in
        experimental|stock|install|status) [ -z "$ACTION" ] || usage; ACTION="$arg" ;;
        --restart) RESTART=1 ;;
        -h|--help) usage 0 ;;
        *) usage ;;
    esac
done

case "$ACTION" in
    experimental) do_experimental ;;
    stock)        do_stock ;;
    install)      build_and_install ;;
    status)       do_status ;;
    *)            usage ;;
esac
