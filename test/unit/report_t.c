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

#include <stddef.h>

#include "units.h"
#include "libdm/libdevmapper.h"

struct report_object {
	const char *name;
};

static void *_get_object(void *object)
{
	return object;
}

static int _name_disp(struct dm_report *rh,
		      struct dm_pool *mem __attribute__((unused)),
		      struct dm_report_field *field, const void *data,
		      void *private __attribute__((unused)))
{
	return dm_report_field_string(rh, field, (const char *const *) data);
}

static int _failing_disp(struct dm_report *rh __attribute__((unused)),
			 struct dm_pool *mem __attribute__((unused)),
			 struct dm_report_field *field __attribute__((unused)),
			 const void *data __attribute__((unused)),
			 void *private __attribute__((unused)))
{
	/* A field the report cannot compute fails the whole row. */
	return 0;
}

#define TEST_REPORT_TYPE 1

static const struct dm_report_object_type _test_types[] = {
	{ TEST_REPORT_TYPE, "Test Object", "tst_", _get_object },
	{ 0, "", "", NULL }
};

static const struct dm_report_field_type _test_fields[] = {
	{ TEST_REPORT_TYPE, DM_REPORT_FIELD_TYPE_STRING,
	  offsetof(struct report_object, name), 8,
	  "tst_name", "Name", _name_disp,
	  "A value the report can compute." },
	{ TEST_REPORT_TYPE, DM_REPORT_FIELD_TYPE_STRING,
	  offsetof(struct report_object, name), 8,
	  "tst_fail", "Failing", _failing_disp,
	  "A value the report cannot compute." },
	{ 0 }
};

static struct dm_report *_report_init(const char *fields)
{
	uint32_t report_types = TEST_REPORT_TYPE;

	return dm_report_init(&report_types, _test_types, _test_fields,
			      fields, " ", 0, NULL, NULL);
}

static void test_computed_row(void *fixture __attribute__((unused)))
{
	struct report_object object = { .name = "lv" };
	struct dm_report *rh = _report_init("tst_name");
	int selected = 0;
	int r;

	T_ASSERT(rh);
	r = dm_report_object_is_selected(rh, &object, 0, &selected);
	dm_report_free(rh);

	T_ASSERT_EQUAL(r, 1);
	T_ASSERT_EQUAL(selected, 1);
}

static void test_failed_row(void *fixture __attribute__((unused)))
{
	struct report_object object = { .name = "lv" };
	struct dm_report *rh = _report_init("tst_fail");
	/* A stale result from the previous object must be replaced. */
	int selected = 1;
	int r;

	T_ASSERT(rh);
	r = dm_report_object_is_selected(rh, &object, 0, &selected);
	dm_report_free(rh);

	T_ASSERT_EQUAL(r, 0);
	T_ASSERT_EQUAL(selected, 0);
}

#define T(path, desc, fn) register_test(ts, "/base/report/" path, desc, fn)

void report_tests(struct dm_list *all_tests)
{
	struct test_suite *ts = test_suite_create(NULL, NULL);
	if (!ts) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}

	T("computed-row", "a reportable row is selected", test_computed_row);
	T("failed-row", "a row whose report fails is not selected",
	  test_failed_row);

	dm_list_add(all_tests, &ts->list);
}
