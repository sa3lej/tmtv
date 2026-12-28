#!/usr/bin/env bash
# Build tmtv's libraries for macOS from pinned sources, all against one OpenSSL.
#
# Homebrew is not used for these: it links libssh to a newer OpenSSL major
# version than the one tmtv links, and has no Intel binary packages any more,
# so an install there compiles OpenSSL and CMake from source as well.
#
# usage: build-macos-deps.sh PREFIX OPENSSL_PREFIX
set -euo pipefail
prefix=$1
openssl=$2
test -f "$openssl/lib/libcrypto.a"

jobs=$(getconf _NPROCESSORS_ONLN)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$prefix"

# fetch NAME SHA256 URL: download, verify and unpack into $work/NAME
fetch() {
	curl -fsSL --retry 3 -o "$work/$1.tar" "$3"
	echo "$2  $work/$1.tar" | shasum -a 256 -c -
	mkdir "$work/$1"
	tar -xf "$work/$1.tar" -C "$work/$1" --strip-components 1
	cd "$work/$1"
}

# Shared libraries record their full path, as Homebrew's do.
cmake_install() {
	cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib \
		-DCMAKE_INSTALL_NAME_DIR="$prefix/lib" "$@"
	cmake --build build -j "$jobs"
	cmake --install build
}

fetch libevent f7e9383b8c0baa81b687e5b5eecc01beefaf1b19b64151d95ed61647fe7a315c \
	https://github.com/libevent/libevent/releases/download/release-2.1.13-stable/libevent-2.1.13-stable.tar.gz
./configure --prefix="$prefix" --disable-openssl --disable-samples \
	--disable-libevent-regress --disable-debug-mode
make -j "$jobs"
make install

fetch libssh 49560f677d96e3706a904ac2de1116e25f3680937d51e5c92198fcba4a1c1e9f \
	https://www.libssh.org/files/0.12/libssh-0.12.2.tar.xz
cmake_install -DBUILD_STATIC_LIB=ON -DWITH_SYMBOL_VERSIONING=OFF \
	-DWITH_EXAMPLES=OFF -DOPENSSL_ROOT_DIR="$openssl"
# Not installed by libssh's own rules.
cp build/src/libssh.a "$prefix/lib/"

fetch msgpack 6ae50f69612871aa01de76bec904165cd2a2fc30ff9f653f2f60a663c5c1a86c \
	https://github.com/msgpack/msgpack-c/releases/download/c-7.0.2/msgpack-c-7.0.2.tar.gz
cmake_install -DMSGPACK_BUILD_TESTS=OFF -DMSGPACK_BUILD_EXAMPLES=OFF

fetch jemalloc 200776fac271093e7c2f21edd6d62657ecd2be578d9328633f2a86bfa6ef4f1d \
	https://github.com/jemalloc/jemalloc/releases/download/5.4.0/jemalloc-5.4.0.tar.bz2
./configure --prefix="$prefix" --disable-debug --with-jemalloc-prefix=
make -j "$jobs" build_lib
make install_bin install_include install_lib

fetch utf8proc f564011d38b2888d583d510b08e69ffa15aa117155db1b9b49ef1dfe1fa25111 \
	https://github.com/JuliaStrings/utf8proc/archive/refs/tags/v2.12.0.tar.gz
# The library's recorded path is fixed when it is linked, not when installed.
make -j "$jobs" prefix="$prefix"
make install prefix="$prefix"

# Programs find these libraries by the path recorded in each of them.
if [ "$(uname -s)" = Darwin ]; then
	for lib in "$prefix"/lib/*.dylib; do
		id=$(otool -D "$lib" | tail -n 1)
		if [ ! -e "$id" ] || [ "${id#"$prefix"/lib/}" = "$id" ]; then
			echo "ERROR: $lib records the path $id" >&2
			exit 1
		fi
	done
fi

ls -l "$prefix/lib" "$prefix/lib/pkgconfig"
