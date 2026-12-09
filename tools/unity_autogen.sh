#!/bin/bash
# unity_autogen.sh: the generated build files (configure, Makefile.in, config.h.in, aclocal.m4, the libtool and
# automake helper scripts) of one branch of Unity-Technologies/mono, packed for a Mac that has no autotools.
#
#   tools/unity_autogen.sh <branch> [--legacy] [--commit SHA] [--cache DIR]
#
# Run on a Mac with autoconf, automake and libtool (Homebrew's: glibtoolize is found under that name). It writes
# tools/unity_autogen/<branch>.tgz and <branch>.commit; unity_aot.sh on the build Mac unpacks them into a clone of the
# same commit with the same patches on (tools/unity_patches, or tools/unity_patches_legacy with --legacy), so the
# build Mac (an Intel Mac for the legacy runtime) needs no autotools. Nothing here compiles Mono: it is seconds of
# shell and m4, safe on any Mac.
#
# The patches go on BEFORE the generators run, because a patch may change their input (legacy 00 renames
# AM_CONFIG_HEADER, which automake 1.13 and later refuse). Only files the generators wrote are packed: a patched source
# file comes from the patch on the build Mac, never from the archive.
set -euo pipefail
H=$(cd "$(dirname "$0")/.." && pwd)
REPO=${UNITY_MONO_REPO:-https://github.com/Unity-Technologies/mono.git}
[ $# -ge 1 ] || { sed -n '4p' "$0" | sed 's/^# *//'; exit 2; }
BRANCH=$1; shift; LEGACY=0 PIN= CACHE="${TMPDIR:-/private/var/tmp}/unity-autogen"
while [ $# -gt 0 ]; do
    case $1 in
        --legacy) LEGACY=1; shift ;;
        --commit) PIN=$2; shift 2 ;;
        --cache) CACHE=$2; shift 2 ;;
        *) echo "unity_autogen: unknown option $1" >&2; exit 2 ;;
    esac
done
say() { echo "unity_autogen: $*"; }
die() { echo "unity_autogen: $*" >&2; exit 1; }
LT=$(command -v glibtoolize || command -v libtoolize || true)
for t in autoconf automake aclocal autoheader; do command -v $t >/dev/null || die "$t is not installed (Homebrew: autoconf automake libtool)"; done
[ -n "$LT" ] || die "libtoolize (glibtoolize) is not installed (Homebrew: libtool)"
say "autoconf $(autoconf --version | head -1 | awk '{print $NF}'), automake $(automake --version | head -1 | awk '{print $NF}'), $(basename "$LT") $("$LT" --version | head -1 | awk '{print $NF}')"

PATCHES="$H/tools/unity_patches$( [ "$LEGACY" = 1 ] && echo _legacy || true )"
SRC="$CACHE/$BRANCH"
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=url.https://github.com/.insteadOf GIT_CONFIG_VALUE_0=git://github.com/
# a fresh clone every time: a clone that carried an earlier patch set or generator run would pack its leftovers
[ ! -e "$SRC" ] || die "$SRC exists: remove it first (a fresh clone is packed, never a used one)"
mkdir -p "$CACHE"
git clone --depth 1 --branch "$BRANCH" --recurse-submodules --shallow-submodules "$REPO" "$SRC"
if [ -n "$PIN" ] && [ "$(git -C "$SRC" rev-parse HEAD)" != "$PIN" ]; then
    git -C "$SRC" fetch --depth 1 origin "$PIN"; git -C "$SRC" checkout -q "$PIN"
    git -C "$SRC" submodule update --init --recursive --depth 1
fi
COMMIT=$(git -C "$SRC" rev-parse HEAD)
say "$BRANCH at $COMMIT"
for p in "$PATCHES"/*.patch; do
    [ -e "$p" ] || continue
    git -C "$SRC" apply --check "$p" || die "$(basename "$p") does not apply to $BRANCH at $COMMIT"
    git -C "$SRC" apply "$p"; say "applied $(basename "$p")"
done

# every file the generators write is newer than this mark (the clone and the patches are older)
sleep 1; touch "$CACHE/.mark-$BRANCH"; sleep 1
gen_dir() {   # the generator steps of one configure input, as Mono 2.6's autogen.sh ran them
    local d=$1 in; in=$(ls "$d"/configure.ac "$d"/configure.in 2>/dev/null | head -1)
    [ -n "$in" ] || die "no configure.ac or configure.in in $d"
    say "generating in ${d#$SRC/}"
    ( cd "$d"
      if grep -qE '^(AM|AC)_PROG_LIBTOOL' "$(basename "$in")"; then "$LT" --force --copy; fi
      aclocal -I . ${ACLOCAL_FLAGS:-}
      if grep -qE '^(AC_CONFIG_HEADERS?|AM_CONFIG_HEADER)\(' "$(basename "$in")"; then autoheader; fi
      automake --add-missing --copy --gnu
      autoconf ) > "$CACHE/gen-$BRANCH-$(basename "$d").log" 2>&1 \
        || { tail -20 "$CACHE/gen-$BRANCH-$(basename "$d").log" >&2; die "the generators failed in $d (log: $CACHE/gen-$BRANCH-$(basename "$d").log)"; }
}
if [ "$LEGACY" = 1 ]; then
    # Mono 2.6: the top level, its collector (libgc) and its embedded glib (eglib); its autogen.sh skips eglib and,
    # once AM_CONFIG_HEADER is renamed, autoheader too, so the steps are run here
    gen_dir "$SRC"; gen_dir "$SRC/libgc"; gen_dir "$SRC/eglib"
else
    ( cd "$SRC" && env NOCONFIGURE=1 LIBTOOLIZE="$LT" ./autogen.sh ) > "$CACHE/gen-$BRANCH.log" 2>&1 \
        || { tail -20 "$CACHE/gen-$BRANCH.log" >&2; die "autogen.sh failed (log: $CACHE/gen-$BRANCH.log)"; }
fi
[ -x "$SRC/configure" ] || die "no configure was generated"

# the files the generators wrote, relative to the clone; the generators' caches stay out
LIST="$CACHE/files-$BRANCH.txt"
( cd "$SRC" && find . -type f -newer "$CACHE/.mark-$BRANCH" ! -path './.git/*' ! -path '*/.git/*' ! -path '*/autom4te.cache/*' ! -name '*.orig' \
    | sed 's|^\./||' | LC_ALL=C sort ) > "$LIST"
n=$(wc -l < "$LIST" | tr -d ' ')
[ "$n" -gt 0 ] || die "the generators wrote nothing newer than the mark"
# a patched source file must never ride in the archive (it would undo a later patch change on the build Mac)
for p in "$PATCHES"/*.patch; do
    [ -e "$p" ] || continue
    while IFS= read -r f; do
        if grep -qxF "$f" "$LIST"; then
            case "$f" in configure.in|configure.ac|*/configure.in|*/configure.ac|*.am) die "$f is both patched and rewritten by the generators";; esac
        fi
    done < <(git -C "$SRC" apply --numstat "$p" | awk '{print $3}')
done
mkdir -p "$H/tools/unity_autogen"
# owner and group are not the generating machine's; the times are kept (the build Mac touches them after unpacking)
( cd "$SRC" && tar --uid 0 --gid 0 --uname root --gname wheel -czf "$H/tools/unity_autogen/$BRANCH.tgz" -T "$LIST" )
printf '%s\n' "$COMMIT" > "$H/tools/unity_autogen/$BRANCH.commit"
# the patches that change the generators' input, as unity_aot.sh sums them: output made for other ones is not used
( for p in "$PATCHES"/*.patch; do [ -e "$p" ] || continue; grep -qE '^\+\+\+ b/(.*configure\.(ac|in)|.*Makefile\.am|.*\.m4)$' "$p" && cat "$p"; done; true ) | shasum -a 256 | cut -c1-16 > "$H/tools/unity_autogen/$BRANCH.inputs"
say "packed $n generated files: tools/unity_autogen/$BRANCH.tgz ($(du -h "$H/tools/unity_autogen/$BRANCH.tgz" | cut -f1)), commit $COMMIT"
grep -E '^(configure|aclocal\.m4|config\.h\.in|libgc/configure|eglib/configure)$' "$LIST" | sed 's/^/unity_autogen:   /'
