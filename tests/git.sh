#!/bin/sh
# git.sh MICROEMU MICROC BUILD_DIR: git on micros and a `git daemon` on Linux, over TCP: a clone of this very repository, a check
# of all of it, a commit, a push. The line is linux.sh's, good and then bad (root, /dev/net/tun); git and a shell are those in
# MICROC's static root file system, put in the initrd. Both sides must end up with the same.
emu=$1 usr=$2/build/hostfs/rootfs/usr b=$3 here=$(cd "$(dirname "$0")" && pwd)
if [ "$4" ]; then # in a network namespace of its own: LOSS, DIRECTORY
    t=$5
    python3 "$here/linux.py" "$t/wire" "$4" > "$t/peer" 2>&1 & peer=$!
    for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do grep -q ready "$t/peer" && break; sleep 0.5; done
    git daemon --export-all --enable=receive-pack --reuseaddr --base-path="$t" --pid-file="$t/pid" "$t" > "$t/daemon" 2>&1 & daemon=$!
    for i in 1 2 3 4 5 6 7 8 9 10; do [ -s "$t/pid" ] && break; sleep 0.2; done
    "$emu" ${JIT:+-jit} -timeout "${TEST_TIMEOUT:-200}" -net "$t/wire" -initrd "$t/../initrd.tar" -machine desk -m 2G -smp 4 \
        -append "ip=192.0.2.15/24 init=/git.sh poweroff" "$b/kernel.elf" < /dev/null > "$b/git-$4.log" 2>&1
    kill "$(cat "$t/pid")" $daemon $peer
    exit 0
fi
[ -x "$usr/bin/git" ] || { echo "no git in $usr: microc's rootfs/mkgit.sh, then rootfs/mkhostfs.sh, with STATIC=1"; exit 1; }
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT
mkdir -p "$t/root/usr/bin" "$t/root/tmp"
cp "$usr/mbox" "$t/root/usr/" && cp "$usr/bin/git" "$t/root/usr/bin/" && cp -a "$usr/libexec" "$usr/share" "$t/root/usr/" && ln -s ../mbox "$t/root/usr/bin/sh"
cat > "$t/root/git.sh" <<'END'
#!/usr/bin/sh
export PATH=/usr/bin HOME=/tmp GIT_AUTHOR_NAME=a GIT_AUTHOR_EMAIL=a@b GIT_COMMITTER_NAME=c GIT_COMMITTER_EMAIL=c@d
cd /tmp && git clone -q git://192.0.2.2/git.git w && cd w && git fsck --no-progress && git status --short && echo here > from-micros && git add from-micros &&
    git commit -qm "from micros" && git push -q origin HEAD:refs/heads/micros && echo "git: pushed $(git rev-parse HEAD) on $(git rev-parse HEAD~1)"
END
chmod +x "$t/root/git.sh"
tar --format=ustar --owner=0 --group=0 -C "$t/root" -cf "$t/initrd.tar" .
for loss in 0 50; do
    mkdir "$t/$loss"
    git clone -q --bare "$here/.." "$t/$loss/git.git" && git -C "$t/$loss/git.git" config daemon.receivepack true || exit 1
    unshare -n sh "$here/git.sh" "$1" "$2" "$3" $loss "$t/$loss" &
done
wait
for loss in 0 50; do
    g="git -C $t/$loss/git.git"
    if ! new=$($g rev-parse --verify -q micros) || ! tr -d '\r' < "$b/git-$loss.log" | grep -aqx "git: pushed $new on $($g rev-parse HEAD)" ||
        ! $g fsck --no-progress > /dev/null || [ "$($g show micros:from-micros)" != here ] || grep -a panic "$b/git-$loss.log"; then
        echo "FAIL (one frame in $loss lost, 0: none; the log: $b/git-$loss.log)"
        cat "$t/$loss/daemon"
        exit 1
    fi
    echo "one frame in $loss lost (0: none): cloned, committed, pushed"
done
echo "PASS"
