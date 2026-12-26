#!/usr/bin/env bash
# walk_chain() of src/fdos/fattab.cpp against next_cluster(), on ARM code under
# qemu-user, compiled with the flags of a firmware that was built before.
#   tools/fat_test/run.sh BUILD_DIRECTORY [programs] [seed]
set -euo pipefail
cd "$(dirname "$0")/../.."
root=$PWD build=$(cd "$1" && pwd) out="${TMPDIR:-/tmp}/fat_test"
python3 -I - "$build" "$root" "$out" <<'P'
import shlex, subprocess, sys
build, root, out = sys.argv[1:]
text = open(build + '/build.ninja').read()
part = text[text.rindex('src/fdos/fattab.cpp.o:'):].split('\nbuild ')[0]
v = dict(l.strip().split(' = ', 1) for l in part.splitlines()[1:] if ' = ' in l)
compiler = next(l.split('=', 1)[1] for l in open(build + '/CMakeCache.txt') if l.startswith('CMAKE_CXX_COMPILER:'))
for source, to in (('src/fdos/fattab.cpp', '.a.o'), ('tools/fat_test/fat_test.cpp', '.b.o')):
    flags = shlex.split(' '.join((v['DEFINES'], v['INCLUDES'], v['FLAGS'])).replace('$', ''))
    subprocess.run([compiler.strip(), *(f for f in flags if f != '-mcmse'), '-I' + root + '/src/fdos', '-w', '-c', root + '/' + source, '-o', out + to], cwd=build, check=True)
P
arm-linux-gnueabihf-gcc -O1 -static -c tools/fat_test/main.c -o "$out.c.o"
arm-linux-gnueabihf-gcc -static -Wl,--no-warn-mismatch,--gc-sections,-z,noexecstack "$out.c.o" "$out.a.o" "$out.b.o" -o "$out"
qemu-arm "$out" "${@:2}"
