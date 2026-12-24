#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
#
# Download ps5-payload-sdk into vendor/sdk-dl/, where the Makefiles expect it.
# The SDK is not kept in this repository: it is a separate GPL-3.0-or-later
# project, https://github.com/ps5-payload-dev/sdk

set -euo pipefail

VERSION=v0.50
SHA256=2993a69e52fea04a32bf1753318fc60b3f918ab635bdf946870e7d1849557bb2
URL=https://github.com/ps5-payload-dev/sdk/releases/download/$VERSION/ps5-payload-sdk.zip

dest="$(cd "$(dirname "$0")/.." && pwd)/vendor/sdk-dl"

if [ -e "$dest/ps5-payload-sdk/toolchain/prospero.mk" ]; then
    echo "ps5-payload-sdk is already in $dest"
    exit 0
fi

mkdir -p "$dest"
zip="$dest/ps5-payload-sdk.zip"

echo "downloading ps5-payload-sdk $VERSION"
curl --fail --location --silent --show-error --output "$zip" "$URL"

if ! echo "$SHA256  $zip" | sha256sum --check --status; then
    echo "checksum mismatch for $zip: not unpacking it" >&2
    exit 1
fi

unzip -q -o "$zip" -d "$dest"
echo "ps5-payload-sdk $VERSION unpacked in $dest/ps5-payload-sdk"
