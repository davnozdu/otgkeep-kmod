// SPDX-License-Identifier: GPL-2.0
/*
 * otgkeep — не даёт драйверу зарядника снять OTG-питание, пока в порту очки XREAL.
 *
 * Проблема: на fire PD-стек MTK на Hard Reset переводит порт в SRC_TRANS_DFT
 * и снимает VBUS на ~750 мс. XREAL One Pro без аккумулятора это не переживает.
 *
 * Решение: kprobe на i2c_transfer; в pre_handler правим буфер сообщения так,
 * что запись REG03 (BQ2589x, бит5 = OTG_CONFIG) уходит в чип с восстановленным
 * битом. Команда выключения до зарядника не доходит вообще — разрыва нет.
 *
 * Детект очков — через usb_register_notify. Чтение sysfs из kernel-домена
 * запрещено SELinux (avc denied sysfs_usb_nonplat), поэтому sysfs не трогаем.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/i2c.h>
#include <linux/usb.h>
#include <linux/atomic.h>
#include <linux/byteorder/generic.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

#define DRV_NAME		"otgkeep"
#define XREAL_VID		0x3318
#define CHG_I2C_ADDR		0x6a	/* syv690 на i2c-6 */
#define REG_OTG			0x03
#define OTG_CONFIG_BIT		0x20	/* BQ2589X_OTG_CONFIG_MASK (shift 5) */
#define REG_BOOST		0x0a
#define BOOST_VAL		0xb6	/* 5.25 В / 2.15 А */

static atomic_t xreal_present = ATOMIC_INIT(0);
static unsigned long forced;
static unsigned long seen_add, seen_remove;
static unsigned long seen_reg03;
static unsigned long set_otg_calls, set_otg_forced;
static unsigned long vbus_calls, vbus_forced;
static bool vbus_hooked;
static unsigned long ilmt_calls, ilmt_forced;
static bool ilmt_hooked;
#define BOOST_ILMT_MAX_UA 2450000

static unsigned long svid_blocked, mode_blocked;
static bool svid_hooked, mode_hooked, enter_hooked;

/*
 * Alt mode очкам не нужен: у MT6768 нет DP, а очки, не дождавшись
 * DisplayPort, уходят в сброс и роняют USB-сеть. Заставляем DPM считать,
 * что SVID/режимы не поддерживаются, — переговоры остаются в USB-only.
 * x0 = возвращаемое значение.
 */
static int svid_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	if (!atomic_read(&xreal_present))
		return 0;
	regs->regs[0] = (unsigned long)-1;
	svid_blocked++;
	pr_info_ratelimited(DRV_NAME ": alt-mode SVID blocked (total %lu)\n",
			    svid_blocked);
	return 0;
}

static int mode_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	if (!atomic_read(&xreal_present))
		return 0;
	regs->regs[0] = (unsigned long)-1;
	mode_blocked++;
	pr_info_ratelimited(DRV_NAME ": alt-mode mode/enter blocked (total %lu)\n",
			    mode_blocked);
	return 0;
}

/*
 * Detach приходит РАНЬШЕ, чем PD-стек снимает питание: линк рвётся,
 * через ~1.3 с идёт HardReset и otg_en = 0. Если сбрасывать флаг сразу,
 * к моменту выключения охрана уже снята. Поэтому держим её ещё 10 с.
 */
#define GUARD_GRACE_SEC 10
static struct timer_list guard_timer;

static void guard_expire(struct timer_list *t)
{
	atomic_set(&xreal_present, 0);
	pr_info(DRV_NAME ": grace over, hands off\n");
}

static int usb_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct usb_device *udev = data;

	if (!udev)
		return NOTIFY_DONE;
	if (le16_to_cpu(udev->descriptor.idVendor) != XREAL_VID)
		return NOTIFY_DONE;

	switch (action) {
	case USB_DEVICE_ADD:
		del_timer(&guard_timer);
		atomic_set(&xreal_present, 1);
		seen_add++;
		pr_info(DRV_NAME ": XREAL %04x:%04x attached, guarding OTG\n",
			le16_to_cpu(udev->descriptor.idVendor),
			le16_to_cpu(udev->descriptor.idProduct));
		break;
	case USB_DEVICE_REMOVE:
		seen_remove++;
		/* не снимаем охрану сразу — даём окно на PD hard reset */
		mod_timer(&guard_timer, jiffies + GUARD_GRACE_SEC * HZ);
		pr_info(DRV_NAME ": XREAL detached, holding guard %d s\n",
			GUARD_GRACE_SEC);
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block usb_nb = {
	.notifier_call = usb_notify,
};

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
			pr_info_ratelimited(DRV_NAME ": OTG off intercepted -> 0x%02x (total %lu)\n",
					    b[1], forced);
		}

		/* REG0A: держим поднятый лимит/напряжение буста */
		if (b[0] == REG_BOOST && b[1] != BOOST_VAL)
			b[1] = BOOST_VAL;
	}
}

/*
 * Драйвер писал бы через i2c_transfer, но bq2589x/SYV690 использует
 * i2c_smbus_write_byte_data -> i2c_smbus_xfer -> adapter->smbus_xfer,
 * то есть i2c_transfer вообще не вызывается. Хукаем smbus напрямую.
 *
 * s32 i2c_smbus_xfer(struct i2c_adapter *adapter, u16 addr, unsigned short flags,
 *                    char read_write, u8 command, int protocol,
 *                    union i2c_smbus_data *data)
 * x0=adapter x1=addr x2=flags x3=read_write x4=command x5=protocol x6=data
 */
static int smbus_pre(struct kprobe *p, struct pt_regs *regs)
{
	unsigned long addr = regs->regs[1] & 0xffff;
	unsigned long rw = regs->regs[3];
	unsigned long cmd = regs->regs[4] & 0xff;
	unsigned long proto = regs->regs[5];
	union i2c_smbus_data *data = (union i2c_smbus_data *)regs->regs[6];

	if (addr != CHG_I2C_ADDR)
		return 0;
	if (rw != I2C_SMBUS_WRITE)
		return 0;
	if (proto != I2C_SMBUS_BYTE_DATA || !data)
		return 0;

	/* диагностика: видим ли мы вообще записи в REG03 */
	if (cmd == REG_OTG) {
		seen_reg03++;
		if (seen_reg03 <= 5)
			pr_info(DRV_NAME ": saw REG03 write 0x%02x (seen %lu)\n",
				data->byte, seen_reg03);
	}

	if (!atomic_read(&xreal_present))
		return 0;

	if (cmd == REG_OTG && !(data->byte & OTG_CONFIG_BIT)) {
		u8 orig = data->byte;

		data->byte |= OTG_CONFIG_BIT;
		forced++;
		pr_info_ratelimited(DRV_NAME ": OTG off intercepted 0x%02x -> 0x%02x (total %lu)\n",
				    orig, data->byte, forced);
	}

	if (cmd == REG_BOOST && data->byte != BOOST_VAL)
		data->byte = BOOST_VAL;

	return 0;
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

static struct kprobe kp_smbus = {
	.symbol_name = "i2c_smbus_xfer",
	.pre_handler = smbus_pre,
};

/*
 * Главный хук: SYV690_set_otg(chg_dev, en) снимает питание ДВУМЯ путями —
 * gpio_set_value(otg_en_gpio, en) и regmap-запись бита F_OTG_CFG в REG03.
 * GPIO выключается первым, поэтому удержание бита в регистре ничего не даёт.
 * Перехватываем саму функцию и передаём en = 1.
 * x0 = chg_dev, x1 = en
 */
static int set_otg_pre(struct kprobe *p, struct pt_regs *regs)
{
	unsigned long en = regs->regs[1];

	set_otg_calls++;
	if (!atomic_read(&xreal_present))
		return 0;
	if (en)
		return 0;

	regs->regs[1] = 1;
	set_otg_forced++;
	pr_info_ratelimited(DRV_NAME ": set_otg(0) blocked, en kept 1 (total %lu)\n",
			    set_otg_forced);
	return 0;
}

static struct kprobe kp_otg = {
	.symbol_name = "SYV690_set_otg",
	.pre_handler = set_otg_pre,
};

/*
 * Настоящий выключатель VBUS: mtk_usb_extcon_set_vbus_v1(is_on).
 * В трейсе он идёт на 200 мкс раньше SYV690_set_otg:
 *   TCPC HardResetAlert -> SRC_HRESET_RECV -> "source vbus = 0mv" -> is_on=0
 * x0 = is_on
 */
static int extcon_vbus_pre(struct kprobe *p, struct pt_regs *regs)
{
	vbus_calls++;
	if (!atomic_read(&xreal_present))
		return 0;
	if (regs->regs[0])
		return 0;

	regs->regs[0] = 1;
	vbus_forced++;
	pr_info_ratelimited(DRV_NAME ": VBUS off blocked (total %lu)\n", vbus_forced);
	return 0;
}

static struct kprobe kp_vbus = {
	.symbol_name = "mtk_usb_extcon_set_vbus_v1",
	.pre_handler = extcon_vbus_pre,
};

/*
 * Лимит тока OTG-буста: драйвер ставит 1.65 А, чего очкам не хватает.
 * При превышении буст проседает, очки ловят провал VBUS и шлют PD Hard Reset.
 * Держим максимум из таблицы (2.45 А). x1 = curr (u32, мкА)
 */
static int boost_ilmt_pre(struct kprobe *p, struct pt_regs *regs)
{
	ilmt_calls++;
	if (!atomic_read(&xreal_present))
		return 0;
	if ((u32)regs->regs[1] >= BOOST_ILMT_MAX_UA)
		return 0;

	regs->regs[1] = BOOST_ILMT_MAX_UA;
	ilmt_forced++;
	pr_info_ratelimited(DRV_NAME ": boost limit -> %d uA (total %lu)\n",
			    BOOST_ILMT_MAX_UA, ilmt_forced);
	return 0;
}

static struct kprobe kp_ilmt = {
	.symbol_name = "SYV690_set_boost_ilmt",
	.pre_handler = boost_ilmt_pre,
};

/* три kretprobe на VDM-обнаружение: SVID, режимы, вход в режим */
static struct kretprobe kr_svid = {
	.kp = { .symbol_name = "tcpm_dpm_vdm_discover_svid" },
	.handler = svid_ret,
	.maxactive = 8,
};

static struct kretprobe kr_mode = {
	.kp = { .symbol_name = "tcpm_dpm_vdm_discover_mode" },
	.handler = mode_ret,
	.maxactive = 8,
};

static struct kretprobe kr_enter = {
	.kp = { .symbol_name = "tcpm_dpm_vdm_enter_mode" },
	.handler = mode_ret,
	.maxactive = 8,
};

static int otgkeep_show(struct seq_file *m, void *v)
{
	seq_printf(m, "present=%d forced=%lu seen_reg03=%lu add=%lu remove=%lu set_otg_calls=%lu set_otg_forced=%lu vbus_calls=%lu vbus_forced=%lu ilmt_calls=%lu ilmt_forced=%lu svid_blocked=%lu mode_blocked=%lu\n",
		   atomic_read(&xreal_present), forced, seen_reg03,
		   seen_add, seen_remove, set_otg_calls, set_otg_forced,
		   vbus_calls, vbus_forced, ilmt_calls, ilmt_forced,
		   svid_blocked, mode_blocked);
	return 0;
}

static int otgkeep_open(struct inode *inode, struct file *file)
{
	return single_open(file, otgkeep_show, NULL);
}

static const struct file_operations otgkeep_fops = {
	.owner = THIS_MODULE,
	.open = otgkeep_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int __init otgkeep_init(void)
{
	int ret;

	ret = register_kprobe(&kp);
	if (ret) {
		pr_err(DRV_NAME ": register_kprobe(i2c_transfer) failed: %d\n", ret);
		return ret;
	}

	timer_setup(&guard_timer, guard_expire, 0);

	ret = register_kprobe(&kp_smbus);
	if (ret) {
		pr_err(DRV_NAME ": register_kprobe(i2c_smbus_xfer) failed: %d\n", ret);
		unregister_kprobe(&kp);
		return ret;
	}

	/* не критично: остальные хуки продолжат работать */
	ret = register_kprobe(&kp_otg);
	if (ret)
		pr_err(DRV_NAME ": register_kprobe(SYV690_set_otg) failed: %d\n", ret);
	else
		pr_info(DRV_NAME ": hooked SYV690_set_otg\n");

	ret = register_kprobe(&kp_vbus);
	if (ret)
		pr_err(DRV_NAME ": register_kprobe(mtk_usb_extcon_set_vbus_v1) failed: %d\n", ret);
	else {
		vbus_hooked = true;
		pr_info(DRV_NAME ": hooked mtk_usb_extcon_set_vbus_v1\n");
	}

	ret = register_kprobe(&kp_ilmt);
	if (ret)
		pr_err(DRV_NAME ": register_kprobe(SYV690_set_boost_ilmt) failed: %d\n", ret);
	else {
		ilmt_hooked = true;
		pr_info(DRV_NAME ": hooked SYV690_set_boost_ilmt\n");
	}

	svid_hooked = (register_kretprobe(&kr_svid) == 0);
	if (!svid_hooked)
		pr_err(DRV_NAME ": kretprobe discover_svid failed\n");
	else
		pr_info(DRV_NAME ": blocking alt-mode svid discovery\n");

	mode_hooked = (register_kretprobe(&kr_mode) == 0);
	enter_hooked = (register_kretprobe(&kr_enter) == 0);
	pr_info(DRV_NAME ": alt-mode hooks: svid=%d mode=%d enter=%d\n",
		svid_hooked, mode_hooked, enter_hooked);

	/* в 4.19 usb_register_notify() возвращает void */
	usb_register_notify(&usb_nb);

	pr_info(DRV_NAME ": armed (addr 0x%02x, VID %04x)\n", CHG_I2C_ADDR, XREAL_VID);

	proc_create(DRV_NAME, 0444, NULL, &otgkeep_fops);
	return 0;
}

static void __exit otgkeep_exit(void)
{
	remove_proc_entry(DRV_NAME, NULL);
	if (enter_hooked)
		unregister_kretprobe(&kr_enter);
	if (mode_hooked)
		unregister_kretprobe(&kr_mode);
	if (svid_hooked)
		unregister_kretprobe(&kr_svid);
	del_timer_sync(&guard_timer);
	usb_unregister_notify(&usb_nb);
	if (ilmt_hooked)
		unregister_kprobe(&kp_ilmt);
	if (vbus_hooked)
		unregister_kprobe(&kp_vbus);
	unregister_kprobe(&kp_otg);
	unregister_kprobe(&kp_smbus);
	unregister_kprobe(&kp);
	pr_info(DRV_NAME ": unloaded, intercepted %lu, reg03 seen %lu, add %lu, remove %lu\n",
		forced, seen_reg03, seen_add, seen_remove);
}

module_init(otgkeep_init);
module_exit(otgkeep_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Keep XREAL OTG power alive on SYV690/BQ2589x (fire)");
