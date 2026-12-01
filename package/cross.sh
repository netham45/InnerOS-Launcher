#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run in the pinned kernel PS5 build container.
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
: "${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK to the pinned SDK installation}"
sdk=$(realpath -- "$PS5_PAYLOAD_SDK")
base=$(realpath -m -- "${INNEROS_PS5_DEPS:-$root/build/ps5-deps}")
archives=$(realpath -m -- "${INNEROS_PS5_SOURCES:-$root/build/ps5-sources}")
mkdir -p "$base" "$archives"

source_tree() {
    local name=$1 repo=$2 tag=$3 archive dst
    archive=$archives/$name.tar.gz
    dst=$base/source/$name
    if [[ ! -f $archive ]]; then
        curl --fail --show-error --silent --location --proto '=https' --proto-redir '=https' \
            "https://github.com/$repo/archive/refs/tags/$tag.tar.gz" -o "$archive.new"
        mv -- "$archive.new" "$archive"
    fi
    if [[ ! -f $dst/.extracted ]]; then
        mkdir -p "$dst"
        tar -xzf "$archive" --strip-components=1 -C "$dst"
        touch "$dst/.extracted"
    fi
}

build_dep() {
    local name=$1; shift
    cmake -S "$base/source/$name" -B "$base/obj/$name" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$sdk/toolchain/prospero.cmake" \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DCMAKE_INSTALL_PREFIX="$base" -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_FLAGS_RELEASE='-O2 -DNDEBUG' \
        -DCMAKE_EXE_LINKER_FLAGS="-L$base/lib -lkernel_sys" \
        -DCMAKE_C_FLAGS='-ffunction-sections -fdata-sections' -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF "$@"
    cmake --build "$base/obj/$name" --target install --parallel "${PS5_BUILD_JOBS:-4}"
}

source_tree yaml yaml/libyaml 0.2.5
source_tree json-c json-c/json-c json-c-0.18-20240915
source_tree zlib madler/zlib v1.3.1
source_tree libarchive libarchive/libarchive v3.8.2
source_tree mbedtls Mbed-TLS/mbedtls mbedtls-3.6.4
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
    "$sdk/bin/prospero-clang" -std=c11 -O2 -DNDEBUG -ffunction-sections -fdata-sections -fPIC \
        -I"$mbed/include" -I"$root/package" '-DMBEDTLS_CONFIG_FILE="mbed-config.h"' \
        -c "$mbed/library/$part.c" -o "$base/obj/mbed/$part.o"
done
"$sdk/bin/prospero-ar" rcs "$base/lib/libinneros-hash.a" "$base/obj/mbed/"*.o
