// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zip.h>

#include "oscompat.h"
#include "qdl.h"
#include "file.h"

/*
 * Identity of the file an archive was opened from, so that a cached handle
 * is not handed out for a path that has since been rewritten.
 */
struct qdl_zip_id {
	dev_t dev;
	ino_t ino;
	time_t mtime;
	off_t size;
};

struct qdl_zip {
	zip_t *zip;
	unsigned int refcount;

	/*
	 * Path the archive was opened from, and link in the archive cache.
	 * The path is NULL for archives that are not cached.
	 */
	char *path;
	struct qdl_zip_id id;
	struct qdl_zip *next;
};

/*
 * Archives are cached so that walking a build referring to hundreds of
 * files inside the same zip opens - and inflates the central directory of
 * - that zip once. The cache owns a reference on every entry, which is
 * dropped at exit; entries are therefore kept alive across the transient
 * open/close cycles of path resolution.
 */
static struct qdl_zip *qdl_zip_cache;
static bool qdl_zip_cache_armed;

static bool qdl_path_is_sep(char ch)
{
#ifdef _WIN32
	return ch == '/' || ch == '\\';
#else
	return ch == '/';
#endif
}

/*
 * Rewrite @path into the form zip archives store their member names in:
 * '/' separators, no leading separator and no "." or ".." components. This
 * is what lets a caller reach an archive member through an ordinary looking
 * path such as "build.zip/images/./boot.img".
 */
static int qdl_zip_normalize(const char *path, char *out, size_t out_sz)
{
	size_t comp_len;
	size_t len = 0;
	const char *comp;
	char *sep;

	while (*path) {
		if (qdl_path_is_sep(*path)) {
			path++;
			continue;
		}

		comp = path;
		while (*path && !qdl_path_is_sep(*path))
			path++;
		comp_len = path - comp;

		if (comp_len == 1 && comp[0] == '.')
			continue;

		if (comp_len == 2 && comp[0] == '.' && comp[1] == '.') {
			if (!len)
				continue;

			out[len] = '\0';
			sep = strrchr(out, '/');
			len = sep ? (size_t)(sep - out) : 0;
			continue;
		}

		if (len + (len ? 1 : 0) + comp_len + 1 > out_sz)
			return -1;

		if (len)
			out[len++] = '/';

		memcpy(out + len, comp, comp_len);
		len += comp_len;
	}

	out[len] = '\0';

	return 0;
}

static zip_int64_t qdl_zip_locate(zip_t *zip, const char *member)
{
	zip_int64_t idx;

	idx = zip_name_locate(zip, member, 0);
#ifdef _WIN32
	/*
	 * Windows paths are case insensitive, so an archive built on one
	 * routinely disagrees with the XML referring to its members in case
	 * alone. Match the platform's filesystem semantics rather than the
	 * archive's byte-exact names.
	 */
	if (idx < 0)
		idx = zip_name_locate(zip, member, ZIP_FL_NOCASE);
#endif

	return idx;
}

/*
 * A zip archive need not contain explicit entries for its directories, so a
 * directory exists if any member is stored below it.
 */
static bool qdl_zip_has_dir(zip_t *zip, const char *member)
{
	zip_int64_t entries;
	zip_int64_t i;
	const char *name;
	size_t len;

	len = strlen(member);
	if (!len)
		return true;

	entries = zip_get_num_entries(zip, 0);
	for (i = 0; i < entries; i++) {
		name = zip_get_name(zip, i, 0);
		if (!name)
			continue;

		if (!strncmp(name, member, len) && name[len] == '/')
			return true;
	}

	return false;
}

static void qdl_zip_cache_unlink(struct qdl_zip *qdl_zip)
{
	struct qdl_zip **it;

	for (it = &qdl_zip_cache; *it; it = &(*it)->next) {
		if (*it == qdl_zip) {
			*it = qdl_zip->next;
			qdl_zip->next = NULL;
			return;
		}
	}
}

static void qdl_zip_cache_drop(void)
{
	struct qdl_zip *qdl_zip;
	struct qdl_zip *next;

	qdl_zip = qdl_zip_cache;
	qdl_zip_cache = NULL;

	while (qdl_zip) {
		next = qdl_zip->next;
		qdl_zip->next = NULL;
		qdl_zip_put(qdl_zip);
		qdl_zip = next;
	}
}

static bool qdl_zip_id_of(const char *path, struct qdl_zip_id *id)
{
	struct stat sb;

	if (stat(path, &sb) < 0)
		return false;

	id->dev = sb.st_dev;
	id->ino = sb.st_ino;
	id->mtime = sb.st_mtime;
	id->size = sb.st_size;

	return true;
}

static bool qdl_zip_id_equal(const struct qdl_zip_id *a, const struct qdl_zip_id *b)
{
	return a->dev == b->dev && a->ino == b->ino &&
	       a->mtime == b->mtime && a->size == b->size;
}

static struct qdl_zip *qdl_zip_cache_lookup(const char *path, const struct qdl_zip_id *id)
{
	struct qdl_zip *qdl_zip;

	for (qdl_zip = qdl_zip_cache; qdl_zip; qdl_zip = qdl_zip->next) {
		if (strcmp(qdl_zip->path, path))
			continue;

		if (qdl_zip_id_equal(&qdl_zip->id, id))
			return qdl_zip;

		/*
		 * The name now refers to a different file, so the cached
		 * handle is stale. Drop the cache's reference; any current
		 * user keeps reading the archive it opened.
		 */
		qdl_zip_cache_unlink(qdl_zip);
		qdl_zip_put(qdl_zip);
		return NULL;
	}

	return NULL;
}

static void qdl_zip_cache_insert(struct qdl_zip *qdl_zip, const char *path,
				 const struct qdl_zip_id *id)
{
	qdl_zip->path = strdup(path);
	if (!qdl_zip->path)
		return;

	qdl_zip->id = *id;

	if (!qdl_zip_cache_armed) {
		atexit(qdl_zip_cache_drop);
		qdl_zip_cache_armed = true;
	}

	qdl_zip->refcount++;
	qdl_zip->next = qdl_zip_cache;
	qdl_zip_cache = qdl_zip;
}

/*
 * Split @filename at the first component naming a regular file. When that
 * file turns out to be a zip archive the remainder of the path addresses a
 * member inside it, which is what makes archives usable as directories.
 *
 * Returns 1 and a reference to the archive in @zipp when @filename points
 * into one, 0 when it is an ordinary filesystem path, and -1 on error.
 */
static int qdl_path_split_zip(const char *filename, struct qdl_zip **zipp,
			      char *member, size_t member_sz)
{
	char prefix[PATH_MAX];
	struct qdl_zip *zip;
	struct stat sb;
	size_t i;

	if (strlen(filename) >= sizeof(prefix)) {
		ux_err("path \"%s\" is too long\n", filename);
		return -1;
	}

	for (i = 0; filename[i]; i++) {
		if (!qdl_path_is_sep(filename[i]) || i == 0)
			continue;

		/* Skip the second and further separators of a run. */
		if (qdl_path_is_sep(filename[i - 1]))
			continue;

#ifdef _WIN32
		/* "C:" is a drive prefix, not something to stat. */
		if (filename[i - 1] == ':')
			continue;
#endif

		memcpy(prefix, filename, i);
		prefix[i] = '\0';

		if (stat(prefix, &sb) < 0) {
#ifdef _WIN32
			/*
			 * Drive and UNC roots do not stat, so keep walking
			 * rather than concluding the path cannot exist.
			 */
			continue;
#else
			/*
			 * A missing prefix means no longer prefix can exist
			 * either, so this is not a path into an archive.
			 */
			return 0;
#endif
		}

		if (S_ISDIR(sb.st_mode))
			continue;

		if (!S_ISREG(sb.st_mode))
			return 0;

		/* A regular file with a path below it: a zip, or nothing. */
		if (qdl_zip_open(prefix, &zip) < 0 || !zip)
			return 0;

		if (qdl_zip_normalize(filename + i + 1, member, member_sz) < 0) {
			ux_err("\"%s\" is too long to resolve inside \"%s\"\n",
			       filename, prefix);
			qdl_zip_put(zip);
			return -1;
		}

		ux_debug("resolved \"%s\" to member \"%s\" of archive \"%s\"\n",
			 filename, member, prefix);

		*zipp = zip;
		return 1;
	}

	return 0;
}

/* Consumes the reference to @qdl_zip, also on failure. */
static int qdl_file_open_member(struct qdl_zip *qdl_zip, const char *member,
				struct qdl_file *file)
{
	struct zip_stat st;
	zip_int64_t idx;
	zip_file_t *zf;

	idx = qdl_zip_locate(qdl_zip->zip, member);
	if (idx < 0) {
		ux_err("unable to locate \"%s\" in zip archive\n", member);
		goto err_put_zip;
	}

	if (zip_stat_index(qdl_zip->zip, idx, 0, &st) < 0 ||
	    !(st.valid & ZIP_STAT_SIZE)) {
		ux_err("unable to stat \"%s\" in zip archive\n", member);
		goto err_put_zip;
	}

	zf = zip_fopen_index(qdl_zip->zip, idx, 0);
	if (!zf) {
		ux_err("unable to open \"%s\" in zip archive\n", member);
		goto err_put_zip;
	}

	file->type = QDL_FILE_TYPE_ZIP;
	file->fd = -1;
	file->size = st.size;
	file->zip_file = zf;
	file->zip = qdl_zip;
	file->zip_index = idx;
	file->seekable = (st.valid & ZIP_STAT_COMP_METHOD) &&
			 st.comp_method == ZIP_CM_STORE;
	file->pos = 0;

	return 0;

err_put_zip:
	qdl_zip_put(qdl_zip);
	return -1;
}

/*
 * Open @filename for reading. When @qdl_zip is given the name is resolved as
 * a member of that archive; otherwise @filename is an ordinary path, which
 * may traverse a zip archive as if it were a directory.
 */
int qdl_file_open(struct qdl_zip *qdl_zip, const char *filename, struct qdl_file *file)
{
	char member[PATH_MAX];
	struct qdl_zip *zip = NULL;
	off_t len;
	int fd;
	int ret;

	memset(file, 0, sizeof(*file));
	file->fd = -1;
	file->zip_index = -1;

	if (qdl_zip) {
		if (qdl_zip_normalize(filename, member, sizeof(member)) < 0) {
			ux_err("\"%s\" is too long to resolve in zip archive\n", filename);
			return -1;
		}

		return qdl_file_open_member(qdl_zip_get(qdl_zip), member, file);
	}

	ret = qdl_path_split_zip(filename, &zip, member, sizeof(member));
	if (ret < 0)
		return -1;
	if (ret == 1)
		return qdl_file_open_member(zip, member, file);

	fd = open(filename, O_RDONLY | O_BINARY);
	if (fd < 0) {
		ux_err("failed to open \"%s\" for reading\n", filename);
		return -1;
	}

	len = lseek(fd, 0, SEEK_END);
	if (len < 0) {
		ux_err("failed to find end of \"%s\"\n", filename);
		close(fd);
		return -1;
	}

	lseek(fd, 0, SEEK_SET);

	file->type = QDL_FILE_TYPE_POSIX;
	file->fd = fd;
	file->size = len;

	return 0;
}

/*
 * Check whether @filename names an existing file or directory, looking
 * inside zip archives named along the path.
 */
bool qdl_file_exists(const char *filename)
{
	char member[PATH_MAX];
	struct qdl_zip *zip = NULL;
	struct stat sb;
	bool found;
	int ret;

	if (!filename || !filename[0])
		return false;

	ret = qdl_path_split_zip(filename, &zip, member, sizeof(member));
	if (ret < 0)
		return false;

	if (ret == 1) {
		found = qdl_zip_locate(zip->zip, member) >= 0 ||
			qdl_zip_has_dir(zip->zip, member);
		qdl_zip_put(zip);
		return found;
	}

	return stat(filename, &sb) == 0;
}

void *qdl_file_load(struct qdl_file *file, size_t *len)
{
	ssize_t n;
	void *buf;

	if (file->type == QDL_FILE_TYPE_UNKNOWN) {
		ux_err("internal error: attempting to load unknown file type\n");
		return NULL;
	}

	if (qdl_file_seek(file, 0, SEEK_SET) < 0) {
		ux_err("failed to rewind file before loading\n");
		return NULL;
	}

	buf = malloc(file->size ? file->size : 1);
	if (!buf) {
		ux_err("unable to allocate memory to load file\n");
		return NULL;
	}

	n = qdl_file_read_exact(file, buf, file->size);
	if (n < 0 || (size_t)n != file->size) {
		ux_err("failed to load content of file\n");
		free(buf);
		return NULL;
	}

	*len = file->size;
	return buf;
}

void qdl_file_close(struct qdl_file *file)
{
	switch (file->type) {
	case QDL_FILE_TYPE_UNKNOWN:
		break;
	case QDL_FILE_TYPE_POSIX:
		close(file->fd);
		file->fd = -1;
		break;
	case QDL_FILE_TYPE_ZIP:
		zip_fclose(file->zip_file);
		file->zip_file = NULL;
		qdl_zip_put(file->zip);
		file->zip = NULL;
		break;
	};

	file->type = QDL_FILE_TYPE_UNKNOWN;
}

size_t qdl_file_getsize(struct qdl_file *file)
{
	return file->size;
}

ssize_t qdl_file_read(struct qdl_file *file, void *buf, size_t len)
{
	ssize_t n;

	switch (file->type) {
	case QDL_FILE_TYPE_UNKNOWN:
		break;
	case QDL_FILE_TYPE_POSIX:
		return read(file->fd, buf, len);
	case QDL_FILE_TYPE_ZIP:
		n = zip_fread(file->zip_file, buf, len);
		if (n > 0)
			file->pos += n;
		return n;
	};

	return -1;
}

/*
 * Loop around qdl_file_read() until @len bytes have been read into
 * @buf. Returns the number of bytes read, which equals @len for full
 * reads and is less than @len only on EOF; negative on a read error.
 *
 * Wraps the underlying read() / zip_fread() so callers that don't
 * tolerate short reads don't have to roll their own loop. The bytes
 * past the returned length are left untouched - callers that need a
 * fixed-size buffer must zero them themselves.
 */
ssize_t qdl_file_read_exact(struct qdl_file *file, void *buf, size_t len)
{
	uint8_t *p = buf;
	size_t got = 0;
	ssize_t n;

	while (got < len) {
		n = qdl_file_read(file, p + got, len - got);
		if (n < 0)
			return -1;
		if (n == 0)
			break;
		got += (size_t)n;
	}

	return (ssize_t)got;
}

/* Reopen the member behind @file, rewinding it to offset 0. */
static int qdl_file_zip_rewind(struct qdl_file *file)
{
	zip_file_t *zf;

	zf = zip_fopen_index(file->zip->zip, file->zip_index, 0);
	if (!zf) {
		ux_err("unable to rewind zip file member\n");
		return -1;
	}

	zip_fclose(file->zip_file);
	file->zip_file = zf;
	file->pos = 0;

	return 0;
}

/* Read and discard bytes until @file is positioned at @target. */
static int qdl_file_zip_skip(struct qdl_file *file, off_t target)
{
	char buf[4096];
	size_t chunk;
	ssize_t n;

	while (file->pos < target) {
		chunk = MIN((size_t)(target - file->pos), sizeof(buf));

		n = qdl_file_read(file, buf, chunk);
		if (n <= 0) {
			ux_err("unable to seek within zip file member\n");
			return -1;
		}
	}

	return 0;
}

/*
 * Seek within a zip member. libzip can only seek within stored (that is,
 * uncompressed) entries, so a deflated member is instead rewound by
 * reopening it and repositioned by reading forward.
 */
static off_t qdl_file_zip_seek(struct qdl_file *file, off_t offset, int whence)
{
	off_t target;

	switch (whence) {
	case SEEK_SET:
		target = offset;
		break;
	case SEEK_CUR:
		target = file->pos + offset;
		break;
	case SEEK_END:
		target = (off_t)file->size + offset;
		break;
	default:
		ux_err("invalid whence in seek of zip file member\n");
		return -1;
	}

	if (target < 0 || target > (off_t)file->size) {
		ux_err("attempt to seek outside zip file member\n");
		return -1;
	}

	if (target == file->pos)
		return target;

	if (file->seekable) {
		if (zip_fseek(file->zip_file, target, SEEK_SET) == 0) {
			file->pos = target;
			return target;
		}

		/*
		 * A failed zip_fseek() leaves the member in an error state
		 * that fails every later read, so the handle has to be
		 * replaced before falling back to reading forward.
		 */
		if (qdl_file_zip_rewind(file) < 0)
			return -1;
	} else if (target < file->pos) {
		if (qdl_file_zip_rewind(file) < 0)
			return -1;
	}

	if (qdl_file_zip_skip(file, target) < 0)
		return -1;

	return file->pos;
}

off_t qdl_file_seek(struct qdl_file *file, off_t offset, int whence)
{
	switch (file->type) {
	case QDL_FILE_TYPE_UNKNOWN:
		return -1;
	case QDL_FILE_TYPE_POSIX:
		return lseek(file->fd, offset, whence);
	case QDL_FILE_TYPE_ZIP:
		return qdl_file_zip_seek(file, offset, whence);
	};

	return -1;
}

/*
 * A libzip source reading through struct qdl_file, so that content the zip
 * writer pulls in can itself live inside an archive. Only the byte range
 * [@start, @start + @size) of the file is presented.
 */
struct qdl_file_source {
	char *path;
	off_t start;
	zip_uint64_t size;

	struct qdl_file file;
	bool opened;
	zip_uint64_t left;

	zip_error_t error;
};

static void qdl_file_source_close(struct qdl_file_source *src)
{
	if (src->opened) {
		qdl_file_close(&src->file);
		src->opened = false;
	}
}

static zip_int64_t qdl_file_source_cb(void *userdata, void *data, zip_uint64_t len,
				      zip_source_cmd_t cmd)
{
	struct qdl_file_source *src = userdata;
	zip_stat_t *st;
	ssize_t n;

	switch (cmd) {
	case ZIP_SOURCE_OPEN:
		if (qdl_file_open(NULL, src->path, &src->file) < 0) {
			zip_error_set(&src->error, ZIP_ER_OPEN, 0);
			return -1;
		}
		src->opened = true;

		if (qdl_file_seek(&src->file, src->start, SEEK_SET) < 0) {
			qdl_file_source_close(src);
			zip_error_set(&src->error, ZIP_ER_SEEK, 0);
			return -1;
		}

		src->left = src->size;
		return 0;

	case ZIP_SOURCE_READ:
		if (len > src->left)
			len = src->left;
		if (!len)
			return 0;

		n = qdl_file_read_exact(&src->file, data, len);
		if (n < 0) {
			zip_error_set(&src->error, ZIP_ER_READ, 0);
			return -1;
		}

		src->left -= (zip_uint64_t)n;
		return n;

	case ZIP_SOURCE_CLOSE:
		qdl_file_source_close(src);
		return 0;

	case ZIP_SOURCE_STAT:
		if (len < sizeof(*st))
			return -1;

		st = data;
		zip_stat_init(st);
		st->valid = ZIP_STAT_SIZE;
		st->size = src->size;
		return sizeof(*st);

	case ZIP_SOURCE_ERROR:
		return zip_error_to_data(&src->error, data, len);

	case ZIP_SOURCE_FREE:
		qdl_file_source_close(src);
		zip_error_fini(&src->error);
		free(src->path);
		free(src);
		return 0;

	case ZIP_SOURCE_SUPPORTS:
		return zip_source_make_command_bitmap(ZIP_SOURCE_OPEN, ZIP_SOURCE_READ,
						      ZIP_SOURCE_CLOSE, ZIP_SOURCE_STAT,
						      ZIP_SOURCE_ERROR, ZIP_SOURCE_FREE,
						      ZIP_SOURCE_SUPPORTS, -1);

	default:
		zip_error_set(&src->error, ZIP_ER_OPNOTSUPP, 0);
		return -1;
	}
}

static bool qdl_path_is_archive_member(const char *filename)
{
	char member[PATH_MAX];
	struct qdl_zip *zip = NULL;

	if (qdl_path_split_zip(filename, &zip, member, sizeof(member)) != 1)
		return false;

	/* The archive stays cached, so this does not close it. */
	qdl_zip_put(zip);

	return true;
}

/**
 * qdl_file_zip_source() - wrap a file as a source for the zip writer
 * @zip: archive being written
 * @filename: file to read from, which may itself sit inside an archive
 * @start: offset of the first byte to take from @filename
 * @len: number of bytes to take, or -1 for everything up to the end
 *
 * Ordinary paths are handed to libzip's own file source; a file addressed
 * through an archive is streamed instead, so that repacking a build does not
 * require staging its images in memory.
 *
 * Returns: the source, which the caller must free unless it was consumed by
 * zip_file_add(), or NULL on error.
 */
struct zip_source *qdl_file_zip_source(struct zip *zip, const char *filename,
				       uint64_t start, int64_t len)
{
	struct qdl_file_source *src;
	zip_source_t *source;
	struct qdl_file probe;
	size_t size;

	if (!qdl_path_is_archive_member(filename))
		return zip_source_file(zip, filename, start, len);

	/* The writer asks for the size before it opens the source. */
	if (qdl_file_open(NULL, filename, &probe) < 0)
		return NULL;

	size = qdl_file_getsize(&probe);
	qdl_file_close(&probe);

	if (start > size) {
		ux_err("\"%s\" is too short for the requested offset\n", filename);
		return NULL;
	}

	if (len >= 0 && (uint64_t)len > size - start) {
		ux_err("\"%s\" is too short for the requested length\n", filename);
		return NULL;
	}

	src = calloc(1, sizeof(*src));
	if (!src)
		return NULL;

	src->path = strdup(filename);
	if (!src->path) {
		free(src);
		return NULL;
	}

	src->start = (off_t)start;
	src->size = len < 0 ? size - start : (zip_uint64_t)len;
	zip_error_init(&src->error);

	source = zip_source_function(zip, qdl_file_source_cb, src);
	if (!source) {
		zip_error_fini(&src->error);
		free(src->path);
		free(src);
		return NULL;
	}

	return source;
}

/*
 * Open @filename as a zip archive. Returns 0 with *@__qdl_zip set to NULL
 * when the file exists but is not an archive, so that callers can fall back
 * to treating it as a plain file.
 */
int qdl_zip_open(const char *filename, struct qdl_zip **__qdl_zip)
{
	struct qdl_zip_id id;
	struct qdl_zip *qdl_zip;
	zip_t *zip;

	*__qdl_zip = NULL;

	if (!qdl_zip_id_of(filename, &id))
		return 0;

	qdl_zip = qdl_zip_cache_lookup(filename, &id);
	if (qdl_zip) {
		*__qdl_zip = qdl_zip_get(qdl_zip);
		return 0;
	}

	zip = zip_open(filename, ZIP_RDONLY, NULL);
	if (!zip)
		return 0;

	qdl_zip = calloc(1, sizeof(*qdl_zip));
	if (!qdl_zip) {
		zip_close(zip);
		return -1;
	}

	qdl_zip->zip = zip;
	qdl_zip->refcount = 1;

	qdl_zip_cache_insert(qdl_zip, filename, &id);

	*__qdl_zip = qdl_zip;

	return 0;
}

struct qdl_zip *qdl_zip_get(struct qdl_zip *qdl_zip)
{
	if (qdl_zip)
		qdl_zip->refcount++;

	return qdl_zip;
}

void qdl_zip_put(struct qdl_zip *qdl_zip)
{
	if (qdl_zip) {
		if (--qdl_zip->refcount == 0) {
			qdl_zip_cache_unlink(qdl_zip);
			zip_close(qdl_zip->zip);
			free(qdl_zip->path);
			free(qdl_zip);
		}
	}
}
