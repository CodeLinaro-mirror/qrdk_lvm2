#!/bin/bash
# Test vgchange --locksettings on a VG using persistent reservations,
# and against failures and concurrent conversion.
#
# The mode conversion tests in shared-vg-global-mode.sh use VGs without
# VG PR, so the PR paths of the conversion are not covered there:
#
# - the conversion takes exclusive PR on the VG (persist_upgrade_ex):
#   it stops the VG's own PR key, registers a transient generation-zero
#   key with exclusive access, updates the leases and tags, and then
#   releases the transient key.  After the conversion no key is
#   registered on the VG's devs, and PR must be restarted (a plain
#   lockstart does not start PR; the lockspace generation changed, so
#   the restarted PR uses a new key)
# - other hosts' PR must be stopped before converting: their shared
#   reservations block the exclusive PR the conversion takes (the
#   conversion error message says to run vgchange --persist stop on
#   the other hosts)
# - a conversion that fails after taking the exclusive PR releases it:
#   no key remains even though the command failed
# - a PR key registered by another host blocks the conversion before
#   it takes any PR, leaving the VG unchanged; removing the key lets
#   the conversion proceed
# - two hosts converting the same VG concurrently: the second host
#   fails cleanly (lockspace check, PR check or PR claim), without
#   corrupting the conversion in progress; the state after the race is
#   consistent and a retry completes the conversion
# - a conversion killed mid-flight (SIGKILL at varying delays) leaves
#   a state that a retry repairs: the leaked exclusive PR is released
#   with lvmpersist stop, the lockspace and PR restart, and the
#   conversion completes, ending with no transient key left behind
# - --locksettings with the lockspace stopped locally fails cleanly
#   instead of proceeding without the VG lock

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

# The default policy (persistent_reservations=auto) bootstraps global
# mode 2 for the first shared VG in a new environment.
node1 "lvmconfig --type default global/persistent_reservations | grep -q 'persistent_reservations=\[\"auto\"\]'"

# node1's generation-zero (global/claim) key
GEN0_KEY=0x1000000000000001

# a key that no node derives
FOREIGN_KEY=0x99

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

# check_gllk <vg> enabled|disabled: the GLLK lease name on disk (the
# lockspace must be started on node1 so the lvmlock LV is active).
# The GLLK is at lease 65, which is 68157440 bytes with 512 byte
# sectors and 1MiB align.
check_gllk() {
    noden 1 "sanlock direct dump /dev/mapper/$1-lvmlock:68157440:1048576" > out
    cat out
    if [ "$2" = "enabled" ]; then
        grep -qw GLLK out
    else
        grep -q _GLLK_disabled out
    fi
}

# check_no_keys <dev>: no PR key at all remains registered.  Both the
# converting host's key (stopped by persist_upgrade_ex) and the other
# hosts' keys (stopped before the conversion) are gone, and the
# transient exclusive key is released.
check_no_keys() {
    node1 "lvmpersist read-keys --device $1" > out
    cat out
    if ! grep -q "keys: none" out; then
        echo "ERROR: PR keys remain registered on $1"
        exit 1
    fi
}

# check_no_gen0 <dev>: no transient generation-zero key remains (keys
# of hosts that raced and lost may remain until their PR is restarted)
check_no_gen0() {
    node1 "lvmpersist read-keys --device $1" > out
    cat out
    if grep -q "0x100000000000" out; then
        echo "ERROR: transient generation-zero key remains on $1"
        exit 1
    fi
}

# get_key <node>: the VG PR key registered by the node
get_key() {
    noden $1 vgchange --persist check testvg | grep "key for local host is registered" | grep -oE '0x[0-9a-fA-F]+'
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

locksettings() {
    retry_node1 "vgchange --locksettings $1 testvg"
}

# Run the conversion expecting it to fail for a specific reason,
# retrying while only the transient lockspace state (other hosts that
# just stopped) is seen, so the failure lands past the checks that
# precede the expected one.
not_locksettings() {   # <global mode> <expected error>
    local i
    for i in $(seq 1 24); do
        if node1 "vgchange --locksettings global_mode=$1 testvg 2>&1" > out; then
            echo "ERROR: the conversion unexpectedly succeeded"
            exit 1
        fi
        cat out
        grep -q "not stopped on other hosts" out || break
        sleep 5
    done
    grep -q "$2" out
}

# Stop the lockspace and PR on the other hosts: their shared PR
# reservations would block the exclusive PR the conversion takes, and
# the lockspace must be stopped on other hosts anyway.
stop_others() {
    local n
    for n in $(seq 2 $CLUSTER_NUM_NODES); do
        noden $n "vgchange --lockstop --persist stop testvg" || true
    done
}

# Convert the global mode of testvg: stop PR and the lockspace on the
# other hosts, then convert on node1.
convert() {   # <global mode>
    stop_others
    sleep 1
    locksettings global_mode=$1
}

# Restart the lockspace and PR on every host.  The conversion stopped
# all PR keys and changed the sanlock generation, so PR must be
# restarted with the new generation key (a plain lockstart refuses to
# start a require VG whose PR is not started.)
lockstart_pr() {
    local i n ok
    for i in $(seq 1 10); do
        ok=1
        for n in $(seq 1 $CLUSTER_NUM_NODES); do
            noden $n "vgchange --lockstart --persist start testvg" || ok=0
        done
        [ "$ok" = "1" ] && return 0
        sleep 3
    done
    echo "ERROR: lockstart testvg failed"
    return 1
}

# Repair a conversion interrupted mid-flight: release a leaked
# exclusive PR (a no-op when nothing leaked), restart the lockspace
# and PR, then complete the conversion.  Any landing point of the
# interruption must be repairable this way.
repair_convert() {   # <global mode>
    local i
    for i in $(seq 1 12); do
        node1 "lvmpersist stop --ourkey $GEN0_KEY --device $dev1 --device $dev2" >/dev/null 2>&1 || true
        lockstart_pr || true
        if convert $1; then
            return 0
        fi
        sleep 3
    done
    echo "ERROR: conversion repair failed"
    return 1
}

echo "== Test 1: mode conversion of a VG with PR started =="

node1 vgcreate --shared --setpersist y testvg $dev1 $dev2

# --setpersist y requires PR before the VG can be used
node1 vgchange --persist start testvg
KEY1=$(get_key 1)
node1 "lvmpersist check-key --key $KEY1 --device $dev1"

# GM2 -> GM1 with the VG PR active: the conversion stops the VG's PR,
# holds the transient exclusive PR while it updates the leases and
# tags, and releases it after; no key remains
convert 1
check_tags testvg 1 0 1 0
check_no_keys $dev1
check_no_keys $dev2

# the GLLK is enabled and the VG is usable with PR restarted for the
# new lockspace generation
lockstart_pr
check_gllk testvg enabled
KEY1=$(get_key 1)
node1 "lvmpersist check-key --key $KEY1 --device $dev1"
node1 lvcreate -y -l4 -n lv1 testvg
node1 lvremove -y testvg/lv1

# GM1 -> GM2 with the VG PR active on all hosts
convert 2
check_tags testvg 0 1 0 1
check_no_keys $dev1
check_no_keys $dev2

lockstart_pr
check_gllk testvg disabled
KEY1=$(get_key 1)
node1 vgchange --persist check testvg | grep -q "$KEY1"

echo "== Test 2: a failed conversion releases the exclusive PR =="

# The conversion fails after persist_upgrade_ex at the metadata write
# to the read-only PV; the transient key must be released on the exit
# path.  (The VG's own key was already stopped by persist_upgrade_ex,
# so no key may remain although the command failed.)
stop_others
sleep 1
node1 "blockdev --setro $dev2"
not_locksettings 1 "Failed to write VG testvg"
node1 "blockdev --setrw $dev2"

check_no_keys $dev1
check_no_keys $dev2

# the VG is still usable and repairable: PR restarts and the retry
# completes the conversion
lockstart_pr
KEY1=$(get_key 1)
node1 vgchange --persist check testvg | grep -q "$KEY1"

convert 1
check_tags testvg 1 0 1 0
check_no_keys $dev1
check_no_keys $dev2
lockstart_pr
check_gllk testvg enabled

echo "== Test 2b: a foreign PR key blocks the conversion before it starts =="

# A key registered by another host makes the PR state check fail
# before the conversion takes any PR: the VG must be unchanged.
stop_others
sleep 1
node2 "lvmpersist start --ourkey $FOREIGN_KEY --access sh --device $dev1 --device $dev2"

not_locksettings 1 "Found 2 PR keys"

# the VG is unchanged: still global mode 1 with PR started
check_tags testvg 1 0 1 0
KEY1=$(get_key 1)
node1 "lvmpersist check-key --key $KEY1 --device $dev1"

node2 "lvmpersist stop --ourkey $FOREIGN_KEY --device $dev1 --device $dev2"

# with the foreign key removed, the conversion succeeds again
locksettings global_mode=1
check_tags testvg 1 0 1 0

echo "== Test 3: two hosts converting the same VG concurrently =="

# node2's lockspace and PR are stopped so that node1's conversion
# passes the lockspace check and can take the exclusive PR.  node2
# restarts its lockspace and PR and starts converting while node1 may
# still be mid-conversion: it then fails the lockspace check, the PR
# check, or the PR claim, or starts after node1 finished (the
# conversion is then a no-op).  In every case the state after the race
# must be consistent and a retry must complete the conversion.
lockstart_pr
stop_others
sleep 1

nodepp 1:"vgchange --locksettings global_mode=2 testvg 2>&1" \
       2:"sleep 1; vgchange --lockstart --persist start testvg 2>&1; vgchange --locksettings global_mode=2 testvg 2>&1" || true

# no transient key from the losing attempt
check_no_gen0 $dev1
check_no_gen0 $dev2

# the retry completes the conversion and leaves no key behind
lockstart_pr || true
convert 2
check_tags testvg 0 1 0 1
check_no_keys $dev1
check_no_keys $dev2
lockstart_pr
check_gllk testvg disabled
KEY1=$(get_key 1)
node1 vgchange --persist check testvg | grep -q "$KEY1"

echo "== Test 4: a killed conversion is repaired by a retry =="

# Kill the conversion at short delays: with the lockspace already
# stopped on the other hosts the conversion completes in well under a
# second, so the delays are kept short enough to land inside it.
# Whatever state the kill leaves behind (the conversion not started,
# holding the exclusive PR, or completed), releasing a leaked exclusive
# PR, a lockstart and a retry must end in a consistent state with no
# transient key left behind.

for spec in "1 0.05" "2 0.1" "1 0.2"; do
    set -- $spec
    target=$1
    delay=$2

    stop_others
    sleep 1
    node1 "
        vgchange --locksettings global_mode=$target testvg >/tmp/ls-kill.out 2>&1 &
        pid=\$!
        sleep $delay
        if kill -9 \$pid 2>/dev/null; then
            echo \"killed the conversion to global_mode=$target after ${delay}s\"
        else
            wait \$pid
            echo \"the conversion to global_mode=$target completed before the kill\"
        fi
        exit 0
    "

    repair_convert $target

    if [ "$target" = "1" ]; then
        check_tags testvg 1 0 1 0
    else
        check_tags testvg 0 1 0 1
    fi
    check_no_keys $dev1
    check_no_keys $dev2

    lockstart_pr
    if [ "$target" = "1" ]; then
        check_gllk testvg enabled
    else
        check_gllk testvg disabled
    fi
    KEY1=$(get_key 1)
    node1 vgchange --persist check testvg | grep -q "$KEY1"
done

echo "== Test 5: --locksettings with the lockspace stopped locally =="

# The command needs to read the VG through the VG lock; with the
# lockspace stopped locally it must fail cleanly instead of proceeding.
stop_others
node1 vgchange --lockstop testvg
node1 "not vgchange --locksettings global_mode=2 testvg 2>&1" > out
cat out
grep -q "Cannot access VG testvg due to failed lock" out

lockstart_pr

# cleanup
stop_others
sleep 1
for i in $(seq 1 10); do
    if node1 vgremove -y -f testvg; then
        break
    fi
    node1 "vgchange --lockstart --persist start testvg" >/dev/null 2>&1 || true
    sleep 2
done

node1 "dd if=/dev/zero of=$dev1 bs=1M count=2"
node1 "dd if=/dev/zero of=$dev2 bs=1M count=2"

echo "== Test passed =="
