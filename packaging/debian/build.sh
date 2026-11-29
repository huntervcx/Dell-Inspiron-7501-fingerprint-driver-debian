#!/usr/bin/env bash
# Build the libfprint-2-2 .deb (with the goodixtls53xd driver) for the
# distribution this script runs on. Output: ./dist/*.deb
#
#   packaging/debian/build.sh            version ...+goodix538d.1~<codename>
#   PKG_REV=1.2 packaging/debian/build.sh
#
# Needs: git, dpkg-dev, debhelper, fakeroot, build-essential and the build
# dependencies listed in packaging/debian/control (there is no source package,
# so `apt-get build-dep` cannot be used: see docs/PACKAGING.md for the list).
set -euo pipefail
cd "$(dirname "$0")/../.."
REPO=$PWD
UPSTREAM=https://github.com/goodix-fp-linux-dev/libfprint
UPSTREAM_BRANCH=0x00002a/libfprint-sigfm
BASE=7ebe0c809b4d1df3400e84299a4ec4acdea84590
UPSTREAM_VERSION=1.94.5   # version in the base commit's meson.build
WORK=${WORK:-$REPO/build/deb}
PKG_REV=${PKG_REV:-1}

. /etc/os-release
CODENAME=${VERSION_CODENAME:-unknown}
# Epoch 2: always above the distribution's 1:1.9x versions (Debian trixie
# already has 1:1.94.9, newer than the 1.94.5 this fork is based on), so apt
# neither prefers nor "upgrades back" to the distribution's library.
VERSION="2:${UPSTREAM_VERSION}+goodix538d.${PKG_REV}~${CODENAME}"

rm -rf "$WORK"
mkdir -p "$WORK"
git clone -q --branch "$UPSTREAM_BRANCH" "$UPSTREAM" "$WORK/libfprint"
cd "$WORK/libfprint"
git checkout -q --detach "$BASE"
git apply "$REPO"/patches/*.patch
rm -rf .git
cp -a "$REPO/packaging/debian" debian
rm -f debian/build.sh

export DEBFULLNAME="goodix-538d-linux contributors"
export DEBEMAIL="noreply@users.noreply.github.com"
dch_date=$(date -R)
cat > debian/changelog <<EOT
libfprint-2-2 (${VERSION}) ${CODENAME}; urgency=medium

  * libfprint ${UPSTREAM_VERSION} (goodix-fp-linux-dev fork, commit ${BASE:0:7})
    with the goodixtls53xd driver for the Goodix 27c6:538d sensor.

 -- ${DEBFULLNAME} <${DEBEMAIL}>  ${dch_date}
EOT

dpkg-buildpackage -b -us -uc
mkdir -p "$REPO/dist"
cp -v "$WORK"/*.deb "$REPO/dist/"
