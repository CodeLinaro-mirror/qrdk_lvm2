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

test_description='Shared VGs are ignored when lvmlockd is not used'

. lib/inittest --skip-with-lvmpolld --skip-with-lvmlockd

aux prepare_devs 1

vgcreate $vg "$dev1"
lvcreate -an -Zn -l1 -n $lv1 $vg

# Turn the local VG into what a host using lvmlockd would have written.
vgcfgbackup -f bak $vg
sed -e 's|^\(\t\)seqno = .*|&\n\1lock_type = "dlm"\n\1lock_args = "1.0.0:test"|' bak > bak-shared
grep 'lock_type = "dlm"' bak-shared
vgcfgrestore -f bak-shared $vg

# Not reported unless asked for.
vgs -o name | tee out
not grep $vg out
lvs -o vg_name | tee out
not grep $vg out
pvs -o vg_name | tee out
not grep $vg out
check vg_field $vg vg_lock_type "dlm" --shared
check vg_attr_bit cluster $vg "s" --shared

# Not usable.
not vgs $vg 2>err
grep "requires lvmlockd" err
not vgchange -ay $vg
not vgchange -aay --autoactivation event $vg
not lvchange -ay $vg/$lv1
not lvcreate -an -Zn -l1 $vg
not lvremove -ff $vg/$lv1
not vgremove -ff $vg
not dmsetup info $vg-$lv1

# Not autoactivated.
pvscan --cache --listvg --checkcomplete --vgonline --autoactivation event \
	--udevoutput --journal=output "$dev1" | tee out
not grep LVM_VG_NAME_COMPLETE out
pvscan --cache -aay "$dev1"
not dmsetup info $vg-$lv1

check vg_field $vg lv_count "1" --shared
