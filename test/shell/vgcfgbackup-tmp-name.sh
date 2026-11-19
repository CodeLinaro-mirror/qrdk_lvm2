#!/bin/sh
# A VG name ending in .tmp is a legal name and must get a backup file like
# any other.  The text format used to refuse it because it clashed with its
# own temporary file name: vgcfgbackup crashed, later failed, and each
# reporting command archived the VG again as no backup could be written.

SKIP_WITH_LVMPOLLD=1

. lib/inittest

aux prepare_pvs 2
get_devs

aux lvmconf "backup/backup = 1" "backup/archive = 1"

vgcreate $SHARED x.tmp "$dev1"
vgcreate $SHARED x "$dev2"

rm -f etc/backup/x.tmp
vgcfgbackup x.tmp
test -e etc/backup/x.tmp

# Backing up VG x must not use the backup file of VG x.tmp
vgcfgbackup x
grep "^x.tmp {" etc/backup/x.tmp
grep "^x {" etc/backup/x
test ! -e "etc/backup/x.tmp~"
test ! -e "etc/backup/x.tmp.tmp~"

# Reporting recreates a missing backup and archives the VG only once
rm -f etc/backup/x.tmp
vgs x.tmp
test -e etc/backup/x.tmp
ls etc/archive/x.tmp_* >out1
vgs x.tmp
ls etc/archive/x.tmp_* >out2
diff out1 out2

vgcfgbackup -f bak.tmp x.tmp
vgcfgrestore -f bak.tmp x.tmp

vgremove -ff x.tmp
vgremove -ff x
