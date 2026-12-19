#!/usr/bin/env bash

# Copyright (C) 2026 Red Hat, Inc. All rights reserved.
#
# This copyrighted material is made available to anyone wishing to use,
# modify, copy, redistribute it subject to the terms and conditions
# of the GNU General Public License v.2.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software Foundation,
# Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA

# lvmdevices --addid with device ids that are shared by a whole device
# and its partitions.  The devices file should get an entry for the
# partition in preference to the partitioned whole device, and an error
# should be printed if the device id matches multiple devices.

test_description='devices file with lvmdevices --addid'

. lib/inittest --skip-with-lvmpolld

# The fake sysfs dir used for device ids must match the major:minor of
# the real devices.
test "$DM_DEV_DIR" = "/dev" || skip "Only works with /dev access -> make check LVM_TEST_DEVDIR=/dev"

which sfdisk || skip

SYS_DIR="$PWD/test/sys"
WWID1="naa.6001405100000000a123b5049592f60"

DFDIR="$LVM_SYSTEM_DIR/devices"
mkdir -p "$DFDIR" || true
DF="$DFDIR/system.devices"

# requires trailing / to match dm
aux lvmconf "devices/device_id_sysfs_dir = \"$SYS_DIR/\"" \
        "devices/use_devicesfile = 1" \
        'devices/global_filter = [ "a|.*|" ]' \
        'devices/scan = "/dev"'

# Create a fake sysfs wwid for a whole device.  A partition of the
# device reads the wwid of the whole device (lvm falls back to the
# primary device when reading the id of a partition.)
setup_wwid() {
	local dev=$1
	local maj min
	maj=$(stat -L -c '%t' "$dev")
	min=$(stat -L -c '%T' "$dev")
	mkdir -p "$SYS_DIR/dev/block/$((0x$maj)):$((0x$min))/device"
	echo "$WWID1" > "$SYS_DIR/dev/block/$((0x$maj)):$((0x$min))/device/wwid"
}

#
# --addid with an unpartitioned whole device: the whole device is added
#

aux prepare_devs 2

setup_wwid "$dev1"

rm -f "$DF"
rm -f "$DF"-unused.*
touch "$DF"

lvmdevices --addid "$WWID1" --deviceidtype sys_wwid >out 2>&1
grep "Added device $dev1" out
grep "IDTYPE=sys_wwid" "$DF"
grep "IDNAME=$WWID1" "$DF"
grep "DEVNAME=$dev1" "$DF"
not grep "PART" "$DF"

# adding the same device again changes nothing
lvmdevices --addid "$WWID1" --deviceidtype sys_wwid >out 2>&1
grep "already in the devices file" out

# removing the device id removes the entry
lvmdevices --delid "$WWID1" --deviceidtype sys_wwid >out 2>&1
not grep "$WWID1" "$DF"

# removing the device_id again fails
not lvmdevices --delid "$WWID1" --deviceidtype sys_wwid

# an unknown device id is not added
not lvmdevices --addid "bogus_id_value" --deviceidtype sys_wwid >out 2>&1
grep "No device found" out
not grep "bogus_id_value" "$DF"

#
# --addid errors if multiple whole devices share the device id
#

setup_wwid "$dev2"

rm -f "$DF"
touch "$DF"

not lvmdevices --addid "$WWID1" --deviceidtype sys_wwid >out 2>&1
grep "Multiple devices have device_id" out
grep "use --adddev" out
not grep "IDNAME" "$DF"

# a specific device can be added by name
lvmdevices --adddev "$dev1" >out 2>&1
grep "DEVNAME=$dev1" "$DF"

aux teardown_devs
rm -rf "$SYS_DIR"

#
# --addid with a partitioned device: the partition is added in place
# of the partitioned whole device
#

aux prepare_loop 100 -P || skip
LOOP=$(< LOOP)

setup_wwid "$LOOP"

echo "2048,65536" | sfdisk -uS --force "$LOOP"
aux udev_wait

test -e "${LOOP}p1"

rm -f "$DF"
touch "$DF"

# the partition shares the wwid of the whole device
lvmdevices --listids "${LOOP}p1" | grep "$WWID1"
lvmdevices --listids "${LOOP}p1" --deviceidtype sys_wwid | grep "$WWID1"

lvmdevices --addid "$WWID1" --deviceidtype sys_wwid >out 2>&1
grep "Added device ${LOOP}p1" out
grep "IDTYPE=sys_wwid" "$DF"
grep "IDNAME=$WWID1" "$DF"
grep "DEVNAME=${LOOP}p1" "$DF"
grep "PART=1" "$DF"
not grep "DEVNAME=$LOOP PVID" "$DF"

# the added partition is usable
pvcreate "${LOOP}p1"
pvs "${LOOP}p1"

# adding the same device id again changes nothing
lvmdevices --addid "$WWID1" --deviceidtype sys_wwid >out 2>&1
grep "already in the devices file" out

#
# --addid adds the partition when the whole device already has an
# entry sharing the device id.  The whole entry cannot be matched
# to the whole loop device (sys_wwid is not allowed for loop
# devices), so the shared device_id is reported as already used for
# a missing device.
#

rm -f "$DF"
touch "$DF"

# a whole loop device would use the loop_file (or devname) device id
# type, so specify sys_wwid to create the entry that a whole disk of
# another type would have, sharing the device id with the partition
lvmdevices --adddev "$LOOP" --deviceidtype sys_wwid >out 2>&1
grep "IDNAME=$WWID1" "$DF"
grep "DEVNAME=$LOOP PVID" "$DF"

lvmdevices --addid "$WWID1" --deviceidtype sys_wwid >out 2>err
grep "Added device ${LOOP}p1" out
grep "already used for missing device" err
grep "DEVNAME=${LOOP}p1" "$DF"
grep "PART=1" "$DF"
grep "DEVNAME=$LOOP PVID" "$DF"

pvs "${LOOP}p1"

#
# --delid errors if multiple devices file entries share the device id
#

not lvmdevices --delid "$WWID1" --deviceidtype sys_wwid >out 2>&1
grep "Multiple devices file entries" out
grep "use --deldev" out

# a specific entry can be removed by name
lvmdevices --deldev "${LOOP}p1"
not grep "DEVNAME=${LOOP}p1" "$DF"
grep "DEVNAME=$LOOP PVID" "$DF"

# --delid removes the one remaining entry with the device id
lvmdevices --delid "$WWID1" --deviceidtype sys_wwid
not grep "$WWID1" "$DF"

#
# adding the whole device when its partition has an entry warns that
# the partition entry shares the same device id
#

rm -f "$DF"
touch "$DF"

lvmdevices --adddev "${LOOP}p1" >out 2>&1
grep "DEVNAME=${LOOP}p1" "$DF"

lvmdevices --adddev "$LOOP" --deviceidtype sys_wwid >out 2>err
grep "already used for its partition" err
grep "DEVNAME=$LOOP PVID" "$DF"
grep "DEVNAME=${LOOP}p1" "$DF"

#
# --addid errors if multiple partitions share the device id
#

aux wipefs_a "$LOOP"
aux udev_wait

sfdisk -uS --force "$LOOP" <<EOF
2048,65536
71680,65536
EOF
aux udev_wait

test -e "${LOOP}p1"
test -e "${LOOP}p2"

rm -f "$DF"
touch "$DF"

not lvmdevices --addid "$WWID1" --deviceidtype sys_wwid >out 2>&1
grep "Multiple partitions have device_id" out
grep "use --adddev" out
not grep "IDNAME" "$DF"

# a specific partition can be added by name
lvmdevices --adddev "${LOOP}p1"
grep "DEVNAME=${LOOP}p1" "$DF"
