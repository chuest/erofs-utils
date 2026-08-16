# Android arm64 build

This directory builds the official erofs-utils sources in this repository
directly for Android.  It does not import a downstream erofs-utils fork or its
build files.

The supported, reproducible configuration is:

- Android NDK `28.2.13676358` (r28c)
- `arm64-v8a`
- Android API 30
- LZ4/LZ4HC v1.10.0 at the commit and source checksums recorded in
  `dependencies.lock.json`
- PIE executables linked to Android's system C runtime

LZ4 and LZ4HC are the only bundled third-party EROFS codecs in this Android
profile. LZMA and Zstd are intentionally unavailable. The official built-in
deflate encoder remains compiled, but optional deflate input decompression is
not enabled. OCI, S3, FUSE, ublk, SELinux labeling, and multithreaded backends
are excluded from this minimal mobile build.

On Windows, run from the repository root:

```powershell
./scripts/build-android.ps1
```

The script verifies the NDK revision, fetches only the locked LZ4 checkout,
validates its compiled source/header and license checksums, builds both
programs, and checks their ELF headers, program headers, and dynamic dependency
tables with the NDK `llvm-readelf`.

Outputs are kept below the ignored scratch directory:

```text
android/.build/arm64-v8a-api30/dist/bin/erofs2tar
android/.build/arm64-v8a-api30/dist/bin/mkfs.erofs
android/.build/arm64-v8a-api30/dist/jniLibs/arm64-v8a/liberofs2tar.so
android/.build/arm64-v8a-api30/dist/jniLibs/arm64-v8a/libmkfs_erofs.so
android/.build/arm64-v8a-api30/dist/licenses/LZ4-LICENSE
android/.build/arm64-v8a-api30/dist/licenses/LZ4-REPOSITORY-NOTICE
android/.build/arm64-v8a-api30/dist/licenses/EROFS-UTILS-COPYING
android/.build/arm64-v8a-api30/dist/licenses/EROFS-UTILS-MIT
android/.build/arm64-v8a-api30/dist/licenses/EROFS-UTILS-GPL-2.0
android/.build/arm64-v8a-api30/dist/SHA256SUMS
```

The `.so` files are byte-for-byte copies of the executables. Their
suffix only lets an APK package them through `jniLibs`; they are programs to be
executed, not shared libraries to load with `System.loadLibrary`.

The programs use Android's `/system/bin/linker64` and system libraries. EROFS
code and the locked LZ4 codec remain linked directly into each executable. This
avoids static-bionic startup failures on current Android releases without
adding any APK-side shared libraries.

For API 30 execution, configure the APK to extract native libraries and launch
the packaged copy from `ApplicationInfo.nativeLibraryDir`. The fake `.so`
layout exists specifically to avoid executing a copied binary from writable
app data.

`SHA256SUMS` covers all distributed paths so application integration can verify
the exact packaged bytes. Each `.so` copy has the same digest as its source
binary. APK releases containing these binaries must include the bundled EROFS
and LZ4 notices; both projects' licensing texts are retained alongside the
executables for clear provenance.

Use `-Clean` to recreate the target build directory.  Dependency and build
scratch data never leaves `android/.deps` and `android/.build`.
