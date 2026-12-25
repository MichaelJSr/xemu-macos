#!/bin/zsh
# Make a fresh git worktree buildable, with the main checkout's configuration.
#
#   cd <worktree> && <main>/scripts/lane-setup.sh [--no-build]
#
# Runs the main checkout's build/config.status with its paths moved to this
# worktree, so the lane's binary matches the gate's (PGO use, thin LTO). The PGO
# profile is the worktree's own copy: a retrain in the main tree can't break
# the lane's incremental links. macos-libs is a symlink; the wrap checkouts
# and the ThinLTO cache are cp -Rc clones (free on the same APFS volume).
# Then builds qemu-system-i386 at nice 10 (~75 s in all). Prints HEAD, to check
# against the commit the lane should start from, and the lane's gate command
# (the fixtures and dist/ exist only next to the main checkout).
set -e
WT=$(git rev-parse --show-toplevel)
MAIN=${$(git rev-parse --path-format=absolute --git-common-dir):h}
[[ $WT != $MAIN ]] || { print -u2 "lane-setup: run it inside a worktree, not in $MAIN"; exit 2 }
[[ -f $MAIN/build/config.status ]] || { print -u2 "lane-setup: $MAIN/build isn't configured (XEMU_PGO=use ./build.sh)"; exit 1 }
grep -q -- '-fprofile-generate' $MAIN/build/config.status &&
  { print -u2 "lane-setup: $MAIN/build is a PGO training build; reconfigure it with XEMU_PGO=use first"; exit 1 }
grep -q -- '-fprofile-use' $MAIN/build/config.status ||
  print -u2 "lane-setup: WARNING $MAIN/build has no PGO profile, so neither will this lane (goldens may move)"
cd $WT
print "lane-setup: $WT at $(git log -1 --format='%h %s')"

[[ -e macos-libs ]] || ln -s $MAIN/macos-libs macos-libs
for d in $MAIN/subprojects/*(/); do
  [[ -e subprojects/${d:t} ]] || cp -Rc $d subprojects/
done
mkdir -p build
[[ -d build/.lto-cache || ! -d $MAIN/build/.lto-cache ]] || cp -Rc $MAIN/build/.lto-cache build/
sed "s|$MAIN/|$WT/|g" $MAIN/build/config.status > build/lane-config.sh
(cd build && sh ./lane-config.sh > lane-config.log 2>&1) ||
  { tail -20 build/lane-config.log >&2; print -u2 "lane-setup: configure failed (build/lane-config.log)"; exit 1 }
gate="XEMU_TEST_CONFIG=${MAIN:h}/fixtures/xemu.toml python3 -I scripts/bench-det.py --check goldens,d98 --bundle $MAIN/dist/xemu.app new=build/qemu-system-i386"
[[ $1 == --no-build ]] && { print "lane-setup: configured; gate: $gate"; exit 0 }
nice -n 10 ninja -C build qemu-system-i386 > build/lane-build.log 2>&1 ||
  { grep -A5 'error:\|FAILED' build/lane-build.log | head -40 >&2; print -u2 "lane-setup: build failed (build/lane-build.log)"; exit 1 }
print "lane-setup: built $WT/build/qemu-system-i386\nlane-setup: gate: $gate"
