#!/bin/bash
# Host contention for the global protection of dev args commands using
# persistent reservations with persistent_reservations=["full"] on
# hosts that do not use lvmlockd (use_lvmlockd=0).
#
# Without lvmlockd, full is the only policy that protects dev args
# between hosts: lock_global_devs() calls persist_global_devices_lock()
# directly, i.e. the lvmpersist start --claim protocol (register the
# host key, verify that no other host's key is registered, reserve),
# with no global lock to fall back to and no global mode to resolve.
# Each node uses a distinct local/pr_key, which is also the global
# claim key; the host_id-derived key form is covered by
# local-vg-global-devices-pr.sh.
#
# The scenarios are shared with the lvmlockd global mode contention
# tests (lib/dev-args-contention.sh); the raced VGs are local VGs
# (--setpersist n, no lockspaces to start).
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
#
# A pivot at the start proves PR is in use: pvcreate takes and releases
# the global PR (lvmpersist runs with --quiet, so the result is only in
# the journal), its output shows no "not protected" warning, and a
# foreign key registered by another host blocks the command.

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

# The full policy without lvmlockd protects dev args with PR.
nodes "lvmconfig --edit global/use_lvmlockd=0 --edit 'global/persistent_reservations=\"full\"'"
node1 "lvmconfig --mergedconfig global/persistent_reservations | grep -q 'persistent_reservations=\"full\"'"

# A distinct pr_key per node: the global claim key is the pr_key itself
# (with no pr_key it is derived from local/host_id).
nodes 'lvmconfig --edit "local/pr_key=\"0x110${NODE_NUM}\"" --edit local/host_id=-'
node1 "lvmconfig --mergedconfig local/pr_key | grep -q 'pr_key=\"0x1101\"'"
KEY1=0x1101

# Local VGs get the creating host's system ID (system_id_source=uname),
# so the nodes must be allowed to access the VGs raced by the others
# (shared VGs, raced by the other contention tests, carry no system ID).
# This also exercises the list form of lvmconfig --edit on a setting
# with an undefined default, which the edit used to drop silently.
all_sids=""
for n in $(seq 1 $CLUSTER_NUM_NODES); do
    sid=$(noden $n "uname -n" | head -1 | tr -d ' ')
    if [ -z "$all_sids" ]; then
        all_sids=" \"$sid\""
    else
        all_sids="$all_sids, \"$sid\""
    fi
done
nodes "lvmconfig --edit 'local/extra_system_ids=[$all_sids]'"
nodep "lvmconfig --mergedconfig local/extra_system_ids | grep -q \"\$(uname -n)\""

# A key that no node derives.
FOREIGN_KEY=0x99

# No protection may be left on a raced device: every node must see the
# device with no registered PR keys.
check_residue() {
    nodep "lvmpersist read-keys --device $1 | grep -q \"keys: none\""
}

# The raced VGs are local: not --shared, no lockspaces to start, and no
# VG PR (--setpersist n keeps them usable without persist start; the
# dev args claim is independent of it).
vgcreate_opts="--setpersist n"
vg_lockstart=0

# Restore the host configuration on exit, also after a failure.
full_cleanup() {
    set +e
    nodes "lvmconfig --edit global/persistent_reservations=- --edit global/use_lvmlockd=-"
    nodes 'lvmconfig --edit local/pr_key=- --edit local/host_id=${NODE_NUM}'
    nodes "lvmconfig --edit local/extra_system_ids=-"
    set -e
}
trap full_cleanup EXIT

# clear leftover labels
node1 "dd if=/dev/zero of=$dev1 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev2 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev3 bs=1M count=2"

# The extension races need a local VG.
node1 vgcreate --setpersist n testvg $dev1

echo "== pivot: PR protects dev args =="

# pvcreate takes and releases the global PR, and must not run
# unprotected
node1 "pvcreate -y $dev2 2>&1" > out
if grep -q "not protected between hosts" out; then
    echo "ERROR: pvcreate ran without PR protection"
    cat out
    exit 1
fi
node1 "journalctl --no-pager -n 100 | grep -q \"lvmpersist: started.*with key $KEY1\"" || {
    echo "ERROR: lvmpersist start not found in journal"
    exit 1
}
node1 "lvmpersist read-keys --device $dev2 | grep -q 'keys: none'"
node1 "pvremove -y $dev2"

# a foreign key registered by another host blocks the command
node2 "lvmpersist start --ourkey $FOREIGN_KEY --prtype WE --device $dev2"
node2 "lvmpersist check-key --key $FOREIGN_KEY --device $dev2"
node1 "not pvcreate -y $dev2"
node1 "not pvs $dev2"
node2 "lvmpersist stop --ourkey $FOREIGN_KEY --device $dev2"
node1 "lvmpersist read-keys --device $dev2 | grep -q 'keys: none'"

echo "== pvcreate: staggered race =="
race_pvcreate $dev2 1

echo "== pvcreate: synchronized race =="
node1 "pvremove -y $dev2"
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
