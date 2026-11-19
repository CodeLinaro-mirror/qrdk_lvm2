/*
 * Copyright (C) 2015 Red Hat, Inc. All rights reserved.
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
#include "libdm/libdevmapper.h"

static void *_mem_init(void)
{
	struct dm_pool *mem = dm_pool_create("dmstatus test", 1024);
	if (!mem) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}

	return mem;
}

static void _mem_exit(void *mem)
{
	dm_pool_destroy(mem);
}

static void _test_mirror_status(void *fixture)
{
	struct dm_pool *mem = fixture;
	struct dm_status_mirror *s = NULL;

	T_ASSERT(dm_get_status_mirror(mem,
				       "2 253:1 253:2 80/81 1 AD 3 disk 253:0 A",
				       &s));
	if (s) {
		T_ASSERT_EQUAL(s->total_regions, 81);
		T_ASSERT_EQUAL(s->insync_regions, 80);
		T_ASSERT_EQUAL(s->dev_count, 2);
		T_ASSERT_EQUAL(s->devs[0].health, 'A');
		T_ASSERT_EQUAL(s->devs[0].major, 253);
		T_ASSERT_EQUAL(s->devs[0].minor, 1);
		T_ASSERT_EQUAL(s->devs[1].health, 'D');
		T_ASSERT_EQUAL(s->devs[1].major, 253);
		T_ASSERT_EQUAL(s->devs[1].minor, 2);
		T_ASSERT_EQUAL(s->log_count, 1);
		T_ASSERT_EQUAL(s->logs[0].major, 253);
		T_ASSERT_EQUAL(s->logs[0].minor, 0);
		T_ASSERT_EQUAL(s->logs[0].health, 'A');
		T_ASSERT(!strcmp(s->log_type, "disk"));
	}

	T_ASSERT(dm_get_status_mirror(mem,
				       "4 253:1 253:2 253:3 253:4 10/10 1 ADFF 1 core",
				       &s));
	if (s) {
		T_ASSERT_EQUAL(s->total_regions, 10);
		T_ASSERT_EQUAL(s->insync_regions, 10);
		T_ASSERT_EQUAL(s->dev_count, 4);
		T_ASSERT_EQUAL(s->devs[3].minor, 4);
		T_ASSERT_EQUAL(s->devs[3].health, 'F');
		T_ASSERT_EQUAL(s->log_count, 0);
		T_ASSERT(!strcmp(s->log_type, "core"));
	}

	/* Fewer health chars than announced images or log devices. */
	T_ASSERT(!dm_get_status_mirror(mem,
				       "4 253:1 253:2 253:3 253:4 10/10 1 AD",
				       &s));
	T_ASSERT(!dm_get_status_mirror(mem,
				       "2 253:1 253:2 80/81 1 AD 6 disk 253:0 253:3 253:4 253:5",
				       &s));
	T_ASSERT(!dm_get_status_mirror(mem,
				       "2 253:1 253:2 80/81 1 AD 4 disk 253:0 253:3 A",
				       &s));
}

static void _test_raid_status(void *fixture)
{
	struct dm_pool *mem = fixture;
	struct dm_status_raid *s = NULL;

	/* dm-raid < 1.5.0 does not report sync_action or mismatch_count. */
	T_ASSERT(dm_get_status_raid(mem,
				    "raid1 2 AA 48/68",
				    &s));
	if (s) {
		T_ASSERT_EQUAL(s->total_regions, 68);
		T_ASSERT_EQUAL(s->insync_regions, 48);
		T_ASSERT_EQUAL(s->dev_count, 2);
		T_ASSERT(!s->sync_action);
		T_ASSERT_EQUAL(s->mismatch_count, 0);
		T_ASSERT_EQUAL(s->data_offset, 0);
	}

	/* dm-raid 1.5.0 status may report a full ratio while recovering. */
	T_ASSERT(dm_get_status_raid(mem,
				    "raid1 2 Aa 68/68 recover 0",
				    &s));
	if (s) {
		T_ASSERT_EQUAL(s->total_regions, 68);
		T_ASSERT_EQUAL(s->insync_regions, 67);
		T_ASSERT_EQUAL(s->dev_count, 2);
		T_ASSERT(!strcmp(s->sync_action, "recover"));
		T_ASSERT_EQUAL(s->mismatch_count, 0);
		T_ASSERT_EQUAL(s->data_offset, 0);
	}

	T_ASSERT(dm_get_status_raid(mem,
				    "raid6_zr 5 AAAAA 48/68 idle 10 20 -",
				    &s));
	if (s) {
		T_ASSERT_EQUAL(s->total_regions, 68);
		T_ASSERT_EQUAL(s->insync_regions, 48);
		T_ASSERT_EQUAL(s->dev_count, 5);
		T_ASSERT(!strcmp(s->raid_type, "raid6_zr"));
		T_ASSERT(!strcmp(s->dev_health, "AAAAA"));
		T_ASSERT(!strcmp(s->sync_action, "idle"));
		T_ASSERT_EQUAL(s->mismatch_count, 10);
		T_ASSERT_EQUAL(s->data_offset, 20);
		T_ASSERT_EQUAL(s->advertised_dev_count, 5);
	}

	/* Omitted health char: dev_count is the health length, advertised is #devs. */
	T_ASSERT(dm_get_status_raid(mem,
				    "raid1 3 AD 100/100 idle 0",
				    &s));
	if (s) {
		T_ASSERT_EQUAL(s->dev_count, 2);
		T_ASSERT_EQUAL(s->advertised_dev_count, 3);
		T_ASSERT(!strcmp(s->dev_health, "AD"));
	}

	/* The health characters remain those reported by the target. */
	T_ASSERT(dm_get_status_raid(mem,
				    "raid1 2 aa 10/20 resync 0 0 -",
				    &s));
	if (s) {
		T_ASSERT_EQUAL(s->total_regions, 20);
		T_ASSERT_EQUAL(s->insync_regions, 10);
		T_ASSERT_EQUAL(s->dev_count, 2);
		T_ASSERT(!strcmp(s->raid_type, "raid1"));
		T_ASSERT(!strcmp(s->dev_health, "aa"));
		T_ASSERT(!strcmp(s->sync_action, "resync"));
	}

	/* Do not treat all reported 'a' as all legs when a slot is omitted. */
	T_ASSERT(dm_get_status_raid(mem, "raid1 3 aa 10/20 resync 0", &s));
	if (s) {
		T_ASSERT_EQUAL(s->dev_count, 2);
		T_ASSERT_EQUAL(s->advertised_dev_count, 3);
		T_ASSERT(!strcmp(s->dev_health, "aa"));
	}

	T_ASSERT(dm_get_status_raid(mem, "raid1 3 aa 10/20 idle 0", &s));
	if (s)
		T_ASSERT(!strcmp(s->dev_health, "aa"));

	/* A complete RAID1 idle status is not rewritten either. */
	T_ASSERT(dm_get_status_raid(mem, "raid1 2 aa 10/20 idle 0", &s));
	if (s)
		T_ASSERT(!strcmp(s->dev_health, "aa"));

	T_ASSERT(dm_get_status_raid(mem, "raid1 3 -aa 10/20 resync 0", &s));
	if (s)
		T_ASSERT(!strcmp(s->dev_health, "-aa"));

	/* Other RAID levels keep all-a health unchanged. */
	T_ASSERT(dm_get_status_raid(mem, "raid5_ls 3 aaa 10/20 resync 0", &s));
	if (s)
		T_ASSERT(!strcmp(s->dev_health, "aaa"));

	T_ASSERT(dm_get_status_raid(mem, "raid5_ls 3 aaa 10/20 idle 0", &s));
	if (s)
		T_ASSERT(!strcmp(s->dev_health, "aaa"));

	T_ASSERT(dm_get_status_raid(mem, "raid10_near 4 aaaa 10/20 resync 0", &s));
	if (s)
		T_ASSERT(!strcmp(s->dev_health, "aaaa"));

}

static void _test_raid_status_aligned(void *fixture)
{
	struct dm_pool *mem = fixture;
	struct dm_status_raid *s = NULL;
	struct dm_info info = { .major = 4242, .minor = 4242 };

	/*
	 * One character per device: the string is already at its slots, so
	 * the result is the parsed status.  The device does not exist and
	 * must not be needed.
	 */
	T_ASSERT(dm_get_status_raid_aligned(mem, &info,
					    "raid6_zr 5 AAAAA 48/68 idle 10 20 -",
					    &s));
	if (s) {
		T_ASSERT_EQUAL(s->dev_count, 5);
		T_ASSERT_EQUAL(s->advertised_dev_count, 5);
		T_ASSERT(!strcmp(s->dev_health, "AAAAA"));
		T_ASSERT(!strcmp(s->raid_type, "raid6_zr"));
	}

	T_ASSERT(dm_get_status_raid_aligned(mem, &info,
					    "raid5_ls 3 aaa 10/20 idle 0",
					    &s));
	if (s)
		T_ASSERT(!strcmp(s->dev_health, "aaa"));

	T_ASSERT(dm_get_status_raid_aligned(mem, &info,
					    "raid1 2 aa 10/20 resync 0",
					    &s));
	if (s)
		T_ASSERT(!strcmp(s->dev_health, "aa"));

	/*
	 * A short string needs the table.  The device does not exist, so the
	 * alignment fails, the parsed status is released and nothing that
	 * cannot be indexed by slot is handed back.
	 */
	s = NULL;
	T_ASSERT(!dm_get_status_raid_aligned(mem, &info,
					     "raid1 3 AD 100/100 idle 0",
					     &s));
	T_ASSERT(!s);

	/* No device to read a table from: the status is returned as parsed. */
	s = NULL;
	T_ASSERT(dm_get_status_raid_aligned(mem, NULL,
					    "raid1 3 AD 100/100 idle 0",
					    &s));
	if (s) {
		T_ASSERT_EQUAL(s->dev_count, 2);
		T_ASSERT_EQUAL(s->advertised_dev_count, 3);
		T_ASSERT(!strcmp(s->dev_health, "AD"));
	}

	/* A NULL out-pointer is accepted and no status is returned. */
	T_ASSERT(dm_get_status_raid_aligned(mem, &info,
					    "raid1 2 aa 10/20 idle 0",
					    NULL));
}

static void _test_cache_status(void *fixture)
{
	struct dm_pool *mem = fixture;
	struct dm_status_cache *s = NULL;

	T_ASSERT(dm_get_status_cache(mem,
				     "8 9/2048 128 2/1024 0 4 0 0 0 0 0 1 writeback "
				     "2 migration_threshold 2048 smq 0 rw - ",
				     &s));
	if (s) {
		T_ASSERT_EQUAL(s->core_argc, 2);
		T_ASSERT(!strcmp(s->core_argv[0], "migration_threshold"));
		T_ASSERT(!strcmp(s->core_argv[1], "2048"));
		T_ASSERT(!strcmp(s->policy_name, "smq"));
		T_ASSERT_EQUAL(s->policy_argc, 0);
		T_ASSERT(!s->policy_argv);
		T_ASSERT(!s->read_only);
	}

	/* Policy args may be the last fields of the status. */
	T_ASSERT(dm_get_status_cache(mem,
				     "8 9/2048 128 2/1024 0 4 0 0 0 0 0 1 writethrough "
				     "2 migration_threshold 2048 "
				     "mq 4 random_threshold 4 sequential_threshold 512",
				     &s));
	if (s) {
		T_ASSERT(!strcmp(s->policy_name, "mq"));
		T_ASSERT_EQUAL(s->policy_argc, 4);
		T_ASSERT(!strcmp(s->policy_argv[0], "random_threshold"));
		T_ASSERT(!strcmp(s->policy_argv[3], "512"));
	}

	/* Negative or unbacked count of policy args. */
	T_ASSERT(!dm_get_status_cache(mem,
				      "8 9/2048 128 2/1024 0 4 0 0 0 0 0 1 writeback "
				      "2 migration_threshold 2048 smq -1 rw - ",
				      &s));
	T_ASSERT(!dm_get_status_cache(mem,
				      "8 9/2048 128 2/1024 0 4 0 0 0 0 0 1 writeback "
				      "2 migration_threshold 2048 smq 268435456 rw - ",
				      &s));
	T_ASSERT(!dm_get_status_cache(mem,
				      "8 9/2048 128 2/1024 0 4 0 0 0 0 0 1 writeback "
				      "2 migration_threshold 2048 smq 2147483647 rw - ",
				      &s));

	/* Negative or unbacked count of core args. */
	T_ASSERT(!dm_get_status_cache(mem,
				      "8 9/2048 128 2/1024 0 4 0 0 0 0 0 1 writeback "
				      "-2 migration_threshold 2048 smq 0 rw - ",
				      &s));
	T_ASSERT(!dm_get_status_cache(mem,
				      "8 9/2048 128 2/1024 0 4 0 0 0 0 0 1 writeback "
				      "536870912 migration_threshold 2048 smq 0 rw - ",
				      &s));
}

void dm_status_tests(struct dm_list *all_tests)
{
	struct test_suite *ts = test_suite_create(_mem_init, _mem_exit);
	if (!ts) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}

	register_test(ts, "/device-mapper/mirror/status", "parsing mirror status", _test_mirror_status);
	register_test(ts, "/device-mapper/raid/status", "parsing raid status", _test_raid_status);
	register_test(ts, "/device-mapper/raid/status-aligned", "parsing aligned raid status", _test_raid_status_aligned);
	register_test(ts, "/device-mapper/cache/status", "parsing cache status", _test_cache_status);
	dm_list_add(all_tests, &ts->list);
}
