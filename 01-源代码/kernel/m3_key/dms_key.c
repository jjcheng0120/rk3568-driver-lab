// M3：dms-key 中断驱动（GPIO 自环 + 中断上下半部 + 去抖 + 阻塞读）
//
// 硬件接法（22pin 扩展口）：
//     GPIO3_C5 (gpio 117) ──杜邦线──► GPIO3_C4 (gpio 116)
//     117 配成输出，由驱动/hrtimer 翻转；118 配成输入 + 双边沿中断。
//     这样不依赖板载按键（板载 5 个键是 ADC 的，做不了 GPIO 中断）。
//
// 设计要点（对应 docs/00-方案设计.md 的 M3）：
//   1. request_threaded_irq：上半部只记时间戳并返回 IRQ_WAKE_THREAD，
//      下半部（内核线程）里做去抖和唤醒，避免在硬中断上下文里做重活
//   2. 自测模式：hrtimer 每 period_us 翻转一次 sig 脚，同时记下 t_toggle，
//      中断里用 t_irq - t_toggle 算出**端到端中断延迟**
//   3. 事件环形缓冲 + waitqueue，用户态 read() 阻塞取事件
//   4. 去抖：可配 debounce_ms，窗口内的抖动直接丢掉

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/ktime.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define DMS_KEY_NAME "dms-key"
#define EVENT_RING   16

struct dms_key_event {
	__u64 seq;
	__u64 ts_ns;
	__u64 delay_ns; /* 自测模式：从中断触发到进入下半部的时间 */
};


struct dms_key {
	struct platform_device *pdev;
	struct device *cdev;
	struct class *cls;

	int sig_gpio;
	int irq_gpio;
	int irq;

	/* 事件环（中断上下文写，进程上下文读） */
	spinlock_t lock;
	struct dms_key_event ring[EVENT_RING];
	unsigned int head, tail;
	wait_queue_head_t wq;

	/* 统计 */
	u64 count, last_ns, max_ns, sum_ns;
	u64 irq_delay; /* 上半部记下的延迟，下半部取走 */

	/* 自测脉冲发生器 */
	struct hrtimer pulse;
	bool enable;
	unsigned int period_us;
	ktime_t t_toggle;

	/* 去抖 */
	unsigned int debounce_ms;
	unsigned long last_edge_jiffies;
};

static struct dms_key *g_key;

/* ---------------- 模块参数 ---------------- */
static int sig_gpio = 117; /* GPIO3_C5 */
module_param(sig_gpio, int, 0444);
MODULE_PARM_DESC(sig_gpio, "自环的输出脚（默认 117 = GPIO3_C5）");

static int irq_gpio = 116; /* GPIO3_C4 = 96+16+4 = 116（C4 是第 20 位，不是 22 位） */
module_param(irq_gpio, int, 0444);
MODULE_PARM_DESC(irq_gpio, "自环的输入脚（默认 116 = GPIO3_C4）");

static int period_us = 50000; /* 20Hz */
module_param(period_us, int, 0644);
MODULE_PARM_DESC(period_us, "自测脉冲周期（微秒，默认 50000 = 20Hz）");

static bool auto_start = true;
module_param(auto_start, bool, 0644);
MODULE_PARM_DESC(auto_start, "加载后是否自动开始自测脉冲");

static unsigned int debounce_ms;
module_param(debounce_ms, uint, 0644);
MODULE_PARM_DESC(debounce_ms, "去抖窗口（毫秒，0 = 不去抖，自测建议 0）");

/* ---------------- 事件环 ---------------- */
static void push_event(struct dms_key *k, u64 delay_ns)
{
	unsigned long flags;
	unsigned int next;

	spin_lock_irqsave(&k->lock, flags);

	next = (k->head + 1) % EVENT_RING;
	if (next != k->tail) { /* 满了就丢最旧的 */
		k->ring[k->head].seq = ++k->count;
		k->ring[k->head].ts_ns = ktime_get_ns();
		k->ring[k->head].delay_ns = delay_ns;
		k->head = next;
	}
	k->last_ns = delay_ns;
	if (delay_ns > k->max_ns)
		k->max_ns = delay_ns;
	k->sum_ns += delay_ns;

	spin_unlock_irqrestore(&k->lock, flags);
	wake_up_interruptible(&k->wq);
}

/* ---------------- 中断：上半部只记时间 ---------------- */
static irqreturn_t dms_key_irq(int irq, void *data)
{
	struct dms_key *k = data;
	ktime_t now = ktime_get();
	u64 delay = 0;

	if (k->enable)
		delay = ktime_to_ns(ktime_sub(now, k->t_toggle));

	/* 把延迟塞进下半部，避免硬中断里做唤醒/统计 */
	k->irq_delay = delay; /* 简化：直接写字段，下半部读 */
	return IRQ_WAKE_THREAD;
}

/* ---------------- 中断：下半部（内核线程，可睡眠） ---------------- */
static irqreturn_t dms_key_thread(int irq, void *data)
{
	struct dms_key *k = data;
	unsigned long now_j = jiffies;

	/* 去抖：窗口内的边沿丢掉 */
	if (k->debounce_ms &&
	    time_before(now_j, k->last_edge_jiffies + msecs_to_jiffies(k->debounce_ms)))
		return IRQ_HANDLED;

	k->last_edge_jiffies = now_j;
	push_event(k, k->irq_delay);
	return IRQ_HANDLED;
}

/* ---------------- 自测脉冲发生器 ---------------- */
static enum hrtimer_restart dms_pulse_cb(struct hrtimer *t)
{
	struct dms_key *k = from_timer(k, t, pulse);
	static int level;

	if (!k->enable)
		return HRTIMER_NORESTART;

	level = !level;
	gpio_set_value(k->sig_gpio, level);
	k->t_toggle = ktime_get(); /* 记下"我什么时候翻转的" */

	hrtimer_forward_now(t, ktime_set(0, (u64)k->period_us * 1000));
	return HRTIMER_RESTART;
}

static void dms_key_start(struct dms_key *k)
{
	if (!k->enable) {
		k->enable = true;
		hrtimer_start(&k->pulse, ktime_set(0, (u64)k->period_us * 1000),
		              HRTIMER_MODE_REL);
	}
}

static void dms_key_stop(struct dms_key *k)
{
	if (k->enable) {
		k->enable = false;
		hrtimer_cancel(&k->pulse);
		gpio_set_value(k->sig_gpio, 0);
	}
}

/* ---------------- read ---------------- */
static ssize_t dms_key_read(struct file *filp, char __user *ubuf, size_t len, loff_t *off)
{
	struct dms_key *k = g_key;
	struct dms_key_event ev;
	unsigned long flags;
	int ret;

	if (len < sizeof(ev))
		return -EINVAL;

	for (;;) {
		spin_lock_irqsave(&k->lock, flags);
		if (k->tail != k->head) {
			ev = k->ring[k->tail];
			k->tail = (k->tail + 1) % EVENT_RING;
			spin_unlock_irqrestore(&k->lock, flags);
			break;
		}
		spin_unlock_irqrestore(&k->lock, flags);

		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(k->wq, READ_ONCE(k->head) != READ_ONCE(k->tail)))
			return -ERESTARTSYS;
	}

	ret = copy_to_user(ubuf, &ev, sizeof(ev)) ? -EFAULT : (int)sizeof(ev);
	return ret;
}

static int dms_key_open(struct inode *inode, struct file *filp)
{
	if (!g_key)
		return -ENODEV;
	return 0;
}

static const struct file_operations dms_key_fops = {
	.owner = THIS_MODULE,
	.open = dms_key_open,
	.read = dms_key_read,
	.llseek = no_llseek,
};

static struct miscdevice dms_key_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "dms_key",
	.fops = &dms_key_fops,
	.mode = 0666,
};

/* ---------------- sysfs ---------------- */
static ssize_t count_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%llu\n", (unsigned long long)g_key->count);
}
static DEVICE_ATTR_RO(count);

static ssize_t last_us_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%llu\n", (unsigned long long)(g_key->last_ns / 1000));
}
static DEVICE_ATTR_RO(last_us);

static ssize_t max_us_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%llu\n", (unsigned long long)(g_key->max_ns / 1000));
}
static DEVICE_ATTR_RO(max_us);

static ssize_t avg_us_show(struct device *dev, struct device_attribute *a, char *buf)
{
	u64 cnt = g_key->count ? g_key->count : 1;

	return scnprintf(buf, PAGE_SIZE, "%llu\n", (unsigned long long)(g_key->sum_ns / cnt / 1000));
}
static DEVICE_ATTR_RO(avg_us);

static ssize_t enable_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", g_key->enable);
}

static ssize_t enable_store(struct device *dev, struct device_attribute *a, const char *buf,
                            size_t len)
{
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);

	if (ret)
		return ret;
	if (v)
		dms_key_start(g_key);
	else
		dms_key_stop(g_key);
	return len;
}
static DEVICE_ATTR_RW(enable);

static ssize_t period_us_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", g_key->period_us);
}

static ssize_t period_us_store(struct device *dev, struct device_attribute *a, const char *buf,
                               size_t len)
{
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);

	if (ret)
		return ret;
	if (v < 1000 || v > 5000000)
		return -EINVAL;
	g_key->period_us = v;
	if (g_key->enable) { /* 重启动以生效 */
		dms_key_stop(g_key);
		dms_key_start(g_key);
	}
	return len;
}
static DEVICE_ATTR_RW(period_us);

static ssize_t gpio_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "sig=%d irq=%d irqnum=%d\n", g_key->sig_gpio,
	                 g_key->irq_gpio, g_key->irq);
}
static DEVICE_ATTR_RO(gpio);

static struct attribute *dms_key_attrs[] = {
	&dev_attr_count.attr,   &dev_attr_last_us.attr, &dev_attr_max_us.attr,
	&dev_attr_avg_us.attr,  &dev_attr_enable.attr,  &dev_attr_period_us.attr,
	&dev_attr_gpio.attr,    NULL,
};
ATTRIBUTE_GROUPS(dms_key);

/* ---------------- probe / remove ---------------- */
static int dms_key_probe(struct platform_device *pdev)
{
	struct dms_key *k;
	struct device_node *np = pdev->dev.of_node;
	int ret;

	k = devm_kzalloc(&pdev->dev, sizeof(*k), GFP_KERNEL);
	if (!k)
		return -ENOMEM;

	k->pdev = pdev;
	k->sig_gpio = sig_gpio;
	k->irq_gpio = irq_gpio;
	k->period_us = (unsigned int)period_us;
	k->debounce_ms = debounce_ms;
	spin_lock_init(&k->lock);
	init_waitqueue_head(&k->wq);
	platform_set_drvdata(pdev, k);

	if (np) {
		int g;

		g = of_get_named_gpio(np, "sig-gpios", 0);
		if (g >= 0)
			k->sig_gpio = g;
		g = of_get_named_gpio(np, "irq-gpios", 0);
		if (g >= 0)
			k->irq_gpio = g;
		of_property_read_u32(np, "period-us", &k->period_us);
		of_property_read_u32(np, "debounce-ms", &k->debounce_ms);
	}

	ret = gpio_request_one(k->sig_gpio, GPIOF_OUT_INIT_LOW, "dms-key-sig");
	if (ret) {
		dev_err(&pdev->dev, "申请 sig gpio %d 失败: %d\n", k->sig_gpio, ret);
		return ret;
	}

	ret = gpio_request_one(k->irq_gpio, GPIOF_IN, "dms-key-irq");
	if (ret) {
		dev_err(&pdev->dev, "申请 irq gpio %d 失败: %d\n", k->irq_gpio, ret);
		goto err_sig;
	}

	k->irq = gpio_to_irq(k->irq_gpio);
	if (k->irq < 0) {
		ret = k->irq;
		dev_err(&pdev->dev, "gpio_to_irq 失败: %d\n", ret);
		goto err_irq_gpio;
	}

	/* 双边沿：自环时每次翻转都能触发一次中断 */
	ret = request_threaded_irq(k->irq, dms_key_irq, dms_key_thread,
	                           IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
	                           DMS_KEY_NAME, k);
	if (ret) {
		dev_err(&pdev->dev, "request_threaded_irq 失败: %d\n", ret);
		goto err_irq_gpio;
	}

	k->cls = class_create(THIS_MODULE, DMS_KEY_NAME);
	if (IS_ERR(k->cls)) {
		ret = PTR_ERR(k->cls);
		goto err_thread_irq;
	}
	k->cdev = device_create_with_groups(k->cls, &pdev->dev, 0, k, dms_key_groups,
	                                    DMS_KEY_NAME "0");
	if (IS_ERR(k->cdev)) {
		ret = PTR_ERR(k->cdev);
		goto err_class;
	}

	hrtimer_init(&k->pulse, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	k->pulse.function = dms_pulse_cb;

	g_key = k;

	ret = misc_register(&dms_key_misc);
	if (ret) {
		dev_err(&pdev->dev, "misc_register 失败: %d\n", ret);
		g_key = NULL;
		goto err_cdev;
	}

	if (auto_start)
		dms_key_start(k);

	dev_info(&pdev->dev, "dms-key 就绪：sig=%d irq=%d(irqnum %d)，period=%uus，自测=%d\n",
	         k->sig_gpio, k->irq_gpio, k->irq, k->period_us, (int)k->enable);
	dev_info(&pdev->dev, "别忘记用杜邦线把 %d 和 %d 短接\n", k->sig_gpio, k->irq_gpio);
	return 0;

err_cdev:
	device_destroy(k->cls, 0);
err_class:
	class_destroy(k->cls);
err_thread_irq:
	free_irq(k->irq, k);
err_irq_gpio:
	gpio_free(k->irq_gpio);
err_sig:
	gpio_free(k->sig_gpio);
	return ret;
}

static int dms_key_remove(struct platform_device *pdev)
{
	struct dms_key *k = platform_get_drvdata(pdev);

	dms_key_stop(k);
	misc_deregister(&dms_key_misc);
	free_irq(k->irq, k);
	gpio_free(k->irq_gpio);
	gpio_free(k->sig_gpio);

	device_destroy(k->cls, 0);
	class_destroy(k->cls);
	g_key = NULL;
	dev_info(&pdev->dev, "dms-key 已移除\n");
	return 0;
}

static const struct of_device_id dms_key_of_match[] = {
	{ .compatible = "atk,dms-key" },
	{ }
};
MODULE_DEVICE_TABLE(of, dms_key_of_match);

static struct platform_driver dms_key_driver = {
	.probe = dms_key_probe,
	.remove = dms_key_remove,
	.driver = {
		.name = DMS_KEY_NAME,
		.of_match_table = dms_key_of_match,
	},
};

static struct platform_device *self_pdev;

static int __init dms_key_init(void)
{
	int ret;

	ret = platform_driver_register(&dms_key_driver);
	if (ret)
		return ret;

	if (!of_find_compatible_node(NULL, NULL, "atk,dms-key")) {
		self_pdev = platform_device_register_simple(DMS_KEY_NAME, -1, NULL, 0);
		if (IS_ERR(self_pdev)) {
			ret = PTR_ERR(self_pdev);
			self_pdev = NULL;
			platform_driver_unregister(&dms_key_driver);
			return ret;
		}
		pr_info("dms-key: 没有设备树节点，已自注册 platform_device（sig=%d irq=%d）\n",
		        sig_gpio, irq_gpio);

		if (!self_pdev->dev.driver) {
			platform_device_unregister(self_pdev);
			self_pdev = NULL;
			platform_driver_unregister(&dms_key_driver);
			pr_err("dms-key: probe 失败（gpio 被占用？）\n");
			return -ENODEV;
		}
	}
	return 0;
}

static void __exit dms_key_exit(void)
{
	if (self_pdev)
		platform_device_unregister(self_pdev);
	platform_driver_unregister(&dms_key_driver);
}

module_init(dms_key_init);
module_exit(dms_key_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("dms driver lab");
MODULE_DESCRIPTION("DMS driver lab: GPIO loopback interrupt driver");
MODULE_VERSION("0.1");