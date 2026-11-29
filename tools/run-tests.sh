#!/usr/bin/env bash
# Build libfprint (upstream + patch, as install.sh does) and run the
# goodixtls53xd test suite. Nothing is installed, no root, no sensor access.
#
#   tools/run-tests.sh          plain build
#   tools/run-tests.sh asan     AddressSanitizer + UndefinedBehaviorSanitizer
#   tools/run-tests.sh all      both
#
# TREE (default build/libfprint) is the libfprint checkout, shared with
# `./install.sh build`.
set -euo pipefail
cd "$(dirname "$0")/.."
export TREE=${TREE:-$PWD/build/libfprint}

run() {
    local name=$1; shift
    local dir=$TREE/builddir-$name
    ./install.sh build   # (re)applies the patch if it changed; keep its output,
                         # meson reports its errors on stdout
    if [ ! -d "$dir" ]; then
        meson setup "$dir" "$TREE" -Ddrivers=goodixtls53xd -Ddoc=false \
            -Dgtk-examples=false -Dintrospection=false "$@"
    fi
    ninja -C "$dir"
    meson test -C "$dir" --print-errorlogs
}

case "${1:-plain}" in
    plain) run plain ;;
    asan)  ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
               run asan -Db_sanitize=address,undefined -Db_lundef=false ;;
    all)   "$0" plain; "$0" asan ;;
    *)     echo "usage: $0 [plain|asan|all]" >&2; exit 2 ;;
esac
