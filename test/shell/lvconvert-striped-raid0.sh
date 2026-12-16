#!/usr/bin/env bash

# Copyright (C) 2018,2026 Red Hat, Inc. All rights reserved.
#
# This copyrighted material is made available to anyone wishing to use,
# modify, copy, or redistribute it subject to the terms and conditions
# of the GNU General Public License v.2.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software Foundation,
# Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA



. lib/inittest --skip-with-lvmpolld

aux have_raid 1 7 0 || skip
aux have_fs ext2 || skip

aux prepare_vg 3 24

lvcreate -aey --type striped -i 3 -l 12 -n $lv $vg
lvextend -l +12 $vg/$lv
check lv_field $vg/$lv lv_size "12.00m"

# The conversion only moves areas between LV layers, so data must survive it
aux mkdev_md5sum $vg $lv

lvconvert -y --type raid0_meta $vg/$lv
check lv_field $vg/$lv segtype "raid0_meta"
check dev_md5sum $vg $lv

# No reshape space takes part in this conversion, it must not reach the metadata
vgcfgbackup -f backup $vg
not grep reshape_count backup

# Converting back to striped retrieves the same areas and drops the rimage LVs
lvconvert -y --type striped $vg/$lv
check lv_field $vg/$lv segtype "striped"
check lv_field $vg/$lv lv_size "12.00m"
check dev_md5sum $vg $lv
check vg_field $vg lv_count 1

vgremove -ff $vg
