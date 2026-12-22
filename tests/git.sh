#!/bin/sh
# git.sh MICROEMU MICROC BUILD_DIR: git on micros and servers on Linux, by name (DNS, names.py): who knows names, and the address, come by DHCP
# the first time and from the command line the second. Over git:// (`git daemon`) a clone of this very repository, a check of all of it, a commit, a push; then over
# https:// a clone of what is there now, a commit, a push; and what must be refused: a certificate for another name, one by an unknown
# authority, a name that does not exist. The line is linux.sh's, good and then bad (root, /dev/net/tun); git, curl and a shell are
# those in MICROC's static root file system, put in the initrd. Both sides must end up with the same.
emu=$1 usr=$2/build/hostfs/rootfs/usr b=$3 here=$(cd "$(dirname "$0")" && pwd)
if [ "$4" ]; then # in a network namespace of its own: LOSS, DIRECTORY
    t=$5
    python3 "$here/linux.py" "$t/wire" "$4" > "$t/peer" 2>&1 & peer=$!
    for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do grep -q ready "$t/peer" && break; sleep 0.5; done
    git daemon --export-all --enable=receive-pack --reuseaddr --base-path="$t" --pid-file="$t/pid" "$t" > "$t/daemon" 2>&1 & daemon=$!
    python3 "$here/names.py" "$t" > "$t/names" 2>&1 & names=$!
    for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do grep -q ready "$t/names" && [ -s "$t/pid" ] && break; sleep 0.5; done
    mkdir -p "$t/root/etc/ssl/certs" && cp "$t/ca.pem" "$t/root/etc/ssl/certs/ca-certificates.crt"
    cp "$t/../initrd.tar" "$t/initrd.tar" && tar --format=ustar --owner=0 --group=0 -C "$t/root" -rf "$t/initrd.tar" etc
    how=; [ "$4" = 0 ] || how="ip=192.0.2.15/24 dns=192.0.2.2"
    "$emu" ${JIT:+-jit} -timeout "${TEST_TIMEOUT:-200}" -net "$t/wire" -initrd "$t/initrd.tar" -machine desk -m 2G -smp 4 \
        -append "$how init=/git.sh poweroff" "$b/kernel.elf" < /dev/null > "$b/${LOG:+$LOG-}git-$4.log" 2>&1
    kill "$(cat "$t/pid")" $daemon $names $peer
    exit 0
fi
[ -x "$usr/bin/git" ] && [ -e "$usr/libexec/git-core/git-remote-https" ] ||
    { echo "no git with https in $usr: microc's rootfs/mkulibs.sh (z, bearssl, curl), mkgit.sh, mkcurl.sh, then mkhostfs.sh, with STATIC=1"; exit 1; }
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT
mkdir -p "$t/root/usr/bin" "$t/root/tmp"
cp "$usr/mbox" "$t/root/usr/" && cp "$usr/bin/git" "$usr/bin/curl" "$t/root/usr/bin/" && cp -a "$usr/libexec" "$usr/share" "$t/root/usr/" && ln -s ../mbox "$t/root/usr/bin/sh"
cat > "$t/root/git.sh" <<'END'
#!/usr/bin/sh
export PATH=/usr/bin HOME=/tmp GIT_AUTHOR_NAME=a GIT_AUTHOR_EMAIL=a@b GIT_COMMITTER_NAME=c GIT_COMMITTER_EMAIL=c@d
work() { # URL DIRECTORY BRANCH
    git clone -q "$1" $2 && cd $2 && git fsck --no-progress && git status --short && echo "$3" > "from-$3" && git add "from-$3" &&
        git commit -qm "from $3" && git push -q origin HEAD:refs/heads/$3 && echo "git: pushed $3 $(git rev-parse HEAD) on $(git rev-parse HEAD~1)"
    cd /tmp
}
cd /tmp
work git://git.test/git.git w micros
work https://git.test/git.git s secure
echo "curl: $(curl -sS https://git.test/hello) $?"
curl -sS https://wrong.test/hello;             echo "curl: another's certificate: $?"
curl -sS https://stranger.test:444/hello;      echo "curl: an unknown authority: $?"
curl -sS https://nowhere.test/hello;           echo "curl: no such name: $?"
git ls-remote https://wrong.test/git.git;      echo "git: another's certificate: $?"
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
    said() { tr -d '\r' < "$b/${LOG:+$LOG-}git-$loss.log" | grep -aqx "$1"; }
    ok() { # what each branch must be, there and here, and what curl must have said
        for way in micros secure; do
            new=$($g rev-parse --verify -q $way) && said "git: pushed $way $new on $($g rev-parse HEAD)" && [ "$($g show $way:from-$way)" = $way ] || return 1
        done
        $g fsck --no-progress > /dev/null && said "curl: hello over TLS 0" && said "curl: another's certificate: 60" &&
            said "curl: an unknown authority: 60" && said "curl: no such name: 6" && said "git: another's certificate: 128" && ! grep -a panic "$b/${LOG:+$LOG-}git-$loss.log"
    }
    if ! ok; then
        echo "FAIL (one frame in $loss lost, 0: none; the log: $b/${LOG:+$LOG-}git-$loss.log)"
        cat "$t/$loss/daemon" "$t/$loss/names"
        exit 1
    fi
    echo "one frame in $loss lost (0: none): cloned, committed, pushed, by git:// and by https://; certificates looked at"
done
echo "PASS"
