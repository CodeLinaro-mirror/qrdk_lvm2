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

static void *_mem_init(void)
{
	struct dm_pool *mem = dm_pool_create("pool test", 1024);

	if (!mem) {
		fprintf(stderr, "out of memory");
		exit(1);
	}

	return mem;
}

static void _mem_exit(void *mem)
{
	dm_pool_destroy(mem);
}

/*
 * A hint is turned into a chunk size by adding the chunk header and the
 * alignment.  When that sum wraps the pool has to refuse the request;
 * handing the wrapped size to the chunk allocator writes its header past
 * a much smaller malloc.
 */
static void test_wrapped_hint(void *fixture)
{
	struct dm_pool *mem = fixture;

	/* Warm up: the hint is measured against an existing chunk. */
	T_ASSERT(dm_pool_alloc(mem, 1));

	T_ASSERT(!dm_pool_begin_object(mem, (size_t) -1));

	/* A hint that fits is still accepted and the pool stays usable. */
	T_ASSERT(dm_pool_begin_object(mem, 64));
	T_ASSERT(dm_pool_end_object(mem));
	T_ASSERT(dm_pool_alloc(mem, 16));
}

/*
 * A growth is turned into a chunk size from the current object length plus
 * the new bytes, doubled when it is large.  Both sums can wrap and must be
 * refused before the chunk allocator sees them.
 */
static void test_wrapped_grow(void *fixture)
{
	struct dm_pool *mem = fixture;
	const char payload[8] = "1234567";

	T_ASSERT(dm_pool_alloc(mem, 1));
	T_ASSERT(dm_pool_begin_object(mem, 16));

	/*
	 * The object length plus the new bytes does not wrap, but the
	 * doubled chunk size does.
	 */
	T_ASSERT(!dm_pool_grow_object(mem, payload, (size_t) -1));

	/* The object length plus the new bytes wraps. */
	T_ASSERT(dm_pool_grow_object(mem, payload, sizeof(payload)));
	T_ASSERT(!dm_pool_grow_object(mem, payload, (size_t) -8));

	/* A refused growth does not consume the data already stored. */
	T_ASSERT(dm_pool_end_object(mem));
}

#define T(path, desc, fn) register_test(ts, "/base/pool/" path, desc, fn)

void pool_tests(struct dm_list *all_tests)
{
	struct test_suite *ts = test_suite_create(_mem_init, _mem_exit);
	if (!ts) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}

	T("wrapped-hint", "a hint whose chunk size wraps is refused",
	  test_wrapped_hint);
	T("wrapped-grow", "a growth whose chunk size wraps is refused",
	  test_wrapped_grow);

	dm_list_add(all_tests, &ts->list);
}
