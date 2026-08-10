# SPDX-License-Identifier: MIT

ACLOCAL_AMFLAGS = -I m4

EXTRA_DIST = \
	.github/workflows/portable-tar.yml \
	LICENSES/GPL-2.0 \
	LICENSES/MIT \
	VERSION \
	android/CMakeLists.txt \
	android/README.md \
	android/config.h.in \
	android/dependencies.lock.json \
	docs/PORTABLE_FORK.md \
	docs/erofs-export-tar.md \
	scripts/build-android.ps1

SUBDIRS = man lib mkfs dump fsck erofs2tar tests
if ENABLE_FUSE
SUBDIRS += fuse
endif
SUBDIRS += mount contrib
