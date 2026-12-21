#!/bin/sh
# kexts.sh — build this repo's kexts from the data in their directories.
#
# Every top-level directory holding a kext.env is one kext, named after the
# directory (E21 P4, nextbsd-kernel-extensions#3). Nothing about a kext is
# written into the workflow: where its source is, which module it builds from
# and what it bundles are all here, so moving a module's source (E22) changes
# only its kext.env. The directories are seeded by tools/gen-kext-dirs.py from
# data/ and then edited by hand. kext.env is a sh fragment that sets:
#
#   KEXT_NAME           the bundle name, <KEXT_NAME>.kext; must match the directory
#   KEXT_ID             CFBundleIdentifier (E21 D7: org.nextbsd.<group>.<Name>)
#   KEXT_ARCHES         the arches it ships on, e.g. "amd64" or "amd64 arm64"
#   KEXT_MODULE         the sys/modules/<module> directory it is built from (the
#                       build's MODULES_OVERRIDE is the list of these), or
#                       "local": built from this directory's own Makefile (the
#                       net80211 family, the vendored Realtek driver)
#   KEXT_KO             the .ko that module produces
#   KEXT_CATEGORY       the inventory category (hwdriver, netgraph, ...)
#   KEXT_MATCH          "required" for a hardware driver: it must carry a
#                       personality the kernel matches (E21 D12), or the build
#                       fails; "none" for libraries and request-loaded kexts
#   KEXT_PERSONALITIES  optional: "<generator in tools/> <path in the source
#                       tree>" (in the kext's own directory for a "local"
#                       kext), a hand-written generator used instead of the
#                       module's own PNP metadata
#   KEXT_FIRMWARE_PINNED optional: firmware from somewhere other than
#                       linux-firmware, one "<name>|<url>|<sha256>" entry per
#                       file, space-separated. <url> must name an immutable
#                       revision (a commit, not a branch) and the download must
#                       match <sha256>, or the build fails. <name> is where it
#                       lands under Contents/Resources/firmware and may carry a
#                       subdirectory (brcm/BCM4345C0.hcd)
#   KEXT_FIRMWARE_LOCAL optional: files kept in the kext's own directory (a
#                       licence text no upstream ships), space-separated,
#                       copied flat into Contents/Resources/firmware
#   KEXT_REQUIRED       optional: OSBundleRequired, for a kext that must be
#                       loaded before root is mounted (Root, Local-Root, ...).
#                       Empty for every kext today; a ZFS-root kext would set
#                       Root, for the loader to preload it (#4)
#   KEXT_FIRMWARE       optional: firmware bundled into Contents/Resources/
#                       firmware, from linux-firmware at $LINUX_FIRMWARE_TAG.
#                       A list of "[<subdir>=]<path>" entries: <path> is a
#                       directory, whose contents are copied in flat, or a
#                       file or a file glob (intel/ibt-*), whose matches are
#                       copied in; <subdir>, when given, puts them in
#                       firmware/<subdir>/. linux-firmware's WHENCE Link:
#                       names that fall under <path> are copied in too, as
#                       files, since its copy-firmware.sh creates them only at
#                       install. E.g. "intel/iwlwifi LICENCE.iwlwifi_firmware",
#                       or "intel=intel/ibt-* intel=LICENCE.ibt_firmware"
#
# Personalities and OSBundleLibraries otherwise come from the module itself:
# `inputs` records each .ko's metadata with kldxref, and `wrap` turns it into
# Info.plist entries with tools/kext-meta.py (E21 #4).
#
# usage:
#   kexts.sh modules <arch>
#       print the MODULES_OVERRIDE list for <arch> (sys/modules kexts)
#   kexts.sh local <arch>
#       print the directories built from their own Makefile for <arch>
#   kexts.sh inputs <arch> <srcdir> <objdir> <out>
#       copy each kext's .ko from the obj tree, record its metadata with
#       $KLDXREF (when set), and run any hand-written personality generator,
#       into <out>/<KEXT_NAME>/ (in the toolchain container)
#   kexts.sh wrap <arch> <inputs> <out>
#       wrap each into <out>/<KEXT_NAME>.kext with its personalities,
#       dependencies, provided module names and firmware, and stamp every kext with
#       <inputs>/KERNEL-ABI-VERSION as NBSDKernelABIVersion (nextbsd-kernel#376)
#       and <inputs>/KERNEL-BUILD-ID as the legacy NBSDKernelBuildID
#       (nextbsd-kernel#326). Every MODULE_DEPEND
#       must be met by a kext in the set or by the kernel
#       (<inputs>/kernel.modules, from the kernel SDK). Also writes the
#       codeless System.kext (org.nextbsd.kernel) describing that kernel,
#       from <inputs>/kernel.modules and kernel.version (#5)
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(dirname "$HERE")

die() { echo "ERROR: $*" >&2; exit 1; }

# sha256 <file>: its SHA-256 in hex (Linux CI or a BSD host).
sha256() {
	if command -v sha256sum >/dev/null 2>&1; then
		sha256sum "$1" | cut -d' ' -f1
	else
		command sha256 -q "$1"
	fi
}

# load <dir>: read <dir>/kext.env into KEXT_* and check it.
load() {
	KEXT_NAME= KEXT_ID= KEXT_ARCHES= KEXT_MODULE= KEXT_KO= KEXT_CATEGORY=
	KEXT_MATCH=none KEXT_PERSONALITIES= KEXT_FIRMWARE= KEXT_REQUIRED=
	KEXT_FIRMWARE_PINNED= KEXT_FIRMWARE_LOCAL=
	. "$1/kext.env"
	for _v in KEXT_NAME KEXT_ID KEXT_ARCHES KEXT_MODULE KEXT_KO; do
		eval "_x=\${$_v}"
		[ -n "$_x" ] || die "$1/kext.env: $_v is not set"
	done
	[ "$(basename "$1")" = "$KEXT_NAME" ] || die "$1/kext.env: KEXT_NAME $KEXT_NAME does not match its directory"
}

# kexts <arch>: the kext directories that ship on <arch>.
kexts() {
	for _f in "$ROOT"/*/kext.env; do
		[ -f "$_f" ] || continue
		_d=$(dirname "$_f")
		( load "$_d"; case " $KEXT_ARCHES " in *" $1 "*) echo "$_d" ;; esac )
	done
}

cmd=${1:-}; [ $# -ge 2 ] || die "usage: kexts.sh modules|local|inputs|wrap <arch> ..."
arch=$2
dirs=$(kexts "$arch")
[ -n "$dirs" ] || die "no kext ships on $arch"

case "$cmd" in
modules)
	for d in $dirs; do ( load "$d"; [ "$KEXT_MODULE" = local ] || echo "$KEXT_MODULE" ); done |
	    sort -u | tr '\n' ' ' | sed 's/ $//'
	echo
	;;
local)
	for d in $dirs; do ( load "$d"; [ "$KEXT_MODULE" != local ] || echo "$d" ); done
	;;
inputs)
	[ $# -eq 5 ] || die "usage: kexts.sh inputs <arch> <srcdir> <objdir> <out>"
	src=$3; obj=$4; out=$5
	missing=$(mktemp)
	for d in $dirs; do
		(
		load "$d"
		if [ "$KEXT_MODULE" = local ]; then
			# An out-of-tree build leaves its objects beside the source.
			ko=$(find "$d" "$obj" -type f -name "$KEXT_KO" -path "*/$KEXT_NAME/*" 2>/dev/null | head -1)
		else
			ko=$(find "$obj" -type f -name "$KEXT_KO" -path "*/modules/$KEXT_MODULE/*" | head -1)
			[ -n "$ko" ] || ko=$(find "$obj" -type f -name "$KEXT_KO" -path '*/modules/*' | head -1)
		fi
		if [ -z "$ko" ]; then
			echo "$KEXT_NAME ($KEXT_MODULE/$KEXT_KO)" >> "$missing"
			exit 0
		fi
		mkdir -p "$out/$KEXT_NAME"
		cp "$ko" "$out/$KEXT_NAME/"
		echo "$KEXT_ID" > "$out/$KEXT_NAME/kext.id"
		if [ -n "${KLDXREF:-}" ]; then
			# -d prints the module and dependency records but only the
			# header of each PNP table; the entries are printed (at -v -v)
			# only while kldxref writes a hints file, so it does both,
			# the second on a scratch directory holding just this module.
			x=$(mktemp -d)
			cp "$ko" "$x/"
			{
				"$KLDXREF" -d "$out/$KEXT_NAME/$KEXT_KO"
				"$KLDXREF" -v -v "$x"
			} > "$out/$KEXT_NAME/$KEXT_NAME.kldxref" 2>&1 ||
			    die "$KEXT_NAME: kldxref failed"
		fi
		if [ -n "$KEXT_PERSONALITIES" ]; then
			set -- $KEXT_PERSONALITIES
			# A kext built from its own Makefile names a file of its own.
			base=$src
			[ "$KEXT_MODULE" != local ] || base=$d
			[ -e "$base/$2" ] || die "$KEXT_NAME: $2 not in $base"
			sh "$HERE/$1" "$base/$2" "$KEXT_ID" "$KEXT_NAME" > "$out/$KEXT_NAME/$KEXT_NAME.iokitpersonalities"
		fi
		)
	done
	if [ -s "$missing" ]; then
		echo "ERROR: $(wc -l < "$missing" | tr -d ' ') kext module(s) were not built for $arch:" >&2
		sed 's/^/  /' "$missing" >&2
		exit 1
	fi
	echo "inputs: $(ls "$out" | wc -l | tr -d ' ') kexts for $arch"
	;;
wrap)
	[ $# -eq 4 ] || die "usage: kexts.sh wrap <arch> <inputs> <out>"
	in=$3; out=$4
	kbid=$(cat "$in/KERNEL-BUILD-ID") || die "no $in/KERNEL-BUILD-ID"
	[ -n "$kbid" ] || die "$in/KERNEL-BUILD-ID is empty"
	kabi=$(cat "$in/KERNEL-ABI-VERSION") || die "no $in/KERNEL-ABI-VERSION"
	[ -n "$kabi" ] || die "$in/KERNEL-ABI-VERSION is empty"
	mkdir -p "$out"
	# One sparse linux-firmware checkout for every kext that bundles firmware:
	# each entry's path, anchored at the top (a glob stays a glob), and WHENCE.
	fw_paths=$(for d in $dirs; do ( load "$d"; set -f
		for e in $KEXT_FIRMWARE; do echo "/${e#*=}"; done ); done | sort -u | tr '\n' ' ')
	lf=$(mktemp -d)
	if [ -n "$(echo $fw_paths)" ]; then
		: "${LINUX_FIRMWARE_TAG:?LINUX_FIRMWARE_TAG is not set}"
		git clone -q --depth 1 --branch "$LINUX_FIRMWARE_TAG" --filter=blob:none --sparse \
			https://gitlab.com/kernel-firmware/linux-firmware.git "$lf/lf"
		( cd "$lf/lf" && set -f && git sparse-checkout set --no-cone $fw_paths /WHENCE )
	fi
	nomatch=$(mktemp); nodep=$(mktemp)
	[ -s "$in/kernel.modules" ] || die "no $in/kernel.modules (the kernel SDK's, nextbsd-kernel#362)"
	export KERNEL_MODULES="$in/kernel.modules"
	for d in $dirs; do
		(
		load "$d"
		set --
		pers="$in/$KEXT_NAME/$KEXT_NAME.iokitpersonalities"
		libs=""
		if [ -f "$in/$KEXT_NAME/$KEXT_NAME.kldxref" ]; then
			# Generated: dependencies always, personalities unless a
			# hand-written generator already produced them.
			gen="$in/$KEXT_NAME/$KEXT_NAME.generated"
			mods="$in/$KEXT_NAME/$KEXT_NAME.modules"
			libs=$(python3 "$HERE/kext-meta.py" "$in" "$KEXT_NAME" "$gen" "$mods" 2>> "$nodep") || [ $? -eq 3 ] ||
			    die "$KEXT_NAME: kext-meta.py failed"
			[ -s "$pers" ] || { [ ! -s "$gen" ] || cp "$gen" "$pers"; }
			for m in $(cat "$mods"); do set -- "$@" -m "$m"; done
		fi
		for l in $libs; do set -- "$@" -l "$l"; done
		if [ -s "$pers" ]; then
			set -- "$@" -p "$pers"
		elif [ "$KEXT_MATCH" = required ]; then
			echo "$KEXT_NAME ($KEXT_KO)" >> "$nomatch"
		fi
		if [ -n "$KEXT_FIRMWARE" ]; then
			# A private tree, laid out as Resources/firmware will be.
			fw="$lf/fw-$KEXT_NAME"
			mkdir -p "$fw"
			set -f
			for e in $KEXT_FIRMWARE; do
				sub=; path=$e
				case "$e" in *=*) sub=${e%%=*}; path=${e#*=} ;; esac
				dst="$fw${sub:+/$sub}"
				mkdir -p "$dst"
				set +f
				n=0
				for m in "$lf/lf/"$path; do
					[ -e "$m" ] || continue
					if [ -d "$m" ]; then
						cp -RL "$m"/. "$dst/"
					else
						cp -L "$m" "$dst/"
					fi
					n=$((n + 1))
				done
				set -f
				[ "$n" -gt 0 ] || die "$KEXT_NAME: linux-firmware $LINUX_FIRMWARE_TAG has no $path"
				# WHENCE's Link: names under <path>, each a copy of its target.
				[ -d "$lf/lf/$path" ] && pat="$path/*" || pat=$path
				sed -n 's/^Link: \([^ ]*\) -> \([^ ]*\)$/\1 \2/p' "$lf/lf/WHENCE" |
				while read -r link target; do
					case "$link" in $pat) ;; *) continue ;; esac
					t="$lf/lf/$(dirname "$link")/$target"
					[ -f "$t" ] || die "$KEXT_NAME: WHENCE links $link to $target, which is not in $path"
					cp -L "$t" "$dst/$(basename "$link")"
				done
			done
			set +f
		fi
		if [ -n "$KEXT_FIRMWARE_PINNED" ]; then
			fw="$lf/fw-$KEXT_NAME"
			for e in $KEXT_FIRMWARE_PINNED; do
				name=${e%%|*}; rest=${e#*|}
				url=${rest%%|*}; sum=${rest#*|}
				[ -n "$name" ] && [ -n "$url" ] && [ -n "$sum" ] && [ "$sum" != "$rest" ] ||
				    die "$KEXT_NAME: bad KEXT_FIRMWARE_PINNED entry $e"
				mkdir -p "$(dirname "$fw/$name")"
				curl -fsSL --retry 3 -o "$fw/$name" "$url" ||
				    die "$KEXT_NAME: cannot fetch $url"
				got=$(sha256 "$fw/$name")
				[ "$got" = "$sum" ] ||
				    die "$KEXT_NAME: $name is $got, expected $sum ($url)"
			done
		fi
		if [ -n "$KEXT_FIRMWARE_LOCAL" ]; then
			fw="$lf/fw-$KEXT_NAME"
			mkdir -p "$fw"
			for e in $KEXT_FIRMWARE_LOCAL; do
				[ -f "$d/$e" ] || die "$KEXT_NAME: $d/$e is not a file"
				cp "$d/$e" "$fw/"
			done
		fi
		if [ -n "$KEXT_FIRMWARE$KEXT_FIRMWARE_PINNED$KEXT_FIRMWARE_LOCAL" ]; then
			echo "$KEXT_NAME: firmware $(du -sk "$fw" | cut -f1) KB" >&2
			set -- "$@" -f "$fw"
		fi
		[ -z "$KEXT_REQUIRED" ] || set -- "$@" -r "$KEXT_REQUIRED"
		sh "$HERE/ko2kext.sh" -o "$out" "$@" "$in/$KEXT_NAME/$KEXT_KO" "$KEXT_NAME" "$KEXT_ID" > /dev/null
		)
	done
	if [ -s "$nodep" ]; then
		echo "ERROR: kext(s) on $arch need a module nothing provides; kldload would refuse them:" >&2
		sed 's/^/  /' "$nodep" >&2
		echo "  Convert the provider too, or hold the kext back in data/decisions.tsv." >&2
		exit 1
	fi
	# E21 D12: a hardware driver ships as a kext only if it autoloads.
	if [ -s "$nomatch" ]; then
		echo "ERROR: $(wc -l < "$nomatch" | tr -d ' ') hardware kext(s) on $arch carry no personality the kernel can match (E21 D12):" >&2
		sed 's/^/  /' "$nomatch" >&2
		echo "  Add a personality, or hold the driver back in data/decisions.tsv." >&2
		exit 1
	fi
	# The kernel itself, as Darwin's System.kext describes it: codeless,
	# OSKernelResource, the built-in modules, the kernel version and its ABI.
	python3 "$HERE/gen-system-kext.py" "$in" "$out" || die "gen-system-kext.py failed"
	echo "wrap: $(ls -d "$out"/*.kext | wc -l | tr -d ' ') kexts for $arch"
	python3 "$HERE/stamp-kernel-abi.py" "$kabi" "$kbid" "$out"
	;;
*)
	die "unknown command $cmd"
	;;
esac
