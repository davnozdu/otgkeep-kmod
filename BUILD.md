# Сборка otgkeep_kmod.ko

Нужна сборочная машина с деревом ядра LineageOS 23.2 для fire и его Module.symvers
(то есть та, на которой вы собираете ром/драйвер). Ядро: 4.19.325-cip124-st8-perf.

    # в дереве ядра, уже собранном (должен быть vmlinux + Module.symvers)
    make ARCH=arm64 CC=clang O=out fire_defconfig     # или ваш готовый .config из /proc/config.gz
    make ARCH=arm64 CC=clang O=out -j$(nproc)          # один раз, чтобы получить Module.symvers

    cd /путь/otgkeep
    make KDIR=/путь/к-ядру/out ARCH=arm64 CC=clang

Проверка совместимости перед загрузкой:

    modinfo otgkeep_kmod.ko | grep vermagic     # должно быть 4.19.325-cip124-st8-perf ... modversions
    adb push otgkeep_kmod.ko /data/local/tmp/
    adb shell su -c 'insmod /data/local/tmp/otgkeep_kmod.ko'
    adb shell su -c 'dmesg | grep otgkeep'
    adb shell su -c 'cat /data/local/tmp/otgkeep_kmod.log'
    adb shell su -c 'lsmod | grep otgkeep'

Что должно быть в dmesg при подключённых очках:

    otgkeep: armed, guarding OTG_CONFIG on 0x6a
    otgkeep: OTG off intercepted (val 0x0a -> 0x2a) ...

Если после загрузки модуля переподключения очков прекратились (dmesg без
"new high-speed USB device"), а приложения на очках продолжают работать —
цель достигнута.

Откат: rmmod otgkeep_kmod (или удалить модуль из Magisk).

Установка как Magisk/KernelSU-модуль: положить otgkeep_kmod.ko рядом с module.prop
в zip вида:

    otgkeep/
      module.prop
      service.sh
      uninstall.sh
      post-fs-data.sh
      otgkeep_kmod.ko
