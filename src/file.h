/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#ifndef __QDL_FILE_H__
#define __QDL_FILE_H__

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

struct zip;
struct zip_file;
struct zip_source;

enum qdl_file_type {
	QDL_FILE_TYPE_UNKNOWN,
	QDL_FILE_TYPE_POSIX,
	QDL_FILE_TYPE_ZIP,
};

struct qdl_file {
	enum qdl_file_type type;

	size_t size;

	int fd;
	struct zip_file *zip_file;

	/*
	 * Zip members only: an owned reference to the archive the member came
	 * from, the member's index within it, whether libzip can seek within
	 * it and the current read offset. Index and offset let qdl_file_seek()
	 * emulate a rewind by reopening the member, as libzip can only seek
	 * within stored (uncompressed) entries.
	 */
	struct qdl_zip *zip;
	int64_t zip_index;
	bool seekable;
	off_t pos;
};

struct qdl_zip;

int qdl_file_open(struct qdl_zip *qzip, const char *filename, struct qdl_file *file);
void *qdl_file_load(struct qdl_file *file, size_t *len);
void qdl_file_close(struct qdl_file *file);
size_t qdl_file_getsize(struct qdl_file *file);
ssize_t qdl_file_read(struct qdl_file *file, void *buf, size_t len);
ssize_t qdl_file_read_exact(struct qdl_file *file, void *buf, size_t len);
off_t qdl_file_seek(struct qdl_file *file, off_t offset, int whence);
bool qdl_file_exists(const char *filename);
struct zip_source *qdl_file_zip_source(struct zip *zip, const char *filename,
				       uint64_t start, int64_t len);

int qdl_zip_open(const char *filename, struct qdl_zip **__qdl_zip);
struct qdl_zip *qdl_zip_get(struct qdl_zip *qzip);
void qdl_zip_put(struct qdl_zip *qzip);
#endif
