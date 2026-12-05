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

# A read-only LV named like a tracked split image reaches lv_raid_merge()
# without being a real raid image.  Its parent is a plain LV and has no
# metadata sub LVs, so the merge must refuse it instead of reading the
# missing metadata area.

. lib/inittest --skip-with-lvmpolld --skip-with-lvmlockd

aux prepare_vg 1

lvcreate -an -l2 -n base "$vg"

CRAFTED="$PWD/lvconvert-raid-merge.d"
mkdir -p "$CRAFTED"
trap 'rm -rf "$CRAFTED"' EXIT

vgcfgbackup -f "$CRAFTED/base" "$vg"

# The name is reserved for lvcreate, so the image LV is imported from a
# backup instead.  The parent "base" is a striped LV.
awk '
	/^[[:space:]]*logical_volumes \{/ {
		print
		print "\t\tbase_rimage_0 {"
		print "\t\t\tid = \"AAAAAA-AAAA-AAAA-AAAA-AAAA-AAAA-AAAAA1\""
		print "\t\t\tstatus = [\"READ\", \"VISIBLE\"]"
		print "\t\t\tflags = []"
		print "\t\t\tsegment_count = 1"
		print "\t\t\tsegment1 {"
		print "\t\t\t\tstart_extent = 0"
		print "\t\t\t\textent_count = 1"
		print "\t\t\t\ttype = \"striped\""
		print "\t\t\t\tstripe_count = 1"
		print "\t\t\t\tstripes = [\"pv0\", 2]"
		print "\t\t\t}"
		print "\t\t}"
		next
	}
	{ print }
' "$CRAFTED/base" > "$CRAFTED/parent"

vgcfgrestore --force -f "$CRAFTED/parent" "$vg"

not lvconvert --merge "$vg/base_rimage_0" 2>err
grep "non-raid1" err

vgremove -ff "$vg"
