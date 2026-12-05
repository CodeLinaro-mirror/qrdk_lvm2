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

#include <sys/stat.h>
#include <unistd.h>

/*
 * A pid file left behind by a crashed daemon must be tightened too: the
 * owner-only mode closes the shared-lock denial, and O_CREAT applies it
 * only when the file is created.
 */
static void test_existing_file(void *fixture)
{
	char path[] = "lockfile_t.XXXXXX";
	struct stat st;
	int fd;

	(void) fixture;

	T_ASSERT((fd = mkstemp(path)) >= 0);
	T_ASSERT(!close(fd));

	/* An older daemon left its pid file readable by every user. */
	T_ASSERT(!chmod(path, 0644));
	T_ASSERT(!stat(path, &st));
	T_ASSERT_EQUAL(st.st_mode & 0777, 0644);

	T_ASSERT(dm_create_lockfile(path));

	T_ASSERT(!stat(path, &st));
	T_ASSERT_EQUAL(st.st_mode & 0777, 0600);

	T_ASSERT(!unlink(path));
}

#define T(path, desc, fn) \
	register_test(ts, "/base/libdm/lockfile/" path, desc, fn)

void lockfile_tests(struct dm_list *all_tests)
{
	struct test_suite *ts = test_suite_create(NULL, NULL);

	if (!ts) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}

	T("existing", "an existing pid file is made owner-only",
	  test_existing_file);

	dm_list_add(all_tests, &ts->list);
}
