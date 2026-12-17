#!/bin/bash
# Host contention for the global protection of dev args commands using
# the global lock (GL2LK) in lvmlockd global mode 2.
#
# In global mode 2, dev args that support PR are protected by the PR
# claim (see shared-vg-contention-pr.sh).  Dev args that do not support
# PR fall back to the global lock held by the VG with the
# LOCKD_GLOBAL_LOCK_2 tag.  The devices exported by the test cluster
# (scsi/nvme/multipath) all support PR, so the fallback is reached by
# mapping the shared device through a dm-linear device on each node:
# the dm device type fails dev_allow_pr() (it has no scsi major number,
# no mpath- dm uuid, and is not nvme), while the writes pass through to
# the same shared storage, giving true host contention.
#
# The underlying device is removed from the lvm devices file and the
# dm-linear device is added in its place (lvmdevices --deldev/--adddev),
# so lvm sees each shared device through a single path.  The dm device
# has no wwid, so its devices file entry uses a devname device id.  A
# devname entry whose PVID no longer matches the device is treated as a
# renamed device and dropped (unlike wwid entries, which self-heal), so
# whenever a race leaves a host's entry with a stale PVID, the test
# re-adds the entry (resync_dev) to pick up the current PVID.
#
# A pivot at the start proves the fallback is used: with the lockspace
# of the gl-holding VG stopped on all nodes, dev args commands fail
# (there is no gl to take); with it started, they succeed.

set -e

if [ "$CLUSTER_NUM_NODES" -lt 2 ]; then
    echo "SKIP: This test requires at least 2 nodes (found $CLUSTER_NUM_NODES)"
    exit 0
fi

if [ -z "${dev3:-}" ]; then
    echo "SKIP: This test requires at least 3 devices"
    exit 0
fi

if [ "${CLUSTER_LOCK_TYPE:-sanlock}" != "sanlock" ]; then
    echo "SKIP: This test requires the sanlock lock type"
    exit 0
fi

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/dev-args-contention.sh"

# The GM2 bootstrap of the first shared VG uses the PR claim on the VG
# device, which needs the host id.
nodes 'lvmconfig --edit local/pr_key=- --edit local/host_id=${NODE_NUM}'

# No protection may be left behind: the gl must be free after every
# command exit.
check_residue() {
    node1 "lvmlockctl --dump" > out
    if grep -Eq "name=(gl|GLLK|GL2LK) type=gl mode=ex" out; then
        echo "ERROR: the global lock is still held after the command exited"
        grep "type=gl" out
        return 1
    fi
    return 0
}

# After a race in which one host created or recreated the PV on a
# shared dm device, the other hosts' devices file entries hold a stale
# PVID.  A devname-type entry with a wrong PVID is treated as a
# renamed device and dropped, so re-add the entry on every node to
# pick up the current PVID from the device.
resync_dev() {
    nodes "lvmdevices -y --deldev $1" || true
    nodes "lvmdevices --adddev $1"
}

# wrap_dev <dm-name> <underlying-dev>
#
# Map the shared device through a dm-linear device on every node and
# replace it in the lvm devices file, so lvm sees the shared storage
# only through the non-PR dm device.  The dm device name is the same on
# every node, so commands using it need no device translation.
#
wrap_dev() {
    local name=$1 dev=$2 n size

    size=$(node1 "blockdev --getsz $dev")

    # clean up any dm device left from a previous failed run
    nodes "lvmdevices -y --deldev /dev/mapper/$name" || true
    nodes "dmsetup remove $name 2>/dev/null" || true

    nodes "dmsetup create $name --table \"0 $size linear $dev 0\""
    nodes udevadm settle
    nodes "lvmdevices --adddev /dev/mapper/$name"

    # the underlying device must not be in the devices file on any
    # node, so lvm sees the shared storage through a single path
    # (the grep runs node-side so $dev is translated to the node's
    # own path for the same device)
    nodes "lvmdevices -y --deldev $dev" || true
    for n in $(seq 1 $CLUSTER_NUM_NODES); do
        if noden $n "lvmdevices | grep -q \"$dev\""; then
            echo "ERROR: $dev is still in the devices file on node $n"
            exit 1
        fi
    done
}

# Restore the devices file and remove the dm devices on exit, also
# after a failure: the devices file persists across tests.  The dd
# through the dm device also clears the label on the underlying device.
gl2_cleanup() {
    set +e
    nodes "dd if=/dev/zero of=/dev/mapper/gl2a bs=1M count=2"
    nodes "dd if=/dev/zero of=/dev/mapper/gl2b bs=1M count=2"
    nodes "lvmdevices -y --deldev /dev/mapper/gl2a"
    nodes "lvmdevices -y --deldev /dev/mapper/gl2b"
    nodes "dmsetup remove gl2a"
    nodes "dmsetup remove gl2b"
    nodes "lvmdevices --adddev $dev2"
    nodes "lvmdevices --adddev $dev3"
    set -e
}
trap gl2_cleanup EXIT

# clear leftover labels
node1 "dd if=/dev/zero of=$dev1 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev2 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev3 bs=1M count=2"

# Establish global mode 2: testvg holds LOCKD_GLOBAL_LOCK_2.
node1 vgcreate --shared testvg $dev1
lockstart_vg_all testvg

# The lvmdevices --adddev commands below create the system devices file
# on each node (pvcreate/vgcreate do not create it while existing VGs
# are visible, e.g. the root VG).  Once the file exists, lvm only scans
# the devices it lists, so testvg's PV must be in it, or the VG (and
# with it the global mode tags needed by the gl fallback) would become
# invisible.
nodes "lvmdevices --adddev $dev1" || true
nodep "vgs --noheadings -o vg_name testvg | grep -q testvg"

wrap_dev gl2a $dev2
wrap_dev gl2b $dev3

A=/dev/mapper/gl2a
B=/dev/mapper/gl2b

echo "== pivot: the gl fallback is used =="

# a dev args command on the non-PR device succeeds through the gl, and
# must not fall back to running unprotected
node1 "pvcreate -y $A 2>&1" > out
if grep -q "not protected between hosts" out; then
    echo "ERROR: pvcreate ran without global protection"
    cat out
    exit 1
fi
node1 "pvremove -y $A"
resync_dev $A
check_residue

# with the gl-holding lockspace stopped on all nodes there is no gl to
# take, so the command must fail
nodep "vgchange --lockstop testvg" || true
node1 "not pvcreate -y $A"
lockstart_vg_all testvg

echo "== pvcreate: staggered race =="
race_pvcreate $A 1

echo "== pvcreate: synchronized race =="
node1 "pvremove -y $A"
resync_dev $A
race_pvcreate $A

echo "== pvchange --uuid race =="
race_pvchange_uuid $A

echo "== pvresize race =="
race_pvresize $A

echo "== pvremove race =="
race_pvremove $A

echo "== vgcreate race =="
race_vgcreate vg2 $A
cleanup_vg vg2
node1 "dd if=/dev/zero of=$A bs=1M count=2"
resync_dev $A

echo "== vgextend race =="
race_vgextend testvg $A

echo "== pvcreate vs vgcreate =="
cross_pvcreate_vs_vgcreate vg3 $B
cleanup_vg vg3
node1 "dd if=/dev/zero of=$B bs=1M count=2"
resync_dev $B

echo "== pvcreate vs vgextend =="
cross_pvcreate_vs_vgextend testvg $B

echo "== pvremove vs vgextend =="
node1 vgreduce testvg $B
cross_pvremove_vs_vgextend testvg $B

# cleanup (the trap restores the devices file and removes the dm
# devices afterwards)
cleanup_vg testvg
node1 "dd if=/dev/zero of=$dev1 bs=1M count=2"

echo "== Test passed =="
