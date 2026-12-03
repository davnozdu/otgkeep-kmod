#!/system/bin/sh
MODDIR=${0%/*}
LOG=/data/local/tmp/otgkeep_kmod.log
echo "$(date) старт" >> "$LOG"
[ -f "$MODDIR/disable" ] && exit 0
insmod "$MODDIR/otgkeep_kmod.ko" 2>>"$LOG"
echo "$(date) insmod rc=$? $(lsmod | grep otgkeep)" >> "$LOG"
