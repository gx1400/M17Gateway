#!/bin/bash
#
# Copyright (C) 2027 by NZ0P
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 2 of the License, or
# (at your option) any later version.
#
# Build, test and package one release binary with the top-level Makefile.
#
#	ci/build.sh <version> <amd64|arm64|armhf> <plain|gpsd> <output directory>
#
# The version is the release's semantic version (v1.2.3); the binary's own VERSION string
# (Version.h) is left as it is. Writes <output>/M17Gateway-<version>-<debian>-<arch>-<variant>.tar.gz,
# where <debian> is the codename of the Debian release it's built on (bookworm, trixie): the binary
# runs there and on later releases with the same libraries, and the gpsd build needs that
# release's libgps.
# Set SKIP_TESTS=1 to package without running the tests.

set -euo pipefail

version=${1:?usage: ci/build.sh <version> <arch> <variant> <output>}
arch=${2:?}
variant=${3:?}
out=${4:?}

case "$arch" in
	amd64) triplet=x86_64-linux-gnu;   qemu=qemu-x86_64  ;;
	arm64) triplet=aarch64-linux-gnu;  qemu=qemu-aarch64 ;;
	armhf) triplet=arm-linux-gnueabihf; qemu=qemu-arm    ;;
	*) echo "ci/build.sh: unknown architecture $arch" >&2; exit 2 ;;
esac

case "$variant" in
	plain) cflags="";           libs="-lpthread -lmosquitto" ;;
	gpsd)  cflags="-DUSE_GPSD"; libs="-lpthread -lgps -lmosquitto" ;;
	*) echo "ci/build.sh: unknown variant $variant" >&2; exit 2 ;;
esac

# The Debian release this runs on, which the binary is built for
. /etc/os-release
debian=${VERSION_CODENAME:?no VERSION_CODENAME in /etc/os-release}

if [ "$arch" = "$(dpkg --print-architecture)" ]; then
	cxx=c++
	strip=strip
	run=()
else
	cxx=$triplet-g++
	strip=$triplet-strip
	run=("$qemu")
fi

# The same flags as the Makefile's defaults and build.yml
CFLAGS="-g -O3 -Wall -DHAVE_LOG_H -std=c++0x -pthread $cflags"

make clean >/dev/null
make -j"$(nproc)" CXX="$cxx" CFLAGS="$CFLAGS" LIBS="$libs"

file M17Gateway
"${run[@]}" ./M17Gateway -v

if [ "${SKIP_TESTS:-0}" != "1" ]; then
	make -C tests clean >/dev/null
	make -C tests unit CXX="$cxx" RUN="${run[*]}"
	E2E_REQUIRE_MQTT=1 E2E_EXEC="${run[*]}" python3 -W ignore::ResourceWarning tests/e2e/run.py ./M17Gateway
fi

name=M17Gateway-$version-$debian-$arch-$variant
stage=$(mktemp -d)/$name
mkdir -p "$stage" "$out"

install -m 755 M17Gateway "$stage/M17Gateway"
"$strip" "$stage/M17Gateway"
install -m 644 M17Gateway.ini LICENSE README.md "$stage/"
install -m 755 M17HostsUpdate.sh "$stage/"
cp -r Audio systemd "$stage/"

# What the binary needs from the system it runs on
glibc=$("$triplet-objdump" -T M17Gateway | grep -oE 'GLIBC_[0-9.]+' | sed 's/GLIBC_//' | sort -uV | tail -n 1)
libraries=$("$triplet-objdump" -p M17Gateway | awk '/NEEDED/ { print $2 }' | paste -sd ' ')

cat > "$stage/VERSION" <<EOF
release=$version
commit=$(git rev-parse HEAD)
gateway_version=$(sed -n 's/.*VERSION = "\(.*\)".*/\1/p' Version.h)
architecture=linux-$arch
variant=$variant
built_on=debian $debian
needs_glibc=$glibc
libraries=$libraries
EOF

tar -C "$(dirname "$stage")" --owner=0 --group=0 --sort=name -czf "$out/$name.tar.gz" "$name"
echo "packaged $out/$name.tar.gz"
