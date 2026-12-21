#!/bin/sh
#
# Copyright (c) 2026 Simon Peter
#
# SPDX-License-Identifier: BSD-2-Clause
#
# gen-resources-personality.sh - emit an IOKitPersonalities block that loads a
# kext with no hardware as soon as kextd pushes the catalogue at boot.
#
# Darwin loads such kexts through a personality on IOResources, the provider
# that is always there. NextBSD's kextd pushes these as a resources:<bundle ID>
# match string that the kernel matches at once (nextbsd/nextbsd-kernel#486,
# nextbsd/nextbsd-userland#781). OSKext validation requires IOClass, so the
# kext name is used, as for the other generated personalities.
#
# usage: gen-resources-personality.sh <source file> <bundle-id> <ioclass>
#   <source file> only has to exist: it ties the personality to the kext's
#   own code, the way the other generators read theirs.
# Output (stdout): a complete <key>IOKitPersonalities</key><dict>...</dict>
# block for ko2kext.sh -p.
set -eu

[ $# -eq 3 ] || { echo "usage: gen-resources-personality.sh <source file> <bundle-id> <ioclass>" >&2; exit 1; }
SRC="$1"; BUNDLE_ID="$2"; IOCLASS="$3"
[ -f "$SRC" ] || { echo "gen-resources-personality: no such file: $SRC" >&2; exit 1; }

cat <<PLIST
	<key>IOKitPersonalities</key>
	<dict>
		<key>${IOCLASS}</key>
		<dict>
			<key>CFBundleIdentifier</key>
			<string>${BUNDLE_ID}</string>
			<key>IOClass</key>
			<string>${IOCLASS}</string>
			<key>IOProviderClass</key>
			<string>IOResources</string>
			<key>IOResourceMatch</key>
			<string>IOKit</string>
		</dict>
	</dict>
PLIST

echo "gen-resources-personality: ${IOCLASS} loads on IOResources ($(basename "$SRC"))" >&2
