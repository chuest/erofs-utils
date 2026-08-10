# Portable EROFS export

`erofs2tar` serializes an EROFS file tree without materializing it on the host.
The output is a streaming POSIX ustar archive with PAX extended headers.  The
tool never calls host `link`, `symlink`, `mknod`, `chown`, or `setxattr`, so the
export itself needs no elevated privileges.

This format preserves filesystem-tree semantics.  It does not promise a
byte-identical rebuilt image: compression layout, physical blocks, NIDs,
shared-xattr layout, and other encoder choices can change.

The source filesystem UUID and volume label are preserved as archive-level
metadata.  A non-empty label uses the GNU volume-header record already
understood by the upstream TAR importer.

## Command line

```text
erofs2tar [OPTIONS] IMAGE

  -o, --output=FILE   write FILE; `-` means stdout and is the default
  -f, --force         replace an existing regular output file
  -d N                set diagnostic level from 0 through 9
      --device=FILE   add a blob device, in image order; repeatable
      --offset=BYTES  skip bytes before the EROFS image
      --no-sbcrc      bypass superblock checksum verification
      --no-xattrs     deliberately omit extended attributes
  -V, --version
  -h, --help
```

Named output files are created exclusively unless `--force` is selected.  The
tool rejects an output file which resolves to the input image.  A failed export
does not write the two zero blocks which mark a complete tar archive.

## Entry mapping

| EROFS inode | Archive representation |
| --- | --- |
| root directory | explicit `.` directory member |
| regular file | ustar type `0`, followed by streamed file data |
| directory | type `5`, emitted before its children |
| symbolic link | type `2` plus `linkpath` when needed |
| hard-link alias | type `1`, referring to the first path for that NID |
| character device | type `3` with major and minor |
| block device | type `4` with major and minor |
| FIFO | type `6` |
| socket | type `s` plus `LIBEROFS.filetype=socket` |

A GNU type `V` metadata record carries a non-empty EROFS volume label.  It is
not a file-tree member.

Every non-directory hard-link group is checked after traversal.  The number of
paths encountered must equal the source inode's `i_nlink`; an incomplete or
inconsistent image fails instead of silently producing a lossy archive.

## PAX metadata

Local PAX headers carry values which ustar cannot represent exactly:

- `path` and `linkpath`;
- unsigned 32-bit UID and GID;
- 64-bit file size;
- signed modification time with exactly nine fractional digits;
- `LIBARCHIVE.xattr.<encoded-name>=<base64-value>` for every VFS-named xattr
  exposed by liberos;
- `LIBEROFS.filetype=socket` for the socket extension.

Xattr names are percent-encoded byte by byte.  Values use standard RFC 4648
base64, including padding.  Empty and binary values are preserved.

The first record is a global PAX header containing:

```text
LIBEROFS.uuid=xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx
LIBEROFS.archive-version=1
```

Versioned portable archives require the standard two zero end-of-archive
blocks.  This lets `mkfs.erofs` reject a producer that stopped after emitting
only part of a stream instead of silently building a partial filesystem.
Archive versions other than `1` are rejected rather than guessed.

This repository's `mkfs.erofs --tar` recognizes these fields.  A command-line
`-U clear`, `-U random`, or `-U <uuid>` always has higher priority.

Unknown PAX implementations safely ignore `LIBEROFS.*`.  The nonstandard
socket type flag prevents an older reader from silently treating a socket as a
regular file.

## Round trip

```sh
erofs2tar -o partition.tar partition.img
mkfs.erofs --tar=f -zlz4hc rebuilt.img < partition.tar
```

The pipeline can be streamed without an intermediate archive:

```sh
set -o pipefail
erofs2tar partition.img | mkfs.erofs --tar=f -zlz4hc rebuilt.img
```

Diagnostics are written to stderr.  Standard output contains only archive
bytes even at high debug levels; progress output is disabled by `erofs2tar`.
The caller must propagate both process exit codes (for example with Bash
`pipefail`, or by waiting for both child processes in an application).  An
invalid input image can make the producer fail before the archive version
marker exists, while the TAR importer intentionally remains compatible with
legacy empty streams.

## Intentional boundaries

- `--no-xattrs` is lossy and opt-in.
- Raw EROFS xattr indexes which have no VFS name are outside the libarchive
  convention.  Every VFS-named attribute reported by liberos is exported;
  failure to list, read, encode, or allocate one aborts the archive.
- Extra-device images require matching `--device` arguments.
- Rebuilding selects compression, block size, fragments, and deduplication via
  normal `mkfs.erofs` options; those are not file-tree metadata.
