// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe.c - character device hoat dong nhu pipe, phat trien tu simplebuf
 * (Lab 5.3: hai thiet bi, moi thiet bi co cau truc rieng, tim bang
 * container_of trong open()).
 *
 * Moi thiet bi /dev/sbpipeN co:
 *   - ring buffer rieng, dung luong 'capacity' byte (tham so module);
 *   - mot mutex rieng bao ve toan bo trang thai;
 *   - hai hang doi cho: rq (tien trinh doc cho du lieu) va
 *     wq (tien trinh ghi cho cho trong).
 *
 * Bien dich voi -DSBPIPE_FAULT=N de tao cac ban loi co chu dich, dung de
 * chung minh bo test phat hien duoc loi that:
 *   1 - bo hoan toan lock
 *   2 - tien trinh ghi ngu trong khi van giu mutex
 *   3 - thay mutex bang spinlock, copy_*_user() chay khi giu spinlock
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/minmax.h>

#define DEVICE_NAME	"sbpipe"
#define DEV_FMT		"sbpipe%d"
#define NUM_DEVICES	2
#define SBPIPE_ATOMIC	64		/* write() <= 64 byte: khong bi tach */
#define CAPACITY_MAX	(1U << 20)

#ifndef SBPIPE_FAULT
#define SBPIPE_FAULT	0
#endif

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Dung luong ring buffer moi thiet bi, byte (64..1048576)");

struct sbpipe_dev {
	struct cdev cdev;
	dev_t devt;
	int index;

	/* Trang thai dung chung, bao ve boi 'lock' */
	char *buf;		/* vung nho 'size' byte */
	size_t size;		/* = capacity, khong doi sau init */
	size_t head;		/* vi tri byte cu nhat (doc tiep theo) */
	size_t count;		/* so byte dang luu */
	unsigned int writers;	/* so file dang mo voi FMODE_WRITE */
	unsigned int readers;	/* so file dang mo voi FMODE_READ */

#if SBPIPE_FAULT == 3
	spinlock_t slock;
#endif
	struct mutex lock;
	wait_queue_head_t rq;	/* cho du lieu (hoac het writer) */
	wait_queue_head_t wq;	/* cho cho trong */
};

static dev_t base_devt;
static struct class *sbpipe_class;
static struct sbpipe_dev sbpipe_devs[NUM_DEVICES];

/* ---------- lock: mot cho duy nhat de doi khi tao ban loi ---------- */

#if SBPIPE_FAULT == 1
static inline int sb_lock(struct sbpipe_dev *dev) { return 0; }
static inline void sb_unlock(struct sbpipe_dev *dev) { }
#elif SBPIPE_FAULT == 3
static inline int sb_lock(struct sbpipe_dev *dev)
{
	spin_lock(&dev->slock);
	return 0;
}

static inline void sb_unlock(struct sbpipe_dev *dev)
{
	spin_unlock(&dev->slock);
}
#else
static inline int sb_lock(struct sbpipe_dev *dev)
{
	return mutex_lock_interruptible(&dev->lock);
}

static inline void sb_unlock(struct sbpipe_dev *dev)
{
	mutex_unlock(&dev->lock);
}
#endif

/*
 * Dieu kien cho wait_event_*(). Doc khong giu lock nen chi la goi y:
 * sau khi thuc day, ham goi luon lay lai lock va kiem tra lai.
 */
static bool sbpipe_readable(struct sbpipe_dev *dev)
{
	return READ_ONCE(dev->count) > 0 || READ_ONCE(dev->writers) == 0;
}

static bool sbpipe_has_space(struct sbpipe_dev *dev, size_t need)
{
	return dev->size - READ_ONCE(dev->count) >= need;
}

/* ---------- file operations ---------- */

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = container_of(inode->i_cdev,
					      struct sbpipe_dev, cdev);

	filp->private_data = dev;

	/* dem writer/reader khong bi ngat boi tin hieu: dung mutex_lock thuong */
#if SBPIPE_FAULT == 3
	spin_lock(&dev->slock);
#elif SBPIPE_FAULT == 0 || SBPIPE_FAULT == 2
	mutex_lock(&dev->lock);
#endif
	if (filp->f_mode & FMODE_WRITE)
		dev->writers++;
	if (filp->f_mode & FMODE_READ)
		dev->readers++;
	sb_unlock(dev);

	pr_debug("sbpipe%d: open (r=%u w=%u)\n",
		 dev->index, dev->readers, dev->writers);

	/* thiet bi la luong tuan tu: khong co offset, lseek() -> -ESPIPE */
	return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = filp->private_data;
	bool last_writer = false;

#if SBPIPE_FAULT == 3
	spin_lock(&dev->slock);
#elif SBPIPE_FAULT == 0 || SBPIPE_FAULT == 2
	mutex_lock(&dev->lock);
#endif
	if (filp->f_mode & FMODE_WRITE) {
		dev->writers--;
		last_writer = (dev->writers == 0);
	}
	if (filp->f_mode & FMODE_READ)
		dev->readers--;
	sb_unlock(dev);

	/* writer cuoi cung dong: reader dang ngu phai thuc day de nhan EOF */
	if (last_writer)
		wake_up_interruptible(&dev->rq);

	pr_debug("sbpipe%d: release (r=%u w=%u)\n",
		 dev->index, dev->readers, dev->writers);
	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t n, first;
	ssize_t ret;

	if (len == 0)
		return 0;

	if (sb_lock(dev))
		return -ERESTARTSYS;

	while (dev->count == 0) {
		if (dev->writers == 0) {
			ret = 0;			/* het file */
			goto out_unlock;
		}
		if (filp->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out_unlock;
		}
		/* (R1) nha lock truoc khi ngu: writer can lock de them du lieu */
		sb_unlock(dev);
		if (wait_event_interruptible(dev->rq, sbpipe_readable(dev)))
			return -ERESTARTSYS;		/* (R2) bi tin hieu */
		/* (R3) lay lai lock, quay lai dau vong lap de kiem tra lai */
		if (sb_lock(dev))
			return -ERESTARTSYS;
	}

	n = min(len, dev->count);
	n = min(n, dev->size);		/* phong thu: khong vuot vung nho buf */
	first = min(n, dev->size - dev->head);

	/*
	 * Copy truoc, cap nhat chi so sau: neu copy_to_user() loi thi
	 * head/count giu nguyen, du lieu van con trong buffer.
	 */
	if (copy_to_user(ubuf, dev->buf + dev->head, first) ||
	    copy_to_user(ubuf + first, dev->buf, n - first)) {
		ret = -EFAULT;
		goto out_unlock;
	}

	dev->head = (dev->head + n) % dev->size;
	dev->count -= n;
	ret = n;

out_unlock:
	sb_unlock(dev);
	if (ret > 0)
		wake_up_interruptible(&dev->wq);	/* da co them cho trong */
	return ret;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t need, n, tail, first;
	ssize_t ret;

	if (len == 0)
		return 0;

	/* <= 64 byte: phai co du cho cho ca khoi; lon hon: chi can 1 byte */
	need = (len <= SBPIPE_ATOMIC) ? len : 1;

	if (sb_lock(dev))
		return -ERESTARTSYS;

	while (dev->size - dev->count < need) {
		if (filp->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out_unlock;
		}
#if SBPIPE_FAULT == 2
		/*
		 * LOI CO CHU DICH: ngu trong khi van giu mutex. Reader can
		 * chinh mutex nay de giai phong cho -> khong ai danh thuc duoc.
		 */
		if (wait_event_interruptible(dev->wq,
					     sbpipe_has_space(dev, need))) {
			ret = -ERESTARTSYS;
			goto out_unlock;
		}
#else
		/* (W1) nha lock truoc khi ngu */
		sb_unlock(dev);
		if (wait_event_interruptible(dev->wq,
					     sbpipe_has_space(dev, need)))
			return -ERESTARTSYS;		/* (W2) bi tin hieu */
		/* (W3) lay lai lock va kiem tra lai dieu kien */
		if (sb_lock(dev))
			return -ERESTARTSYS;
#endif
	}

	n = min(len, dev->size - dev->count);
	n = min(n, dev->size);		/* phong thu: khong vuot vung nho buf */
	tail = (dev->head + dev->count) % dev->size;
	first = min(n, dev->size - tail);

	/*
	 * Byte chep vao vung trong chua thuoc du lieu cho den khi count
	 * tang. Neu copy_from_user() loi, count giu nguyen nen noi dung
	 * buffer (nhin tu phia reader) khong doi.
	 */
	if (copy_from_user(dev->buf + tail, ubuf, first) ||
	    copy_from_user(dev->buf, ubuf + first, n - first)) {
		ret = -EFAULT;
		goto out_unlock;
	}

	dev->count += n;
	ret = n;

out_unlock:
	sb_unlock(dev);
	if (ret > 0)
		wake_up_interruptible(&dev->rq);	/* da co du lieu moi */
	return ret;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_dev *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->rq, wait);
	poll_wait(filp, &dev->wq, wait);

#if SBPIPE_FAULT == 3
	spin_lock(&dev->slock);
#elif SBPIPE_FAULT == 0 || SBPIPE_FAULT == 2
	mutex_lock(&dev->lock);
#endif
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	else if (dev->writers == 0)
		mask |= EPOLLHUP;		/* read() se tra ve 0 ngay */
	if (dev->count < dev->size)
		mask |= EPOLLOUT | EPOLLWRNORM;
	sb_unlock(dev);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner		= THIS_MODULE,
	.open		= sbpipe_open,
	.release	= sbpipe_release,
	.read		= sbpipe_read,
	.write		= sbpipe_write,
	.poll		= sbpipe_poll,
	/* khong co .llseek: stream_open() bo FMODE_LSEEK nen lseek() -> -ESPIPE */
};

/* ---------- khoi tao / go module ---------- */

static void sbpipe_free_dev(struct sbpipe_dev *dev)
{
	kfree(dev->buf);
	dev->buf = NULL;
	mutex_destroy(&dev->lock);
}

static int __init sbpipe_init(void)
{
	int ret, i;
	int added = 0, created = 0;

	if (capacity < SBPIPE_ATOMIC || capacity > CAPACITY_MAX) {
		pr_err("sbpipe: capacity=%u ngoai khoang [%u, %u]\n",
		       capacity, SBPIPE_ATOMIC, CAPACITY_MAX);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&base_devt, 0, NUM_DEVICES, DEVICE_NAME);
	if (ret < 0) {
		pr_err("sbpipe: alloc_chrdev_region failed: %d\n", ret);
		return ret;
	}

	sbpipe_class = class_create(DEVICE_NAME);
	if (IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		pr_err("sbpipe: class_create failed: %d\n", ret);
		goto err_unreg_region;
	}

	/* trang thai phai san sang truoc cdev_add(): tu luc do open() co the den */
	for (i = 0; i < NUM_DEVICES; i++) {
		struct sbpipe_dev *dev = &sbpipe_devs[i];

		dev->index = i;
		dev->devt = MKDEV(MAJOR(base_devt), MINOR(base_devt) + i);
		dev->size = capacity;
		dev->head = 0;
		dev->count = 0;
		dev->writers = 0;
		dev->readers = 0;
		mutex_init(&dev->lock);
#if SBPIPE_FAULT == 3
		spin_lock_init(&dev->slock);
#endif
		init_waitqueue_head(&dev->rq);
		init_waitqueue_head(&dev->wq);

		dev->buf = kzalloc(capacity, GFP_KERNEL);
		if (!dev->buf) {
			mutex_destroy(&dev->lock);
			ret = -ENOMEM;
			goto err_cleanup;
		}

		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;
		ret = cdev_add(&dev->cdev, dev->devt, 1);
		if (ret < 0) {
			pr_err("sbpipe: cdev_add minor %d failed: %d\n", i, ret);
			sbpipe_free_dev(dev);
			goto err_cleanup;
		}
		added++;
	}

	for (i = 0; i < NUM_DEVICES; i++) {
		struct device *d;

		d = device_create(sbpipe_class, NULL, sbpipe_devs[i].devt,
				  NULL, DEV_FMT, i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			pr_err("sbpipe: device_create minor %d failed: %d\n",
			       i, ret);
			goto err_cleanup;
		}
		created++;
	}

	pr_info("sbpipe: registered %d devices (major=%d, minors=%d..%d, capacity=%u, fault=%d)\n",
		NUM_DEVICES, MAJOR(base_devt), MINOR(base_devt),
		MINOR(base_devt) + NUM_DEVICES - 1, capacity, SBPIPE_FAULT);
	return 0;

err_cleanup:
	for (i = created - 1; i >= 0; i--)
		device_destroy(sbpipe_class, sbpipe_devs[i].devt);
	for (i = added - 1; i >= 0; i--) {
		cdev_del(&sbpipe_devs[i].cdev);
		sbpipe_free_dev(&sbpipe_devs[i]);
	}
	class_destroy(sbpipe_class);
err_unreg_region:
	unregister_chrdev_region(base_devt, NUM_DEVICES);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = NUM_DEVICES - 1; i >= 0; i--)
		device_destroy(sbpipe_class, sbpipe_devs[i].devt);
	class_destroy(sbpipe_class);

	for (i = NUM_DEVICES - 1; i >= 0; i--) {
		cdev_del(&sbpipe_devs[i].cdev);
		sbpipe_free_dev(&sbpipe_devs[i]);
	}

	unregister_chrdev_region(base_devt, NUM_DEVICES);
	pr_info("sbpipe: unregistered %d devices and cleaned up\n", NUM_DEVICES);
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Pham Trung Sy");
MODULE_DESCRIPTION("sbpipe: pipe-like character device developed from simplebuf");
