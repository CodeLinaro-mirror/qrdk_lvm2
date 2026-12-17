#!/bin/bash
# Host contention for the global protection of dev args commands using
# persistent reservations (PR) in lvmlockd global mode 2.
#
# The default persistent_reservations policy (auto) bootstraps global
# mode 2 for the first shared VG, so the dev args commands (pvcreate,
# pvremove, vgcreate, vgextend, pvchange, pvresize) protect their
# devices between hosts with a PR claim: lvmpersist start --claim
# registers the host's key, verifies that no other host's key is
# registered, and reserves.  See shared-vg-dev-args-claim.sh for the
# claim protocol itself (raced with vgcreate); this test extends the
# contention coverage to all the dev args commands, and to cross-command
# races (pvcreate vs vgcreate/vgextend, pvremove vs vgextend).
#
# Each scenario races one command on the same shared device from all
# nodes and requires:
# - for commands that change VG membership or remove a PV (vgcreate,
#   vgextend, pvremove): at most one node writes (the others fail
#   cleanly); with the PR claim all nodes may also back off seeing
#   each other's registered keys, in which case nothing is written and
#   a single node retries and succeeds
# - for commands on an orphan PV (pvcreate, pvchange --uuid,
#   pvresize): any number of nodes may succeed serially (pvcreate -y
#   legitimately recreates an existing orphan PV once the previous
#   node released its claim), with every write serialized by the claim
# - no PR key remains registered on the device after the commands exit
# - the result is a single valid state, identical on all nodes

set -e

if [ "$CLUSTER_NUM_NODES" -lt 2 ]; then
    echo "SKIP: This test requires at least 2 nodes (found $CLUSTER_NUM_NODES)"
    exit 0
fi

if [ -z "${dev3:-}" ]; then
    echo "SKIP: This test requires at least 3 devices"
    exit 0
fi

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/dev-args-contention.sh"

# The PR claim key is derived from the host id.
nodes 'lvmconfig --edit local/pr_key=- --edit local/host_id=${NODE_NUM}'

# The default policy bootstraps global mode 2 for the first shared VG.
node1 "lvmconfig --type default global/persistent_reservations | grep -q 'persistent_reservations=\[\"auto\"\]'"

# No protection may be left on a raced device: every node must see the
# device with no registered PR keys.
check_residue() {
    nodep "lvmpersist read-keys --device $1 | grep -q \"keys: none\""
}

# clear leftover labels
node1 "dd if=/dev/zero of=$dev1 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev2 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev3 bs=1M count=2"

# Establish global mode 2 with a shared VG.  No VG PR is used
# (--setpersist), so the only keys on the raced devices are the global
# claim keys, which must not remain after each command.
node1 vgcreate --shared testvg $dev1
lockstart_vg_all testvg
check_residue $dev1

echo "== pvcreate: staggered race =="
race_pvcreate $dev2 1

echo "== pvcreate: synchronized race =="
node1 pvremove -y $dev2
race_pvcreate $dev2

echo "== pvchange --uuid race =="
race_pvchange_uuid $dev2

echo "== pvresize race =="
race_pvresize $dev2

echo "== pvremove race =="
race_pvremove $dev2

echo "== vgcreate race =="
race_vgcreate vg2 $dev2
cleanup_vg vg2
node1 "dd if=/dev/zero of=$dev2 bs=1M count=2"

echo "== vgextend race =="
race_vgextend testvg $dev2

echo "== pvcreate vs vgcreate =="
cross_pvcreate_vs_vgcreate vg3 $dev3
cleanup_vg vg3
node1 "dd if=/dev/zero of=$dev3 bs=1M count=2"

echo "== pvcreate vs vgextend =="
cross_pvcreate_vs_vgextend testvg $dev3

echo "== pvremove vs vgextend =="
node1 vgreduce testvg $dev3
cross_pvremove_vs_vgextend testvg $dev3

# cleanup
cleanup_vg testvg
node1 "dd if=/dev/zero of=$dev1 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev2 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev3 bs=1M count=2"

echo "== Test passed =="
