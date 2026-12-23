// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/version.h>

#define DRIVER_NAME        "sbpipe"
#define SBPIPE_NUM_DEVS    2
#define SBPIPE_ATOMIC_MAX  64

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity per device in bytes (default: 4096, min: 64)");

struct sbpipe_dev {
	char *buf;
	unsigned int capacity;
	unsigned int head;
	unsigned int tail;
	unsigned int count;

	unsigned int readers;
	unsigned int writers;

	struct mutex lock;
	wait_queue_head_t read_q;
	wait_queue_head_t write_q;
	struct cdev cdev;
};

static dev_t sbpipe_devno;
static struct class *sbpipe_class;
static struct sbpipe_dev sbpipe_devs[SBPIPE_NUM_DEVS];

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	filp->private_data = dev;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	if (filp->f_mode & FMODE_READ)
		dev->readers++;
	if (filp->f_mode & FMODE_WRITE)
		WRITE_ONCE(dev->writers, dev->writers + 1);

	mutex_unlock(&dev->lock);
	return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = filp->private_data;

	mutex_lock(&dev->lock);
	if (filp->f_mode & FMODE_READ)
		dev->readers--;
	if (filp->f_mode & FMODE_WRITE) {
		WRITE_ONCE(dev->writers, dev->writers - 1);
		if (dev->writers == 0)
			wake_up_interruptible(&dev->read_q);
	}
	mutex_unlock(&dev->lock);
	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t to_read, first, second;

	if (len == 0)
		return 0;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (dev->count == 0) {
		if (dev->writers == 0) {
			mutex_unlock(&dev->lock);
			return 0; /* EOF */
		}
		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}
		/* Nhả lock trước khi ngủ để phía ghi/release có thể đánh thức */
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->read_q,
				READ_ONCE(dev->count) > 0 ||
				READ_ONCE(dev->writers) == 0))
			return -ERESTARTSYS;

		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
		/* Vòng while sẽ kiểm tra lại điều kiện sau khi lấy lại lock */
	}

	to_read = min_t(size_t, len, dev->count);
	first = min_t(size_t, to_read, dev->capacity - dev->head);
	second = to_read - first;

	/* Không cập nhật head/count nếu copy_to_user() lỗi -> buffer giữ nguyên */
	if (copy_to_user(ubuf, dev->buf + dev->head, first)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	if (second > 0 && copy_to_user(ubuf + first, dev->buf, second)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->head = (dev->head + (unsigned int)to_read) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count - ((unsigned int)to_read));

	mutex_unlock(&dev->lock);
	wake_up_interruptible(&dev->write_q);
	return (ssize_t)to_read;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t need, free_space, to_write, first, second;
	char *kbuf;

	if (len == 0)
		return 0;

	/* Ghi <= 64 byte phải nguyên tử, không xen kẽ */
	need = (len <= SBPIPE_ATOMIC_MAX) ? len : 1;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (dev->capacity - dev->count < need) {
		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}
		/* Nhả lock trước khi ngủ để phía đọc có thể giải phóng chỗ */
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->write_q,
				(READ_ONCE(dev->capacity) - READ_ONCE(dev->count)) >= need))
			return -ERESTARTSYS;

		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
		/* Vòng while sẽ kiểm tra lại điều kiện sau khi lấy lại lock */
	}

	free_space = dev->capacity - dev->count;
	to_write = (len <= SBPIPE_ATOMIC_MAX) ? len : min_t(size_t, len, free_space);

	/* Copy qua buffer tạm để đảm bảo -EFAULT không làm biến đổi ring buffer */
	kbuf = kmalloc(to_write, GFP_KERNEL);
	if (!kbuf) {
		mutex_unlock(&dev->lock);
		return -ENOMEM;
	}

	if (copy_from_user(kbuf, ubuf, to_write)) {
		kfree(kbuf);
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	first = min_t(size_t, to_write, dev->capacity - dev->tail);
	second = to_write - first;

	memcpy(dev->buf + dev->tail, kbuf, first);
	if (second > 0)
		memcpy(dev->buf, kbuf + first, second);

	dev->tail = (dev->tail + (unsigned int)to_write) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count + ((unsigned int)to_write));

	kfree(kbuf);
	mutex_unlock(&dev->lock);
	wake_up_interruptible(&dev->read_q);
	return (ssize_t)to_write;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_dev *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->read_q, wait);
	poll_wait(filp, &dev->write_q, wait);

	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	if (dev->writers == 0)
		mask |= EPOLLHUP;
	mutex_unlock(&dev->lock);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
};

static int __init sbpipe_init(void)
{
	int ret, i;
	struct device *d;

	if (capacity < SBPIPE_ATOMIC_MAX) {
		pr_err(DRIVER_NAME ": capacity must be >= %d\n", SBPIPE_ATOMIC_MAX);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&sbpipe_devno, 0, SBPIPE_NUM_DEVS, DRIVER_NAME);
	if (ret < 0)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sbpipe_class = class_create(DRIVER_NAME);
#else
	sbpipe_class = class_create(THIS_MODULE, DRIVER_NAME);
#endif
	if (IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		goto err_unreg;
	}

	for (i = 0; i < SBPIPE_NUM_DEVS; i++) {
		struct sbpipe_dev *dev = &sbpipe_devs[i];

		memset(dev, 0, sizeof(*dev));
		dev->capacity = capacity;
		dev->buf = kmalloc(capacity, GFP_KERNEL);
		if (!dev->buf) {
			ret = -ENOMEM;
			goto err_devs;
		}

		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->read_q);
		init_waitqueue_head(&dev->write_q);

		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;
		ret = cdev_add(&dev->cdev, MKDEV(MAJOR(sbpipe_devno), i), 1);
		if (ret < 0) {
			kfree(dev->buf);
			dev->buf = NULL;
			goto err_devs;
		}

		d = device_create(sbpipe_class, NULL,
				  MKDEV(MAJOR(sbpipe_devno), i),
				  NULL, "sbpipe%d", i);
		if (IS_ERR(d)) {
			cdev_del(&dev->cdev);
			kfree(dev->buf);
			dev->buf = NULL;
			ret = PTR_ERR(d);
			goto err_devs;
		}
	}

	pr_info(DRIVER_NAME ": loaded (major=%d, devs=%d, capacity=%u)\n",
		MAJOR(sbpipe_devno), SBPIPE_NUM_DEVS, capacity);
	return 0;

err_devs:
	while (--i >= 0) {
		device_destroy(sbpipe_class, MKDEV(MAJOR(sbpipe_devno), i));
		cdev_del(&sbpipe_devs[i].cdev);
		kfree(sbpipe_devs[i].buf);
	}
	class_destroy(sbpipe_class);
err_unreg:
	unregister_chrdev_region(sbpipe_devno, SBPIPE_NUM_DEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = 0; i < SBPIPE_NUM_DEVS; i++) {
		device_destroy(sbpipe_class, MKDEV(MAJOR(sbpipe_devno), i));
		cdev_del(&sbpipe_devs[i].cdev);
		kfree(sbpipe_devs[i].buf);
	}
	class_destroy(sbpipe_class);
	unregister_chrdev_region(sbpipe_devno, SBPIPE_NUM_DEVS);
	pr_info(DRIVER_NAME ": unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Vu Huy Hoang");
MODULE_DESCRIPTION("Pipe-like multi-device character driver (sbpipe)");
