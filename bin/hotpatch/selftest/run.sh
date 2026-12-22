#!/bin/sh
# Build the self test program with the hot patch layout, build four blobs
# for it, and patch it while it runs. Prints ALL OK and exits 0 on success.
#
#   bin/hotpatch/selftest/run.sh [build-dir]
#
# Needs cmake, g++ or clang++, GNU ld, OpenSSL headers and python3.
# x86-64 Linux only.
set -e
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
build=${1:-$here/build}
hpbuild="python3 $repo/bin/hotpatch/hpbuild.py"

cmake -S "$here" -B "$build" > "$build.cmake.log" 2>&1 || { cat "$build.cmake.log"; exit 1; }
cmake --build "$build" > "$build.build.log" 2>&1 || { cat "$build.build.log"; exit 1; }

# The replacement functions, compiled as the program was.
cxx="${CXX:-c++} -std=c++20 -O3 -DNDEBUG -fPIE -fpatchable-function-entry=5 -I$here"
for f in fix1 fix2 fix3; do
    $cxx -c "$here/fix/$f.cpp" -o "$build/$f.o"
done

cd "$build"
$hpbuild build --image rippled --out fix1.xhp fix1.o
$hpbuild build --image rippled --out fix1i.xhp --immediate fix1.o
$hpbuild build --image rippled --out fix2.xhp --after fix1i.xhp fix2.o
$hpbuild build --image rippled --out fix3.xhp --after fix2.xhp \
    --replace _ZL8txHiddeni fix3.o

exec ./rippled fix1.xhp fix1i.xhp fix2.xhp fix3.xhp "${THREADS:-8}"
