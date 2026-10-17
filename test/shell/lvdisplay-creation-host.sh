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

# creation_host read from metadata must not add lines or
# control characters to the output of display and reporting commands.

. lib/inittest --skip-with-lvmpolld

aux prepare_vg 1

lvcreate -an -Zn -l 1 -n $lv1 $vg
vgcfgbackup -f bak $vg

# creation_host with embedded newlines and an escape sequence
sed -e 's,^\t\t\tcreation_host = .*,creation_host = "a\n  LV Name forged\x1b[1mb",' bak > bak1
vgcfgrestore -f bak1 $vg

for i in "lvdisplay" "vgdisplay -v" "lvs -o lv_host" ; do
	$i $vg | tee out
	not grep "^ *LV Name forged" out
	grep "a?  LV Name forged?\[1mb" out
done

# Metadata itself is left unchanged
vgcfgbackup -f bak2 $vg
grep "^  LV Name forged" bak2

vgremove -ff $vg
