#!/bin/bash
# Host contention for the global protection of dev args commands using
# the classic global lock (GLLK) in lvmlockd global mode 1.
#
# persistent_reservations=none makes the first shared VG bootstrap
# global mode 1, and the dev args commands (pvcreate, pvremove,
# vgcreate, vgextend, pvchange, pvresize) take the global lock ex from
# the VG holding the LOCKD_GLOBAL_LOCK_1 tag.  The GL is used
# regardless of whether the devices support PR, so the plain shared
# devices can be raced directly.
#
# A pivot proves the gl is what protects the devices: with the global
# lock disabled in the gl-holding VG, dev args commands fail; enabled
# again, they succeed.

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

# Global mode 1: PR is not used on this host, and the first shared VG
# bootstraps global mode 1.
nodes "lvmconfig --edit 'global/persistent_reservations=\"none\"'"
node1 "lvmconfig --mergedconfig global/persistent_reservations | grep -q 'persistent_reservations=\"none\"'"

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

# vgchange --locksettings, retrying while sanlock still reports the
# other hosts' state from before the lockstop (unknown host state, or
# the lockspace not stopped on other hosts).
locksettings() {
    local i

    for i in $(seq 1 24); do
        if node1 "vgchange --locksettings $1 testvg 2>&1" > out; then
            cat out
            return 0
        fi
        cat out
        grep -Eq "unknown host state|not stopped on other hosts" out || break
        sleep 5
    done

    echo "ERROR: vgchange --locksettings $1 testvg failed"
    return 1
}

# Restore the host policy on exit, also after a failure.
gl1_cleanup() {
    set +e
    nodes "lvmconfig --edit global/persistent_reservations=-"
    set -e
}
trap gl1_cleanup EXIT

# clear leftover labels
node1 "dd if=/dev/zero of=$dev1 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev2 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev3 bs=1M count=2"

# Bootstraps global mode 1; testvg holds LOCKD_GLOBAL_LOCK_1 and the
# GLLK lease is enabled.
node1 vgcreate --shared testvg $dev1
lockstart_vg_all testvg

# sanity: testvg records global mode 1 and holds the global lock
node1 "lvs -a --noheadings -o lv_tags testvg/lvmlock" > out
grep -q LOCKD_GLOBAL_MODE_1 out
grep -q LOCKD_GLOBAL_LOCK_1 out

echo "== pivot: the gl protects dev args =="

# with no VG holding the gl, dev args commands fail.  --locksettings
# needs the lockspace stopped on the other hosts, and stops it on the
# host running it (the VG must still be accessible there), so stop
# only the other hosts first.
gl_lockstop_others() {
    local n
    for n in $(seq 2 $CLUSTER_NUM_NODES); do
        noden $n "vgchange --lockstop testvg" || true
    done
}

gl_lockstop_others
locksettings global_lock=disable
lockstart_vg_all testvg
node1 "not pvcreate -y $dev2"

# with the gl enabled again, they succeed
gl_lockstop_others
locksettings global_lock=enable
lockstart_vg_all testvg
node1 "pvcreate -y $dev2"
node1 "pvremove -y $dev2"
check_residue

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
