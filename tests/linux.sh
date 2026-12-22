#!/bin/sh
# linux.sh MICROEMU BUILD_DIR: micros's TCP against Linux's. microemu's desk machine has the network card; its cable goes
# to a TAP device in a network namespace of its own (tests/linux.py; this needs root and /dev/net/tun), and
# tests/glibc/peer.c runs in the guest. Twice: on a good line, and on one that loses one TCP frame in fifty each way and
# delays another. With TAP=1, whoever plays microemu gets a TAP device's name for a cable, in this very namespace, and large frames have to go both ways.
emu=$1 b=$2 here=$(dirname "$0")
t=$(mktemp -d) || exit 1
trap 'kill $peer 2> /dev/null; rm -rf "$t"' EXIT
wire=$t/wire apart="unshare -n"
[ "$TAP" ] && wire=tap1 apart=
for loss in 0 50; do
    rm -f "$t/wire" "$t/wire.peer"
    $apart python3 "$here/linux.py" "$wire" $loss > "$t/peer" 2>&1 &
    peer=$!
    for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do grep -q ready "$t/peer" || sleep 0.5; done
    echo "one frame in $loss lost (0: none):"
    "$emu" ${JIT:+-jit} -timeout "${TEST_TIMEOUT:-200}" -net "$wire" -initrd "$b/initrd.tar" -machine desk -m 2G -smp 4 \
        -append "ip=192.0.2.15/24 init=/bin/peer poweroff" "$b/kernel.elf" < /dev/null > "$b/${LOG:-linux}-$loss.log" 2>&1
    status=$?
    kill $peer
    wait $peer 2> /dev/null
    [ "$TAP" ] && grep '^linux: large' "$t/peer"
    grep -a '^peer:\|panic' "$b/${LOG:-linux}-$loss.log" | tr -d '\r'
    if [ "$status" -ne 0 ] || { [ "$TAP" ] && [ "$(grep -c '^linux: large' "$t/peer")" != 2 ]; } || ! grep -aq '^peer: ok' "$b/${LOG:-linux}-$loss.log"; then
        echo "FAIL (status $status; the log: $b/${LOG:-linux}-$loss.log)"
        cat "$t/peer"
        exit 1
    fi
done
echo "PASS"
