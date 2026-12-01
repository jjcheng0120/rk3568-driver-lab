// M1：dmsbuf 字符设备驱动
//
// 设计目标（对应 docs/00-方案设计.md 的 M1）：
//   1. misc 设备自动创建 /dev/dmsbuf
//   2. 内核里一块环形缓冲（默认 256KB，可 module_param 调）
//   3. read 支持阻塞/非阻塞；write 支持"满了丢弃"和"覆盖最旧"两种模式
//   4. ioctl：取统计 / 重置 / 切换模式
//   5. sysfs：size / overflow / open_count 三个只读属性
//
// 关键点（面试会被问）：
//   - 共享数据（缓冲指针 + 统计）用 mutex 保护，读等待用 waitqueue
//   - 阻塞读的标准写法：先加锁判断，没数据就放锁 sleep，醒来重新加锁再判断
//   - copy_to_user 失败要返回 -EFAULT，不能用 memcpy 直接写用户地址

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/ioctl.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define DMSBUF_NAME       "dmsbuf"
#define DMSBUF_DEFAULT_KB 256
#define DMSBUF_MAX_KB     4096

/* ---- 用户态接口 ---- */
struct dmsbuf_stats {
	__u64 read_bytes;
	__u64 write_bytes;
	__u64 overflow; /* 因为满而被丢弃/覆盖的字节数 */
	__u32 size;
	__u32 count;  /* 当前可读字节数 */
	__u32 mode;   /* 0=满了丢弃  1=覆盖最旧 */
};

#define DMSBUF_IOC_MAGIC 'D'
#define DMSBUF_GET_STATS _IOR(DMSBUF_IOC_MAGIC, 1, struct dmsbuf_stats)
#define DMSBUF_RESET     _IO(DMSBUF_IOC_MAGIC, 2)
#define DMSBUF_SET_MODE  _IOW(DMSBUF_IOC_MAGIC, 3, int)

/* ---- 驱动私有数据 ---- */
struct dmsbuf_dev {
	struct miscdevice mdev;
	struct mutex lock;          /* 保护 buf/head/tail/count 和统计 */
	wait_queue_head_t wq;       /* 有数据可读时唤醒 read */
	char *buf;
	size_t size;
	size_t head;                /* 写位置 */
	size_t tail;                /* 读位置 */
	size_t count;               /* 可读字节数 */
	int overwrite;              /* 0 丢弃 / 1 覆盖 */
	u64 read_bytes;
	u64 write_bytes;
	u64 overflow;
	atomic_t open_count;
};

static struct dmsbuf_dev *g_dev;

static unsigned int size_kb = DMSBUF_DEFAULT_KB;
module_param(size_kb, uint, 0444);
MODULE_PARM_DESC(size_kb, "环形缓冲大小（KB），默认 256");

/* ========================= open / release ========================= */

static int dmsbuf_open(struct inode *inode, struct file *filp)
{
	struct dmsbuf_dev *d = container_of(filp->private_data, struct dmsbuf_dev, mdev);

	filp->private_data = d;
	atomic_inc(&d->open_count);
	pr_debug("dmsbuf: open, 当前打开数 %d\n", atomic_read(&d->open_count));
	return 0;
}

static int dmsbuf_release(struct inode *inode, struct file *filp)
{
	struct dmsbuf_dev *d = filp->private_data;

	atomic_dec(&d->open_count);
	/* 有读者在睡，唤醒它去发现"没人写了"——这里简单唤醒，让它重新判断 */
	wake_up_interruptible(&d->wq);
	pr_debug("dmsbuf: release, 剩余 %d\n", atomic_read(&d->open_count));
	return 0;
}

/* ============================= read ============================== */

static ssize_t dmsbuf_read(struct file *filp, char __user *ubuf, size_t len, loff_t *off)
{
	struct dmsbuf_dev *d = filp->private_data;
	size_t n, first;
	int ret;

	if (len == 0)
		return 0;

	for (;;) {
		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
		if (d->count > 0)
			break; /* 拿到了锁，且有数据 */

		mutex_unlock(&d->lock);

		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN; /* 非阻塞：立刻告诉调用者"没数据" */

		/* 阻塞：睡在等待队列上，直到 write 里 wake_up 或信号打断 */
		if (wait_event_interruptible(d->wq, READ_ONCE(d->count) > 0))
			return -ERESTARTSYS;
		/* 醒来后回到循环开头，重新加锁重新判断（防止假唤醒/竞争） */
	}

	n = min(len, d->count);
	first = min(n, d->size - d->tail);

	if (copy_to_user(ubuf, d->buf + d->tail, first)) {
		ret = -EFAULT;
		goto out;
	}
	if (n > first && copy_to_user(ubuf + first, d->buf, n - first)) {
		ret = -EFAULT;
		goto out;
	}

	d->tail = (d->tail + n) % d->size;
	d->count -= n;
	d->read_bytes += n;
	ret = (int)n;

out:
	mutex_unlock(&d->lock);
	return ret;
}

/* ============================= write ============================= */

static ssize_t dmsbuf_write(struct file *filp, const char __user *ubuf, size_t len, loff_t *off)
{
	struct dmsbuf_dev *d = filp->private_data;
	size_t space, drop, n;
	int ret;

	if (len == 0)
		return 0;
	if (len > d->size)
		len = d->size; /* 一次最多写满整个缓冲 */

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;

	space = d->size - d->count;
	if (len > space) {
		if (!d->overwrite) {
			ret = -ENOSPC; /* 模式 0：满了就报错，调用者自己重试 */
			goto out;
		}
		/* 模式 1：丢掉最旧的数据，给新数据腾地方 */
		drop = len - space;
		d->tail = (d->tail + drop) % d->size;
		d->count -= drop;
		d->overflow += drop;
	}

	n = min(len, d->size - d->head);
	if (copy_from_user(d->buf + d->head, ubuf, n)) {
		ret = -EFAULT;
		goto out;
	}
	if (len > n && copy_from_user(d->buf, ubuf + n, len - n)) {
		ret = -EFAULT;
		goto out;
	}

	d->head = (d->head + len) % d->size;
	d->count += len;
	d->write_bytes += len;
	ret = (int)len;

	wake_up_interruptible(&d->wq); /* 唤醒阻塞在 read 的进程 */

out:
	mutex_unlock(&d->lock);
	return ret;
}

/* ============================= ioctl ============================ */

static long dmsbuf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct dmsbuf_dev *d = filp->private_data;
	struct dmsbuf_stats st;
	int mode;

	switch (cmd) {
	case DMSBUF_GET_STATS:
		memset(&st, 0, sizeof(st));
		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
		st.read_bytes = d->read_bytes;
		st.write_bytes = d->write_bytes;
		st.overflow = d->overflow;
		st.size = (u32)d->size;
		st.count = (u32)d->count;
		st.mode = d->overwrite;
		mutex_unlock(&d->lock);

		if (copy_to_user((void __user *)arg, &st, sizeof(st)))
			return -EFAULT;
		return 0;

	case DMSBUF_RESET:
		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
		d->head = d->tail = d->count = 0;
		d->read_bytes = d->write_bytes = d->overflow = 0;
		mutex_unlock(&d->lock);
		return 0;

	case DMSBUF_SET_MODE:
		if (copy_from_user(&mode, (void __user *)arg, sizeof(mode)))
			return -EFAULT;
		if (mode != 0 && mode != 1)
			return -EINVAL;
		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
		d->overwrite = mode;
		mutex_unlock(&d->lock);
		return 0;

	default:
		return -ENOTTY;
	}
}

static const struct file_operations dmsbuf_fops = {
	.owner = THIS_MODULE,
	.open = dmsbuf_open,
	.release = dmsbuf_release,
	.read = dmsbuf_read,
	.write = dmsbuf_write,
	.unlocked_ioctl = dmsbuf_ioctl,
	.llseek = no_llseek,
};

/* ============================= sysfs ============================ */

static ssize_t size_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct dmsbuf_dev *d = g_dev;

	return scnprintf(buf, PAGE_SIZE, "%lu\n", (unsigned long)d->size);
}
static DEVICE_ATTR_RO(size);

static ssize_t overflow_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct dmsbuf_dev *d = g_dev;

	return scnprintf(buf, PAGE_SIZE, "%llu\n", (unsigned long long)d->overflow);
}
static DEVICE_ATTR_RO(overflow);

static ssize_t open_count_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct dmsbuf_dev *d = g_dev;

	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&d->open_count));
}
static DEVICE_ATTR_RO(open_count);

/* ========================== init / exit ========================= */

static int __init dmsbuf_init(void)
{
	struct dmsbuf_dev *d;
	int ret;

	if (size_kb == 0 || size_kb > DMSBUF_MAX_KB) {
		pr_err("dmsbuf: size_kb 必须在 1~%d 之间\n", DMSBUF_MAX_KB);
		return -EINVAL;
	}

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	d->size = (size_t)size_kb * 1024;
	d->buf = kzalloc(d->size, GFP_KERNEL);
	if (!d->buf) {
		kfree(d);
		return -ENOMEM;
	}

	mutex_init(&d->lock);
	init_waitqueue_head(&d->wq);
	atomic_set(&d->open_count, 0);

	d->mdev.minor = MISC_DYNAMIC_MINOR;
	d->mdev.name = DMSBUF_NAME;
	d->mdev.fops = &dmsbuf_fops;
	d->mdev.mode = 0666;

	ret = misc_register(&d->mdev);
	if (ret) {
		pr_err("dmsbuf: misc_register 失败 %d\n", ret);
		goto err_buf;
	}

	/* misc 注册成功后 this_device 才有效，sysfs 属性绑在它上面 */
	device_create_file(d->mdev.this_device, &dev_attr_size);
	device_create_file(d->mdev.this_device, &dev_attr_overflow);
	device_create_file(d->mdev.this_device, &dev_attr_open_count);

	g_dev = d;
	pr_info("dmsbuf: 已加载，缓冲 %zu KB，设备 /dev/%s\n", d->size / 1024, DMSBUF_NAME);
	return 0;

err_buf:
	kfree(d->buf);
	kfree(d);
	return ret;
}

static void __exit dmsbuf_exit(void)
{
	struct dmsbuf_dev *d = g_dev;

	if (!d)
		return;

	device_remove_file(d->mdev.this_device, &dev_attr_size);
	device_remove_file(d->mdev.this_device, &dev_attr_overflow);
	device_remove_file(d->mdev.this_device, &dev_attr_open_count);
	misc_deregister(&d->mdev);

	kfree(d->buf);
	kfree(d);
	g_dev = NULL;
	pr_info("dmsbuf: 已卸载\n");
}

module_init(dmsbuf_init);
module_exit(dmsbuf_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("dms driver lab");
MODULE_DESCRIPTION("DMS driver lab: ring-buffer char device");
MODULE_VERSION("0.1");