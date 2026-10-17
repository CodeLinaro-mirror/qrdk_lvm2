#!/usr/bin/env bash

# Copyright (C) 2023 Red Hat, Inc. All rights reserved.
#
# This copyrighted material is made available to anyone wishing to use,
# modify, copy, or redistribute it subject to the terms and conditions
# of the GNU General Public License v.2.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software Foundation,
# Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA


. lib/inittest --skip-with-lvmpolld --skip-with-lvmlockd

# Don't attempt to test stats with driver < 4.33.00
aux driver_at_least 4 33 || skip

# ensure we can create devices (uses dmsetup, etc)
aux prepare_devs 1

GROUP_NAME="group0"

# Create a region, then group it under an alias
dmstats create "$dev1"

# A colon would end the alias in the stored group descriptor.
not dmstats group --alias "bad:alias" --regions 0 "$dev1"

# Group the region with a valid alias.
dmstats group --alias "$GROUP_NAME" --regions 0 "$dev1"
dmstats list -ostats_name |& tee out
grep "$GROUP_NAME" out

# Remove the group and its regions
dmstats delete --groupid 0 "$dev1"

# The alias ends at the first ':' of the stored group descriptor, so an alias
# containing ':' could replace the member list and must not be stored
dmstats create "$dev1"
dmstats create "$dev1"
not dmstats group --alias 'x":0-1#' --regions 0 "$dev1"
dmsetup message "$dev1" 0 @stats_list |& tee out
not grep DMS_GROUP out
dmstats delete --allregions "$dev1"
