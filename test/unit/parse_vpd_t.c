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

#include "lib/misc/lib.h"
#include "lib/commands/toolcontext.h"
#include "lib/device/device.h"
#include "lib/device/device_id.h"

#include "units.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * lib/device/parse_vpd.c parses the VPD page 0x83 (device identification)
 * and page 0x80 (unit serial number) byte strings that libudev/systemd
 * provide for a device.  Everything is a pure buffer parser; the only
 * dependency is dev_add_scsi_wwid(), which allocates and list-adds.
 */

/*-----------------------------------------------------------------
 * format_general_id / format_t10_id
 *-----------------------------------------------------------------*/

static void _assert_str(const char *out, unsigned len, const char *expected)
{
	size_t elen = strlen(expected);

	T_ASSERT_EQUAL(len, elen);
	T_ASSERT_EQUAL(memcmp(out, expected, elen), 0);
}

/*
 * Shared function-pointer type for the formatters: byte array in, string out.
 */
typedef int (*fmt_fn_t)(const unsigned char *in, size_t in_bytes,
			char *out, size_t out_bytes);

/*
 * Assert that fn returns 0 for buffers too small to hold anything but the
 * terminator: out_bytes 0 is left untouched, out_bytes 1 and 2 hold an empty
 * string because the two-byte margin covers the space+character emit.
 */
static void _assert_small_out_bytes(fmt_fn_t fn,
				    const unsigned char *in,
				    size_t in_bytes)
{
	static const size_t small[] = { 1, 2 };
	char out[32];
	unsigned i;

	/* a zero size buffer must not be touched */
	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(fn(in, in_bytes, out, 0), 0);
	T_ASSERT_EQUAL(out[0], 'x');

	/* 1 and 2 byte buffers hold only the terminator */
	for (i = 0; i < DM_ARRAY_SIZE(small); i++) {
		memset(out, 'x', sizeof(out));
		T_ASSERT_EQUAL(fn(in, in_bytes, out, small[i]), 0);
		T_ASSERT_EQUAL(out[0], '\0');
		T_ASSERT_EQUAL(out[1], 'x');
	}
}

static void test_general_id_empty(void *fixture)
{
	char out[32];

	/* an empty input still leaves a NUL-terminated empty string */
	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(format_general_id((const unsigned char *) "", 0,
					 out, sizeof(out)), 0);
	T_ASSERT_EQUAL(out[0], '\0');

	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(format_general_id((const unsigned char *) "     ", 5,
					 out, sizeof(out)), 0);
	T_ASSERT_EQUAL(out[0], '\0');

	/* a leading NUL is treated like an empty input */
	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(format_general_id((const unsigned char *) "\0ABC", 4,
					 out, sizeof(out)), 0);
	T_ASSERT_EQUAL(out[0], '\0');
}

static void test_general_id_trim(void *fixture)
{
	char out[32];

	_assert_str(out, format_general_id((const unsigned char *) "  ACME  ", 8,
					   out, sizeof(out)), "ACME");
	_assert_str(out, format_general_id((const unsigned char *) "ACME", 4,
					   out, sizeof(out)), "ACME");
	_assert_str(out, format_general_id((const unsigned char *) "  ACME CORP  ", 13,
					   out, sizeof(out)), "ACME_CORP");
}

static void test_general_id_spaces(void *fixture)
{
	char out[32];

	/* each space becomes an underscore, unlike format_t10_id */
	_assert_str(out, format_general_id((const unsigned char *) "ACME  CORP", 10,
					   out, sizeof(out)), "ACME__CORP");
}

static void test_general_id_filter(void *fixture)
{
	char out[32];
	const char *in = "\"\x01\x80" "ACME" "\n" "\"" " CORP";

	/* quotes, non-ascii and non-printable characters are dropped */
	_assert_str(out, format_general_id((const unsigned char *) in, strlen(in),
					   out, sizeof(out)), "ACME_CORP");
}

static void test_general_id_truncate(void *fixture)
{
	char out[32];

	/* out_bytes - 2 characters fit, then the NUL terminator */
	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(format_general_id((const unsigned char *) "ABCDEFG", 7, out, 5), 3);
	_assert_str(out, 3, "ABC");

	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(format_general_id((const unsigned char *) "ABCDEFG", 7, out, 6), 4);
	_assert_str(out, 4, "ABCD");

	/* last usable byte holds the NUL, the byte past it is untouched */
	T_ASSERT_EQUAL(out[4], '\0');
	T_ASSERT_EQUAL(out[5], 'x');

	/* tiny buffers hold only the terminator, or nothing at size 0 */
	_assert_small_out_bytes(format_general_id,
				(const unsigned char *) "AB", 2);
}

static void test_general_id_in_bytes(void *fixture)
{
	char out[32];
	const unsigned char *in = (const unsigned char *) "ABCDEF";

	/* the input ends at in_bytes, not at the NUL */
	_assert_str(out, format_general_id(in, 3, out, sizeof(out)), "ABC");

	/* trailing spaces before the in_bytes limit are trimmed */
	_assert_str(out, format_general_id((const unsigned char *) "ACME  TAIL", 6,
					   out, sizeof(out)), "ACME");

	/* an in_bytes of zero produces no output */
	T_ASSERT_EQUAL(format_general_id(in, 0, out, sizeof(out)), 0);
}

static void test_general_id_nul(void *fixture)
{
	char out[32];
	unsigned char embedded[] = { 'A', 'B', 0, 'C', 'D', 0 };
	char padded[8] = "ACME";

	/* the first NUL ends the input even when in_bytes extends past it */
	_assert_str(out, format_general_id(embedded, sizeof(embedded),
					   out, sizeof(out)), "AB");

	/* the zero padded buffer that sysfs readers hand in ends at its NUL */
	_assert_str(out, format_general_id((const unsigned char *) padded, sizeof(padded),
					   out, sizeof(out)), "ACME");
}

static void test_t10_id_trim(void *fixture)
{
	char out[32];
	unsigned char in[16];

	/* fields are fixed length and space padded, not NUL terminated */
	memset(in, ' ', sizeof(in));
	memcpy(in, "ACME", 4);
	_assert_str(out, format_t10_id(in, sizeof(in), out, sizeof(out)), "ACME");

	memset(in, ' ', sizeof(in));
	memcpy(in, "  ACME  CORP", 12);
	_assert_str(out, format_t10_id(in, sizeof(in), out, sizeof(out)), "ACME_CORP");
}

static void test_t10_id_spaces(void *fixture)
{
	char out[32];

	/* a series of spaces collapses to a single underscore */
	_assert_str(out, format_t10_id((unsigned char *) "ACME   CORP", 11, out, sizeof(out)),
		    "ACME_CORP");
	/* a trailing series of spaces produces no trailing underscore */
	_assert_str(out, format_t10_id((unsigned char *) "ACME CORP   ", 12, out, sizeof(out)),
		    "ACME_CORP");
	/* a single space still separates */
	_assert_str(out, format_t10_id((unsigned char *) "ACME CORP", 9, out, sizeof(out)),
		    "ACME_CORP");
}

static void test_t10_id_filter(void *fixture)
{
	char out[32];
	unsigned char in[] = { 0x01, 'A', 0x80, '"', 'B', '\n', ' ' , 'C' };

	_assert_str(out, format_t10_id(in, sizeof(in), out, sizeof(out)), "AB_C");
}

static void test_t10_id_nul_and_truncate(void *fixture)
{
	char out[32];
	unsigned char in[] = { 'A', 0, 'B', 'C' };

	/* parsing stops at an embedded NUL, at in_bytes characters */
	_assert_str(out, format_t10_id(in, sizeof(in), out, sizeof(out)), "A");

	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(format_t10_id((unsigned char *) "ABCDEFG", 7, out, 5), 3);
	_assert_str(out, 3, "ABC");

	/* an underscore takes one of the reserved slots too */
	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(format_t10_id((unsigned char *) "A BCDEFG", 8, out, 4), 3);
	_assert_str(out, 3, "A_B");

	/* tiny buffers hold only the terminator, or nothing at size 0 */
	_assert_small_out_bytes(format_t10_id,
				(const unsigned char *) "AB", 2);
}

/*-----------------------------------------------------------------
 * parse_vpd_serial: header in[0..3], length big endian in[2..3]
 *-----------------------------------------------------------------*/

static void test_vpd_serial(void *fixture)
{
	unsigned char in[16] = { 0, 0, 0, 6, 'S', 'E', 'R', 'I', 'A', 'L' };
	char out[16];

	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(parse_vpd_serial(in, out, sizeof(out)), 6);
	T_ASSERT_EQUAL(strcmp(out, "SERIAL"), 0);
}

static void test_vpd_serial_trim(void *fixture)
{
	unsigned char in[16] = { 0, 0, 0, 8, 'S', 'E', 'R', ' ', ' ', ' ', ' ', ' ' };
	char out[16];

	/* trailing spaces are removed from the declared length */
	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(parse_vpd_serial(in, out, sizeof(out)), 3);
	T_ASSERT_EQUAL(strcmp(out, "SER"), 0);

	/* then leading spaces are skipped by advancing the input pointer */
	memset(in, ' ', sizeof(in));
	in[0] = in[1] = in[2] = 0;
	in[3] = 6;
	memcpy(in + 7, "SER", 3);
	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(parse_vpd_serial(in, out, sizeof(out)), 3);
	T_ASSERT_EQUAL(strcmp(out, "SER"), 0);
}

static void test_vpd_serial_edges(void *fixture)
{
	unsigned char in[16] = { 0, 0, 0, 6, 'S', 'E', 'R', 'I', 'A', 'L' };
	char out[16];

	/* outsize 0 returns 0 without writing to out */
	T_ASSERT_EQUAL(parse_vpd_serial(in, out, 0), 0);

	/* a zero length leaves the output alone */
	in[3] = 0;
	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(parse_vpd_serial(in, out, sizeof(out)), 0);
	T_ASSERT_EQUAL(out[0], 'x');

	/* the result is always NUL terminated and truncated to outsize */
	in[3] = 6;
	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(parse_vpd_serial(in, out, 4), 3);
	T_ASSERT_EQUAL(strcmp(out, "SER"), 0);
	T_ASSERT_EQUAL(out[3], '\0');
}

static void test_vpd_serial_long(void *fixture)
{
	unsigned char in[4 + 200];
	char out[256];
	unsigned i;

	memset(in, 'A', sizeof(in));
	in[0] = in[1] = in[2] = 0;
	in[3] = 200;

	/* length is clamped to DEV_WWID_SIZE */
	memset(out, 'x', sizeof(out));
	T_ASSERT_EQUAL(parse_vpd_serial(in, out, sizeof(out)), DEV_WWID_SIZE);
	T_ASSERT_EQUAL(strlen(out), DEV_WWID_SIZE);
	for (i = 0; i < DEV_WWID_SIZE; i++)
		T_ASSERT_EQUAL(out[i], 'A');
}

/*-----------------------------------------------------------------
 * parse_vpd_ids: 4 byte page header, then descriptors of
 * 4 byte header (type in d[1] & 0xf, length in d[3]) plus payload.
 *-----------------------------------------------------------------*/

struct vpd_page {
	unsigned char buf[512];
	int len;
};

static void _page_init(struct vpd_page *p)
{
	memset(p, 0, sizeof(*p));
	/* peripheral device type, page code 0x83, page length */
	p->buf[0] = 0x00;
	p->buf[1] = 0x83;
	p->len = 4;
}

static void _page_add(struct vpd_page *p, unsigned char type,
		      const unsigned char *data, size_t datalen)
{
	T_ASSERT(datalen <= 0xff);
	T_ASSERT(p->len + 4 + datalen <= sizeof(p->buf));

	p->buf[p->len + 0] = 0x01;	/* code set: ascii */
	p->buf[p->len + 1] = type;
	p->buf[p->len + 2] = 0;
	p->buf[p->len + 3] = (unsigned char) datalen;
	memcpy(p->buf + p->len + 4, data, datalen);
	p->len += 4 + datalen;
}

static void _page_add_t10(struct vpd_page *p, const char *vendor)
{
	char field[8];
	size_t n = strlen(vendor);

	T_ASSERT(n <= sizeof(field));

	/* T10 vendor field is exactly 8 bytes, space padded */
	memset(field, ' ', sizeof(field));
	memcpy(field, vendor, n);
	_page_add(p, 0x1, (const unsigned char *) field, sizeof(field));
}

static void _page_add_name(struct vpd_page *p, const char *name)
{
	_page_add(p, 0x8, (const unsigned char *) name, strlen(name));
}

/*
 * Check the list of wwids added by parse_vpd_ids().  expected is an
 * array of exp_count "id:type" strings, in list order.
 */
static void _check_ids(struct dm_list *ids, const char *const *expected, int exp_count)
{
	struct dev_wwid *dw;
	int count = 0;

	T_ASSERT_EQUAL(dm_list_size(ids), exp_count);

	dm_list_iterate_items(dw, ids) {
		char want[DEV_WWID_SIZE + 8];
		char *sep;
		int type;

		/* expected entry is "id:scsi_type", and ids may contain ':' */
		dm_strncpy(want, expected[count], sizeof(want));
		if (!(sep = strrchr(want, ':')))
			test_fail("bad expectation %s", expected[count]);
		*sep = '\0';
		type = atoi(sep + 1);

		if (strcmp(dw->id, want))
			test_fail("wwid %d is '%s', expected '%s'",
				  count, dw->id, want);
		if (dw->scsi_type != type)
			test_fail("wwid %s has scsi_type %u, expected %d",
				  dw->id, (unsigned) dw->scsi_type, type);
		count++;
	}
}

/*
 * Parse the page in p, check the ids it produced against expected and free
 * them.  expected may be NULL when no ids are expected.
 */
static void _check_page(struct vpd_page *p, const char *const *expected,
			int exp_count, int ret)
{
	struct dm_list ids;

	dm_list_init(&ids);
	T_ASSERT_EQUAL(parse_vpd_ids(p->buf, p->len, &ids), ret);
	_check_ids(&ids, expected, exp_count);
	free_wwids(&ids);
}

static void test_vpd_ids_empty(void *fixture)
{
	struct vpd_page p;
	static const char *const expected[] = { "t10.ACME:1" };

	_page_init(&p);
	_check_page(&p, NULL, 0, -1);

	/* descriptors whose type is not handled are skipped */
	_page_add(&p, 0x4, (const unsigned char *) "IGNORED!", 8);
	_check_page(&p, NULL, 0, -1);

	/* and one after a valid id does not inherit the size of that id */
	_page_init(&p);
	_page_add_t10(&p, "ACME");
	_page_add(&p, 0x5, (const unsigned char *) "IGNORED!", 8);
	_check_page(&p, expected, 1, -1);
}

static void test_vpd_ids_zero_len(void *fixture)
{
	struct vpd_page p;
	static const char *const expected[] = { "t10.ACME:1" };

	/* descriptors with no payload do not add an empty id */
	_page_init(&p);
	_page_add(&p, 0x1, (const unsigned char *) "", 0);
	_page_add(&p, 0x2, (const unsigned char *) "", 0);
	_page_add(&p, 0x3, (const unsigned char *) "", 0);
	_page_add(&p, 0x8, (const unsigned char *) "", 0);
	_check_page(&p, NULL, 0, -1);

	/* a zero length descriptor does not disturb the descriptors after it */
	_page_init(&p);
	_page_add(&p, 0x1, (const unsigned char *) "", 0);
	_page_add_t10(&p, "ACME");
	_check_page(&p, expected, 1, (int) strlen("t10.ACME"));

	/* but one after a valid id does not inherit the size of that id */
	_page_init(&p);
	_page_add_t10(&p, "ACME");
	_page_add(&p, 0x1, (const unsigned char *) "", 0);
	_check_page(&p, expected, 1, -1);
}

static void test_vpd_ids_t10(void *fixture)
{
	struct vpd_page p;
	static const char *const expected[] = { "t10.ACME:1" };

	_page_init(&p);
	_page_add_t10(&p, "ACME");
	_check_page(&p, expected, 1, (int) strlen("t10.ACME"));
}

static void test_vpd_ids_eui(void *fixture)
{
	struct vpd_page p;
	static const unsigned char eui8[8] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
	static const unsigned char eui12[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0xa, 0xb };
	static const unsigned char eui16[16] = { 0, 1, 2, 3, 4, 5, 6, 7,
						 8, 9, 0xa, 0xb, 0xc, 0xd, 0xe, 0xf };
	static const char *const expected8[] = { "eui.0011223344556677:2" };
	static const char *const expected12[] = { "eui.000102030405060708090a0b:2" };
	static const char *const expected16[] = {
		"eui.000102030405060708090a0b0c0d0e0f:2"
	};

	_page_init(&p);
	_page_add(&p, 0x2, eui8, sizeof(eui8));
	_check_page(&p, expected8, 1, (int) strlen("eui.0011223344556677"));

	_page_init(&p);
	_page_add(&p, 0x2, eui12, sizeof(eui12));
	_check_page(&p, expected12, 1, (int) strlen("eui.000102030405060708090a0b"));

	_page_init(&p);
	_page_add(&p, 0x2, eui16, sizeof(eui16));
	_check_page(&p, expected16, 1, (int) strlen("eui.000102030405060708090a0b0c0d0e0f"));

	/* an unsupported EUI length is not used as an id */
	_page_init(&p);
	_page_add(&p, 0x2, eui8, 7);
	_check_page(&p, NULL, 0, -1);

	/* ... and does not inherit the size of an earlier valid id */
	_page_init(&p);
	_page_add(&p, 0x2, eui8, sizeof(eui8));
	_page_add(&p, 0x2, eui8, 7);
	_check_page(&p, expected8, 1, -1);
}

static void test_vpd_ids_naa(void *fixture)
{
	struct vpd_page p;
	static const unsigned char naa8[8] = { 0x50, 0x00, 0xc5, 0x00, 0x12, 0x34, 0xab, 0xcd };
	static const unsigned char naa16[16] = { 0x60, 0x00, 0x14, 0x05, 0x00, 0x00, 0x00, 0x00,
						 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 };
	static const char *const expected8[] = { "naa.5000c5001234abcd:3" };
	static const char *const expected16[] = {
		"naa.60001405000000000000000000000001:3"
	};

	_page_init(&p);
	_page_add(&p, 0x3, naa8, sizeof(naa8));
	_check_page(&p, expected8, 1, (int) strlen("naa.5000c5001234abcd"));

	_page_init(&p);
	_page_add(&p, 0x3, naa16, sizeof(naa16));
	_check_page(&p, expected16, 1, (int) strlen("naa.60001405000000000000000000000001"));

	/* an unsupported NAA length is not used as an id */
	_page_init(&p);
	_page_add(&p, 0x3, naa16, 12);
	_check_page(&p, NULL, 0, -1);

	/* ... and does not inherit the size of an earlier valid id */
	_page_init(&p);
	_page_add(&p, 0x3, naa8, sizeof(naa8));
	_page_add(&p, 0x3, naa16, 12);
	_check_page(&p, expected8, 1, -1);
}

static void test_vpd_ids_name(void *fixture)
{
	struct vpd_page p;
	static const char *const expected_naa[] = { "naa.5000c5001234abcd:3" };
	static const char *const expected_eui[] = { "eui.0011223344556677:2" };
	static const char *const expected_upper[] = { "EUI.0011223344556677:8" };
	static const char *const expected_iqn[] = { "iqn.2001-04.com.example:disk:8" };

	/* a name starting with naa. is lowercased and typed as NAA */
	_page_init(&p);
	_page_add_name(&p, "naa.5000C5001234ABCD");
	_check_page(&p, expected_naa, 1, (int) strlen("naa.5000c5001234abcd"));

	/* the same for eui. */
	_page_init(&p);
	_page_add_name(&p, "eui.0011223344556677");
	_check_page(&p, expected_eui, 1, (int) strlen("eui.0011223344556677"));

	/* the prefix test is case sensitive, so this stays a plain name */
	_page_init(&p);
	_page_add_name(&p, "EUI.0011223344556677");
	_check_page(&p, expected_upper, 1, (int) strlen("EUI.0011223344556677"));

	/* anything else keeps type 8 and its case */
	_page_init(&p);
	_page_add_name(&p, "iqn.2001-04.com.example:disk");
	_check_page(&p, expected_iqn, 1, (int) strlen("iqn.2001-04.com.example:disk"));
}

static void test_vpd_ids_all(void *fixture)
{
	struct vpd_page p;
	static const unsigned char naa8[8] = { 0x50, 0x00, 0xc5, 0x00, 0x12, 0x34, 0xab, 0xcd };
	static const unsigned char eui8[8] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
	static const char *const expected[] = {
		"t10.ACME:1",
		"eui.0011223344556677:2",
		"naa.5000c5001234abcd:3",
		"naa.5000c5001234abcd:3",
	};

	_page_init(&p);
	/* an unhandled descriptor first, it must not disturb the rest */
	_page_add(&p, 0x5, (const unsigned char *) "IGNORED!", 8);
	_page_add_t10(&p, "ACME");
	_page_add(&p, 0x2, eui8, sizeof(eui8));
	_page_add(&p, 0x3, naa8, sizeof(naa8));
	_page_add_name(&p, "naa.5000C5001234ABCD");

	_check_page(&p, expected, 4, (int) strlen("naa.5000c5001234abcd"));
}

static void test_vpd_ids_truncated(void *fixture)
{
	struct dm_list ids;
	static const char *const expected[] = { "t10.ACME:1" };
	unsigned char buf[4 + 4 + 8];

	dm_list_init(&ids);

	/* the descriptor claims 100 bytes but the page ends after 8 */
	memset(buf, 0, sizeof(buf));
	buf[1] = 0x83;
	buf[4] = 0x01;
	buf[5] = 0x01;
	buf[7] = 100;
	memset(buf + 8, ' ', 8);
	memcpy(buf + 8, "ACME", 4);

	/* _vpd_descriptor_id_size() clamps to what is actually there */
	T_ASSERT_EQUAL(parse_vpd_ids(buf, sizeof(buf), &ids), (int) strlen("t10.ACME"));
	_check_ids(&ids, expected, 1);
	free_wwids(&ids);
}

/*-----------------------------------------------------------------*/

#define T(path, desc, fn) register_test(ts, "/device/parse-vpd/" path, desc, fn)

void parse_vpd_tests(struct dm_list *all_tests)
{
	struct test_suite *ts = test_suite_create(NULL, NULL);

	if (!ts) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}

	T("general-id-empty", "format_general_id() on empty and blank input",
	  test_general_id_empty);
	T("general-id-trim", "format_general_id() strips leading and trailing spaces",
	  test_general_id_trim);
	T("general-id-spaces", "format_general_id() maps each space to an underscore",
	  test_general_id_spaces);
	T("general-id-filter", "format_general_id() drops quotes and non-printable bytes",
	  test_general_id_filter);
	T("general-id-truncate", "format_general_id() honours out_bytes",
	  test_general_id_truncate);
	T("general-id-in-bytes", "format_general_id() honours in_bytes",
	  test_general_id_in_bytes);
	T("general-id-nul", "format_general_id() ends the input at the first NUL",
	  test_general_id_nul);

	T("t10-id-trim", "format_t10_id() strips padding from fixed size fields",
	  test_t10_id_trim);
	T("t10-id-spaces", "format_t10_id() collapses space series into one underscore",
	  test_t10_id_spaces);
	T("t10-id-filter", "format_t10_id() drops quotes and non-printable bytes",
	  test_t10_id_filter);
	T("t10-id-nul-truncate", "format_t10_id() stops at NUL and honours out_bytes",
	  test_t10_id_nul_and_truncate);

	T("serial", "parse_vpd_serial() reads a plain serial",
	  test_vpd_serial);
	T("serial-trim", "parse_vpd_serial() strips leading and trailing spaces",
	  test_vpd_serial_trim);
	T("serial-edges", "parse_vpd_serial() handles empty, zero length and small outsize",
	  test_vpd_serial_edges);
	T("serial-long", "parse_vpd_serial() clamps the length to DEV_WWID_SIZE",
	  test_vpd_serial_long);

	T("ids-empty", "parse_vpd_ids() on an empty page and unknown types",
	  test_vpd_ids_empty);
	T("ids-zero-length", "parse_vpd_ids() skips descriptors with no payload",
	  test_vpd_ids_zero_len);
	T("ids-t10", "parse_vpd_ids() reads a T10 vendor id",
	  test_vpd_ids_t10);
	T("ids-eui", "parse_vpd_ids() reads 8, 12 and 16 byte EUI-64 ids",
	  test_vpd_ids_eui);
	T("ids-naa", "parse_vpd_ids() reads 8 and 16 byte NAA ids",
	  test_vpd_ids_naa);
	T("ids-name", "parse_vpd_ids() types scsi name strings by their prefix",
	  test_vpd_ids_name);
	T("ids-all", "parse_vpd_ids() reads a page with every descriptor kind",
	  test_vpd_ids_all);
	T("ids-truncated", "parse_vpd_ids() clamps a descriptor that runs past the page",
	  test_vpd_ids_truncated);

	dm_list_add(all_tests, &ts->list);
}
