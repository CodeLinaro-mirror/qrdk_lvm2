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

# When resume of a newly created device fails, the devices created
# for the activation are removed and no device is left suspended.

. lib/inittest --skip-with-lvmpolld

aux have_cache 1 10 0 || skip
aux target_at_least dm-zero 1 0 0 || skip "missing dm-zero target"

aux prepare_vg 1

# Cache target is loaded either into the top-level LV, or with a snapshot
# into the -real device below the origin and the snapshot.
for snapshot in no yes; do
	lvcreate -l1 -n $lv1 $vg
	lvcreate -H -L1 -n $lv2 --chunksize 32k --poolmetadatasize 4M \
		--poolmetadataspare n $vg/$lv1
	test "$snapshot" = no || lvcreate -s -l2 -n $lv3 $vg/$lv1
	vgchange -an $vg

	# Use 64GiB of zeros as cache pool data: the table of such cache
	# still loads, but its mappings cannot fit in the pool metadata,
	# so the kernel fails to resume the device.
	vgcfgbackup -f backup $vg
	sed -e "/\t${lv2}_cpool {/,/^\t\t}/s/extent_count = .*/extent_count = 131072/" \
	    -e "/\t${lv2}_cpool_cdata {/,/^\t\t}/s/extent_count = .*/extent_count = 131072/" \
	    -e "/\t${lv2}_cpool_cdata {/,/^\t\t}/s/type = \"striped\"/type = \"zero\"/" \
	    backup >backup_zero
	vgcfgrestore -f backup_zero $vg
	check lv_field $vg/${lv2}_cpool_cdata segtype "zero" -a

	not lvchange -ay $vg/$lv1
	check inactive $vg $lv1
	dmsetup info -c | not grep $vg

	lvremove -f $vg
done

vgremove -f $vg
