#!/usr/bin/sh
# work.sh: what mcc, microbuild and git are asked to do, on micros and on Linux alike (run.sh). In /work, which has the sources.
# Lines that begin with "= " have to be the same on both; the rest is for whoever reads the log.
export PATH=/usr/bin HOME=/work/home TMPDIR=/work/tmp LC_ALL=C MCC=/usr/bin/mcc MICROBUILD_JOBS=4
say() { echo "= $(printf %s "$*" | tr "\n" " ")"; }
sum() { for f; do say "$(sha256sum "$f" 2>&1)"; done; }
last() { sed -n 's/ ([0-9.]* s)$//; /^microbuild: .* actions/p' "$1"; }
cd /work && mkdir -p home tmp out || exit 1

printf '#include <math.h>\n#include <stdio.h>\nint main(int c, char **v) { printf("%%s %%d %%.6f\\n", v[1], c, sqrt(2.0)); return 7; }\n' > hello.c
for how in "" "-static -O2" "-static -O2 -march=native"; do
    mcc $how -o out/hello hello.c
    say "mcc $how: $? $(out/hello micros; echo $?)"
done
printf 'int f(void) { return 1 +; }\n' > bad.c
mcc -c -o out/bad.o bad.c > out/bad.txt 2>&1
say "a mistake: $? $(cat out/bad.txt)"

# mcc from its sources, and the C library, each on its own processor while microbuild has the rest
( cd microc && time mcc -mno-glibc -static -o ../out/mcc src/*.c; echo $? > ../out/mcc.status ) > out/mcc.log 2>&1 &
( cd microc && time sh libc/mklxlibc.sh /usr/bin/mcc ../out x86_64; echo $? > ../out/libc.status ) > out/libc.log 2>&1 &

# microbuild from its sources: all of it, then nothing, then only what a change needs, and with a mistake
cd microbuild
export MICROBUILD_ROOT=$PWD
build() { # WHAT
    time microbuild > ../out/mb.log 2>&1
    status=$?
    grep '^real\|^user\|^sys' ../out/mb.log | tr '\n' ' '; echo
    say "microbuild, $1: $status $(last ../out/mb.log)"
}
build "the first time"
sum build/mb
build "again"
rm -rf build; build "from the cache"
sum build/mb
cp src/main.c ../out/main.c
echo 'int unused_and_new;' >> src/main.c; build "one file changed"
echo 'int f(void) { return 1 +; }' >> src/main.c; build "with a mistake"
cp ../out/main.c src/main.c; build "as it was"
sum build/mb
sh tests/run.sh build/mb /usr/bin/mcc > ../out/tests.log 2>&1
while read -r l; do case $l in "ok "* | "FAIL "*) say "$l" ;; esac; done < ../out/tests.log

cd /work; wait

# the kernel of micros, four files at a time
cd micros && mkdir -p out
flags="-mno-glibc -march=x86-64-v3 -mgeneral-regs-only -mno-red-zone -mcmodel=kernel -std=c23 -ffreestanding -fno-pic -fno-stack-protector -fno-omit-frame-pointer -fno-strict-aliasing -O2 -g -Iinclude -Ikernel"
compile() { for f; do mcc $flags -c "$f" -o "out/${f##*/}.o" || echo "$f" >> out/failed; done; }
compile_all() {
    while [ $# -gt 0 ]; do
        for f in "$1" "$2" "$3" "$4"; do [ -z "$f" ] || compile "$f" & done
        wait
        shift $(($# < 4 ? $# : 4))
    done
}
compile_all kernel/*.c kernel/*.S
mcc elf ld -T kernel/kernel.ld -z max-page-size=4096 --gc-sections -o out/kernel.elf out/*.o
say "the kernel by mcc: $? $(ls out/*.o | wc -l) files $(cat out/failed 2>/dev/null)"; sum out/kernel.elf
cd /work
cat out/mcc.log out/libc.log
say "mcc by mcc: $(cat out/mcc.status)"; sum out/mcc
say "libc by mcc: $(cat out/libc.status)"; sum out/linux-x64/lib/libc.a out/linux-x64/lib/libc.so
# git, with the time standing still, so that every commit has the same name everywhere
if command -v git > /dev/null; then
export GIT_AUTHOR_NAME=a GIT_AUTHOR_EMAIL=a@b GIT_COMMITTER_NAME=c GIT_COMMITTER_EMAIL=c@d GIT_AUTHOR_DATE="1700000000 +0000" GIT_COMMITTER_DATE="1700000000 +0000"
run() { out=$("$@" 2>&1); st=$?; say "git ${*#git}: $st $out"; }
mkdir g && cd g
run git --version
run git init -q -b main .
cp -r ../microbuild/src ../microbuild/tests .; i=0
while [ $i -lt 300 ]; do echo "file $i" > f$i; i=$((i+1)); done
run git add .
run git commit -q -m first
run git rev-parse HEAD
run git status --short
echo more >> f7; rm f8; git mv f9 dir9 
run git status --short
run git diff --stat
run git commit -qam second
run git checkout -q -b side HEAD~1
echo side > side; echo x >> f100
run git add side f100
run git commit -qm side
run git checkout -q main
run git merge -q -m merged side
run git log --oneline --graph
echo conflict1 > f1; git commit -qam c1; git checkout -q side; echo conflict2 > f1; git commit -qam c2
run git merge main
echo solved > f1; run git commit -qam solved
run git rev-parse HEAD
run git checkout -q -b re HEAD~1
echo r1 > r1; git add r1; git commit -qm r1; echo r2 > r2; git add r2; git commit -qm r2
run git rebase -q side
run git rev-parse HEAD
run git stash list; echo z >> f2; run git stash -q; run git status --short; run git stash pop -q; run git status --short; git checkout -q f2
run git tag -m t v1
run git gc -q
run git count-objects -v
run git fsck --full
cd ..; run git clone -q g g2; run git clone -q --bare file:///work/g bare
run git -C bare rev-parse re; run git -C bare fsck
cd g2; echo pushed > pushed; git add pushed; git commit -qm pushed; run git push -q /work/bare HEAD:refs/heads/new; run git -C ../bare rev-parse new
run git fetch -q /work/bare main; run git grep -c static -- 'src/*.c'; run git blame -s f7; run git archive --format=tar HEAD -o /work/tmp/a.tar; run sha256sum /work/tmp/a.tar
run git bisect start HEAD HEAD~3; run git bisect good; run git bisect reset; run git worktree add -q ../g3 v1; run git worktree list
cd /work
fi

out/mcc -static -O2 -o out/hello hello.c; say "the new mcc: $? $(out/hello again; echo $?)"; sum out/hello
say "done"
