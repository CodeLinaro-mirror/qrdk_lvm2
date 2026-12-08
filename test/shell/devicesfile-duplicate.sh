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

test_description='devices file duplicate devname entries'


. lib/inittest --skip-with-lvmpolld

aux prepare_devs 2

aux lvmconf 'devices/use_devicesfile = 1'

DFDIR="$LVM_SYSTEM_DIR/devices"
BKDIR="$DFDIR/backup"
mkdir -p "$DFDIR" || true
mkdir -p "$BKDIR" || true
DF="$DFDIR/system.devices"

vgcreate $vg "$dev1" "$dev2"

# PVID with dashes for matching pvs -o+uuid output
OPVID1=$(pvs "$dev1" --noheadings -o uuid | awk '{print $1}')
OPVID2=$(pvs "$dev2" --noheadings -o uuid | awk '{print $1}')

# PVID without dashes for matching devices file fields
PVID1=$(pvs "$dev1" --noheadings -o uuid | tr -d '-' | awk '{print $1}')
PVID2=$(pvs "$dev2" --noheadings -o uuid | tr -d '-' | awk '{print $1}')

# PVIDs of PVs that no longer exist anywhere, left behind in the
# devices file from a device that was reprovisioned.
OLDPVID1="aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa1"
OLDPVID2="aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa2"

# Create a devices file with duplicate entries for one device like the
# file from a system where /dev/foo was repeatedly reprovisioned:
# - stale entries with PVIDs that exist on no device
# - entries with no PVID
# - a duplicate entry for a PV that is correctly entered
# - the correct entry for the device last, so that the earlier stale
#   entry takes over the device matching
#
# Keep the VERSION line from the file lvm wrote; a file with no VERSION
# line looks like it was externally modified, and lvm will not update
# a file that changed since it was read.
VER=$(grep '^VERSION' "$DF")

cat > "$DF" <<EOF
$VER
IDTYPE=devname IDNAME=$dev1 DEVNAME=$dev1 PVID=$OLDPVID1
IDTYPE=devname IDNAME=$dev1 DEVNAME=$dev1 PVID=$OLDPVID2
IDTYPE=devname IDNAME=$dev1 DEVNAME=$dev1 PVID=.
IDTYPE=devname IDNAME=$dev2 DEVNAME=$dev2 PVID=$PVID2
IDTYPE=devname IDNAME=$dev1 DEVNAME=$dev1 PVID=.
IDTYPE=devname IDNAME=$dev2 DEVNAME=$dev2 PVID=$PVID2
IDTYPE=devname IDNAME=$dev1 DEVNAME=$dev1 PVID=$PVID1
EOF
cat "$DF"

# pvs sees the correct PVs
pvs -o+uuid | tee pvs.out
grep "$OPVID1" pvs.out | tee out
grep "$dev1" out
grep "$OPVID2" pvs.out | tee out
grep "$dev2" out

# the entries with no PVID and the duplicate entry are removed from the
# devices file.  The stale entries with PVIDs that are on no device are
# kept: the PV may be on a device that is not attached and will appear
# under a different name later, e.g. after a reboot in which another
# device took over this entry's device name.
grep -c IDTYPE "$DF" | tee out
grep 4 out
not grep "PVID=\." "$DF"
grep "$OLDPVID1" "$DF"
grep "$OLDPVID2" "$DF"
grep "$PVID1" "$DF" | tee out
grep "IDNAME=$dev1" out
grep "DEVNAME=$dev1" out
grep "$PVID2" "$DF" | tee out
grep "IDNAME=$dev2" out
grep "DEVNAME=$dev2" out
cat "$DF"

# The devices file was rewritten to remove the duplicate entries, and
# after that no command rewrites it again even though the stale entries
# remain unmatched.
V1=$(grep VERSION "$DF")
B1=$(ls "$BKDIR" | wc -l)

pvs > out
vgs > out
pvs > out
vgs > out
lvmdevices > out

V2=$(grep VERSION "$DF")
B2=$(ls "$BKDIR" | wc -l)

test "$V1" = "$V2"
test "$B1" = "$B2"

# pvs still reports the correct PVs
pvs -o+uuid | tee pvs.out
grep "$OPVID1" pvs.out | tee out
grep "$dev1" out
grep "$OPVID2" pvs.out | tee out
grep "$dev2" out

#
# An entry for a device that is detached, or that uses a device name
# not in use by another entry, is not removed even though its PVID is
# not found, since the PV may appear when the device is attached.
#

NODEV="${dev1}12345"

cat "$DF" > tmp1.devices
echo "IDTYPE=devname IDNAME=$NODEV DEVNAME=$NODEV PVID=$OLDPVID1" >> tmp1.devices
cp tmp1.devices "$DF"
cat "$DF"

pvs

grep "$NODEV" "$DF" | tee out
grep "$OLDPVID1" out
cat "$DF"

# and it causes no repeated rewriting
V1=$(grep VERSION "$DF")
B1=$(ls "$BKDIR" | wc -l)

pvs > out
vgs > out
pvs > out

V2=$(grep VERSION "$DF")
B2=$(ls "$BKDIR" | wc -l)

test "$V1" = "$V2"
test "$B1" = "$B2"

vgremove -ff $vg
