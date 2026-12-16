#!/bin/bash
#
# dev-args-contention.sh - host contention scenarios for the global
# protection of dev args commands.
#
# Shared by shared-vg-contention-pr.sh (PR claim in lvmlockd global
# mode 2), shared-vg-contention-gl2.sh (GL2LK fallback in global mode
# 2), shared-vg-contention-gl1.sh (GLLK in global mode 1) and
# local-vg-contention-full.sh (PR claim with persistent_reservations=full
# and no lvmlockd, racing local VGs).
#
# Every scenario races one dev args command (pvcreate, pvremove,
# vgcreate, vgextend, pvchange, pvresize) between all nodes, using the
# same shared device from each node, and checks what the global device
# protection must guarantee:
#
# - commands that change whether a device is a PV of a VG (vgcreate,
#   vgextend, pvremove) have a single winner: the losers fail the
#   claim, the usage check or the VG name check cleanly, without
#   writing (with the PR claim every node may also back off seeing
#   another node's registered key, in which case nothing was written
#   and a single node retries and succeeds)
# - commands that create or modify an orphan PV (pvcreate, pvchange
#   --uuid, pvresize) may run serially on all nodes: once the winner
#   has released its claim, the next node claims the same device in
#   turn (pvcreate -y legitimately recreates an existing orphan PV),
#   with every write serialized by the claim.  The result must be a
#   single valid state identical on every node
# - no protection is left behind when the commands exit (the caller's
#   check_residue verifies no PR key is registered on the device, or
#   that the global lock is free)
#
# The calling test must define check_residue <dev> before using the
# race functions, and must have the lockspace of the raced VG started
# on every node.
#
# The calling test may override resync_dev <dev>, which runs after each
# race: a race may leave a host's cached device state stale (e.g. a
# devices file entry whose PVID was changed on the device by another
# host), which the hook refreshes.
#
# This file is sourced by the test script and runs on the test runner.

#
# resync_dev <dev>
#
# Default no-op; overridden by tests that need it.
#
resync_dev() {
    :
}

# Options used by the raced VG creation: the default --shared fits the
# lvmlockd tests; a test racing local VGs overrides this (e.g.
# --setpersist n) and sets vg_lockstart=0, since local VGs have no
# lockspaces to start.
vgcreate_opts="--shared"
vg_lockstart=1

#
# pv_uuid_of <node_num> <dev>
#
pv_uuid_of() {
    noden $1 "pvs --noheadings -o pv_uuid $2" | tr -d ' '
}

#
# check_pv_consistent <dev>
#
# The PV on the device has the same uuid on all nodes.
#
check_pv_consistent() {
    local d=$1 uuid1 n u

    uuid1=$(pv_uuid_of 1 $d)
    if [ -z "$uuid1" ]; then
        echo "ERROR: no PV on $d seen from node 1"
        return 1
    fi

    for n in $(seq 2 $CLUSTER_NUM_NODES); do
        u=$(pv_uuid_of $n $d)
        if [ "$u" != "$uuid1" ]; then
            echo "ERROR: PV uuid on $d differs between nodes: node1=$uuid1 node$n=$u"
            return 1
        fi
    done

    echo "PV on $d is consistent on all nodes (uuid $uuid1)"
    return 0
}

#
# check_vg_pv_count <vg> <count>
#
# The VG has <count> PVs on all nodes.
#
check_vg_pv_count() {
    local vg=$1 count=$2 n c

    for n in $(seq 1 $CLUSTER_NUM_NODES); do
        c=$(noden $n "vgs --noheadings -o pv_count $vg" | tr -d ' ')
        if [ "$c" != "$count" ]; then
            echo "ERROR: $vg pv_count on node $n is '$c', expected $count"
            return 1
        fi
    done

    echo "$vg pv_count is $count on all nodes"
    return 0
}

#
# lockstart_vg_all <vg>
#
# Start the VG lockspace on every node, retrying while sanlock briefly
# reports an unknown host state after the lockspace was stopped or
# recreated.
#
lockstart_vg_all() {
    local vg=$1 i

    [ "$vg_lockstart" = "1" ] || return 0

    for i in $(seq 1 10); do
        nodep "vgchange --lockstart $vg" && return 0
        sleep 3
    done

    echo "ERROR: vgchange --lockstart $vg failed"
    return 1
}

#
# race_pvcreate <dev> [stagger]
#
# <dev> is blank.
#
# The claims serialize the writes but do not stop a later node from
# claiming the same device once the winner has released it: pvcreate -y
# legitimately recreates an existing orphan PV, so any number of nodes
# may succeed, each in turn.  With no second arg all nodes start
# together, in which case every node may also back off seeing another
# node's key (0 successes, nothing written); a single node then
# retries and succeeds.  With the second arg the nodes start staggered
# by 1s, which must produce all nodes succeeding serially.
#
# The result must be a single valid PV, identical on all nodes, with no
# claim key left registered.
#
race_pvcreate() {
    local d=$1 stagger=${2:-0}
    local -a pairs=()
    local n

    if [ "$stagger" = "1" ]; then
        for n in $(seq 1 $CLUSTER_NUM_NODES); do
            if [ $n -eq 1 ]; then
                pairs+=("1:pvcreate -y $d")
            else
                pairs+=("$n:sleep $((n - 1)); pvcreate -y $d")
            fi
        done
        nodepp "${pairs[@]}" || true
        if [ "$NODEP_SUCCESS_COUNT" -eq 0 ]; then
            # no node ran serially: all backed off at the claim
            check_residue $d
            node1 "pvcreate -y $d"
        fi
    else
        nodep "pvcreate -y $d" || true
        if [ "$NODEP_SUCCESS_COUNT" -eq 0 ]; then
            # every node backed off at the claim; nothing was written
            check_residue $d
            node1 "pvcreate -y $d"
        fi
    fi

    resync_dev $d
    check_pv_consistent $d
    check_residue $d
    return 0
}

#
# race_pvchange_uuid <dev>
#
# <dev> holds an orphan PV.
#
# All nodes may run serially, each changing the PV uuid.  The result
# must be a single valid PV with a new uuid, identical on all nodes.
#
race_pvchange_uuid() {
    local d=$1
    local uuid_before uuid_after

    uuid_before=$(pv_uuid_of 1 $d)

    nodep "pvchange --uuid $d" || true
    if [ "$NODEP_SUCCESS_COUNT" -eq 0 ]; then
        # every node backed off at the claim (PR)
        node1 "pvchange --uuid $d"
    fi

    resync_dev $d
    check_pv_consistent $d

    uuid_after=$(pv_uuid_of 1 $d)
    if [ "$uuid_after" = "$uuid_before" ]; then
        echo "ERROR: pv uuid on $d did not change in the pvchange race"
        return 1
    fi

    check_residue $d
    return 0
}

#
# race_pvresize <dev> [size_mb ...]
#
# <dev> holds an orphan PV.
#
# All nodes may run serially, each resizing the PV.  The final size
# must be one of the requested sizes, identical on all nodes.  Without
# sizes, one distinct size per node is generated.
#
race_pvresize() {
    local d=$1; shift
    local -a sizes=("$@")
    local -a pairs=()
    local s n size1 u found

    if [ ${#sizes[@]} -eq 0 ]; then
        for n in $(seq 1 $CLUSTER_NUM_NODES); do
            sizes+=($((400 - 50 * (n - 1))))
        done
    fi

    n=1
    for s in "${sizes[@]}"; do
        pairs+=("$n:pvresize -y --setphysicalvolumesize ${s}m $d")
        n=$((n + 1))
    done
    nodepp "${pairs[@]}" || true
    if [ "$NODEP_SUCCESS_COUNT" -eq 0 ]; then
        # every node backed off at the claim (PR)
        node1 "pvresize -y --setphysicalvolumesize ${sizes[0]}m $d"
    fi

    resync_dev $d
    size1=$(node1 "pvs --noheadings -o pv_size --units b --nosuffix $d" | tr -d ' ')
    found=0
    for s in "${sizes[@]}"; do
        if [ "$size1" = "$((s * 1024 * 1024))" ]; then
            found=1
        fi
    done
    if [ $found -eq 0 ]; then
        echo "ERROR: pv size on $d is $size1, not one of the requested sizes"
        return 1
    fi

    for n in $(seq 2 $CLUSTER_NUM_NODES); do
        u=$(noden $n "pvs --noheadings -o pv_size --units b --nosuffix $d" | tr -d ' ')
        if [ "$u" != "$size1" ]; then
            echo "ERROR: pv size on $d differs between nodes: node1=$size1 node$n=$u"
            return 1
        fi
    done

    check_residue $d
    return 0
}

#
# race_pvremove <dev>
#
# <dev> holds an orphan PV.
#
# Exactly one node removes the PV; the losers fail cleanly.  With the
# PR claim every node may back off, in which case a single node retries
# and succeeds.
#
race_pvremove() {
    local d=$1

    nodep "pvremove -y $d" || true
    if [ "$NODEP_SUCCESS_COUNT" -eq 0 ]; then
        node1 "pvremove -y $d"
    else
        assert_count 1 $((CLUSTER_NUM_NODES - 1)) "pvremove race on $d"
    fi

    resync_dev $d

    # no PV remains, on any node
    nodep "not pvs $d"
    check_residue $d
    return 0
}

#
# race_vgcreate <vg> <dev>
#
# <dev> is blank.
#
# Exactly one node creates the VG on the device; the losers fail the
# claim, the usage check or the VG name check.  With the PR claim every
# node may back off, in which case a single node retries and succeeds.
#
race_vgcreate() {
    local vg=$1 d=$2

    nodep "vgcreate $vgcreate_opts $vg $d" || true
    if [ "$NODEP_SUCCESS_COUNT" -eq 0 ]; then
        check_residue $d
        node1 "vgcreate $vgcreate_opts $vg $d"
    else
        assert_count 1 $((CLUSTER_NUM_NODES - 1)) "vgcreate race on $d"
    fi

    resync_dev $d
    lockstart_vg_all $vg
    check_vg_pv_count $vg 1
    check_residue $d
    return 0
}

#
# race_vgextend <vg> <dev>
#
# <vg> exists, <dev> is blank.
#
# Exactly one node extends the VG with the device; the losers fail the
# claim or the usage check (the device became a PV of the VG).  With
# the PR claim every node may back off, in which case a single node
# retries and succeeds.
#
race_vgextend() {
    local vg=$1 d=$2 before

    before=$(node1 "vgs --noheadings -o pv_count $vg" | tr -d ' ')
    if [ -z "$before" ]; then
        echo "ERROR: could not read pv_count of $vg"
        return 1
    fi

    nodep "vgextend $vg $d" || true
    if [ "$NODEP_SUCCESS_COUNT" -eq 0 ]; then
        check_residue $d
        node1 "vgextend $vg $d"
    else
        assert_count 1 $((CLUSTER_NUM_NODES - 1)) "vgextend race on $d"
    fi

    resync_dev $d
    check_vg_pv_count $vg $((before + 1))
    check_residue $d
    return 0
}

#
# cross_pvcreate_vs_vgcreate <vg> <dev>
#
# <dev> is blank.  node1 runs pvcreate while the other nodes run
# vgcreate on the same device 1s later.
#
# pvcreate may win (vgcreate then adopts the orphan PV, so both
# succeed), or vgcreate may win (pvcreate fails the usage check).
# With the PR claim both may back off.  The outcome is resolved to the
# VG existing with the device, which must be consistent on all nodes.
#
cross_pvcreate_vs_vgcreate() {
    local vg=$1 d=$2
    local -a pairs=("1:pvcreate -y $d")
    local n name

    for n in $(seq 2 $CLUSTER_NUM_NODES); do
        pairs+=("$n:sleep 1; vgcreate $vgcreate_opts $vg $d")
    done
    nodepp "${pairs[@]}" || true

    # refresh the hosts' view of the device, whose PV was created or
    # recreated by another host during the race
    resync_dev $d

    name=$(node1 "vgs --noheadings -o vg_name $vg" | tr -d ' ')
    if [ "$name" != "$vg" ]; then
        # nobody created the VG (PR back-off): the device is either
        # blank or an orphan PV; vgcreate resolves either way
        node1 "vgcreate $vgcreate_opts $vg $d"
    fi

    resync_dev $d
    lockstart_vg_all $vg
    check_vg_pv_count $vg 1
    check_residue $d
    return 0
}

#
# cross_pvcreate_vs_vgextend <vg> <dev>
#
# <vg> exists, <dev> is blank.  node1 runs pvcreate while the other
# nodes run vgextend on the same device 1s later.
#
# pvcreate may win (vgextend then adopts the orphan PV, so both
# succeed), or vgextend may win (pvcreate fails the usage check).
# With the PR claim both may back off.  The outcome is resolved to the
# device being in the VG, which must be consistent on all nodes.
#
cross_pvcreate_vs_vgextend() {
    local vg=$1 d=$2 before after
    local -a pairs=("1:pvcreate -y $d")
    local n

    before=$(node1 "vgs --noheadings -o pv_count $vg" | tr -d ' ')
    if [ -z "$before" ]; then
        echo "ERROR: could not read pv_count of $vg"
        return 1
    fi

    for n in $(seq 2 $CLUSTER_NUM_NODES); do
        pairs+=("$n:sleep 1; vgextend $vg $d")
    done
    nodepp "${pairs[@]}" || true

    resync_dev $d

    after=$(node1 "vgs --noheadings -o pv_count $vg" | tr -d ' ')
    if [ "$after" != "$((before + 1))" ]; then
        # nobody extended: the device is blank or an orphan PV;
        # vgextend resolves either way
        node1 "vgextend $vg $d"
    fi

    resync_dev $d
    check_vg_pv_count $vg $((before + 1))
    check_residue $d
    return 0
}

#
# cross_pvremove_vs_vgextend <vg> <dev>
#
# <vg> exists, <dev> holds an orphan PV.  node1 runs pvremove while
# the other nodes run vgextend on the same device 1s later.
#
# This is the orphan-set race the global protection exists for:
# pvremove may win (vgextend then creates a PV on the blank device and
# extends, so both succeed), or vgextend may win (pvremove fails: the
# PV is in a VG).  With the PR claim both may back off.  The outcome
# is resolved to the device being in the VG, which must be consistent
# on all nodes.
#
cross_pvremove_vs_vgextend() {
    local vg=$1 d=$2 before after
    local -a pairs=("1:pvremove -y $d")
    local n

    before=$(node1 "vgs --noheadings -o pv_count $vg" | tr -d ' ')
    if [ -z "$before" ]; then
        echo "ERROR: could not read pv_count of $vg"
        return 1
    fi

    for n in $(seq 2 $CLUSTER_NUM_NODES); do
        pairs+=("$n:sleep 1; vgextend $vg $d")
    done
    nodepp "${pairs[@]}" || true

    resync_dev $d

    after=$(node1 "vgs --noheadings -o pv_count $vg" | tr -d ' ')
    if [ "$after" != "$((before + 1))" ]; then
        # nobody extended: the device is blank or still an orphan PV;
        # vgextend resolves either way
        node1 "vgextend $vg $d"
    fi

    resync_dev $d
    check_vg_pv_count $vg $((before + 1))
    check_residue $d
    return 0
}
