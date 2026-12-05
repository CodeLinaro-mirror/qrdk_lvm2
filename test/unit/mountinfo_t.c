/*
 * Copyright (C) 2026 Red Hat, Inc. All rights reserved.
 *
 * This file is part of LVM2.
 *
 * This copyrighted material is made available to anyone wishing to use,
 * modify, copy, or redistribute it subject to the terms and conditions
 * of the GNU General Public License v.2.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "units.h"

/*
 * The mountinfo field decoder is internal to libdm and not exported, so
 * compile the same header libdm uses; it is pure string handling.
 */
#include "libdm/libdm-mountinfo.h"

#include <string.h>

static void test_plain_fits(void *fixture)
{
	char buf[8];

	(void) fixture;

	T_ASSERT(_unmangle_mountinfo_string("abc def", buf, sizeof(buf)));
	T_ASSERT(!strcmp(buf, "abc"));
}

static void test_exact_fit(void *fixture)
{
	char buf[4];

	(void) fixture;

	/* Three bytes and the terminator fill the buffer exactly. */
	T_ASSERT(_unmangle_mountinfo_string("abc", buf, sizeof(buf)));
	T_ASSERT(!strcmp(buf, "abc"));
}

static void test_one_byte_short(void *fixture)
{
	char buf[3];

	(void) fixture;

	T_ASSERT(!_unmangle_mountinfo_string("abc", buf, sizeof(buf)));
	/* The partial result is still terminated, never overrun. */
	T_ASSERT(!strcmp(buf, "ab"));
}

static void test_escaped_fits(void *fixture)
{
	char buf[4];

	(void) fixture;

	/* "\040" is a blank: four escaped bytes become one. */
	T_ASSERT(_unmangle_mountinfo_string("a\\040b rest", buf, sizeof(buf)));
	T_ASSERT(!strcmp(buf, "a b"));
}

static void test_escaped_short(void *fixture)
{
	char buf[3];

	(void) fixture;

	T_ASSERT(!_unmangle_mountinfo_string("a\\040b", buf, sizeof(buf)));
	T_ASSERT(!strcmp(buf, "a "));
}

static void test_backslash_escape(void *fixture)
{
	char buf[4];

	(void) fixture;

	/* "\134" is a backslash in the escape table. */
	T_ASSERT(_unmangle_mountinfo_string("\\134x y", buf, sizeof(buf)));
	T_ASSERT(!strcmp(buf, "\\x"));
}

static void test_non_octal_backslash(void *fixture)
{
	char buf[8];

	(void) fixture;

	/* Not four octal digits: the backslash is copied literally. */
	T_ASSERT(_unmangle_mountinfo_string("a\\9b c", buf, sizeof(buf)));
	T_ASSERT(!strcmp(buf, "a\\9b"));
}

static void test_field_endings(void *fixture)
{
	char buf[8];

	(void) fixture;

	T_ASSERT(_unmangle_mountinfo_string("abc\tdef", buf, sizeof(buf)));
	T_ASSERT(!strcmp(buf, "abc"));
	T_ASSERT(_unmangle_mountinfo_string("abc\ndef", buf, sizeof(buf)));
	T_ASSERT(!strcmp(buf, "abc"));
	T_ASSERT(_unmangle_mountinfo_string("abc def", buf, sizeof(buf)));
	T_ASSERT(!strcmp(buf, "abc"));
}

static void test_empty_field(void *fixture)
{
	char buf[1];

	(void) fixture;

	/* An empty field needs only the terminator. */
	T_ASSERT(_unmangle_mountinfo_string("\t", buf, sizeof(buf)));
	T_ASSERT(!buf[0]);
}

static void test_zero_size(void *fixture)
{
	char buf[1] = { 'X' };

	(void) fixture;

	T_ASSERT(!_unmangle_mountinfo_string("abc", buf, 0));
	T_ASSERT(buf[0] == 'X'); /* untouched, not a terminator */
}

#define T(path, desc, fn) \
	register_test(ts, "/base/libdm/mountinfo/" path, desc, fn)

void mountinfo_tests(struct dm_list *all_tests)
{
	struct test_suite *ts = test_suite_create(NULL, NULL);

	if (!ts) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}

	T("plain", "stops at a blank", test_plain_fits);
	T("exact_fit", "fits exactly", test_exact_fit);
	T("short", "one byte short is refused", test_one_byte_short);
	T("escaped", "decodes octal escapes", test_escaped_fits);
	T("escaped_short", "escaped field too long is refused",
	  test_escaped_short);
	T("backslash", "decodes \\134", test_backslash_escape);
	T("non_octal", "keeps a non-octal backslash", test_non_octal_backslash);
	T("endings", "blank, tab and newline end the field",
	  test_field_endings);
	T("empty", "an empty field fits in one byte", test_empty_field);
	T("zero", "a zero-size buffer is refused", test_zero_size);

	dm_list_add(all_tests, &ts->list);
}
