# Portable archive fork

This repository is based on the official `erofs-utils` project:

- upstream: <https://github.com/erofs/erofs-utils>
- baseline tag: `v1.9.3`
- baseline commit: `7db78788b000999e2de88decd2ba90654f26171c`

The fork has one deliberately narrow purpose: lossless file-tree transport
without asking the host filesystem to represent EROFS ownership, hard links,
special files, or privileged xattrs.

## Maintained delta

1. `erofs2tar` reads an EROFS image and streams a USTAR/PAX archive.
2. `lib/tar_export.c` provides the reusable archive writer used by the CLI.
3. The existing TAR importer understands three product-independent
   `LIBEROFS.*` records:
   - global `LIBEROFS.uuid` preserves the source filesystem UUID;
   - global `LIBEROFS.archive-version=1` requires both end-of-archive blocks,
     so a partial producer stream is rejected;
   - local `LIBEROFS.filetype=socket` accompanies type flag `s`, since POSIX
     tar has no socket member type.
   The existing GNU type `V` record carries a non-empty filesystem volume
   label without adding another private key.
4. Semantic round-trip tests build an image from an in-memory archive, export
   it, rebuild it, and compare inode groups and metadata.

There is no application workspace layout, state database, synthetic backing
tree, partition naming rule, or product-specific command-line option in this
repository.  Applications are expected to import the archive into whatever
editable model they choose.

## Updating the baseline

Rebase the fork branch onto a reviewed official release, then run the full
round-trip suite.  Conflicts in `lib/tar.c` and `mkfs/main.c` deserve manual
review because those files define the two extension import rules.  A build or
syntax check alone is not sufficient: the accepted result is semantic
equivalence across both archive-to-image-to-archive passes.

The archive preserves file-tree semantics, not physical image layout.  A
rebuild may legitimately choose different NIDs, compressed clusters, shared
xattr placement, block allocation, or other encoder details.
