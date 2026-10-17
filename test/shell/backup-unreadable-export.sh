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

# A VG whose exported metadata cannot be read back never gets
# an up-to-date backup, so commands only reading the VG
# must not archive it again and again.

. lib/inittest --skip-with-lvmpolld --skip-with-lvmlockd

aux prepare_devs 1

vgcreate $vg "$dev1"
vgcfgbackup -f meta $vg

# -1 is imported as UINT64_MAX and exported as a number the parser rejects
sed -i -e 's/pe_start = [0-9]*/pe_start = -1/' meta
pvck --repairtype metadata -y -f meta "$dev1"

aux lvmconf "backup/archive = 1" "backup/backup = 1"

for i in 1 2; do
	vgs $vg 2>&1 | tee out
	grep "Skipping backup of volume group $vg" out
	vgscan
	vgdisplay $vg
	test ! -e "etc/backup/$vg"
	test -z "$(ls etc/archive 2>/dev/null)"
done
