#!/bin/sh
# Проверка otgkeep_kmod.ko на подключённом телефоне.
set -e
KO=${1:-otgkeep_kmod.ko}
[ -f "$KO" ] || { echo "нет $KO"; exit 1; }

echo "== устройство =="
adb devices -l
adb shell 'getprop ro.build.version.release; cat /proc/version'

echo "== до загрузки модуля =="
adb shell 'su -c "dmesg | grep \"new high-speed USB device\" | tail -1"'

echo "== push + insmod =="
adb push "$KO" /data/local/tmp/otgkeep_kmod.ko
adb shell 'su -c "insmod /data/local/tmp/otgkeep_kmod.ko"' || {
    echo "insmod не прошёл, смотри dmesg:"; adb shell 'su -c "dmesg | tail -5"'; exit 1; }

adb shell 'su -c "lsmod | grep otgkeep; dmesg | grep otgkeep | tail -5"'

echo "== наблюдаем 90 секунд =="
B=$(adb shell 'su -c "dmesg | grep -c \"new high-speed USB device\""' | tr -d '\r')
sleep 90
A=$(adb shell 'su -c "dmesg | grep -c \"new high-speed USB device\""' | tr -d '\r')
echo "переподключений: было $B, стало $A"
adb shell 'su -c "dmesg | grep otgkeep | tail -10"'

echo "== снять модуль =="
adb shell 'su -c "rmmod otgkeep_kmod; echo rmmod rc=\$?"'
