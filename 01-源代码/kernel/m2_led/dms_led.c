// M2：dms-led 平台驱动（设备树匹配 + GPIO + 定时器闪烁）
//
// 目标（对应 docs/00-方案设计.md 的 M2）：
//   1. 用 platform_driver 注册，of_match_table 匹配 "atk,dms-led"
//   2. probe 里取 GPIO（设备树里的 led-gpios），注册字符/类设备
//   3. sysfs 暴露 brightness / blink_ms，用 timer_list 实现闪烁
//   4. remove 里正确停定时器、灭灯、释放资源；重复加载卸载不泄漏
//
// 关于本板的一个现实情况（面试可以讲）：
//   板载 LED 是 GPIO0_C0 = gpio 16，已经被内核的 leds-gpio 驱动占用（/sys/class/leds/work）。
//   本内核 CONFIG_OF_OVERLAY 没开，没法运行时加设备树节点，所以驱动做了双路径：
//     - 有设备树节点时：devm_gpiod_get(&pdev->dev, "led", ...)  ← 标准写法
//     - 没有设备树节点时：模块自己注册一个 platform_device，用模块参数 gpio=16 直接申请
//   这样既能演示设备树匹配的代码，又能立刻在本板验证。
//   测试前需要先解绑系统 LED 驱动：
//     echo leds > /sys/bus/platform/drivers/leds-gpio/unbind

#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/timer.h>
#include <linux/uaccess.h>

#define DMS_LED_NAME "dms-led"

struct dms_led {
	struct device *dev;
	struct platform_device *pdev;

	/* 两种取 GPIO 的方式，二选一 */
	struct gpio_desc *desc; /* 设备树路径 */
	int gpio;               /* 模块参数路径 */

	struct timer_list timer;
	unsigned int blink_ms; /* 0 = 不闪 */
	int level;             /* 当前电平，0/1 */

	struct class *cls;
	struct device *cdev;
};

static int gpio = 16; /* 板载 LED = GPIO0_C0 = gpio 16 */
module_param(gpio, int, 0444);
MODULE_PARM_DESC(gpio, "没有设备树时直接指定 GPIO 号（默认 16 = 板载 LED）");
/* ---- 便捷函数：屏蔽两条路径的差异 ---- */
static void dms_led_set(struct dms_led *l, int v)
{
	l->level = v;
	if (l->desc)
		gpiod_set_value(l->desc, v);
	else
		gpio_set_value(l->gpio, v);
}

static void dms_led_timer(struct timer_list *t)
{
	struct dms_led *l = from_timer(l, t, timer);

	if (!l->blink_ms)
		return;

	dms_led_set(l, !l->level);
	mod_timer(&l->timer, jiffies + msecs_to_jiffies(l->blink_ms));
}

static void dms_led_stop_blink(struct dms_led *l)
{
	del_timer_sync(&l->timer);
}

static void dms_led_start_blink(struct dms_led *l, unsigned int ms)
{
	l->blink_ms = ms;
	mod_timer(&l->timer, jiffies + msecs_to_jiffies(ms));
}

/* ============================ sysfs ============================= */

static ssize_t brightness_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct dms_led *l = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n", l->level);
}

static ssize_t brightness_store(struct device *dev, struct device_attribute *attr,
                                const char *buf, size_t len)
{
	struct dms_led *l = dev_get_drvdata(dev);
	unsigned int v;
	int ret;

	ret = kstrtouint(buf, 0, &v);
	if (ret)
		return ret;
	if (v > 1)
		return -EINVAL;

	/* 手动设亮度等于"停闪烁 + 定死电平" */
	dms_led_stop_blink(l);
	l->blink_ms = 0;
	dms_led_set(l, v);
	return len;
}
static DEVICE_ATTR_RW(brightness);

static ssize_t blink_ms_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct dms_led *l = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", l->blink_ms);
}

static ssize_t blink_ms_store(struct device *dev, struct device_attribute *attr,
                              const char *buf, size_t len)
{
	struct dms_led *l = dev_get_drvdata(dev);
	unsigned int ms;
	int ret;

	ret = kstrtouint(buf, 0, &ms);
	if (ret)
		return ret;

	dms_led_stop_blink(l);
	if (ms == 0) {
		l->blink_ms = 0;
		dms_led_set(l, 0); /* 停闪就灭灯，语义明确 */
	} else {
		if (ms < 20)
			ms = 20; /* 太快没意义，也防止定时器风暴 */
		dms_led_start_blink(l, ms);
	}
	return len;
}
static DEVICE_ATTR_RW(blink_ms);

static ssize_t gpio_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct dms_led *l = dev_get_drvdata(dev);

	if (l->desc)
		return scnprintf(buf, PAGE_SIZE, "desc:%d\n", desc_to_gpio(l->desc));
	return scnprintf(buf, PAGE_SIZE, "%d\n", l->gpio);
}
static DEVICE_ATTR_RO(gpio);

static struct attribute *dms_led_attrs[] = {
	&dev_attr_brightness.attr,
	&dev_attr_blink_ms.attr,
	&dev_attr_gpio.attr,
	NULL,
};
ATTRIBUTE_GROUPS(dms_led);

/* =========================== probe ============================== */

static int dms_led_probe(struct platform_device *pdev)
{
	struct dms_led *l;
	struct device_node *np = pdev->dev.of_node;
	u32 default_ms = 0;
	int ret;

	l = devm_kzalloc(&pdev->dev, sizeof(*l), GFP_KERNEL);
	if (!l)
		return -ENOMEM;

	l->dev = &pdev->dev;
	l->pdev = pdev;
	l->gpio = -1;
	platform_set_drvdata(pdev, l);

	if (np) {
		/* ---- 设备树路径（标准写法） ---- */
		l->desc = devm_gpiod_get(&pdev->dev, "led", GPIOD_OUT_LOW);
		if (IS_ERR(l->desc)) {
			ret = PTR_ERR(l->desc);
			dev_err(&pdev->dev, "拿不到 led-gpios: %d\n", ret);
			return ret;
		}
		of_property_read_u32(np, "default-blink-ms", &default_ms);
		dev_info(&pdev->dev, "设备树模式：gpio=%d\n", desc_to_gpio(l->desc));
	} else {
		/* ---- 模块参数路径（本板：没有 overlay，只能这样） ---- */
		l->gpio = gpio; /* 模块参数 gpio=16 */
		if (l->gpio < 0) {
			dev_err(&pdev->dev, "没有设备树节点，也没给 gpio 参数\n");
			return -ENODEV;
		}
		ret = gpio_request_one(l->gpio, GPIOF_OUT_INIT_LOW, DMS_LED_NAME);
		if (ret) {
			dev_err(&pdev->dev,
			        "申请 gpio %d 失败: %d（可能被 leds-gpio 占着，先 unbind）\n",
			        l->gpio, ret);
			return ret;
		}
		dev_info(&pdev->dev, "模块参数模式：gpio=%d\n", l->gpio);
	}

	timer_setup(&l->timer, dms_led_timer, 0);

	/* 建 /sys/class/dms-led/dms-led0 */
	l->cls = class_create(THIS_MODULE, DMS_LED_NAME);
	if (IS_ERR(l->cls)) {
		ret = PTR_ERR(l->cls);
		goto err_gpio;
	}
	l->cdev = device_create_with_groups(l->cls, &pdev->dev, 0, l, dms_led_groups,
	                                    DMS_LED_NAME "0");
	if (IS_ERR(l->cdev)) {
		ret = PTR_ERR(l->cdev);
		goto err_class;
	}

	if (default_ms)
		dms_led_start_blink(l, default_ms);

	dev_info(&pdev->dev, "dms-led 就绪：/sys/class/%s/%s0\n", DMS_LED_NAME, DMS_LED_NAME);
	return 0;

err_class:
	class_destroy(l->cls);
err_gpio:
	if (!l->desc && l->gpio >= 0)
		gpio_free(l->gpio);
	return ret;
}

static int dms_led_remove(struct platform_device *pdev)
{
	struct dms_led *l = platform_get_drvdata(pdev);

	dms_led_stop_blink(l);
	dms_led_set(l, 0); /* 卸载时灭灯 */

	device_destroy(l->cls, 0);
	class_destroy(l->cls);
	if (!l->desc && l->gpio >= 0)
		gpio_free(l->gpio);

	dev_info(&pdev->dev, "dms-led 已移除\n");
	return 0;
}

static const struct of_device_id dms_led_of_match[] = {
	{ .compatible = "atk,dms-led" },
	{ }
};
MODULE_DEVICE_TABLE(of, dms_led_of_match);

static struct platform_driver dms_led_driver = {
	.probe = dms_led_probe,
	.remove = dms_led_remove,
	.driver = {
		.name = DMS_LED_NAME,
		.of_match_table = dms_led_of_match,
	},
};

/* ======================= 模块参数与加载 ========================= */


static struct platform_device *self_pdev;

static int __init dms_led_init(void)
{
	int ret;

	ret = platform_driver_register(&dms_led_driver);
	if (ret)
		return ret;

	/* 内核里没有匹配的设备树节点，就自己造一个平台设备，好让 probe 被调用 */
	if (!of_find_compatible_node(NULL, NULL, "atk,dms-led")) {
		self_pdev = platform_device_register_simple(DMS_LED_NAME, -1, NULL, 0);
		if (IS_ERR(self_pdev)) {
			ret = PTR_ERR(self_pdev);
			platform_driver_unregister(&dms_led_driver);
			return ret;
		}
		pr_info("dms-led: 没找到设备树节点，已自注册 platform_device（gpio=%d）\n", gpio);

		/* 关键：probe 失败时模块不该"假装加载成功"，否则用户以为装上了其实没工作 */
		if (!self_pdev->dev.driver) {
			platform_device_unregister(self_pdev);
			self_pdev = NULL;
			platform_driver_unregister(&dms_led_driver);
			pr_err("dms-led: probe 失败（gpio %d 可能被 leds-gpio 占着，"
			       "先 echo leds > /sys/bus/platform/drivers/leds-gpio/unbind）\n",
			       gpio);
			return -ENODEV;
		}
	}

	return 0;
}

static void __exit dms_led_exit(void)
{
	if (self_pdev)
		platform_device_unregister(self_pdev);
	platform_driver_unregister(&dms_led_driver);
}

module_init(dms_led_init);
module_exit(dms_led_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("dms driver lab");
MODULE_DESCRIPTION("DMS driver lab: platform driver with GPIO + timer");
MODULE_VERSION("0.1");