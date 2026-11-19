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

# When a device cannot be created during preload, all devices already
# created for the activation are removed, also on upper levels of the tree
# and also when a created device is used by more created devices.

. lib/inittest --skip-with-lvmpolld

# Just skip this test if minor is already in use...
dmsetup info | tee info
grep -E "^Major, minor: *[0-9]+, 123" info && skip

aux prepare_vg 2

lvcreate -an -l1 -n $lv1 $vg "$dev1"
lvcreate -an -l1 -n $lv2 $vg "$dev1"
lvcreate -an -l1 -n $lv3 $vg "$dev1"
lvcreate -an -i2 -l2 -n $lv4 $vg

# Stack $lv2 on top of $lv1, and $lv4 on top of $lv3 and $lv2.
vgcfgbackup -f backup $vg
sed -e "/\t$lv2 {/,/\t$lv3 {/s/\"pv0\", [0-9]*/\"$lv1\", 0/" \
    -e "/\t$lv4 {/,\$s/\"pv0\", [0-9]*/\"$lv3\", 0/" \
    -e "/\t$lv4 {/,\$s/\"pv1\", [0-9]*/\"$lv2\", 0/" backup >backup_stacked
vgcfgrestore -f backup_stacked $vg
check lv_field $vg/$lv2 devices "$lv1(0)"
check lv_field $vg/$lv4 devices "$lv3(0),$lv2(0)"

# $lv2 cannot be created with the minor already taken by $lv1 below it.
lvchange -My --major 253 --minor 123 $vg/$lv1
lvchange -My --major 253 --minor 123 $vg/$lv2
not lvchange -ay $vg/$lv2
check inactive $vg $lv1
check inactive $vg $lv2

# $lv1 below $lv2 cannot be created with the minor already taken by $lv3,
# which is the sibling of $lv2 one level above.
lvchange -Mn $vg/$lv2
lvchange -My --major 253 --minor 123 $vg/$lv3
not lvchange -ay $vg/$lv4
check inactive $vg $lv1
check inactive $vg $lv2
check inactive $vg $lv3
check inactive $vg $lv4

# Put also $lv3 on top of $lv1, so $lv1 is used by both $lv3 and $lv2.
sed -e "/\t$lv3 {/,/\t$lv4 {/s/\"pv0\", [0-9]*/\"$lv1\", 0/" \
    backup_stacked >backup_shared
vgcfgrestore -f backup_shared $vg
check lv_field $vg/$lv3 devices "$lv1(0)"

# $lv4 cannot be created with the minor already taken by $lv1,
# which can be removed only after both $lv3 and $lv2 are removed.
lvchange -My --major 253 --minor 123 $vg/$lv1
lvchange -My --major 253 --minor 123 $vg/$lv4
not lvchange -ay $vg/$lv4
check inactive $vg $lv1
check inactive $vg $lv2
check inactive $vg $lv3
check inactive $vg $lv4

vgcfgrestore -f backup $vg
vgchange -ay $vg

vgremove -f $vg
