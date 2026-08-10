/* SPDX-License-Identifier: GPL-2.0+ OR MIT */
#ifndef __EROFS_TAR_EXPORT_H
#define __EROFS_TAR_EXPORT_H

#ifdef __cplusplus
extern "C"
{
#endif

#include "internal.h"

/*
 * A streaming USTAR/PAX exporter.  The caller owns both this context and the
 * output descriptor.  No function below closes or seeks the descriptor.
 */
struct erofs_tar_exporter {
	struct erofs_sb_info *sbi;
	u64 sequence;
	int fd;
	int error;
	bool initialized;
	bool finished;
};

/* Initialize @tar and immediately emit the portable global PAX records. */
int erofs_tar_export_init(struct erofs_tar_exporter *tar,
			  struct erofs_sb_info *sbi, int fd);

/*
 * Emit one archive member.  @path and @hardlink_path are normalized archive
 * paths without a leading slash.  Pass NULL for @hardlink_path for the first
 * occurrence of an inode.  Any non-directory inode can subsequently be
 * represented by a USTAR hard-link member.
 */
int erofs_tar_export_write_inode(struct erofs_tar_exporter *tar,
				 const char *path,
				 const char *hardlink_path,
				 struct erofs_inode *inode,
				 bool dump_xattrs);

/* Emit the two zero end-of-archive blocks.  The output fd remains open. */
int erofs_tar_export_finish(struct erofs_tar_exporter *tar);

#ifdef __cplusplus
}
#endif

#endif /* __EROFS_TAR_EXPORT_H */
