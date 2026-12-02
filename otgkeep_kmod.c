// SPDX-License-Identifier: GPL-2.0
/*
 * otgkeep — не даёт драйверу зарядника снять OTG-питание, пока в порту очки XREAL.
 *
 * Зачем: на этом телефоне PD-стек MTK на Hard Reset переводит порт в
 * SRC_TRANS_DFT и снимает VBUS на ~750 мс. Очки One Pro без аккумулятора
 * это не переживают и перезагружаются. Перехватываем ЗАПИСЬ регистра
 * управления зарядника (SYV690 = BQ2589x-совместимый, REG03 бит5 = OTG_CONFIG)
 * и возвращаем бит на место ДО того, как байт уйдёт в чип. Чип команду
 * выключения не видит вообще — разрыва питания нет.
 *
 * Условие срабатывания: на USB-шине есть устройство XREAL (VID 3318).
 * Без очков модуль не вмешивается: зарядка, OTG на флешки и т.п. работают штатно.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/i2c.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/atomic.h>
#include <linux/uaccess.h>
#include <linux/version.h>

#define DRV_NAME		"otgkeep"
#define XREAL_VID_STR		"3318"
#define CHG_I2C_ADDR		0x6a	/* syv690 на i2c-6 */
#define REG_OTG			0x03
#define OTG_CONFIG_BIT		0x20	/* BQ2589X_OTG_CONFIG_MASK, shift 5 */
#define REG_BOOST		0x0a
#define BOOST_VAL		0xb6	/* 5.25 В / 2.15 А; 0xc7 = 5.32 В / 2.45 А */

static atomic_t xreal_present = ATOMIC_INIT(0);
static struct task_struct *watch_task;
static unsigned long forced;

static const char *vendor_path = "/sys/bus/usb/devices/1-1/idVendor";

/* --- наличие очков: свой поток, чтобы в обработчике kprobe не было fs-работы --- */
static int xreal_watch(void *unused)
{
	char buf[8];
	struct file *f;
	loff_t pos;
	int n;

	while (!kthread_should_stop()) {
		f = filp_open(vendor_path, O_RDONLY, 0);
		if (IS_ERR(f)) {
			atomic_set(&xreal_present, 0);
		} else {
			pos = 0;
			n = kernel_read(f, buf, sizeof(buf) - 1, &pos);
			filp_close(f, NULL);
			if (n >= 4 && !memcmp(buf, XREAL_VID_STR, 4))
				atomic_set(&xreal_present, 1);
			else
				atomic_set(&xreal_present, 0);
		}
		msleep(250);
	}
	return 0;
}

static void patch_msgs(struct i2c_msg *msgs, int num)
{
	int i;

	for (i = 0; i < num; i++) {
		struct i2c_msg *m = &msgs[i];
		u8 *b;

		/* пишем только в зарядник, только 2+ байта, только запись */
		if (m->flags & I2C_M_RD)
			continue;
		if (m->addr != CHG_I2C_ADDR)
			continue;
		if (m->len < 2 || !m->buf)
			continue;

		b = (u8 *)m->buf;

		/* REG03: возвращаем OTG_CONFIG, не давая выключить буст */
		if (b[0] == REG_OTG && !(b[1] & OTG_CONFIG_BIT)) {
			b[1] |= OTG_CONFIG_BIT;
			forced++;
			pr_info_ratelimited(DRV_NAME ": OTG off intercepted (val 0x%02x -> 0x%02x), total %lu\n",
					    b[1] & ~OTG_CONFIG_BIT, b[1], forced);
		}

		/* REG0A: держим поднятый лимит/напряжение буста */
		if (b[0] == REG_BOOST && b[1] != BOOST_VAL)
			b[1] = BOOST_VAL;
	}
}

static int kp_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct i2c_msg *msgs = (struct i2c_msg *)regs->regs[1];
	int num = (int)regs->regs[2];

	if (!atomic_read(&xreal_present))
		return 0;
	if (!msgs || num <= 0 || num > 8)
		return 0;

	patch_msgs(msgs, num);
	return 0;
}

static struct kprobe kp = {
	.symbol_name = "i2c_transfer",
	.pre_handler = kp_pre,
};

static int __init otgkeep_init(void)
{
	int ret;

	watch_task = kthread_run(xreal_watch, NULL, DRV_NAME "_watch");
	if (IS_ERR(watch_task)) {
		pr_err(DRV_NAME ": no watch thread\n");
		return PTR_ERR(watch_task);
	}

	kp.symbol_name = "i2c_transfer";
	ret = register_kprobe(&kp);
	if (ret) {
		pr_err(DRV_NAME ": register_kprobe(i2c_transfer) failed: %d\n", ret);
		kthread_stop(watch_task);
		return ret;
	}

	pr_info(DRV_NAME ": armed, guarding OTG_CONFIG on 0x%02x\n", CHG_I2C_ADDR);
	return 0;
}

static void __exit otgkeep_exit(void)
{
	unregister_kprobe(&kp);
	if (watch_task)
		kthread_stop(watch_task);
	pr_info(DRV_NAME ": unloaded, intercepted %lu writes\n", forced);
}

module_init(otgkeep_init);
module_exit(otgkeep_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Keep XREAL OTG power alive on SYV690/BQ2589x (fire)");
