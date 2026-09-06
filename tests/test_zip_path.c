// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#define _FILE_OFFSET_BITS 64
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#define _XOPEN_SOURCE 700

#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include <cmocka.h>
#include <zip.h>

#include "common.h"
#include "file.h"
#include "qdl.h"

#ifdef _WIN32
const char *__progname = "test_zip_path";
#endif

#define PAYLOAD_SIZE 65536

#define ARCHIVE_NAME "build.zip"
#define PLAIN_NAME "plain.txt"

#define JSON_MEMBER "flashmap.json"
#define STORED_MEMBER "images/stored.img"
#define DEFLATED_MEMBER "images/deflated.img"
#define DEEP_MEMBER "images/nested/deep.txt"

static const char json_text[] = "{ \"version\": \"1.1.0\" }";
static const char plain_text[] = "not an archive";
static const char deep_text[] = "deep";

static uint8_t payload[PAYLOAD_SIZE];

static char tmpdir[PATH_MAX];
static char archive_path[PATH_MAX];
static char plain_path[PATH_MAX];

void ux_err(const char *fmt, ...)
{
	(void)fmt;
}

void ux_debug(const char *fmt, ...)
{
	(void)fmt;
}

/* Distinct-per-offset content, so a seek can be verified by a single read. */
static uint8_t payload_byte(size_t offset)
{
	return (uint8_t)(offset * 7 + 3);
}

static void join(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int ret;

	va_start(ap, fmt);
	ret = vsnprintf(buf, size, fmt, ap);
	va_end(ap);

	assert_true(ret > 0 && (size_t)ret < size);
}

static void add_member(zip_t *za, const char *name, const void *data, size_t len,
		       zip_int32_t method)
{
	zip_source_t *src;
	zip_int64_t idx;

	src = zip_source_buffer(za, data, len, 0);
	assert_non_null(src);

	idx = zip_file_add(za, name, src, ZIP_FL_OVERWRITE);
	assert_true(idx >= 0);

	assert_int_equal(zip_set_file_compression(za, idx, method, 0), 0);
}

static int setup_fixture(void **state)
{
	zip_t *za;
	FILE *fp;
	size_t i;

	(void)state;

	for (i = 0; i < sizeof(payload); i++)
		payload[i] = payload_byte(i);

	if (test_make_temp_dir(tmpdir, sizeof(tmpdir), "qdl-zip-path"))
		return -1;

	join(archive_path, sizeof(archive_path), "%s/%s", tmpdir, ARCHIVE_NAME);
	join(plain_path, sizeof(plain_path), "%s/%s", tmpdir, PLAIN_NAME);

	fp = fopen(plain_path, "wb");
	if (!fp)
		return -1;
	fwrite(plain_text, 1, strlen(plain_text), fp);
	fclose(fp);

	/*
	 * The buffers handed to zip_source_buffer() are not copied, so they
	 * have to outlive zip_close(); all of them are static.
	 */
	za = zip_open(archive_path, ZIP_CREATE | ZIP_TRUNCATE, NULL);
	if (!za)
		return -1;

	add_member(za, JSON_MEMBER, json_text, strlen(json_text), ZIP_CM_STORE);
	add_member(za, STORED_MEMBER, payload, sizeof(payload), ZIP_CM_STORE);
	add_member(za, DEFLATED_MEMBER, payload, sizeof(payload), ZIP_CM_DEFLATE);
	add_member(za, DEEP_MEMBER, deep_text, strlen(deep_text), ZIP_CM_DEFLATE);

	if (zip_close(za) < 0)
		return -1;

	return 0;
}

static int teardown_fixture(void **state)
{
	(void)state;

	unlink(archive_path);
	unlink(plain_path);
	rmdir(tmpdir);

	return 0;
}

static void open_in_archive(struct qdl_file *file, const char *member)
{
	char path[PATH_MAX];

	join(path, sizeof(path), "%s/%s", archive_path, member);

	if (qdl_file_open(NULL, path, file))
		fail_msg("failed to open \"%s\"", path);
}

static void test_plain_file_is_unaffected(void **state)
{
	struct qdl_file file;
	size_t len;
	char *buf;

	(void)state;

	assert_int_equal(qdl_file_open(NULL, plain_path, &file), 0);
	assert_int_equal(qdl_file_getsize(&file), strlen(plain_text));

	buf = qdl_file_load(&file, &len);
	assert_non_null(buf);
	assert_int_equal(len, strlen(plain_text));
	assert_memory_equal(buf, plain_text, len);

	free(buf);
	qdl_file_close(&file);
}

static void test_member_is_reachable_by_path(void **state)
{
	struct qdl_file file;
	size_t len;
	char *buf;

	(void)state;

	open_in_archive(&file, JSON_MEMBER);
	assert_int_equal(qdl_file_getsize(&file), strlen(json_text));

	buf = qdl_file_load(&file, &len);
	assert_non_null(buf);
	assert_int_equal(len, strlen(json_text));
	assert_memory_equal(buf, json_text, len);

	free(buf);
	qdl_file_close(&file);
}

static void test_member_in_subdirectory(void **state)
{
	struct qdl_file file;
	uint8_t buf[16];

	(void)state;

	open_in_archive(&file, DEFLATED_MEMBER);
	assert_int_equal(qdl_file_getsize(&file), sizeof(payload));
	assert_int_equal(qdl_file_read_exact(&file, buf, sizeof(buf)), sizeof(buf));
	assert_memory_equal(buf, payload, sizeof(buf));

	qdl_file_close(&file);
}

static void test_dot_components_are_resolved(void **state)
{
	struct qdl_file file;

	(void)state;

	open_in_archive(&file, "./images/nested/../stored.img");
	assert_int_equal(qdl_file_getsize(&file), sizeof(payload));

	qdl_file_close(&file);
}

static void test_missing_member_fails(void **state)
{
	struct qdl_file file;
	char path[PATH_MAX];

	(void)state;

	join(path, sizeof(path), "%s/images/absent.img", archive_path);
	assert_int_equal(qdl_file_open(NULL, path, &file), -1);
}

static void test_regular_file_is_not_traversed(void **state)
{
	struct qdl_file file;
	char path[PATH_MAX];

	(void)state;

	join(path, sizeof(path), "%s/inner", plain_path);
	assert_int_equal(qdl_file_open(NULL, path, &file), -1);
	assert_false(qdl_file_exists(path));
}

static void test_exists_covers_members_and_directories(void **state)
{
	char path[PATH_MAX];

	(void)state;

	assert_true(qdl_file_exists(plain_path));
	assert_true(qdl_file_exists(archive_path));

	join(path, sizeof(path), "%s/%s", archive_path, STORED_MEMBER);
	assert_true(qdl_file_exists(path));

	/* Directories are implicit in an archive, but still exist. */
	join(path, sizeof(path), "%s/images", archive_path);
	assert_true(qdl_file_exists(path));

	join(path, sizeof(path), "%s/images/nested", archive_path);
	assert_true(qdl_file_exists(path));

	join(path, sizeof(path), "%s/images/absent.img", archive_path);
	assert_false(qdl_file_exists(path));

	join(path, sizeof(path), "%s/absent", archive_path);
	assert_false(qdl_file_exists(path));

	join(path, sizeof(path), "%s/absent/absent.img", tmpdir);
	assert_false(qdl_file_exists(path));
}

/*
 * Seeking is the interesting part of the member abstraction: libzip can only
 * seek within stored entries, so a deflated one has to be repositioned by
 * reopening and reading forward. Both must behave like an ordinary file.
 */
static void assert_seekable(const char *member)
{
	struct qdl_file file;
	uint8_t buf[8];

	open_in_archive(&file, member);

	assert_int_equal(qdl_file_seek(&file, 0, SEEK_END), sizeof(payload));
	assert_int_equal(qdl_file_read(&file, buf, sizeof(buf)), 0);

	/* Backwards, which is where a deflated member needs a reopen. */
	assert_int_equal(qdl_file_seek(&file, 4096, SEEK_SET), 4096);
	assert_int_equal(qdl_file_read_exact(&file, buf, sizeof(buf)), sizeof(buf));
	assert_memory_equal(buf, payload + 4096, sizeof(buf));

	/* Forwards, relative to the position left by the read above. */
	assert_int_equal(qdl_file_seek(&file, 1016, SEEK_CUR), 5120);
	assert_int_equal(qdl_file_read_exact(&file, buf, sizeof(buf)), sizeof(buf));
	assert_memory_equal(buf, payload + 5120, sizeof(buf));

	assert_int_equal(qdl_file_seek(&file, -16, SEEK_END), sizeof(payload) - 16);
	assert_int_equal(qdl_file_read_exact(&file, buf, sizeof(buf)), sizeof(buf));
	assert_memory_equal(buf, payload + sizeof(payload) - 16, sizeof(buf));

	assert_int_equal(qdl_file_seek(&file, 0, SEEK_SET), 0);
	assert_int_equal(qdl_file_read_exact(&file, buf, sizeof(buf)), sizeof(buf));
	assert_memory_equal(buf, payload, sizeof(buf));

	assert_int_equal(qdl_file_seek(&file, -1, SEEK_SET), -1);
	assert_int_equal(qdl_file_seek(&file, 1, SEEK_END), -1);

	qdl_file_close(&file);
}

static void test_seek_within_stored_member(void **state)
{
	(void)state;

	assert_seekable(STORED_MEMBER);
}

static void test_seek_within_deflated_member(void **state)
{
	(void)state;

	assert_seekable(DEFLATED_MEMBER);
}

static void test_load_rewinds_the_member(void **state)
{
	struct qdl_file file;
	size_t len;
	char *buf;

	(void)state;

	open_in_archive(&file, DEFLATED_MEMBER);

	assert_int_equal(qdl_file_seek(&file, 1024, SEEK_SET), 1024);

	buf = qdl_file_load(&file, &len);
	assert_non_null(buf);
	assert_int_equal(len, sizeof(payload));
	assert_memory_equal(buf, payload, len);

	free(buf);
	qdl_file_close(&file);
}

/* Members can also be addressed relative to an explicitly opened archive. */
static void test_explicit_archive_reference(void **state)
{
	struct qdl_file file;
	struct qdl_zip *zip = NULL;
	uint8_t buf[16];

	(void)state;

	assert_int_equal(qdl_zip_open(archive_path, &zip), 0);
	assert_non_null(zip);

	assert_int_equal(qdl_file_open(zip, STORED_MEMBER, &file), 0);
	assert_int_equal(qdl_file_read_exact(&file, buf, sizeof(buf)), sizeof(buf));
	assert_memory_equal(buf, payload, sizeof(buf));
	qdl_file_close(&file);

	/* The open member holds its own reference, so this must be safe. */
	qdl_zip_put(zip);
}

/*
 * Repacking a build reads its images through qdl_file_zip_source(), so a
 * member of one archive has to be usable as the content of another - here
 * as a byte range, the way a sparse chunk is written.
 */
static void assert_repacked(const char *member, zip_uint64_t start, zip_int64_t len)
{
	char out_path[PATH_MAX];
	char member_path[PATH_MAX];
	struct qdl_file file;
	zip_source_t *src;
	zip_t *out;
	size_t written;
	char *buf;

	join(out_path, sizeof(out_path), "%s/out.zip", tmpdir);
	join(member_path, sizeof(member_path), "%s/%s", archive_path, member);

	out = zip_open(out_path, ZIP_CREATE | ZIP_TRUNCATE, NULL);
	assert_non_null(out);

	src = qdl_file_zip_source(out, member_path, start, len);
	assert_non_null(src);
	assert_true(zip_file_add(out, "chunk.bin", src, ZIP_FL_OVERWRITE) >= 0);
	assert_int_equal(zip_close(out), 0);

	join(member_path, sizeof(member_path), "%s/chunk.bin", out_path);
	assert_int_equal(qdl_file_open(NULL, member_path, &file), 0);

	buf = qdl_file_load(&file, &written);
	assert_non_null(buf);
	assert_int_equal(written, (size_t)len);
	assert_memory_equal(buf, payload + start, written);

	free(buf);
	qdl_file_close(&file);
	unlink(out_path);
}

static void test_stored_member_can_be_repacked(void **state)
{
	(void)state;

	assert_repacked(STORED_MEMBER, 1024, 4096);
}

static void test_deflated_member_can_be_repacked(void **state)
{
	(void)state;

	assert_repacked(DEFLATED_MEMBER, 0, PAYLOAD_SIZE);
}

static void test_plain_file_is_not_an_archive(void **state)
{
	struct qdl_zip *zip = (struct qdl_zip *)-1;

	(void)state;

	assert_int_equal(qdl_zip_open(plain_path, &zip), 0);
	assert_null(zip);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_plain_file_is_unaffected),
		cmocka_unit_test(test_member_is_reachable_by_path),
		cmocka_unit_test(test_member_in_subdirectory),
		cmocka_unit_test(test_dot_components_are_resolved),
		cmocka_unit_test(test_missing_member_fails),
		cmocka_unit_test(test_regular_file_is_not_traversed),
		cmocka_unit_test(test_exists_covers_members_and_directories),
		cmocka_unit_test(test_seek_within_stored_member),
		cmocka_unit_test(test_seek_within_deflated_member),
		cmocka_unit_test(test_load_rewinds_the_member),
		cmocka_unit_test(test_explicit_archive_reference),
		cmocka_unit_test(test_stored_member_can_be_repacked),
		cmocka_unit_test(test_deflated_member_can_be_repacked),
		cmocka_unit_test(test_plain_file_is_not_an_archive),
	};

	return cmocka_run_group_tests(tests, setup_fixture, teardown_fixture);
}
