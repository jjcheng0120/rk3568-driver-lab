// M4：dms-fb 帧缓冲驱动（mmap + poll + 多缓冲）
//
// 这是整个项目的核心模块，对应简历上"零拷贝"那条。设计：
//
//   内核里分配 N 个等长缓冲（默认 4 × 1MB），组成一个池
//   每个槽状态机：FREE --(writer dequeue)--> WRITING --(writer queue)--> READY
//                 READY --(reader acquire)--> readers++  --(release)--> readers--
//                 写方复用槽时要求 state!=WRITING 且 readers==0
//
//   用户态两种用法：
//     writer: mmap 整个池 -> ioctl(DEQUEUE) 拿槽号 -> 直接往槽里写 -> ioctl(QUEUE)
//     reader: mmap 整个池 -> poll() 等新帧 -> ioctl(ACQUIRE) -> 直接读 -> ioctl(RELEASE)
//   全程没有 copy_to_user，这就是"零拷贝"。
//
//   为了对比，还实现了 read()：把最新帧 copy_to_user 到用户缓冲（传统做法，慢）。
//
// 面试会问的点：
//   - mmap 怎么把内核页映射给用户：remap_pfn_range + vmalloc_to_pfn（逐页）
//   - poll 必须配合 waitqueue：poll_wait + 条件满足时返回 EPOLLIN
//   - 多缓冲的意义：写方不用等读者读完，读者也不会看到半截数据

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/ioctl.h>
#include <linux/ktime.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#define DMSFB_NAME "dms_fb"

#define DMSFB_MAX_BUFS 8
#define DMSFB_DEF_BUFS 4
#define DMSFB_DEF_KB   1024 /* 每槽 1MB */
#define DMSFB_MAX_KB   4096

/* ---------------- 用户态接口 ---------------- */

struct dmsfb_info {
	__u32 buf_count;
	__u32 buf_size;
	__u32 ready_index; /* 当前最新可读槽，-1 表示没有 */
	__u32 pad;
	__u64 seq; /* 最新帧序号 */
};

struct dmsfb_frame {
	__u32 index;
	__u32 size;
	__u64 seq;
	__u64 t_ns;
};

struct dmsfb_stats {
	__u64 frames_in;  /* 写方提交的帧数 */
	__u64 frames_out; /* 读者取走的帧数 */
	__u64 drops;      /* 覆盖掉的未读帧数 */
	__u32 bufs;
	__u32 size;
};

#define DMSFB_IOC_MAGIC 'F'
#define DMSFB_GET_INFO  _IOR(DMSFB_IOC_MAGIC, 1, struct dmsfb_info)
#define DMSFB_GET_STATS _IOR(DMSFB_IOC_MAGIC, 2, struct dmsfb_stats)
#define DMSFB_DEQUEUE   _IOR(DMSFB_IOC_MAGIC, 3, __u32)
#define DMSFB_QUEUE     _IOW(DMSFB_IOC_MAGIC, 4, __u32)
#define DMSFB_ACQUIRE   _IOR(DMSFB_IOC_MAGIC, 5, struct dmsfb_frame)
#define DMSFB_RELEASE   _IOW(DMSFB_IOC_MAGIC, 6, __u32)

/* ---------------- 内核数据结构 ---------------- */

enum {
	SLOT_FREE = 0,
	SLOT_WRITING = 1,
	SLOT_READY = 2,
};

struct dmsfb_slot {
	u32 state;
	u32 readers;   /* 有几个读者正持有 */
	u64 seq;       /* 写方提交时的序号 */
	u64 t_ns;      /* 提交时间戳 */
};

struct dmsfb_dev {
	struct miscdevice mdev;
	struct mutex lock;      /* 保护所有槽状态和统计（ioctl 上下文，可以睡） */
	wait_queue_head_t wq_free;  /* 写方等空槽 */
	wait_queue_head_t wq_ready; /* 读方等新帧 */

	void *pool;             /* vmalloc_user 分配的整块 */
	size_t buf_size;
	u32 buf_count;

	struct dmsfb_slot slots[DMSFB_MAX_BUFS];

	u32 ready_index;        /* 最新可读槽，-1 无 */
	u64 seq;                /* 单调递增帧号 */

	u64 frames_in;
	u64 frames_out;
	u64 drops;

	atomic_t map_count;     /* 有多少个 mmap 还挂着 */
	struct class *cls;
	struct device *cdev;
};

struct dmsfb_file {
	struct dmsfb_dev *dev;
	u64 last_seq;  /* 读者上次取到的帧号 */
	u32 hold;      /* 当前持有的槽号，-1 空 */
};

static struct dmsfb_dev *g_fb;

static int bufs = DMSFB_DEF_BUFS;
module_param(bufs, int, 0444);
MODULE_PARM_DESC(bufs, "缓冲槽数量（1~8，默认 4）");

static int size_kb = DMSFB_DEF_KB;
module_param(size_kb, int, 0444);
MODULE_PARM_DESC(size_kb, "每个槽的大小（KB，默认 1024）");

/* ---------------- 工具函数 ---------------- */

static void dmsfb_reset_locked(struct dmsfb_dev *fb)
{
	u32 i;

	for (i = 0; i < fb->buf_count; i++) {
		fb->slots[i].state = SLOT_FREE;
		fb->slots[i].readers = 0;
		fb->slots[i].seq = 0;
		fb->slots[i].t_ns = 0;
	}
	fb->ready_index = (u32)-1;
	fb->seq = 0;
	fb->frames_in = fb->frames_out = fb->drops = 0;
}

/* 找一个能写的槽：不是 WRITING，且没有读者拿着 */
static int dmsfb_find_free_locked(struct dmsfb_dev *fb)
{
	u32 i;

	for (i = 0; i < fb->buf_count; i++) {
		if (fb->slots[i].state != SLOT_WRITING && fb->slots[i].readers == 0)
			return (int)i;
	}
	return -1;
}

/* ---------------- open / release ---------------- */

static int dmsfb_open(struct inode *inode, struct file *filp)
{
	struct dmsfb_dev *fb = container_of(filp->private_data, struct dmsfb_dev, mdev);
	struct dmsfb_file *ctx;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->dev = fb;
	ctx->last_seq = 0;
	ctx->hold = (u32)-1;
	filp->private_data = ctx;
	return 0;
}

static int dmsfb_release(struct inode *inode, struct file *filp)
{
	struct dmsfb_file *ctx = filp->private_data;
	struct dmsfb_dev *fb = ctx->dev;

	/* 如果还持有某个槽，替它释放，避免槽永久泄漏 */
	if (ctx->hold != (u32)-1) {
		mutex_lock(&fb->lock);
		if (fb->slots[ctx->hold].readers)
			fb->slots[ctx->hold].readers--;
		wake_up_interruptible(&fb->wq_free);
		mutex_unlock(&fb->lock);
	}
	kfree(ctx);
	return 0;
}

/* ---------------- read（传统拷贝路径，用于对比） ---------------- */

static ssize_t dmsfb_read(struct file *filp, char __user *ubuf, size_t len, loff_t *off)
{
	struct dmsfb_file *ctx = filp->private_data;
	struct dmsfb_dev *fb = ctx->dev;
	u32 idx;
	size_t n;
	int ret;

	if (len == 0)
		return 0;

	for (;;) {
		if (mutex_lock_interruptible(&fb->lock))
			return -ERESTARTSYS;
		if (fb->ready_index != (u32)-1 && fb->slots[fb->ready_index].seq > ctx->last_seq)
			break;
		mutex_unlock(&fb->lock);
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(fb->wq_ready,
		                             READ_ONCE(fb->ready_index) != (u32)-1))
			return -ERESTARTSYS;
	}

	idx = fb->ready_index;
	n = min(len, fb->buf_size);
	/* 这就是"传统做法"：一次 copy_to_user，1MB 数据要 CPU 搬一遍 */
	if (copy_to_user(ubuf, (char *)fb->pool + (size_t)idx * fb->buf_size, n)) {
		ret = -EFAULT;
		goto out;
	}
	ctx->last_seq = fb->slots[idx].seq;
	fb->frames_out++;
	ret = (int)n;

out:
	mutex_unlock(&fb->lock);
	return ret;
}

/* ---------------- mmap（零拷贝的关键） ---------------- */

static void dmsfb_vma_open(struct vm_area_struct *vma)
{
	struct dmsfb_dev *fb = vma->vm_private_data;

	atomic_inc(&fb->map_count);
}

static void dmsfb_vma_close(struct vm_area_struct *vma)
{
	struct dmsfb_dev *fb = vma->vm_private_data;

	atomic_dec(&fb->map_count);
}

static const struct vm_operations_struct dmsfb_vm_ops = {
	.open = dmsfb_vma_open,
	.close = dmsfb_vma_close,
};

static int dmsfb_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct dmsfb_file *ctx = filp->private_data;
	struct dmsfb_dev *fb = ctx->dev;
	unsigned long size = vma->vm_end - vma->vm_start;
	unsigned long pfn, i;

	if (size > (unsigned long)fb->buf_size * fb->buf_count)
		return -EINVAL;

	/* vmalloc 的页在物理上不连续，必须逐页映射 */
	for (i = 0; i < size; i += PAGE_SIZE) {
		pfn = vmalloc_to_pfn((char *)fb->pool + i);
		if (remap_pfn_range(vma, vma->vm_start + i, pfn, PAGE_SIZE,
		                    vma->vm_page_prot))
			return -EAGAIN;
	}

	/* 告诉内核这块映射不要被 expand/dump 打扰（标准做法） */
	vma->vm_flags |= VM_DONTEXPAND | VM_DONTDUMP;
	vma->vm_ops = &dmsfb_vm_ops;
	vma->vm_private_data = fb;
	atomic_inc(&fb->map_count);
	pr_debug("dms_fb: mmap %lu bytes，当前映射数 %d\n", size, atomic_read(&fb->map_count));
	return 0;
}

/* ---------------- poll ---------------- */

static __poll_t dmsfb_poll(struct file *filp, poll_table *wait)
{
	struct dmsfb_file *ctx = filp->private_data;
	struct dmsfb_dev *fb = ctx->dev;
	__poll_t mask = 0;

	poll_wait(filp, &fb->wq_ready, wait);

	if (READ_ONCE(fb->ready_index) != (u32)-1) {
		u32 idx = READ_ONCE(fb->ready_index);

		if (fb->slots[idx].seq > ctx->last_seq)
			mask |= EPOLLIN | EPOLLRDNORM;
	}
	return mask;
}

/* ---------------- ioctl ---------------- */

static long dmsfb_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct dmsfb_file *ctx = filp->private_data;
	struct dmsfb_dev *fb = ctx->dev;
	struct dmsfb_info info;
	struct dmsfb_stats st;
	struct dmsfb_frame fr;
	u32 idx;
	int ret = 0;

	switch (cmd) {
	case DMSFB_GET_INFO:
		memset(&info, 0, sizeof(info));
		info.buf_count = fb->buf_count;
		info.buf_size = (u32)fb->buf_size;
		info.ready_index = fb->ready_index;
		info.seq = fb->seq;
		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			return -EFAULT;
		return 0;

	case DMSFB_GET_STATS:
		memset(&st, 0, sizeof(st));
		st.frames_in = fb->frames_in;
		st.frames_out = fb->frames_out;
		st.drops = fb->drops;
		st.bufs = fb->buf_count;
		st.size = (u32)fb->buf_size;
		if (copy_to_user((void __user *)arg, &st, sizeof(st)))
			return -EFAULT;
		return 0;

	case DMSFB_DEQUEUE: /* 写方：拿一个可写的槽 */
		for (;;) {
			if (mutex_lock_interruptible(&fb->lock))
				return -ERESTARTSYS;
			ret = dmsfb_find_free_locked(fb);
			if (ret >= 0) {
				fb->slots[ret].state = SLOT_WRITING;
				mutex_unlock(&fb->lock);
				break;
			}
			mutex_unlock(&fb->lock);
			if (filp->f_flags & O_NONBLOCK)
				return -EAGAIN;
			if (wait_event_interruptible(fb->wq_free,
			                             dmsfb_find_free_locked(fb) >= 0))
				return -ERESTARTSYS;
		}
		idx = (u32)ret;
		if (copy_to_user((void __user *)arg, &idx, sizeof(idx))) {
			mutex_lock(&fb->lock);
			fb->slots[idx].state = SLOT_FREE;
			mutex_unlock(&fb->lock);
			return -EFAULT;
		}
		return 0;

	case DMSFB_QUEUE: /* 写方：提交 */
		if (copy_from_user(&idx, (void __user *)arg, sizeof(idx)))
			return -EFAULT;
		if (idx >= fb->buf_count)
			return -EINVAL;
		if (mutex_lock_interruptible(&fb->lock))
			return -ERESTARTSYS;
		if (fb->slots[idx].state != SLOT_WRITING) {
			mutex_unlock(&fb->lock);
			return -EINVAL;
		}
		/* 覆盖掉一个还没被读的帧，记一次 drop */
		if (fb->ready_index != (u32)-1 && fb->ready_index != idx &&
		    fb->slots[fb->ready_index].seq > 0)
			fb->drops++;
		fb->slots[idx].state = SLOT_READY;
		fb->slots[idx].seq = ++fb->seq;
		fb->slots[idx].t_ns = ktime_get_ns();
		fb->ready_index = idx;
		fb->frames_in++;
		mutex_unlock(&fb->lock);
		wake_up_interruptible_all(&fb->wq_ready);
		return 0;

	case DMSFB_ACQUIRE: /* 读方：取最新帧（比上次新） */
		for (;;) {
			if (mutex_lock_interruptible(&fb->lock))
				return -ERESTARTSYS;
			if (fb->ready_index != (u32)-1 &&
			    fb->slots[fb->ready_index].seq > ctx->last_seq)
				break;
			mutex_unlock(&fb->lock);
			if (filp->f_flags & O_NONBLOCK)
				return -EAGAIN;
			if (wait_event_interruptible(fb->wq_ready,
			                             READ_ONCE(fb->ready_index) != (u32)-1))
				return -ERESTARTSYS;
		}
		idx = fb->ready_index;
		/* 还持有旧的先还掉 */
		if (ctx->hold != (u32)-1 && ctx->hold < fb->buf_count) {
			if (fb->slots[ctx->hold].readers)
				fb->slots[ctx->hold].readers--;
		}
		fb->slots[idx].readers++;
		ctx->hold = idx;
		ctx->last_seq = fb->slots[idx].seq;
		fb->frames_out++;   /* 零拷贝路径也要统计"被取走的帧" */

		memset(&fr, 0, sizeof(fr));
		fr.index = idx;
		fr.size = (u32)fb->buf_size;
		fr.seq = fb->slots[idx].seq;
		fr.t_ns = fb->slots[idx].t_ns;
		mutex_unlock(&fb->lock);
		wake_up_interruptible(&fb->wq_free);

		if (copy_to_user((void __user *)arg, &fr, sizeof(fr)))
			return -EFAULT;
		return 0;

	case DMSFB_RELEASE: /* 读方：还槽 */
		if (copy_from_user(&idx, (void __user *)arg, sizeof(idx)))
			return -EFAULT;
		if (idx >= fb->buf_count)
			return -EINVAL;
		if (mutex_lock_interruptible(&fb->lock))
			return -ERESTARTSYS;
		if (fb->slots[idx].readers)
			fb->slots[idx].readers--;
		if (ctx->hold == idx)
			ctx->hold = (u32)-1;
		mutex_unlock(&fb->lock);
		wake_up_interruptible(&fb->wq_free);
		return 0;

	default:
		return -ENOTTY;
	}
}

static const struct file_operations dmsfb_fops = {
	.owner = THIS_MODULE,
	.open = dmsfb_open,
	.release = dmsfb_release,
	.read = dmsfb_read,
	.mmap = dmsfb_mmap,
	.poll = dmsfb_poll,
	.unlocked_ioctl = dmsfb_ioctl,
	.llseek = no_llseek,
};

/* ---------------- sysfs ---------------- */

static ssize_t frames_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct dmsfb_dev *fb = g_fb;

	return scnprintf(buf, PAGE_SIZE, "in=%llu out=%llu drop=%llu\n",
	                 (unsigned long long)fb->frames_in,
	                 (unsigned long long)fb->frames_out,
	                 (unsigned long long)fb->drops);
}
static DEVICE_ATTR_RO(frames);

static ssize_t bufs_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct dmsfb_dev *fb = g_fb;

	return scnprintf(buf, PAGE_SIZE, "count=%u size_kb=%lu maps=%d\n", fb->buf_count,
	                 (unsigned long)(fb->buf_size / 1024), atomic_read(&fb->map_count));
}
static DEVICE_ATTR_RO(bufs);

/* ---------------- init / exit ---------------- */

static int __init dmsfb_init(void)
{
	struct dmsfb_dev *fb;
	size_t total;
	int ret;

	if (bufs <= 0 || bufs > DMSFB_MAX_BUFS) {
		pr_err("dms_fb: bufs 必须在 1~%d\n", DMSFB_MAX_BUFS);
		return -EINVAL;
	}
	if (size_kb <= 0 || size_kb > DMSFB_MAX_KB) {
		pr_err("dms_fb: size_kb 必须在 1~%d\n", DMSFB_MAX_KB);
		return -EINVAL;
	}

	fb = kzalloc(sizeof(*fb), GFP_KERNEL);
	if (!fb)
		return -ENOMEM;

	fb->buf_count = (u32)bufs;
	fb->buf_size = (size_t)size_kb * 1024;
	total = fb->buf_size * fb->buf_count;

	/* vmalloc_user：分配出来的页可以直接 mmap 给用户态 */
	fb->pool = vmalloc_user(total);
	if (!fb->pool) {
		kfree(fb);
		return -ENOMEM;
	}

	mutex_init(&fb->lock);
	init_waitqueue_head(&fb->wq_free);
	init_waitqueue_head(&fb->wq_ready);
	atomic_set(&fb->map_count, 0);
	dmsfb_reset_locked(fb);

	fb->mdev.minor = MISC_DYNAMIC_MINOR;
	fb->mdev.name = DMSFB_NAME;
	fb->mdev.fops = &dmsfb_fops;
	fb->mdev.mode = 0666;

	ret = misc_register(&fb->mdev);
	if (ret)
		goto err_pool;

	fb->cls = class_create(THIS_MODULE, "dms-fb");
	if (IS_ERR(fb->cls)) {
		ret = PTR_ERR(fb->cls);
		goto err_misc;
	}
	fb->cdev = device_create(fb->cls, NULL, 0, NULL, "dms_fb0");
	if (IS_ERR(fb->cdev)) {
		ret = PTR_ERR(fb->cdev);
		goto err_class;
	}
	device_create_file(fb->cdev, &dev_attr_frames);
	device_create_file(fb->cdev, &dev_attr_bufs);

	g_fb = fb;
	pr_info("dms_fb: 已加载，%u 个槽 × %lu KB = %lu KB，设备 /dev/%s\n", fb->buf_count,
	        (unsigned long)(fb->buf_size / 1024), (unsigned long)(total / 1024), DMSFB_NAME);
	return 0;

err_class:
	class_destroy(fb->cls);
err_misc:
	misc_deregister(&fb->mdev);
err_pool:
	vfree(fb->pool);
	kfree(fb);
	return ret;
}

static void __exit dmsfb_exit(void)
{
	struct dmsfb_dev *fb = g_fb;

	if (!fb)
		return;

	if (atomic_read(&fb->map_count) > 0)
		pr_warn("dms_fb: 还有 %d 个映射没关闭，强制卸载\n", atomic_read(&fb->map_count));

	device_remove_file(fb->cdev, &dev_attr_frames);
	device_remove_file(fb->cdev, &dev_attr_bufs);
	device_destroy(fb->cls, 0);
	class_destroy(fb->cls);
	misc_deregister(&fb->mdev);
	vfree(fb->pool);
	kfree(fb);
	g_fb = NULL;
	pr_info("dms_fb: 已卸载\n");
}

module_init(dmsfb_init);
module_exit(dmsfb_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("dms driver lab");
MODULE_DESCRIPTION("DMS driver lab: mmap + poll multi-buffer frame device");
MODULE_VERSION("0.1");