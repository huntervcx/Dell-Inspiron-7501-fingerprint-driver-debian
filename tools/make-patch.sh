#!/usr/bin/env bash
# src/ holds the final version of every libfprint file this project adds or
# changes, at the same path as in libfprint. The patch in patches/ is
# generated from it, so edit src/, then run this script.
#
#   tools/make-patch.sh          regenerate patches/0001-goodixtls53xd-538d.patch
#   tools/make-patch.sh --check  verify that the patch matches src/ (exit 1 if not)
set -euo pipefail
cd "$(dirname "$0")/.."
REPO=$PWD
UPSTREAM=https://github.com/goodix-fp-linux-dev/libfprint
UPSTREAM_BRANCH=0x00002a/libfprint-sigfm
BASE=7ebe0c809b4d1df3400e84299a4ec4acdea84590
PATCH=patches/0001-goodixtls53xd-538d.patch
WORK=${WORK:-$REPO/build/patch-work}

if [ ! -d "$WORK/.git" ]; then
    mkdir -p "$(dirname "$WORK")"
    git clone -q --branch "$UPSTREAM_BRANCH" "$UPSTREAM" "$WORK"
fi
git -C "$WORK" checkout -q --detach "$BASE"
git -C "$WORK" reset -q --hard
git -C "$WORK" clean -qfdx

# Tree expected from src/: upstream base with src/ copied over.
cp -a src/. "$WORK"/
git -C "$WORK" add -A
expected=$(git -C "$WORK" write-tree)
git -C "$WORK" reset -q --hard
git -C "$WORK" clean -qfd

if [ "${1:-}" = "--check" ]; then
    git -C "$WORK" apply --index "$REPO/$PATCH"
    actual=$(git -C "$WORK" write-tree)
    git -C "$WORK" reset -q --hard
    if [ "$expected" = "$actual" ]; then echo "patch matches src/"; exit 0; fi
    echo "patch does NOT match src/: run tools/make-patch.sh" >&2
    exit 1
fi

name=$(git config user.name || echo "goodix-538d contributors")
email=$(git config user.email || echo "noreply@localhost")
date=$(git log -1 --format=%aI -- src 2>/dev/null || true)
date=${date:-$(date -Iseconds)}
commit=$(GIT_AUTHOR_NAME="$name" GIT_AUTHOR_EMAIL="$email" \
         GIT_COMMITTER_NAME="$name" GIT_COMMITTER_EMAIL="$email" \
         GIT_AUTHOR_DATE="$date" GIT_COMMITTER_DATE="$date" \
         git -C "$WORK" commit-tree "$expected" -p "$BASE" -m "goodixtls53xd: driver for Goodix 27c6:538d (Dell Inspiron 7501)

Adds the goodixtls helper and the goodixtls53xd image driver, and replaces
the sigfm matcher with a correlation + elastic verification matcher suited
to the 64x80 sensor, with conservative template learning.

Based on the goodixtls work of goodix-fp-linux-dev.")
git -C "$WORK" format-patch -1 "$commit" --stdout > "$PATCH"
echo "wrote $PATCH ($(wc -l < "$PATCH") lines)"
