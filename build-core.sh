#!/bin/bash -u
# We use set -e and bash with -u to bail on first non zero exit code of any
# processes launched or upon any unbound variable.
# We use set -x to print commands before running them to help with
# debugging.
set -ex

echo "START INSIDE CONTAINER - CORE"

echo "-- BUILD CORES:       $3"
echo "-- GITHUB_REPOSITORY: $1"
echo "-- GITHUB_SHA:        $2"
echo "-- GITHUB_RUN_NUMBER: $4"

# Use mounted filesystem for temp files to avoid container space limits
export TMPDIR=/io/tmp
export TEMP=/io/tmp
export TMP=/io/tmp
mkdir -p /io/tmp
echo "=== Using temp directory: /io/tmp ==="

umask 0000;

cd /io/ &&
echo "Importing env... Lines:" &&
cat .env|wc -l &&
source .env

echo $?
if [[ "$?" -ne "0" ]]; then
  echo "ERR no .env found/sourced"
  exit 127
fi

BUILD_TYPE=Release

mv cmake/deps/WasmEdge.cmake cmake/deps/WasmEdge.old &&
echo "find_package(LLVM REQUIRED CONFIG)
message(STATUS \"Found LLVM \${LLVM_PACKAGE_VERSION}\")
message(STATUS \"Using LLVMConfig.cmake in: \${LLVM_DIR}\")
add_library (wasmedge STATIC IMPORTED GLOBAL)
set_target_properties(wasmedge PROPERTIES IMPORTED_LOCATION \${WasmEdge_LIB})
target_link_libraries (ripple_libs INTERFACE wasmedge)
add_library (wasmedge::wasmedge ALIAS wasmedge)
message(\"WasmEdge DONE\")
" > cmake/deps/WasmEdge.cmake &&

export LDFLAGS="-static-libstdc++"
export CMAKE_EXE_LINKER_FLAGS="-static-libstdc++"
export CMAKE_STATIC_LINKER_FLAGS="-static-libstdc++"

git config --global --add safe.directory /io &&
BRANCH=$(git rev-parse --abbrev-ref HEAD) &&
VERSION="$(date +%Y).$(date +%-m).$(date +%-d)-${BRANCH}${4:+"+$4"}" &&
git checkout src/libxrpl/protocol/BuildInfo.cpp &&
sed -i "s/\"0.0.0\"/\"$VERSION\"/g" src/libxrpl/protocol/BuildInfo.cpp &&
conan export external/snappy --version 1.1.10 --user xahaud --channel stable &&
conan export external/soci --version 4.0.3 --user xahaud --channel stable &&
cd release-build &&
# Install dependencies. The Conan profile tags package_ids with the glibc
# baseline, so tools like b2/protoc are built locally instead of downloaded.
echo "=== Installing dependencies ===" &&
# m4 is a tool_requires of autoconf (pulled in by libcurl's autoreconf step).
# ConanCenter's prebuilt m4 needs glibc >= 2.33 and cannot run on the glibc
# 2.28 of this image. The glibc tag in the Conan profile (release-builder.sh)
# keeps it from matching, so --build missing builds m4 from source once and
# reuses it. If that tag is ever removed, add --build="m4/*" back here.
conan install .. --output-folder . --build missing --settings build_type=$BUILD_TYPE \
  -o with_wasmedge=False -o tool_requires_b2=True &&
cmake .. -G Ninja \
  -DCMAKE_BUILD_TYPE=$BUILD_TYPE \
  -DCMAKE_TOOLCHAIN_FILE:FILEPATH=build/generators/conan_toolchain.cmake \
  -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++" \
  -DLLVM_DIR=$LLVM_DIR \
  -DWasmEdge_LIB=$WasmEdge_LIB \
  -Dxrpld=TRUE \
  -Dtests=TRUE &&
ccache -z &&
ccache -p &&
ninja -j $3 && echo "=== Final link command ===" && ninja -t commands rippled | tail -1 &&
ccache -s &&
strip -s rippled &&
mv rippled xahaud &&
echo "=== Full ldd output ===" &&
ldd xahaud &&
echo "=== Running libcheck ===" &&
# Same check as holy-build-box's libcheck: fail if any shared library outside the
# essential system set is linked (e.g. libstdc++ would mean -static-libstdc++ did not apply)
NEEDED=$(readelf -d xahaud | grep -o 'Shared library: \[[^]]*\]') &&
! echo "$NEEDED" | grep -vE '\[(linux-gate|linux-vdso|libpthread|librt|libdl|libcrypt|libm|libc|ld-linux.*|libutil|libnsl|libgcc_s|libresolv)\.so' &&
echo "=== Checking GLIBC requirement (must be <= 2.28) ===" &&
GLIBC_MAX=$(objdump -T xahaud | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1) &&
echo "Max required: $GLIBC_MAX" &&
[ "$(printf '%s\n' GLIBC_2.28 "$GLIBC_MAX" | sort -V | tail -1)" = "GLIBC_2.28" ] &&
echo "Build host: `hostname`" > release.info &&
echo "Build date: `date`" >> release.info &&
echo "Build md5: `md5sum xahaud`" >> release.info &&
echo "Git remotes:" >> release.info && 
git remote -v >> release.info &&
echo "Git status:" >> release.info &&
git status -v >> release.info &&
echo "Git log [last 20]:" >> release.info &&
git log -n 20 >> release.info || BUILD_FAILED=1

if [[ -n "${BUILD_FAILED:-}" ]]; then
  echo "ERR build failed, not publishing"
elif [[ "$4" == "" ]]; then
  # Non GH, local building
  echo "Non GH, local building, no Action runner magic"
else
  # GH Action, runner
    if [[ "$BRANCH" == "release" ]]; then
        echo "building on the release branch... placing it in builds/candidate"
        mkdir -p /data/builds/candidate
        cp /io/release-build/xahaud /data/builds/candidate/$VERSION
        cp /io/release-build/release.info /data/builds/candidate/$VERSION.releaseinfo
    else
        echo "building non-release branch, placing it in builds root"
        cp /io/release-build/xahaud /data/builds/$VERSION
        cp /io/release-build/release.info /data/builds/$VERSION.releaseinfo
    fi  
  echo "Published build to: http://build.xahau.tech/"
  echo $VERSION | tee /io/release-build/version
fi

cd /io;

mv src/xrpld/net/detail/RegisterSSLCerts.cpp.old src/xrpld/net/detail/RegisterSSLCerts.cpp;
mv cmake/deps/WasmEdge.old cmake/deps/WasmEdge.cmake;
rm src/certs/certbundle.h;
git checkout src/libxrpl/protocol/BuildInfo.cpp;

echo "END INSIDE CONTAINER - CORE"

[[ -z "${BUILD_FAILED:-}" ]] || exit 1
