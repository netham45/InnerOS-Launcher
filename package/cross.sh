#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run in the launcher PS5 build container.
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
# shellcheck source=package/source-cache.sh
source "$root/package/source-cache.sh"
: "${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK to the pinned SDK installation}"
sdk=$(realpath -- "$PS5_PAYLOAD_SDK")
base=$(realpath -m -- "${INNEROS_PS5_DEPS:-$root/build/ps5-deps}")
archives=$(realpath -m -- "${INNEROS_PS5_SOURCES:-$root/build/ps5-sources}")
mkdir -p "$base" "$archives"

# Only CI's verified exact restore or completed cross build sets this flag.
# container.sh has already verified the source archives and installed the SDK.
if [[ ${INNEROS_CI_CROSS_READY:-0} == 1 ]]; then
    [[ -d $base/include && -s $base/lib/libinneros-hash.a ]]
    exit
fi
compile=()
launcher=()
if [[ ${INNEROS_CI_CCACHE:-0} == 1 ]]; then
    compile=(ccache)
    launcher=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
fi

source_tree() {
    local name=$1 archive=$archives/$2 url=$3 sha=$4 dst
    dst=$base/source/$name
    fetch_pinned "$archive" "$url" "$sha" || return
    if [[ ! -f $dst/.extracted || $(<"$dst/.extracted") != "$sha" ]]; then
        rm -rf -- "$dst" || return
        mkdir -p "$dst" || return
        tar -xzf "$archive" --strip-components=1 -C "$dst" || return
        printf '%s\n' "$sha" > "$dst/.extracted"
    fi
}

build_dep() {
    local name=$1; shift
    cmake -S "$base/source/$name" -B "$base/obj/$name" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$sdk/toolchain/prospero.cmake" \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DCMAKE_INSTALL_PREFIX="$base" -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release \
        "${launcher[@]}" \
        -DCMAKE_C_FLAGS_RELEASE='-O2 -DNDEBUG' \
        -DCMAKE_EXE_LINKER_FLAGS="-L$base/lib -lkernel_sys" \
        -DCMAKE_C_FLAGS='-ffunction-sections -fdata-sections' -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF "$@"
    cmake --build "$base/obj/$name" --target install --parallel "${PS5_BUILD_JOBS:-4}"
}

for_cross_sources source_tree
# The Prospero SDK supplies the math entry points through libc.
mkdir -p "$base/lib"
"$sdk/bin/prospero-ar" rcs "$base/lib/libm.a"
build_dep yaml
build_dep json-c -DBUILD_APPS=OFF -DDISABLE_WERROR=ON
build_dep zlib -DZLIB_BUILD_EXAMPLES=OFF
build_dep libarchive -DENABLE_TEST=OFF -DENABLE_TAR=OFF -DENABLE_CPIO=OFF -DENABLE_CAT=OFF -DENABLE_UNZIP=OFF \
    -DENABLE_OPENSSL=OFF -DENABLE_MBEDTLS=OFF -DENABLE_NETTLE=OFF -DENABLE_LIBB2=OFF -DENABLE_LZ4=OFF \
    -DENABLE_LZMA=OFF -DENABLE_LZO=OFF -DENABLE_ZLIB=OFF -DENABLE_BZip2=OFF -DENABLE_ZSTD=OFF \
    -DENABLE_LIBXML2=OFF -DENABLE_EXPAT=OFF -DENABLE_ACL=OFF -DENABLE_XATTR=OFF -DENABLE_ICONV=OFF

# Only the hash primitives are used; do not link a TLS, RNG or network stack.
mbed=$base/source/mbedtls
mkdir -p "$base/obj/mbed" "$base/include" "$base/lib"
cp -r -- "$mbed/include/mbedtls" "$base/include/"
for part in sha1 sha256 sha512 platform_util; do
    "${compile[@]}" "$sdk/bin/prospero-clang" -std=c11 -O2 -DNDEBUG -ffunction-sections -fdata-sections -fPIC \
        -I"$mbed/include" -I"$root/package" '-DMBEDTLS_CONFIG_FILE="mbed-config.h"' \
        -c "$mbed/library/$part.c" -o "$base/obj/mbed/$part.o"
done
"$sdk/bin/prospero-ar" rcs "$base/lib/libinneros-hash.a" "$base/obj/mbed/"*.o
