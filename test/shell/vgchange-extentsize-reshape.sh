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

# Changing the VG extent size must rescale a pending RAID reshape length
# together with the segment length and area length; it is stored in
# extents and would otherwise describe a different amount of space.

. lib/inittest --skip-with-lvmpolld --skip-with-lvmlockd

aux lvmconf 'activation/raid_region_size = 512'

aux have_raid 1 14 0 || skip
aux prepare_vg 5

lvcreate -aey -L16m -n $lv1 $vg

# linear -> raid1
lvconvert -y --type striped --stripes 4 --stripesize 64k \
	--regionsize 128k $vg/$lv1
aux wait_for_sync $vg $lv1

# raid1 -> raid5_n
lvconvert -y --type striped --stripes 4 --stripesize 64k \
	--regionsize 128k $vg/$lv1
aux wait_for_sync $vg $lv1

# raid5_n adding stripes: the reshape is now pending
lvconvert -y --type striped --stripes 4 --stripesize 64k \
	--regionsize 128k $vg/$lv1

check lv_first_seg_field $vg/$lv1 reshape_len_le 10

vgchange -s 256k $vg

# Half the extent size doubles every extent count, the pending reshape
# length included.
check lv_first_seg_field $vg/$lv1 reshape_len_le 20

vgremove -ff $vg
