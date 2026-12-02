Сюда кладётся файл `device.config` — точный `/proc/config.gz` с телефона:

    adb shell su -c 'zcat /proc/config.gz' > configs/device.config

Если файл есть, CI собирает ядро с ним и Module.symvers гарантированно сходится
с работающим ядром (совпадение module_layout). Если файла нет — берётся fire_defconfig.
