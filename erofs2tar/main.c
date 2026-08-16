// SPDX-License-Identifier: MIT
/*
 * Rootless EROFS to POSIX PAX archive exporter.
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "erofs/dir.h"
#include "erofs/inode.h"
#include "erofs/print.h"
#include "erofs/tar_export.h"
#include "erofs/xattr.h"

#define EROFS2TAR_NID_HASHSIZE	16384

enum {
	EROFS2TAR_OPT_DEVICE = 512,
	EROFS2TAR_OPT_OFFSET,
	EROFS2TAR_OPT_NO_SBCRC,
	EROFS2TAR_OPT_NO_XATTRS,
};

struct erofs2tar_cfg {
	const char *output;
	bool force;
	bool no_sbcrc;
	bool dump_xattrs;
};

struct erofs2tar_inode_entry {
	struct list_head list;
	erofs_nid_t nid;
	u32 expected_nlink;
	u32 seen;
	bool is_dir;
	char *path;
};

struct erofs2tar_work_item {
	struct erofs2tar_work_item *next;
	erofs_nid_t pnid;
	erofs_nid_t nid;
	u8 expected_ftype;
	char path[];
};

struct erofs2tar_ctx {
	struct erofs_tar_exporter tar;
	struct list_head inode_hash[EROFS2TAR_NID_HASHSIZE];
	bool dump_xattrs;
};

struct erofs2tar_collect_ctx {
	struct erofs_dir_context ctx;
	const char *parent_path;
	struct erofs2tar_work_item *head;
	struct erofs2tar_work_item *tail;
};

static const struct option long_options[] = {
	{"help", no_argument, NULL, 'h'},
	{"version", no_argument, NULL, 'V'},
	{"output", required_argument, NULL, 'o'},
	{"force", no_argument, NULL, 'f'},
	{"device", required_argument, NULL, EROFS2TAR_OPT_DEVICE},
	{"offset", required_argument, NULL, EROFS2TAR_OPT_OFFSET},
	{"no-sbcrc", no_argument, NULL, EROFS2TAR_OPT_NO_SBCRC},
	{"no-xattrs", no_argument, NULL, EROFS2TAR_OPT_NO_XATTRS},
	{NULL, 0, NULL, 0},
};

static void erofs2tar_usage(FILE *f, const char *program)
{
	fprintf(f,
		"Usage: %s [OPTIONS] IMAGE\n"
		"Export an EROFS filesystem as a rootless POSIX PAX archive.\n\n"
		" -o, --output=FILE       write the archive to FILE ('-' for stdout; default '-')\n"
		" -f, --force             replace an existing regular output file\n"
		"     --device=FILE       specify an extra blob device (repeatable)\n"
		"     --offset=BYTES      skip BYTES at the beginning of IMAGE\n"
		"     --no-sbcrc          bypass superblock checksum verification\n"
		"     --no-xattrs         omit extended attributes from the archive\n"
		" -d N                   set output verbosity (0-9)\n"
		" -V, --version           print the version number and exit\n"
		" -h, --help              display this help and exit\n",
		program);
}

static void erofs2tar_print_version(void)
{
	printf("erofs2tar (erofs-utils) %s\n", cfg.c_version);
}

/* Returns 1 when help/version was printed, 0 on success, or a negative errno. */
static int erofs2tar_parse_options(int argc, char **argv,
				   struct erofs2tar_cfg *ecfg)
{
	bool output_seen = false;
	int opt;

	while ((opt = getopt_long(argc, argv, "Vhfd:o:", long_options, NULL)) != -1) {
		switch (opt) {
		case 'V':
			erofs2tar_print_version();
			return 1;
		case 'h':
			erofs2tar_usage(stdout, argv[0]);
			return 1;
		case 'd': {
			char *end;
			long level;

			errno = 0;
			level = strtol(optarg, &end, 10);
			if (errno || end == optarg || *end ||
			    level < EROFS_MSG_MIN || level > EROFS_MSG_MAX) {
				erofs_err("invalid debug level: %s", optarg);
				return -EINVAL;
			}
			cfg.c_dbg_lvl = level;
			break;
		}
		case 'o':
			if (output_seen || !optarg[0]) {
				erofs_err("invalid or repeated --output option");
				return -EINVAL;
			}
			ecfg->output = optarg;
			output_seen = true;
			break;
		case 'f':
			ecfg->force = true;
			break;
		case EROFS2TAR_OPT_DEVICE:
			if (g_sbi.nblobs >= ARRAY_SIZE(g_sbi.blobfd)) {
				erofs_err("too many extra devices");
				return -E2BIG;
			}
			opt = erofs_blob_open_ro(&g_sbi, optarg);
			if (opt)
				return opt;
			++g_sbi.extra_devices;
			break;
		case EROFS2TAR_OPT_OFFSET: {
			char *end;
			unsigned long long offset;

			errno = 0;
			offset = strtoull(optarg, &end, 0);
			if (errno || end == optarg || *end || optarg[0] == '-') {
				erofs_err("invalid disk offset: %s", optarg);
				return -EINVAL;
			}
			g_sbi.bdev.offset = offset;
			break;
		}
		case EROFS2TAR_OPT_NO_SBCRC:
			ecfg->no_sbcrc = true;
			break;
		case EROFS2TAR_OPT_NO_XATTRS:
			ecfg->dump_xattrs = false;
			break;
		default:
			return -EINVAL;
		}
	}

	if (ecfg->force && !strcmp(ecfg->output, "-")) {
		erofs_err("--force requires a named output file");
		return -EINVAL;
	}
	if (optind >= argc) {
		erofs_err("missing IMAGE argument");
		return -EINVAL;
	}
	if (optind + 1 != argc) {
		erofs_err("unexpected argument: %s", argv[optind + 1]);
		return -EINVAL;
	}

	cfg.c_img_path = strdup(argv[optind]);
	if (!cfg.c_img_path)
		return -ENOMEM;
	return 0;
}

static bool erofs2tar_same_inode(const struct stat *a, const struct stat *b)
{
	return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static int erofs2tar_output_matches_input(int fd)
{
	struct stat output_st, input_st;
	unsigned int i;

	if (fstat(fd, &output_st) < 0)
		return -errno;
	if (fstat(g_sbi.bdev.fd, &input_st) < 0)
		return -errno;
	if (erofs2tar_same_inode(&output_st, &input_st))
		return -EINVAL;

	for (i = 0; i < g_sbi.nblobs; ++i) {
		if (fstat(g_sbi.blobfd[i], &input_st) < 0)
			return -errno;
		if (erofs2tar_same_inode(&output_st, &input_st))
			return -EINVAL;
	}
	return 0;
}

static int erofs2tar_open_output(const struct erofs2tar_cfg *ecfg)
{
	int fd, flags, ret;

	if (!strcmp(ecfg->output, "-")) {
		ret = erofs2tar_output_matches_input(STDOUT_FILENO);
		if (ret == -EINVAL)
			erofs_err("refusing to write the archive over an input image");
		else if (ret)
			erofs_err("failed to inspect stdout: %s", erofs_strerror(ret));
		return ret ? ret : STDOUT_FILENO;
	}

	flags = O_WRONLY | O_CREAT | O_BINARY;
#ifdef O_CLOEXEC
	flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
	flags |= O_NOFOLLOW;
#endif
	if (!ecfg->force)
		flags |= O_EXCL;

	fd = open(ecfg->output, flags, 0644);
	if (fd < 0) {
		erofs_err("failed to open output %s: %s", ecfg->output,
			  strerror(errno));
		return -errno;
	}

	ret = erofs2tar_output_matches_input(fd);
	if (ret == -EINVAL) {
		erofs_err("refusing to write the archive over an input image");
		goto err_close;
	} else if (ret) {
		erofs_err("failed to inspect output %s: %s", ecfg->output,
			  erofs_strerror(ret));
		goto err_close;
	}

	if (ecfg->force) {
		struct stat st;

		if (fstat(fd, &st) < 0) {
			ret = -errno;
			goto err_close;
		}
		if (!S_ISREG(st.st_mode)) {
			erofs_err("--force output is not a regular file: %s",
				  ecfg->output);
			ret = -EINVAL;
			goto err_close;
		}
		if (ftruncate(fd, 0) < 0) {
			ret = -errno;
			erofs_err("failed to truncate output %s: %s",
				  ecfg->output, strerror(errno));
			goto err_close;
		}
	}
	return fd;

err_close:
	close(fd);
	return ret;
}

static unsigned int erofs2tar_nid_hash(erofs_nid_t nid)
{
	return nid % EROFS2TAR_NID_HASHSIZE;
}

static void erofs2tar_inode_hash_init(struct erofs2tar_ctx *ctx)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ctx->inode_hash); ++i)
		init_list_head(&ctx->inode_hash[i]);
}

static struct erofs2tar_inode_entry *
erofs2tar_inode_find(struct erofs2tar_ctx *ctx, erofs_nid_t nid)
{
	struct list_head *head = &ctx->inode_hash[erofs2tar_nid_hash(nid)];
	struct erofs2tar_inode_entry *entry;

	list_for_each_entry(entry, head, list)
		if (entry->nid == nid)
			return entry;
	return NULL;
}

static int erofs2tar_inode_insert(struct erofs2tar_ctx *ctx,
				  struct erofs_inode *inode, const char *path,
				  bool is_dir,
				  struct erofs2tar_inode_entry **entryp)
{
	struct erofs2tar_inode_entry *entry;

	entry = calloc(1, sizeof(*entry));
	if (!entry)
		return -ENOMEM;
	entry->path = strdup(path);
	if (!entry->path) {
		free(entry);
		return -ENOMEM;
	}
	entry->nid = inode->nid;
	entry->is_dir = is_dir;
	entry->expected_nlink = is_dir ? 0 : inode->i_nlink;
	entry->seen = 1;
	list_add_tail(&entry->list,
		      &ctx->inode_hash[erofs2tar_nid_hash(inode->nid)]);
	*entryp = entry;
	return 0;
}

static void erofs2tar_inode_hash_exit(struct erofs2tar_ctx *ctx)
{
	struct erofs2tar_inode_entry *entry, *next;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ctx->inode_hash); ++i) {
		list_for_each_entry_safe(entry, next, &ctx->inode_hash[i], list) {
			list_del(&entry->list);
			free(entry->path);
			free(entry);
		}
	}
}

static int erofs2tar_verify_link_counts(struct erofs2tar_ctx *ctx)
{
	struct erofs2tar_inode_entry *entry;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ctx->inode_hash); ++i) {
		list_for_each_entry(entry, &ctx->inode_hash[i], list) {
			if (entry->is_dir)
				continue;
			if (entry->seen != entry->expected_nlink) {
				erofs_err("hardlink count mismatch @ nid %" PRIu64
					  " (%s): expected %u, found %u",
					  (uint64_t)entry->nid, entry->path,
					  entry->expected_nlink, entry->seen);
				return -EFSCORRUPTED;
			}
		}
	}
	return 0;
}

static void erofs2tar_free_work_items(struct erofs2tar_work_item *item)
{
	while (item) {
		struct erofs2tar_work_item *next = item->next;

		free(item);
		item = next;
	}
}

static struct erofs2tar_work_item *
erofs2tar_alloc_work_item(erofs_nid_t pnid, erofs_nid_t nid,
			  u8 expected_ftype, size_t pathlen)
{
	struct erofs2tar_work_item *item;

	if (pathlen > SIZE_MAX - sizeof(*item) - 1)
		return NULL;
	item = malloc(sizeof(*item) + pathlen + 1);
	if (!item)
		return NULL;
	item->next = NULL;
	item->pnid = pnid;
	item->nid = nid;
	item->expected_ftype = expected_ftype;
	return item;
}

static bool erofs2tar_safe_component(const char *name, size_t len)
{
	if (!len || len > EROFS_NAME_LEN || memchr(name, '\0', len) ||
	    memchr(name, '/', len) || memchr(name, '\\', len))
		return false;
	if (len == 1 && name[0] == '.')
		return false;
	if (len == 2 && name[0] == '.' && name[1] == '.')
		return false;
	return true;
}

static int erofs2tar_collect_dirent(struct erofs_dir_context *dirctx)
{
	struct erofs2tar_collect_ctx *ctx = (void *)dirctx;
	struct erofs2tar_work_item *item;
	const char *name = dirctx->dname;
	size_t namelen = dirctx->de_namelen;
	size_t parentlen, pathlen, pos;

	if (dirctx->dot_dotdot)
		return 0;
	if (!erofs2tar_safe_component(name, namelen) ||
	    (ctx->parent_path[0] == '.' && !ctx->parent_path[1] &&
	     namelen >= 2 && name[1] == ':' &&
	     ((name[0] >= 'A' && name[0] <= 'Z') ||
	      (name[0] >= 'a' && name[0] <= 'z')))) {
		erofs_err("unsafe directory entry @ parent nid %" PRIu64,
			  (uint64_t)dirctx->dir->nid);
		return -EFSCORRUPTED;
	}

	parentlen = strlen(ctx->parent_path);
	if (parentlen == 1 && ctx->parent_path[0] == '.') {
		pos = 0;
		pathlen = namelen;
	} else {
		if (parentlen > SIZE_MAX - namelen - 1)
			return -ENAMETOOLONG;
		pos = parentlen + 1;
		pathlen = pos + namelen;
	}

	item = erofs2tar_alloc_work_item(dirctx->dir->nid, dirctx->de_nid,
					   dirctx->de_ftype, pathlen);
	if (!item)
		return -ENOMEM;
	if (pos) {
		memcpy(item->path, ctx->parent_path, parentlen);
		item->path[parentlen] = '/';
	}
	memcpy(item->path + pos, name, namelen);
	item->path[pathlen] = '\0';

	if (ctx->tail)
		ctx->tail->next = item;
	else
		ctx->head = item;
	ctx->tail = item;
	return 0;
}

static int erofs2tar_write_inode(struct erofs2tar_ctx *ctx,
				 struct erofs_inode *inode,
				 const struct erofs2tar_work_item *item)
{
	struct erofs2tar_inode_entry *entry;
	u8 actual_ftype = erofs_mode_to_ftype(inode->i_mode);
	bool is_dir = S_ISDIR(inode->i_mode);
	const char *hardlink = NULL;
	int ret;

	if (item->expected_ftype != EROFS_FT_UNKNOWN &&
	    item->expected_ftype != actual_ftype) {
		erofs_err("directory entry type mismatch for %s @ nid %" PRIu64,
			  item->path, (uint64_t)inode->nid);
		return -EFSCORRUPTED;
	}
	if (!S_ISREG(inode->i_mode) && !is_dir && !S_ISLNK(inode->i_mode) &&
	    !S_ISCHR(inode->i_mode) && !S_ISBLK(inode->i_mode) &&
	    !S_ISFIFO(inode->i_mode) && !S_ISSOCK(inode->i_mode)) {
		erofs_err("unsupported inode type %o for %s @ nid %" PRIu64,
			  inode->i_mode, item->path, (uint64_t)inode->nid);
		return -EOPNOTSUPP;
	}

	entry = erofs2tar_inode_find(ctx, inode->nid);
	if (is_dir) {
		if (entry) {
			erofs_err("directory alias or loop: %s and %s share nid %" PRIu64,
				  entry->path, item->path, (uint64_t)inode->nid);
			return -ELOOP;
		}
		ret = erofs2tar_inode_insert(ctx, inode, item->path, true,
					     &entry);
		if (ret)
			return ret;
	} else if (entry) {
		if (entry->is_dir || entry->expected_nlink != inode->i_nlink) {
			erofs_err("inconsistent hardlink metadata for %s @ nid %" PRIu64,
				  item->path, (uint64_t)inode->nid);
			return -EFSCORRUPTED;
		}
		if (entry->seen >= entry->expected_nlink) {
			erofs_err("too many hardlinks for %s @ nid %" PRIu64,
				  item->path, (uint64_t)inode->nid);
			return -EFSCORRUPTED;
		}
		hardlink = entry->path;
	} else {
		if (!inode->i_nlink) {
			erofs_err("zero link count for %s @ nid %" PRIu64,
				  item->path, (uint64_t)inode->nid);
			return -EFSCORRUPTED;
		}
		ret = erofs2tar_inode_insert(ctx, inode, item->path, false,
					     &entry);
		if (ret)
			return ret;
	}

	ret = erofs_tar_export_write_inode(&ctx->tar, item->path, hardlink,
					     inode, ctx->dump_xattrs);
	if (!ret && hardlink)
		++entry->seen;
	return ret;
}

static int erofs2tar_export_tree(struct erofs2tar_ctx *ctx,
				 erofs_nid_t root_nid)
{
	struct erofs2tar_work_item *pending, *item;
	int ret = 0;

	item = erofs2tar_alloc_work_item(root_nid, root_nid, EROFS_FT_DIR, 1);
	if (!item)
		return -ENOMEM;
	item->path[0] = '.';
	item->path[1] = '\0';
	pending = item;

	while (pending) {
		struct erofs_inode inode = {
			.sbi = &g_sbi,
		};

		item = pending;
		pending = item->next;
		inode.nid = item->nid;

		ret = erofs_read_inode_from_disk(&inode);
		if (ret) {
			erofs_err("failed to read %s @ nid %" PRIu64 ": %s",
				  item->path, (uint64_t)item->nid,
				  erofs_strerror(ret));
			free(item);
			break;
		}

		ret = erofs2tar_write_inode(ctx, &inode, item);
		erofs_inode_free_xattrs(&inode);
		if (ret) {
			erofs_err("failed to export %s @ nid %" PRIu64 ": %s",
				  item->path, (uint64_t)item->nid,
				  erofs_strerror(ret));
			free(item);
			break;
		}

		if (S_ISDIR(inode.i_mode)) {
			struct erofs2tar_collect_ctx collect = {
				.ctx = {
					.flags = EROFS_READDIR_VALID_PNID,
					.pnid = item->pnid,
					.dir = &inode,
					.cb = erofs2tar_collect_dirent,
				},
				.parent_path = item->path,
			};

			ret = erofs_iterate_dir(&collect.ctx, true);
			if (ret) {
				erofs2tar_free_work_items(collect.head);
				erofs_err("failed to traverse directory %s @ nid %" PRIu64
					  ": %s", item->path, (uint64_t)item->nid,
					  erofs_strerror(ret));
				free(item);
				break;
			}
			/* Prepend the ordered children to get deterministic DFS order. */
			if (collect.tail) {
				collect.tail->next = pending;
				pending = collect.head;
			}
		}
		free(item);
	}

	if (ret)
		erofs2tar_free_work_items(pending);
	else
		ret = erofs2tar_verify_link_counts(ctx);
	return ret;
}

int main(int argc, char **argv)
{
	struct erofs2tar_cfg ecfg = {
		.output = "-",
		.dump_xattrs = true,
	};
	struct erofs2tar_ctx *ctx = NULL;
	bool dev_open = false, super_open = false, packed_open = false;
	bool output_open = false;
	int outfd = -1, ret;

	erofs_init_configure();
	/* A progress meter writes to stdout and would corrupt a streamed TAR. */
	cfg.c_showprogress = false;

	ret = erofs2tar_parse_options(argc, argv, &ecfg);
	if (ret > 0) {
		ret = 0;
		goto out;
	}
	if (ret) {
		erofs2tar_usage(stderr, argv[0]);
		goto out;
	}

	ret = erofs_dev_open(&g_sbi, cfg.c_img_path, O_RDONLY);
	if (ret) {
		erofs_err("failed to open image %s: %s", cfg.c_img_path,
			  erofs_strerror(ret));
		goto out;
	}
	dev_open = true;

	ret = erofs_read_superblock(&g_sbi);
	if (ret) {
		erofs_err("failed to read superblock: %s", erofs_strerror(ret));
		goto out;
	}
	super_open = true;
	if (!ecfg.no_sbcrc && erofs_sb_has_sb_chksum(&g_sbi) &&
	    erofs_superblock_csum_verify(&g_sbi)) {
		erofs_err("failed to verify superblock checksum");
		ret = -EFSCORRUPTED;
		goto out;
	}

	if (erofs_sb_has_fragments(&g_sbi) && g_sbi.packed_nid > 0) {
		ret = erofs_packedfile_init(&g_sbi, false);
		if (ret) {
			erofs_err("failed to initialize packed file: %s",
				  erofs_strerror(ret));
			goto out;
		}
		packed_open = true;
	}

	outfd = erofs2tar_open_output(&ecfg);
	if (outfd < 0) {
		ret = outfd;
		goto out;
	}
	output_open = outfd != STDOUT_FILENO;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		ret = -ENOMEM;
		erofs_err("failed to allocate TAR exporter context");
		goto out;
	}
	erofs2tar_inode_hash_init(ctx);
	ctx->dump_xattrs = ecfg.dump_xattrs;
	ret = erofs_tar_export_init(&ctx->tar, &g_sbi, outfd);
	if (ret) {
		erofs_err("failed to initialize TAR exporter: %s",
			  erofs_strerror(ret));
		goto out_hash;
	}
	ret = erofs2tar_export_tree(ctx, g_sbi.root_nid);
	if (ret)
		goto out_hash;
	ret = erofs_tar_export_finish(&ctx->tar);
	if (ret) {
		erofs_err("failed to finish TAR archive: %s", erofs_strerror(ret));
		goto out_hash;
	}

out_hash:
	/* On failure, do not append end-of-archive blocks to a partial stream. */
	erofs2tar_inode_hash_exit(ctx);
	free(ctx);
out:
	if (output_open && close(outfd) < 0 && !ret) {
		ret = -errno;
		erofs_err("failed to close output: %s", strerror(errno));
	}
	if (packed_open)
		erofs_packedfile_exit(&g_sbi);
	if (super_open)
		erofs_put_super(&g_sbi);
	if (dev_open)
		erofs_dev_close(&g_sbi);
	erofs_blob_closeall(&g_sbi);
	erofs_exit_configure();
	return ret ? 1 : 0;
}
