#!/bin/bash
#
# Copyright (C) 2027 by NZ0P
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 2 of the License, or
# (at your option) any later version.
#
# Install what a release build needs on Debian bookworm or trixie, for one target architecture.
#
#	ci/deps.sh <amd64|arm64|armhf>
#
# A foreign architecture gets its cross compiler, its libc and libgps (multiarch), and
# qemu-user to run the tests.

set -euo pipefail

arch=${1:?usage: ci/deps.sh <amd64|arm64|armhf>}
host=$(dpkg --print-architecture)

# mosquitto is the broker the end-to-end tests run, always for the build machine's architecture,
# and openssl makes the certificate for its TLS port
packages=(build-essential git ca-certificates python3 file nlohmann-json3-dev mosquitto openssl)

if [ "$arch" = "$host" ]; then
	packages+=(libgps-dev libmosquitto-dev)
else
	dpkg --add-architecture "$arch"
	packages+=("crossbuild-essential-$arch" "libc6:$arch" "libstdc++6:$arch" "libgps-dev:$arch" "libmosquitto-dev:$arch" qemu-user)
fi

apt-get update
apt-get install -y --no-install-recommends "${packages[@]}"
