#!/usr/bin/env bash

# Copyright (C) 2016 Red Hat, Inc. All rights reserved.
#
# This copyrighted material is made available to anyone wishing to use,
# modify, copy, or redistribute it subject to the terms and conditions
# of the GNU General Public License v.2.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software Foundation,
# Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA



. lib/inittest --skip-with-lvmpolld

aux prepare_devs 1 8

pvcreate --setphysicalvolumesize 8m --metadatacopies 2 "$dev1"
check pv_field "$dev1" pv_size 8.00m
check pv_field "$dev1" pv_mda_count 2
pvs "$dev1"

pvresize --setphysicalvolumesize 4m -y "$dev1"
check pv_field "$dev1" pv_size 4.00m
check pv_field "$dev1" pv_mda_count 2
pvs "$dev1"

# Check physical size is checked against metadatasize
pvcreate --metadatasize 2m --metadatacopies 1 -y "$dev1"
not pvresize --setphysicalvolumesize 2m -y "$dev1" |& tee out
grep "Size must exceed physical extent start of 6144 sectors on" out
# 3MiB shall pass with 1M default alignment
pvresize --setphysicalvolumesize 3m -y "$dev1"
check pv_field "$dev1" pv_size 3.00m
check pv_field "$dev1" pv_mda_count 1
pvs "$dev1"

# Check refused reduction does not wipe the new position
# of the 2nd mda when it is within allocated extents
pvcreate --metadatacopies 2 -y "$dev1"
vgcreate -s 1m $vg "$dev1"
lvcreate -Zn -l 100%FREE -n $lv1 $vg
dd if=/dev/urandom of=data bs=1M count="$(get lv_field $vg/$lv1 lv_size --units m --nosuffix | cut -d. -f1)"
dd if=data of="$DM_DEV_DIR/$vg/$lv1" bs=1M oflag=direct
not pvresize --setphysicalvolumesize 4m -y "$dev1" |& tee out
grep "cannot resize to" out
dd if="$DM_DEV_DIR/$vg/$lv1" of=data2 bs=1M iflag=direct
cmp data data2
check pv_field "$dev1" pv_mda_count 2
vgck $vg

# Reduction passes when the 2nd mda fits behind allocated extents
lvreduce -f -l 1 $vg/$lv1
pvresize --setphysicalvolumesize 4m -y "$dev1"
check pv_field "$dev1" pv_mda_count 2
dd if="$DM_DEV_DIR/$vg/$lv1" of=data2 bs=1M iflag=direct
cmp -n 1048576 data data2
vgck $vg

vgremove -ff $vg
