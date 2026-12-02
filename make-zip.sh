#!/bin/sh
# Собирает Magisk/KernelSU-архив из готового .ko
set -e
KO=${1:-otgkeep_kmod.ko}
OUT=${2:-otgkeep-v1.0.zip}
[ -f "$KO" ] || { echo "нет $KO"; exit 1; }
TMP=$(mktemp -d)
cp magisk/module.prop magisk/service.sh magisk/uninstall.sh magisk/post-fs-data.sh "$TMP"/
cp "$KO" "$TMP"/
rm -f "$OUT"
( cd "$TMP" && zip -q -X -r "$OLDPWD/$OUT" . )
rm -rf "$TMP"
echo "готово: $OUT"
unzip -l "$OUT"
