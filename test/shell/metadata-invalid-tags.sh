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

. lib/inittest --skip-with-lvmpolld

aux prepare_pvs 1
get_devs

vgcreate $SHARED "$vg" "$dev1"
lvcreate -an -l1 -n "$lv1" "$vg"
vgchange --addtag vg_tag "$vg"
pvchange --addtag pv_tag "$dev1"
lvchange --addtag lv_tag "$vg/$lv1"
vgcfgbackup -f metadata "$vg"

# Valid metadata tags must continue to import.
grep 'tags = \["vg_tag"\]' metadata
grep 'tags = \["pv_tag"\]' metadata
grep 'tags = \["lv_tag"\]' metadata
vgcfgrestore --test -f metadata "$vg"

# Reject an invalid tag on every object that carries one.
for unit in vg pv lv; do
	sed "s/\"${unit}_tag\"/\"bad tag\"/" metadata > "bad_${unit}_tag"
	grep 'tags = \["bad tag"\]' "bad_${unit}_tag"
	not vgcfgrestore --test -f "bad_${unit}_tag" "$vg" 2>err
	grep "Couldn't read tags" err
done

# Segment tags are not checked by vg_validate(), so reject them during import.
sed "/^[[:space:]]*segment1 {$/a\\
\t\t\ttags = [\"bad tag\"]" metadata > bad_seg_tag
grep 'tags = \["bad tag"\]' bad_seg_tag
not vgcfgrestore --test -f bad_seg_tag "$vg" 2>err
grep "Couldn't read tags" err

vgremove -ff "$vg"
