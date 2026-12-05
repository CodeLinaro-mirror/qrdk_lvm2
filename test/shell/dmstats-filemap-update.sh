#!/usr/bin/env bash

# Copyright (C) 2026 Red Hat, Inc. All rights reserved.
#
# This copyrighted material is made available to anyone wishing to use,
# modify, copy, or redistribute it subject to the terms and conditions
# of the GNU General Public License v.2.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software Foundation,
# Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA

# Updating a filemap group after its first extent is deallocated deletes
# the group leader region.  Deleting the leader destroys the group and
# clears its member bitmap, so the update must find the next member
# before the region is removed.

. lib/inittest --skip-with-lvmpolld --skip-with-lvmlockd

aux have_fs xfs || skip

# Don't attempt to test stats with driver < 4.33.00
aux driver_at_least 4 33 || skip

aux prepare_devs 1 1024

mount_dir="mnt"
mkdir -p "$mount_dir"

cleanup() {
	umount "$mount_dir" 2>/dev/null || true
	aux teardown
}
trap cleanup EXIT

mkfs.xfs "$dev1"
mount "$dev1" "$mount_dir"

fallocate -l 8m "$mount_dir/file"

# Consume region ID 0, so the filemap group leader is not bit zero.  The
# old loop only reached a safe negative index when the destroyed group's
# leader was region 0.
dmstats create --start 0 --length 8 "$dev1"

# Create the group without the monitoring daemon; the test drives the
# update itself, so the crash is not raced or hidden by dmfilemapd.
out=$(dmstats create --nomonitor --filemap "$mount_dir/file")
gid=$(echo "$out" | sed -n 's/.*group ID \([0-9][0-9]*\).*/\1/p')
test -n "$gid"
test "$gid" -ne 0

# Deallocate the start of the file, so the leader region disappears.
fallocate --punch-hole -o 0 -l 4096 "$mount_dir/file"

dmstats update_filemap --nomonitor --groupid "$gid" "$mount_dir/file"

# The surviving regions still form a group the report can read: an
# ungrouped region reports '-' as its group ID, so a digit can only
# come from a group.
dmstats list -o group_id "$dev1" | tee out
grep -q '[0-9]' out
