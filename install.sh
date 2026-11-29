#!/usr/bin/env bash
# Build and install libfprint with the goodixtls53xd driver (Goodix 27c6:538d).
#
#   ./install.sh            deps + build + install
#   ./install.sh deps       install build dependencies (Debian/Ubuntu)
#   ./install.sh build      fetch upstream, apply the patch, build (no root)
#   ./install.sh install    install the built library into /usr/local
#   ./install.sh uninstall  remove it again (distro libfprint is used again)
#   ./install.sh status     show what is installed and whether fprintd uses it
#
# The sensor must carry the firmware/PSK expected by this driver first: see
# docs/FIRMWARE.md. PAM is NOT modified by this script: see docs/PAM.md.
set -euo pipefail
cd "$(dirname "$0")"
REPO=$PWD
TREE=${TREE:-$REPO/build/libfprint}
UPSTREAM=https://github.com/goodix-fp-linux-dev/libfprint
UPSTREAM_BRANCH=0x00002a/libfprint-sigfm
BASE=7ebe0c809b4d1df3400e84299a4ec4acdea84590
PREFIX=${PREFIX:-/usr/local}
MODE=${1:-all}

step() { printf '\n== %s\n' "$1"; }

deps() {
    step "Build dependencies"
    if ! command -v apt-get >/dev/null; then
        cat <<'EOF'
Not a Debian/Ubuntu system: install the equivalents of
  meson ninja gcc g++ git glib2 libgusb libgudev udev(udev.pc) pixman nss cairo openssl
  opencv (core, imgproc) gobject-introspection fprintd pam_fprintd
EOF
        return
    fi
    # udev.pc (needed by meson): systemd-dev, or udev on older releases.
    local udevpc=udev
    if apt-cache show systemd-dev >/dev/null 2>&1; then udevpc=systemd-dev; fi
    sudo apt-get install -y --no-install-recommends "$udevpc" build-essential meson ninja-build git \
        pkg-config libglib2.0-dev libgusb-dev libgudev-1.0-dev libpixman-1-dev libnss3-dev \
        libcairo2-dev libssl-dev libopencv-dev fprintd libpam-fprintd
}

build() {
    step "Sources"
    local want have
    want=$(cat "$REPO"/patches/*.patch | sha256sum | cut -c1-64)
    if [ ! -d "$TREE/.git" ]; then
        mkdir -p "$(dirname "$TREE")"
        git clone --branch "$UPSTREAM_BRANCH" "$UPSTREAM" "$TREE"
    fi
    have=$(cat "$TREE/.goodix-538d-patch" 2>/dev/null || true)
    if [ "$have" != "$want" ]; then
        # New tree, or the patch changed since the last build (git pull):
        # start again from the upstream commit. Build directories are kept;
        # ninja rebuilds what changed.
        git -C "$TREE" am --abort >/dev/null 2>&1 || true
        git -C "$TREE" checkout -q -B goodix-538d "$BASE"
        git -C "$TREE" -c user.name=installer -c user.email=installer@localhost \
            am -q "$REPO"/patches/*.patch
        echo "$want" > "$TREE/.goodix-538d-patch"
        echo "upstream $BASE + $(ls "$REPO"/patches/*.patch | wc -l) patch(es)"
    else
        echo "tree up to date: $(git -C "$TREE" log --oneline -1)"
    fi
    step "Build"
    [ -d "$TREE/builddir" ] ||
        meson setup "$TREE/builddir" "$TREE" -Ddrivers=goodixtls53xd -Ddoc=false \
            -Dgtk-examples=false -Dintrospection=false -Dprefix="$PREFIX"
    ninja -C "$TREE/builddir"
}

install_lib() {
    [ -d "$TREE/builddir" ] || build
    step "Install into $PREFIX"
    sudo ninja -C "$TREE/builddir" install >/dev/null
    sudo ldconfig
    sudo systemctl restart fprintd 2>/dev/null || true
    echo "installed; fprintd restarted"
}

uninstall() {
    step "Uninstall"
    sudo ninja -C "$TREE/builddir" uninstall >/dev/null
    sudo ldconfig
    sudo systemctl restart fprintd 2>/dev/null || true
    echo "removed; fprintd now uses the distribution libfprint"
}

status() {
    step "Status"
    if lsusb -d 27c6:538d >/dev/null 2>&1; then echo "[ok] sensor 27c6:538d present"
    else echo "[--] sensor 27c6:538d not found"; fi
    local lib
    lib=$(ls "$PREFIX"/lib/*/libfprint-2.so.2 "$PREFIX"/lib/libfprint-2.so.2 2>/dev/null | head -1 || true)
    if [ -n "$lib" ]; then echo "[ok] library installed: $lib"
    else echo "[--] library not installed in $PREFIX"; fi
    local fprintd
    fprintd=$(ls /usr/libexec/fprintd /usr/lib/fprintd/fprintd 2>/dev/null | head -1 || true)
    if [ -n "$fprintd" ] && ldd "$fprintd" | grep -q "$PREFIX/lib"; then
        echo "[ok] fprintd uses it"
    else
        echo "[--] fprintd does not use $PREFIX (run: sudo ldconfig)"
    fi
}

case "$MODE" in
    all) deps; build; install_lib; status ;;
    deps) deps ;;
    build) build ;;
    install) install_lib; status ;;
    uninstall) uninstall ;;
    status) status ;;
    *) echo "usage: $0 [all|deps|build|install|uninstall|status]"; exit 2 ;;
esac
