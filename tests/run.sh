#!/bin/sh
# run.sh 'QEMU COMMAND' BUILD_DIR: boots the kernel twice. With `test` it runs its self tests (kernel/test.c), which
# include the programs of tests/user and tests/glibc, and leaves QEMU through isa-debug-exit, status 1 for "all passed"
# (the device gives 2 * code + 1). With `test=panic` it faults on purpose: status 3 and a report with a backtrace are
# the pass.
qemu=$1 b=$2
boot() { # NAME CMDLINE: the log, firmware's screen controls out, into $b/NAME.log; the status in $status
    timeout "${TEST_TIMEOUT:-300}" $qemu -display none -fw_cfg name=opt/micros/cmdline,string="$2 " > "$b/$1.raw" 2>&1
    status=$?
    sed 's/\x1b\[[0-9;=?]*[A-Za-z]//g; s/\r//g' "$b/$1.raw" | grep -a '^\[\|^panic\|^backtrace\|^ r' > "$b/$1.log"
}
boot test "test $TEST_CMDLINE"
grep -a -e '\] test' -e '\] glibc' -e 'panic' -e 'backtrace' -A6 "$b/test.log" | grep -av '\] proc \|\] sys: \|^--' | tail -n 30
if [ "$status" -ne 1 ] || ! grep -aq '\] tests: all passed$' "$b/test.log" ||
    ! grep -aq '\] glibc: hello from glibc, 2 arguments, PATH=/bin, sum 2088960, sqrt 21097.456, ' "$b/test.log"; then
    echo "FAIL (qemu status $status; the log: $b/test.log)"
    exit 1
fi
boot panic "test=panic $TEST_CMDLINE"
if [ "$status" -ne 3 ] || ! grep -aq 'panic: page fault .* address 8$' "$b/panic.log" || ! grep -aq 'backtrace: ffffffff8' "$b/panic.log"; then
    echo "FAIL: the deliberate fault was not reported (qemu status $status; the log: $b/panic.log)"
    exit 1
fi
echo "PASS"
