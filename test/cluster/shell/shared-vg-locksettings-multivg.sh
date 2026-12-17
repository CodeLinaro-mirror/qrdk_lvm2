#!/bin/bash
# vgchange --locksettings applies to a single VG.
#
# The command accepts one VG name: naming two VGs is rejected by the
# command parser, and a tag in place of the VG name is rejected by the
# command (test/shell/vgchange-usage.sh).  The duplicate global lock
# holder scenario -- one command enabling the global lock in two VGs
# (H5 in GLOBAL_PROTECT_ANALYSIS_GLM53_20261109.md) -- is therefore
# not reachable through the command interface; this test pins that,
# and checks the single-holder invariant under sequential commands:
# enabling the global lock in a second VG fails until it is disabled
# in the VG holding it.

set -e

if [ "$CLUSTER_NUM_NODES" -lt 2 ]; then
    echo "SKIP: This test requires at least 2 nodes (found $CLUSTER_NUM_NODES)"
    exit 0
fi

if [ -z "${dev2:-}" ]; then
    echo "SKIP: This test requires at least 2 devices"
    exit 0
fi

if [ "${CLUSTER_LOCK_TYPE:-sanlock}" != "sanlock" ]; then
    echo "SKIP: This test requires the sanlock lock type"
    exit 0
fi

# The GM2 bootstrap of the first shared VG uses the PR claim on the VG
# devices, which needs the host id.
nodes 'lvmconfig --edit local/pr_key=- --edit local/host_id=${NODE_NUM}'

node1 "lvmconfig --type default global/persistent_reservations | grep -q 'persistent_reservations=\[\"auto\"\]'"

# has_tag <vg> <tag>: the lvmlock LV of the VG has the tag
has_tag() {
    noden 1 "lvs -a --noheadings -o lv_tags $1/lvmlock" > out
    grep -q "$2" out
}

check_tags() {
    local vg=$1 mode1=$2 mode2=$3 lock1=$4 lock2=$5

    for t in "MODE_1 $mode1" "MODE_2 $mode2" "LOCK_1 $lock1" "LOCK_2 $lock2"; do
        set -- $t
        if has_tag $vg LOCKD_GLOBAL_$1; then
            if [ "$2" != "1" ]; then
                echo "ERROR: $vg has unexpected tag LOCKD_GLOBAL_$1"
                exit 1
            fi
        else
            if [ "$2" != "0" ]; then
                echo "ERROR: $vg is missing tag LOCKD_GLOBAL_$1"
                exit 1
            fi
        fi
    done
}

# Retry a node1 command while sanlock briefly reports an unknown host
# state after the lockspace was stopped or recreated, or still sees
# the lockspace as started on another host that just stopped it.
retry_node1() {
    local i
    for i in $(seq 1 24); do
        if node1 "$1 2>&1" > out; then
            cat out
            return 0
        fi
        cat out
        grep -qE "unknown host state|error -214|Lock start failed|not stopped on other hosts" out || return 1
        sleep 5
    done
    return 1
}

# Stop the lockspaces on the other hosts; --locksettings stops the
# lockspace of the VG it changes on the host running the command.
lockstop_others() {
    local n
    for n in $(seq 2 $CLUSTER_NUM_NODES); do
        noden $n "vgchange --lockstop testvg testvg2" || true
    done
}

# Restart both lockspaces on node1 after a --locksettings command
# stopped one of them.
restart_ls() {
    retry_node1 "vgchange --lockstart testvg testvg2"
}

echo "== --locksettings applies to a single VG =="

node1 vgcreate --shared testvg $dev1
node1 vgcreate --shared testvg2 $dev2

#            mode1 mode2 lock1 lock2
check_tags testvg  0 1 0 1
check_tags testvg2 0 1 0 0

lockstop_others
sleep 1

# a second VG name is rejected by the command parser
node1 "not vgchange --locksettings global_lock=enable testvg testvg2 2>&1" > out
cat out
grep -q "Command does not accept argument" out

echo "== the global lock has a single holder under sequential commands =="

# disable the global lock in testvg so that no VG holds it
retry_node1 "vgchange --locksettings global_lock=disable testvg"
check_tags testvg  0 1 0 0
check_tags testvg2 0 1 0 0

restart_ls

# enable it in testvg2
retry_node1 "vgchange --locksettings global_lock=enable testvg2"
check_tags testvg  0 1 0 0
check_tags testvg2 0 1 0 1

restart_ls

# enabling it in testvg while testvg2 holds it fails
node1 "not vgchange --locksettings global_lock=enable testvg 2>&1" > out
cat out
grep -q "disable it there first" out
check_tags testvg 0 1 0 0

restart_ls

# moving the global lock back to testvg works
retry_node1 "vgchange --locksettings global_lock=disable testvg2"
check_tags testvg2 0 1 0 0

retry_node1 "vgchange --locksettings global_lock=enable testvg"
check_tags testvg  0 1 0 1
check_tags testvg2 0 1 0 0

# cleanup: remove the VG not holding the global lock first; after the
# holder is removed the global lock is lost, and removing another VG
# then fails with "global lock was lost by removing a previous VG".
lockstop_others
sleep 1
restart_ls
for i in $(seq 1 10); do
    if node1 vgremove -y -f testvg2; then
        break
    fi
    retry_node1 "vgchange --lockstart testvg testvg2" || true
    sleep 2
done
for i in $(seq 1 10); do
    if node1 vgremove -y -f testvg; then
        break
    fi
    retry_node1 "vgchange --lockstart testvg" || true
    sleep 2
done

node1 "dd if=/dev/zero of=$dev1 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev2 bs=1M count=2"

echo "== Test passed =="
