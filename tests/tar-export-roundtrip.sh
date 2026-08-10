#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

python=${PYTHON:-python3}
top_build=${abs_top_builddir:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}
top_source=${abs_top_srcdir:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}
mkfs_erofs="$top_build/mkfs/mkfs.erofs"
fsck_erofs="$top_build/fsck/fsck.erofs"
erofs2tar="$top_build/erofs2tar/erofs2tar"
semantics="$top_source/tests/tar_semantics.py"
compression=${EROFS_TEST_COMPRESSION:-}

for executable in "$mkfs_erofs" "$fsck_erofs" "$erofs2tar"; do
	if test ! -x "$executable"; then
		echo "missing test executable: $executable" >&2
		exit 99
	fi
done

workdir=$(mktemp -d "${TMPDIR:-/tmp}/erofs-tar-roundtrip.XXXXXX")
trap 'rm -rf "$workdir"' EXIT HUP INT TERM

fixture="$workdir/fixture.tar"
image1="$workdir/first.erofs"
export1="$workdir/first.tar"
image2="$workdir/second.erofs"
export2="$workdir/second.tar"
force_output="$workdir/force.tar"
same_file="$workdir/same.erofs"
label_fixture="$workdir/label-fixture.tar"
label_image="$workdir/label.erofs"
label_export="$workdir/label.tar"
no_eot="$workdir/no-eot.tar"
one_eot="$workdir/one-eot.tar"
short_global="$workdir/short-global-pax.tar"

build_image()
{
	output=$1
	input=$2
	label=${3:-}
	if test -n "$compression"; then
		if test -n "$label"; then
			"$mkfs_erofs" --quiet --tar=f -L "$label" "$compression" "$output" < "$input"
		else
			"$mkfs_erofs" --quiet --tar=f "$compression" "$output" < "$input"
		fi
	else
		if test -n "$label"; then
			"$mkfs_erofs" --quiet --tar=f -L "$label" "$output" < "$input"
		else
			"$mkfs_erofs" --quiet --tar=f "$output" < "$input"
		fi
	fi
}

"$python" "$semantics" create "$fixture"
"$python" "$semantics" compare "$fixture" "$fixture"

build_image "$image1" "$fixture"
"$fsck_erofs" "$image1" >/dev/null

# Default output is stdout.  A semantic tar parse also proves stdout was not
# prefixed with diagnostics or progress text.
"$erofs2tar" "$image1" > "$export1" 2> "$workdir/first.stderr"
"$python" "$semantics" compare "$fixture" "$export1"

build_image "$image2" "$export1"
"$fsck_erofs" "$image2" >/dev/null
"$erofs2tar" "$image2" > "$export2" 2> "$workdir/second.stderr"
"$python" "$semantics" compare "$fixture" "$export2"
"$python" "$semantics" compare "$export1" "$export2"

# Explicit CLI metadata must take precedence over the source archive.  This
# also protects incremental/rebuild callers after reading an existing image.
"$python" "$semantics" create "$label_fixture" --volume-label explicit-label
build_image "$label_image" "$fixture" explicit-label
"$erofs2tar" "$label_image" > "$label_export" 2> "$workdir/label.stderr"
"$python" "$semantics" compare "$label_fixture" "$label_export"

# Portable streams are transactional: missing either of the two end markers
# means the producer failed and must never yield a successful partial image.
"$python" "$semantics" strip-eot "$fixture" "$no_eot"
"$python" "$semantics" strip-eot "$fixture" "$one_eot" --zero-blocks 1
if build_image "$workdir/no-eot.erofs" "$no_eot"; then
	echo "mkfs.erofs unexpectedly accepted a portable archive without EOT" >&2
	exit 1
fi
if build_image "$workdir/one-eot.erofs" "$one_eot"; then
	echo "mkfs.erofs unexpectedly accepted a portable archive with one EOT block" >&2
	exit 1
fi
"$python" "$semantics" truncate-prefix "$fixture" "$short_global" 520
if build_image "$workdir/short-global.erofs" "$short_global"; then
	echo "mkfs.erofs unexpectedly accepted a truncated global PAX body" >&2
	exit 1
fi

# Named outputs are exclusive by default and --force opts into replacement.
printf '%s\n' 'do not replace without --force' > "$force_output"
cp "$force_output" "$workdir/sentinel"
if "$erofs2tar" -o "$force_output" "$image1" > "$workdir/exclusive.stdout" 2> "$workdir/exclusive.stderr"; then
	echo "erofs2tar unexpectedly replaced an existing output" >&2
	exit 1
fi
cmp "$workdir/sentinel" "$force_output"
"$erofs2tar" --force -o "$force_output" "$image1" 2> "$workdir/force.stderr"
"$python" "$semantics" compare "$fixture" "$force_output"

# Even --force must reject an output path which names the input image, and it
# must do so before truncating the image.
cp "$image1" "$same_file"
if "$erofs2tar" --force -o "$same_file" "$same_file" > "$workdir/same.stdout" 2> "$workdir/same.stderr"; then
	echo "erofs2tar unexpectedly accepted identical input and output" >&2
	exit 1
fi
cmp "$image1" "$same_file"
