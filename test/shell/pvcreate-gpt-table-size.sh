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

# A GPT header can claim a huge partition entry table.  The table size
# cap, not the device size, must stop the scan, so a crafted table that
# still fits on the device must not make the device look partitioned.

. lib/inittest --skip-with-lvmpolld

aux prepare_devs 1 8

# Clear sector 0 so only the GPT header is found.
dd if=/dev/zero of="$dev1" bs=512 count=1 conv=notrunc

# GPT header at LBA 1: entry table at LBA 2, 40000 entries of 128
# bytes (5 MiB, above the 4 MiB cap), one non-zero entry near the end.
{
	env printf 'EFI PART'
	head -c 64 /dev/zero
	env printf '\x02\x00\x00\x00\x00\x00\x00\x00'
	env printf '\x40\x9c\x00\x00'
	env printf '\x80\x00\x00\x00'
} | dd of="$dev1" bs=1 seek=512 conv=notrunc

env printf '\x01\x00\x00\x00\x00\x00\x00\x00' | \
	dd of="$dev1" bs=1 seek=$((1024 + 39999 * 128)) conv=notrunc

# The oversized table is ignored, so the device is not partitioned.
pvcreate -y "$dev1"
pvremove "$dev1"

# A table of exactly 4 MiB is still scanned, so its non-zero entry makes
# the device partitioned.
dd if=/dev/zero of="$dev1" bs=1M count=8 conv=notrunc

{
	env printf 'EFI PART'
	head -c 64 /dev/zero
	env printf '\x02\x00\x00\x00\x00\x00\x00\x00'
	env printf '\x00\x80\x00\x00'
	env printf '\x80\x00\x00\x00'
} | dd of="$dev1" bs=1 seek=512 conv=notrunc

env printf '\x01\x00\x00\x00\x00\x00\x00\x00' | \
	dd of="$dev1" bs=1 seek=$((1024 + 32767 * 128)) conv=notrunc

not pvcreate "$dev1" 2>err
grep "device is partitioned" err
