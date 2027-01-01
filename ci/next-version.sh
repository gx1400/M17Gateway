#!/bin/bash
#
# Copyright (C) 2027 by NZ0P
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 2 of the License, or
# (at your option) any later version.
#
# The next release version, from the newest vX.Y.Z tag.
#
#	ci/next-version.sh <major|minor|patch> [explicit version]
#
# An explicit version (v1.0.0, 1.0.0 or v1.1.0-rc.1) is checked and used as it is. It must be
# newer than the newest release. With no tags yet, an explicit version is required.
# Prints the version with its v.

set -euo pipefail

bump=${1:?usage: ci/next-version.sh <major|minor|patch> [version]}
explicit=${2:-}

SEMVER='^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-[0-9A-Za-z.-]+)?$'

# The newest release tag, ignoring pre-releases
latest=$(git tag --list 'v*' | grep -E '^v[0-9]+\.[0-9]+\.[0-9]+$' | sort -V | tail -n 1 || true)

if [ -n "$explicit" ]; then
	version=v${explicit#v}
	if ! [[ $version =~ $SEMVER ]]; then
		echo "next-version: $explicit is not a semantic version (vMAJOR.MINOR.PATCH[-PRERELEASE])" >&2
		exit 1
	fi
	if git rev-parse -q --verify "refs/tags/$version" >/dev/null; then
		echo "next-version: $version already exists" >&2
		exit 1
	fi
	if [ -n "$latest" ]; then
		# vX.Y.Z, or the vX.Y.Z a pre-release leads to, must be above the newest release
		core=${version%%-*}
		newest=$(printf '%s\n%s\n' "$latest" "$core" | sort -V | tail -n 1)
		if [ "$core" = "$latest" ] || [ "$newest" != "$core" ]; then
			echo "next-version: $version is not newer than $latest" >&2
			exit 1
		fi
	fi
	echo "$version"
	exit 0
fi

if [ -z "$latest" ]; then
	echo "next-version: no release tags yet; give the first version explicitly" >&2
	exit 1
fi

IFS=. read -r major minor patch <<<"${latest#v}"
case "$bump" in
	major) major=$((major + 1)); minor=0; patch=0 ;;
	minor) minor=$((minor + 1)); patch=0 ;;
	patch) patch=$((patch + 1)) ;;
	*) echo "next-version: bump must be major, minor or patch" >&2; exit 1 ;;
esac

echo "v$major.$minor.$patch"
