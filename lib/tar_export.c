// SPDX-License-Identifier: GPL-2.0+ OR MIT
#include <config.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(HAVE_SYS_SYSMACROS_H)
#include <sys/sysmacros.h>
#endif

#include "erofs/tar_export.h"
#include "erofs/xattr.h"
#include "liberofs_base64.h"
#include "liberofs_uuid.h"

#define TAR_BLOCK_SIZE		512
#define TAR_NAME_SIZE		100
#define TAR_LINKNAME_SIZE	100
#define TAR_PREFIX_SIZE		155
#define TAR_UID_MAX		2097151ULL
#define TAR_SIZE_MAX		8589934591ULL
#define TAR_TIME_MAX		8589934591ULL
#define TAR_DEVICE_MAX		2097151ULL
#define TAR_DATA_BUFSIZE	(64 * 1024)

struct erofs_pax_buffer {
	char *data;
	size_t length;
	size_t capacity;
};

struct erofs_tar_path {
	const char *name;
	size_t namelen;
	const char *prefix;
	size_t prefixlen;
};

static const unsigned char erofs_tar_zero_block[TAR_BLOCK_SIZE];
static const char erofs_tar_hex[] = "0123456789ABCDEF";

static int erofs_tar_fail(struct erofs_tar_exporter *tar, int err)
{
	if (err >= 0)
		err = -EIO;
	if (!tar->error)
		tar->error = err;
	return tar->error;
}

static int erofs_tar_write_all(struct erofs_tar_exporter *tar,
			       const void *buffer, size_t length)
{
	const unsigned char *position = buffer;

	while (length) {
		size_t request = length > SSIZE_MAX ? SSIZE_MAX : length;
		ssize_t written = write(tar->fd, position, request);

		if (written < 0) {
			if (errno == EINTR)
				continue;
			return erofs_tar_fail(tar, -errno);
		}
		if (!written)
			return erofs_tar_fail(tar, -EIO);
		position += written;
		length -= written;
	}
	return 0;
}

static int erofs_tar_write_padding(struct erofs_tar_exporter *tar, u64 size)
{
	unsigned int remainder = size & (TAR_BLOCK_SIZE - 1);

	if (!remainder)
		return 0;
	return erofs_tar_write_all(tar, erofs_tar_zero_block,
				   TAR_BLOCK_SIZE - remainder);
}

static size_t erofs_decimal_digits(size_t value)
{
	size_t digits = 1;

	while (value >= 10) {
		value /= 10;
		++digits;
	}
	return digits;
}

static int erofs_pax_reserve(struct erofs_pax_buffer *pax, size_t extra)
{
	size_t required, capacity;
	char *data;

	if (extra > SIZE_MAX - pax->length)
		return -EOVERFLOW;
	required = pax->length + extra;
	if (required <= pax->capacity)
		return 0;

	capacity = pax->capacity ? pax->capacity : 256;
	while (capacity < required) {
		if (capacity > SIZE_MAX / 2) {
			capacity = required;
			break;
		}
		capacity *= 2;
	}
	data = realloc(pax->data, capacity);
	if (!data)
		return -ENOMEM;
	pax->data = data;
	pax->capacity = capacity;
	return 0;
}

static int erofs_pax_add(struct erofs_pax_buffer *pax,
			 const char *key, size_t keylen,
			 const char *value, size_t valuelen)
{
	size_t bodylen, recordlen, adjusted, digits;
	char lengthbuf[3 * sizeof(size_t) + 1];
	int lengthchars, ret;
	char *out;

	/* " KEY=VALUE\n", without the decimal length prefix. */
	if (keylen > SIZE_MAX - valuelen - 3)
		return -EOVERFLOW;
	bodylen = keylen + valuelen + 3;
	recordlen = bodylen + 1;
	for (;;) {
		digits = erofs_decimal_digits(recordlen);
		if (bodylen > SIZE_MAX - digits)
			return -EOVERFLOW;
		adjusted = bodylen + digits;
		if (adjusted == recordlen)
			break;
		recordlen = adjusted;
	}

	ret = erofs_pax_reserve(pax, recordlen);
	if (ret)
		return ret;
	lengthchars = snprintf(lengthbuf, sizeof(lengthbuf), "%zu", recordlen);
	if (lengthchars <= 0 || (size_t)lengthchars != digits)
		return -EIO;

	out = pax->data + pax->length;
	memcpy(out, lengthbuf, digits);
	out += digits;
	*out++ = ' ';
	memcpy(out, key, keylen);
	out += keylen;
	*out++ = '=';
	memcpy(out, value, valuelen);
	out += valuelen;
	*out = '\n';
	pax->length += recordlen;
	return 0;
}

static int erofs_pax_add_string(struct erofs_pax_buffer *pax,
				const char *key, const char *value)
{
	return erofs_pax_add(pax, key, strlen(key), value, strlen(value));
}

static void erofs_pax_exit(struct erofs_pax_buffer *pax)
{
	free(pax->data);
	pax->data = NULL;
	pax->length = 0;
	pax->capacity = 0;
}

static bool erofs_tar_windows_drive(const char *path, size_t length)
{
	if (length < 2 || path[1] != ':')
		return false;
	return (path[0] >= 'A' && path[0] <= 'Z') ||
	       (path[0] >= 'a' && path[0] <= 'z');
}

static int erofs_tar_validate_path(const char *path)
{
	const char *component, *end;
	size_t length;

	if (!path || !*path || *path == '/' || strchr(path, '\\'))
		return -EINVAL;
	if (!strcmp(path, "."))
		return 0;

	component = path;
	for (;;) {
		end = strchr(component, '/');
		length = end ? (size_t)(end - component) : strlen(component);
		if (!length || (length == 1 && component[0] == '.') ||
		    (length == 2 && component[0] == '.' && component[1] == '.'))
			return -EINVAL;
		if (component == path && erofs_tar_windows_drive(component, length))
			return -EINVAL;
		if (!end)
			break;
		component = end + 1;
	}
	return 0;
}

static bool erofs_tar_split_path(const char *path, struct erofs_tar_path *fields)
{
	size_t length = strlen(path);
	const char *slash;

	if (length <= TAR_NAME_SIZE) {
		fields->name = path;
		fields->namelen = length;
		fields->prefix = NULL;
		fields->prefixlen = 0;
		return true;
	}

	slash = path + length;
	while (slash != path) {
		size_t prefixlen, namelen;

		--slash;
		if (*slash != '/')
			continue;
		prefixlen = slash - path;
		namelen = length - prefixlen - 1;
		if (prefixlen && prefixlen <= TAR_PREFIX_SIZE &&
		    namelen && namelen <= TAR_NAME_SIZE) {
			fields->name = slash + 1;
			fields->namelen = namelen;
			fields->prefix = path;
			fields->prefixlen = prefixlen;
			return true;
		}
	}
	return false;
}

static int erofs_tar_write_octal(unsigned char *field, size_t fieldlen,
				 u64 value)
{
	char digits[32];
	int length;

	length = snprintf(digits, sizeof(digits), "%" PRIo64, value);
	if (length <= 0 || (size_t)length > fieldlen - 1)
		return -ERANGE;
	memset(field, '0', fieldlen - 1);
	memcpy(field + fieldlen - 1 - length, digits, length);
	field[fieldlen - 1] = '\0';
	return 0;
}

static int erofs_tar_create_header(unsigned char header[TAR_BLOCK_SIZE],
				   const struct erofs_tar_path *path,
				   umode_t mode, u64 uid, u64 gid, u64 size,
				   u64 mtime, char typeflag,
				   const char *linkname, size_t linknamelen,
				   u64 device_major, u64 device_minor)
{
	unsigned int checksum = 0;
	unsigned int i;
	int ret;

	if (!path->namelen || path->namelen > TAR_NAME_SIZE ||
	    path->prefixlen > TAR_PREFIX_SIZE || linknamelen > TAR_LINKNAME_SIZE)
		return -ENAMETOOLONG;
	if (device_major > TAR_DEVICE_MAX || device_minor > TAR_DEVICE_MAX)
		return -ERANGE;

	memset(header, 0, TAR_BLOCK_SIZE);
	memcpy(header, path->name, path->namelen);
	if (path->prefixlen)
		memcpy(header + 345, path->prefix, path->prefixlen);
	if (linknamelen)
		memcpy(header + 157, linkname, linknamelen);

	ret = erofs_tar_write_octal(header + 100, 8, mode & 07777);
	if (ret)
		return ret;
	ret = erofs_tar_write_octal(header + 108, 8, uid);
	if (ret)
		return ret;
	ret = erofs_tar_write_octal(header + 116, 8, gid);
	if (ret)
		return ret;
	ret = erofs_tar_write_octal(header + 124, 12, size);
	if (ret)
		return ret;
	ret = erofs_tar_write_octal(header + 136, 12, mtime);
	if (ret)
		return ret;
	ret = erofs_tar_write_octal(header + 329, 8, device_major);
	if (ret)
		return ret;
	ret = erofs_tar_write_octal(header + 337, 8, device_minor);
	if (ret)
		return ret;

	memset(header + 148, ' ', 8);
	header[156] = typeflag;
	memcpy(header + 257, "ustar", 5);
	header[262] = '\0';
	memcpy(header + 263, "00", 2);

	for (i = 0; i < TAR_BLOCK_SIZE; ++i)
		checksum += header[i];
	if (checksum > 0777777U)
		return -ERANGE;
	snprintf((char *)header + 148, 8, "%06o", checksum);
	header[154] = '\0';
	header[155] = ' ';
	return 0;
}

static int erofs_tar_write_pax(struct erofs_tar_exporter *tar,
			       const struct erofs_pax_buffer *pax,
			       char typeflag, const char *name)
{
	unsigned char header[TAR_BLOCK_SIZE];
	struct erofs_tar_path path;
	int ret;

	if (!pax->length || pax->length > UINT_MAX)
		return -E2BIG;
	if (!erofs_tar_split_path(name, &path))
		return -ENAMETOOLONG;
	ret = erofs_tar_create_header(header, &path, 0644, 0, 0,
				      pax->length, 0, typeflag, NULL, 0, 0, 0);
	if (ret)
		return ret;
	ret = erofs_tar_write_all(tar, header, sizeof(header));
	if (ret)
		return ret;
	ret = erofs_tar_write_all(tar, pax->data, pax->length);
	if (ret)
		return ret;
	return erofs_tar_write_padding(tar, pax->length);
}

static int erofs_tar_percent_xattr_name(const char *name, size_t namelen,
					char **encoded, size_t *encodedlen)
{
	const unsigned char *source = (const unsigned char *)name;
	char *out, *position;
	size_t i, length = 0;

	for (i = 0; i < namelen; ++i) {
		unsigned char ch = source[i];
		bool unreserved = (ch >= 'a' && ch <= 'z') ||
			(ch >= 'A' && ch <= 'Z') ||
			(ch >= '0' && ch <= '9') || ch == '-' || ch == '.' ||
			ch == '_' || ch == '~';
		size_t add = unreserved ? 1 : 3;

		if (length > SIZE_MAX - add)
			return -EOVERFLOW;
		length += add;
	}
	if (length == SIZE_MAX)
		return -EOVERFLOW;
	out = malloc(length + 1);
	if (!out)
		return -ENOMEM;
	position = out;
	for (i = 0; i < namelen; ++i) {
		unsigned char ch = source[i];
		bool unreserved = (ch >= 'a' && ch <= 'z') ||
			(ch >= 'A' && ch <= 'Z') ||
			(ch >= '0' && ch <= '9') || ch == '-' || ch == '.' ||
			ch == '_' || ch == '~';

		if (unreserved) {
			*position++ = ch;
		} else {
			*position++ = '%';
			*position++ = erofs_tar_hex[ch >> 4];
			*position++ = erofs_tar_hex[ch & 0x0f];
		}
	}
	*position = '\0';
	*encoded = out;
	*encodedlen = length;
	return 0;
}

static int erofs_tar_add_one_xattr(struct erofs_pax_buffer *pax,
				   struct erofs_inode *inode,
				   const char *name, size_t namelen)
{
	static const char prefix[] = "LIBARCHIVE.xattr.";
	char *encoded = NULL, *key = NULL, *base64 = NULL;
	size_t encodedlen, keylen, base64len;
	unsigned char *value = NULL;
	int valuesize, encodedsize, ret;

	ret = erofs_tar_percent_xattr_name(name, namelen, &encoded, &encodedlen);
	if (ret)
		goto out;
	if (encodedlen > SIZE_MAX - (sizeof(prefix) - 1)) {
		ret = -EOVERFLOW;
		goto out;
	}
	keylen = sizeof(prefix) - 1 + encodedlen;
	if (keylen == SIZE_MAX) {
		ret = -EOVERFLOW;
		goto out;
	}
	key = malloc(keylen + 1);
	if (!key) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(key, prefix, sizeof(prefix) - 1);
	memcpy(key + sizeof(prefix) - 1, encoded, encodedlen);
	key[keylen] = '\0';

	valuesize = erofs_getxattr(inode, name, NULL, 0);
	if (valuesize < 0) {
		ret = valuesize;
		goto out;
	}
	if ((size_t)valuesize > ((size_t)INT_MAX / 4) * 3) {
		ret = -E2BIG;
		goto out;
	}
	if (valuesize) {
		value = malloc(valuesize);
		if (!value) {
			ret = -ENOMEM;
			goto out;
		}
		ret = erofs_getxattr(inode, name, (char *)value, valuesize);
		if (ret != valuesize) {
			ret = ret < 0 ? ret : -EIO;
			goto out;
		}
	}

	base64len = ((size_t)valuesize + 2) / 3;
	if (base64len > (SIZE_MAX - 1) / 4) {
		ret = -EOVERFLOW;
		goto out;
	}
	base64len *= 4;
	base64 = malloc(base64len + 1);
	if (!base64) {
		ret = -ENOMEM;
		goto out;
	}
	if (valuesize) {
		encodedsize = erofs_base64_encode(value, valuesize, base64);
		if (encodedsize < 0) {
			ret = encodedsize;
			goto out;
		}
		if ((size_t)encodedsize != base64len) {
			ret = -EIO;
			goto out;
		}
	} else {
		encodedsize = 0;
	}
	base64[encodedsize] = '\0';
	ret = erofs_pax_add(pax, key, keylen, base64, encodedsize);
out:
	free(base64);
	free(value);
	free(key);
	free(encoded);
	return ret;
}

static int erofs_tar_add_xattrs(struct erofs_pax_buffer *pax,
				struct erofs_inode *inode)
{
	char *keys, *key, *end;
	int keylistsize, ret;

	keylistsize = erofs_listxattr(inode, NULL, 0);
	if (keylistsize < 0)
		return keylistsize;
	if (!keylistsize)
		return 0;
	keys = malloc(keylistsize);
	if (!keys)
		return -ENOMEM;
	ret = erofs_listxattr(inode, keys, keylistsize);
	if (ret != keylistsize) {
		ret = ret < 0 ? ret : -EIO;
		goto out;
	}

	key = keys;
	end = keys + keylistsize;
	while (key < end) {
		size_t remaining = end - key;
		size_t namelen = strnlen(key, remaining);

		if (namelen == remaining) {
			ret = -EFSCORRUPTED;
			goto out;
		}
		if (!namelen) {
			ret = -EFSCORRUPTED;
			goto out;
		}
		ret = erofs_tar_add_one_xattr(pax, inode, key, namelen);
		if (ret)
			goto out;
		key += namelen + 1;
	}
	ret = 0;
out:
	free(keys);
	return ret;
}

static int erofs_tar_read_symlink(struct erofs_inode *inode,
				  char **target, size_t *targetlen)
{
	struct erofs_vfile vf = {};
	char *value;
	size_t length;
	int ret;

	if (!inode->i_size || inode->i_size > SIZE_MAX - 1)
		return -EFSCORRUPTED;
	length = inode->i_size;
	value = malloc(length + 1);
	if (!value)
		return -ENOMEM;
	ret = erofs_iopen(&vf, inode);
	if (!ret)
		ret = erofs_pread(&vf, value, length, 0);
	if (ret) {
		free(value);
		return ret;
	}
	if (memchr(value, '\0', length)) {
		free(value);
		return -EFSCORRUPTED;
	}
	value[length] = '\0';
	*target = value;
	*targetlen = length;
	return 0;
}

static u64 erofs_tar_device_major(dev_t device)
{
#if defined(HAVE_SYS_SYSMACROS_H)
	return major(device);
#else
	u64 value = device;

	return (value & 0xfff00ULL) >> 8;
#endif
}

static u64 erofs_tar_device_minor(dev_t device)
{
#if defined(HAVE_SYS_SYSMACROS_H)
	return minor(device);
#else
	u64 value = device;

	return (value & 0xffULL) | ((value >> 12) & 0xfff00ULL);
#endif
}

static int erofs_tar_stream_regular(struct erofs_tar_exporter *tar,
				    struct erofs_inode *inode)
{
	struct erofs_vfile vf = {};
	u64 position = 0;
	unsigned char *buffer;
	int ret;

	buffer = malloc(TAR_DATA_BUFSIZE);
	if (!buffer)
		return -ENOMEM;
	ret = erofs_iopen(&vf, inode);
	while (!ret && position < inode->i_size) {
		size_t count = min_t(u64, TAR_DATA_BUFSIZE,
				     inode->i_size - position);

		ret = erofs_pread(&vf, buffer, count, position);
		if (ret)
			break;
		ret = erofs_tar_write_all(tar, buffer, count);
		if (ret)
			break;
		position += count;
	}
	free(buffer);
	return ret;
}

static int erofs_tar_add_number_if_needed(struct erofs_pax_buffer *pax,
					  const char *key, u64 value,
					  u64 ustar_max)
{
	char number[32];
	int length;

	if (value <= ustar_max)
		return 0;
	length = snprintf(number, sizeof(number), "%" PRIu64, value);
	if (length <= 0 || (size_t)length >= sizeof(number))
		return -EOVERFLOW;
	return erofs_pax_add(pax, key, strlen(key), number, length);
}

static s64 erofs_tar_mtime_seconds(u64 raw_seconds)
{
	s64 seconds;

	/* EROFS stores signed seconds in the two's-complement bits of a u64. */
	memcpy(&seconds, &raw_seconds, sizeof(seconds));
	return seconds;
}

static int erofs_tar_format_mtime(char *buffer, size_t buffer_size,
				  s64 seconds, u32 nanoseconds)
{
	u64 magnitude;
	int length;

	if (nanoseconds > 999999999U)
		return -ERANGE;

	/*
	 * PAX negative fractions are written with a leading minus sign, whereas a
	 * timespec keeps a non-negative nanosecond field.  For example,
	 * {-2, 500000000} is -1.500000000 in PAX notation.
	 */
	if (seconds < 0 && nanoseconds) {
		magnitude = -(seconds + 1);
		length = snprintf(buffer, buffer_size, "-%" PRIu64 ".%09u",
				  magnitude, 1000000000U - nanoseconds);
	} else {
		length = snprintf(buffer, buffer_size, "%" PRId64 ".%09u",
				  seconds, nanoseconds);
	}
	if (length <= 0 || (size_t)length >= buffer_size)
		return -EOVERFLOW;
	return length;
}

int erofs_tar_export_init(struct erofs_tar_exporter *tar,
			  struct erofs_sb_info *sbi, int fd)
{
	struct erofs_pax_buffer pax = {};
	struct erofs_tar_path volume_path = {};
	unsigned char header[TAR_BLOCK_SIZE];
	char uuid[37] = {};
	size_t volume_length;
	int ret;

	if (!tar || !sbi || fd < 0)
		return -EINVAL;
	memset(tar, 0, sizeof(*tar));
	tar->sbi = sbi;
	tar->fd = fd;
	tar->initialized = true;
	erofs_uuid_unparse_lower(sbi->uuid, uuid);
	ret = erofs_pax_add_string(&pax, "LIBEROFS.uuid", uuid);
	if (!ret)
		ret = erofs_pax_add_string(&pax, "LIBEROFS.archive-version", "1");
	if (!ret)
		ret = erofs_tar_write_pax(tar, &pax, 'g',
					    "GlobalHead/LIBEROFS.portable");
	erofs_pax_exit(&pax);
	if (ret)
		return erofs_tar_fail(tar, ret);

	volume_length = strnlen(sbi->volume_name, sizeof(sbi->volume_name));
	if (volume_length) {
		volume_path.name = sbi->volume_name;
		volume_path.namelen = volume_length;
		ret = erofs_tar_create_header(header, &volume_path, 0644, 0, 0,
					      0, 0, 'V', NULL, 0, 0, 0);
		if (!ret)
			ret = erofs_tar_write_all(tar, header, sizeof(header));
		if (ret)
			return erofs_tar_fail(tar, ret);
	}
	return 0;
}

int erofs_tar_export_write_inode(struct erofs_tar_exporter *tar,
				 const char *path,
				 const char *hardlink_path,
				 struct erofs_inode *inode,
				 bool dump_xattrs)
{
	struct erofs_pax_buffer pax = {};
	struct erofs_tar_path header_path;
	unsigned char header[TAR_BLOCK_SIZE];
	char paxname[64], fallback[64], mtime[40];
	const char *linkname = NULL;
	size_t linknamelen = 0, header_linklen = 0;
	char *symlink = NULL;
	u64 datasize = 0, header_uid, header_gid, header_size, header_mtime;
	u64 device_major = 0, device_minor = 0;
	s64 mtime_seconds;
	char typeflag;
	int length, ret;

	if (!tar || !tar->initialized || !inode)
		return -EINVAL;
	if (tar->error)
		return tar->error;
	if (tar->finished)
		return -EINVAL;
	if (inode->sbi != tar->sbi)
		return erofs_tar_fail(tar, -EXDEV);
	ret = erofs_tar_validate_path(path);
	if (ret)
		return erofs_tar_fail(tar, ret);
	if (!strcmp(path, ".") && !S_ISDIR(inode->i_mode))
		return erofs_tar_fail(tar, -EINVAL);
	if (hardlink_path) {
		ret = erofs_tar_validate_path(hardlink_path);
		if (ret)
			return erofs_tar_fail(tar, ret);
		if (!strcmp(hardlink_path, "."))
			return erofs_tar_fail(tar, -EINVAL);
		if (S_ISDIR(inode->i_mode))
			return erofs_tar_fail(tar, -EISDIR);
		typeflag = '1';
		linkname = hardlink_path;
		linknamelen = strlen(hardlink_path);
	} else if (S_ISREG(inode->i_mode)) {
		typeflag = '0';
		datasize = inode->i_size;
	} else if (S_ISDIR(inode->i_mode)) {
		typeflag = '5';
	} else if (S_ISLNK(inode->i_mode)) {
		typeflag = '2';
		ret = erofs_tar_read_symlink(inode, &symlink, &linknamelen);
		if (ret)
			goto fail;
		linkname = symlink;
	} else if (S_ISCHR(inode->i_mode)) {
		typeflag = '3';
		device_major = erofs_tar_device_major(inode->u.i_rdev);
		device_minor = erofs_tar_device_minor(inode->u.i_rdev);
	} else if (S_ISBLK(inode->i_mode)) {
		typeflag = '4';
		device_major = erofs_tar_device_major(inode->u.i_rdev);
		device_minor = erofs_tar_device_minor(inode->u.i_rdev);
	} else if (S_ISFIFO(inode->i_mode)) {
		typeflag = '6';
	} else if (S_ISSOCK(inode->i_mode)) {
		typeflag = 's';
		ret = erofs_pax_add_string(&pax, "LIBEROFS.filetype", "socket");
		if (ret)
			goto fail;
	} else {
		ret = -EOPNOTSUPP;
		goto fail;
	}

	if (datasize > INT64_MAX) {
		ret = -ERANGE;
		goto fail;
	}
	mtime_seconds = erofs_tar_mtime_seconds(inode->i_mtime);
	length = erofs_tar_format_mtime(mtime, sizeof(mtime), mtime_seconds,
					inode->i_mtime_nsec);
	if (length < 0) {
		ret = length;
		goto fail;
	}
	ret = erofs_pax_add(&pax, "mtime", sizeof("mtime") - 1,
			    mtime, length);
	if (ret)
		goto fail;

	ret = erofs_tar_add_number_if_needed(&pax, "uid", inode->i_uid,
					     TAR_UID_MAX);
	if (ret)
		goto fail;
	ret = erofs_tar_add_number_if_needed(&pax, "gid", inode->i_gid,
					     TAR_UID_MAX);
	if (ret)
		goto fail;
	ret = erofs_tar_add_number_if_needed(&pax, "size", datasize,
					     TAR_SIZE_MAX);
	if (ret)
		goto fail;

	if (!erofs_tar_split_path(path, &header_path)) {
		ret = erofs_pax_add(&pax, "path", sizeof("path") - 1,
				    path, strlen(path));
		if (ret)
			goto fail;
		length = snprintf(fallback, sizeof(fallback),
				  "PaxFiles/%016" PRIx64, tar->sequence);
		if (length <= 0 || (size_t)length >= sizeof(fallback) ||
		    !erofs_tar_split_path(fallback, &header_path)) {
			ret = -EOVERFLOW;
			goto fail;
		}
	}
	if (linkname) {
		if (linknamelen <= TAR_LINKNAME_SIZE) {
			header_linklen = linknamelen;
		} else {
			ret = erofs_pax_add(&pax, "linkpath",
					    sizeof("linkpath") - 1,
					    linkname, linknamelen);
			if (ret)
				goto fail;
		}
	}
	if (dump_xattrs && !hardlink_path) {
		ret = erofs_tar_add_xattrs(&pax, inode);
		if (ret)
			goto fail;
	}

	length = snprintf(paxname, sizeof(paxname),
			  "PaxHeaders/%016" PRIx64, tar->sequence);
	if (length <= 0 || (size_t)length >= sizeof(paxname)) {
		ret = -EOVERFLOW;
		goto fail;
	}
	if (tar->sequence == UINT64_MAX) {
		ret = -EOVERFLOW;
		goto fail;
	}
	++tar->sequence;
	ret = erofs_tar_write_pax(tar, &pax, 'x', paxname);
	if (ret)
		goto fail;

	header_uid = inode->i_uid <= TAR_UID_MAX ? inode->i_uid : 0;
	header_gid = inode->i_gid <= TAR_UID_MAX ? inode->i_gid : 0;
	header_size = datasize <= TAR_SIZE_MAX ? datasize : 0;
	header_mtime = mtime_seconds >= 0 && mtime_seconds <= TAR_TIME_MAX ?
			mtime_seconds : 0;
	ret = erofs_tar_create_header(header, &header_path, inode->i_mode,
				      header_uid, header_gid, header_size,
				      header_mtime, typeflag,
				      linkname, header_linklen,
				      device_major, device_minor);
	if (ret)
		goto fail;
	ret = erofs_tar_write_all(tar, header, sizeof(header));
	if (ret)
		goto fail;
	if (typeflag == '0') {
		ret = erofs_tar_stream_regular(tar, inode);
		if (ret)
			goto fail;
		ret = erofs_tar_write_padding(tar, datasize);
		if (ret)
			goto fail;
	}

	erofs_pax_exit(&pax);
	free(symlink);
	return 0;

fail:
	erofs_pax_exit(&pax);
	free(symlink);
	return erofs_tar_fail(tar, ret);
}

int erofs_tar_export_finish(struct erofs_tar_exporter *tar)
{
	int ret;

	if (!tar || !tar->initialized)
		return -EINVAL;
	if (tar->error)
		return tar->error;
	if (tar->finished)
		return 0;
	ret = erofs_tar_write_all(tar, erofs_tar_zero_block,
				  sizeof(erofs_tar_zero_block));
	if (!ret)
		ret = erofs_tar_write_all(tar, erofs_tar_zero_block,
					  sizeof(erofs_tar_zero_block));
	if (ret)
		return erofs_tar_fail(tar, ret);
	tar->finished = true;
	return 0;
}
