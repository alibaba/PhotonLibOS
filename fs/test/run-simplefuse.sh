#!/bin/sh
# Mount a scratch directory through fs/test/simplefuse, exercise it, and unmount.
# Called from ci.linux.x86_64.yml; also runnable by hand with a built binary.
#
# usage: run-simplefuse.sh [path-to-simplefuse] [mountpoint]
#
# Needs /dev/fuse and the right to mount: root, or fusermount for the caller.
# Every failure prints the daemon's log, because "mount never appeared" and
# "daemon exited at once" look identical from the mount table.
set -u

BIN=${1:-$(dirname "$0")/../../build/output/simplefuse}
MNT=${2:-/tmp/photon-simplefuse-$$}
SRC=/tmp/photon-simplefuse-src-$$
LOG=/tmp/photon-simplefuse-$$.log
DAEMON_PID=""

cleanup() {
    if [ -n "$DAEMON_PID" ] && kill -0 "$DAEMON_PID" 2>/dev/null; then
        fusermount -u "$MNT" 2>/dev/null || umount "$MNT" 2>/dev/null
        kill -INT "$DAEMON_PID" 2>/dev/null
        wait "$DAEMON_PID" 2>/dev/null
    fi
    rm -rf "$SRC"
    [ -d "$MNT" ] && rmdir "$MNT" 2>/dev/null
}
trap cleanup EXIT

# mountpoint(1) is Linux-only; the mount table works everywhere.
is_mounted() { mount | grep -q " on $MNT "; }

fail() {
    echo "simplefuse test failed: $1"
    [ -f "$LOG" ] && sed 's/\x1b\[[0-9;]*m//g' "$LOG" | grep -v -i "engine\|ResetHandle" | tail -20
    exit 1
}

[ -x "$BIN" ] || fail "no executable at $BIN"
# macOS talks to macFUSE without a fuse device node; Linux needs one.
if [ "$(uname -s)" = Linux ] && [ ! -c /dev/fuse ]; then
    echo "/dev/fuse missing, trying modprobe fuse"
    sudo modprobe fuse 2>&1 || true
fi
[ "$(uname -s)" != Linux ] || [ -c /dev/fuse ] || fail "/dev/fuse is not available on this runner"

mkdir -p "$SRC" "$MNT" || fail "cannot create scratch dirs"
echo "hello from simplefuse" > "$SRC/hello.txt"
dd if=/dev/urandom of="$SRC/rand.bin" bs=1M count=4 status=none

# simplefuse must stay in the foreground: its main thread owns the fuse session.
"$BIN" -f -o "src=$SRC" "$MNT" > "$LOG" 2>&1 &
DAEMON_PID=$!

i=0
while [ $i -lt 30 ]; do
    is_mounted && break
    kill -0 "$DAEMON_PID" 2>/dev/null || fail "daemon exited before mounting"
    i=$((i + 1))
    sleep 1
done
is_mounted || fail "mount did not appear within 30s"

echo "mounted $SRC at $MNT through $BIN"

cat "$MNT/hello.txt" || fail "read-through of hello.txt"
cmp "$SRC/rand.bin" "$MNT/rand.bin" || fail "4MB binary differs through the mount"

echo "written via fuse" > "$MNT/new.txt" || fail "create through the mount"
[ "$(cat "$SRC/new.txt")" = "written via fuse" ] || fail "source did not see the new file"

mkdir "$MNT/dir" && mv "$MNT/dir" "$MNT/dir2" && rmdir "$MNT/dir2" || fail "mkdir/rename/rmdir through the mount"
[ -e "$SRC/dir2" ] && fail "rmdir through the mount left dir2 behind"

umount "$MNT" 2>/dev/null || fusermount -u "$MNT" || fail "unmount"
i=0
while [ $i -lt 10 ] && kill -0 "$DAEMON_PID" 2>/dev/null; do
    i=$((i + 1)); sleep 1
done
kill -0 "$DAEMON_PID" 2>/dev/null && fail "daemon did not exit after unmount"
DAEMON_PID=""

echo "simplefuse test passed"
