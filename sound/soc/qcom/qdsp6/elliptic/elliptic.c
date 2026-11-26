// SPDX-License-Identifier: GPL-2.0-only
/*
 * Elliptic Labs ultrasound proximity driver - core character device.
 *
 * Copyright Elliptic Labs
 * Copyright (C) 2021 XiaoMi, Inc.
 *
 * Vendored from techpack/audio/dsp/elliptic/elliptic.c and ported to
 * mainline 7.3: class_create()/wakeup source signatures, dropped the
 * legacy get_fs()/sys_* calibration loader and made the user pointers
 * of write()/IOCTL_ELLIPTIC_DATA_IO_MIRROR go through copy_from_user()
 * (arm64 PAN makes the vendor direct dereference fault).
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/semaphore.h>
#include <linux/uaccess.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/init.h>
#include <linux/platform_device.h>
#include <linux/types.h>
#include <linux/kdev_t.h>
#include <linux/device.h>
#include <linux/pm_wakeup.h>
#include <linux/kfifo.h>
#include <linux/poll.h>
#include <linux/kobject.h>

#include "elliptic.h"

static struct elliptic_device *elliptic_devices;

/* Global variable for the device class */
struct class *elliptic_class;

typedef uint32_t el_fifo_size_t;

/* Major number provided by the kernel */
static dev_t elliptic_major;

static struct wakeup_source *wake_source;

static bool mixer_controls_registered;

/* ALSA card the mixer controls are attached to. */
int elliptic_card_index;
module_param_named(card_index, elliptic_card_index, int, 0444);
MODULE_PARM_DESC(card_index, "ALSA card index that receives the Ultrasound controls (default 0)");

struct class *elliptic_get_class(void)
{
	return elliptic_class;
}

void elliptic_data_cancel(struct elliptic_data *elliptic_data)
{
	atomic_set(&elliptic_data->abort_io, 1);
	wake_up_interruptible(&elliptic_data->fifo_isr_not_empty);
}

void elliptic_data_reset_debug_counters(struct elliptic_data *elliptic_data)
{
	elliptic_data->isr_fifo_discard = 0;
}

void elliptic_data_print_debug_counters(struct elliptic_data *elliptic_data)
{
	if (elliptic_data->isr_fifo_discard > 0)
		EL_PRINT_E("isr fifo discarded %u frames",
			   elliptic_data->isr_fifo_discard);

	if (elliptic_data->userspace_read_total !=
	    elliptic_data->isr_write_total)
		EL_PRINT_I("user space reads / isr writes : %u / %u",
			   elliptic_data->userspace_read_total,
			   elliptic_data->isr_write_total);

	EL_PRINT_I("total isr fifo discarded frame count : %u",
		   elliptic_data->isr_fifo_discard_total);
}

void elliptic_data_update_debug_counters(struct elliptic_data *elliptic_data)
{
	elliptic_data->isr_fifo_discard_total +=
		elliptic_data->isr_fifo_discard;
}

/* spin lock for isr must be held prior to calling */
static void elliptic_data_flush_isr_fifo(struct elliptic_data *elliptic_data)
{
	kfifo_reset(&elliptic_data->fifo_isr);
}

/* spin lock for isr must be held prior to calling */
static void elliptic_data_isr_fifo_pop(struct elliptic_data *elliptic_data,
				       size_t size)
{
	static uint8_t temp_buffer[ELLIPTIC_MSG_BUF_SIZE];
	unsigned int fifo_result;

	if (size > ELLIPTIC_MSG_BUF_SIZE)
		EL_PRINT_E("pop size %zu too large", size);

	fifo_result = kfifo_out(&elliptic_data->fifo_isr, temp_buffer, size);

	if (size != fifo_result)
		EL_PRINT_E("failed to pop element");
}

/* inode refers to the actual file on disk */
static int device_open(struct inode *inode, struct file *filp)
{
	unsigned int major;
	unsigned int minor;
	struct elliptic_device *dev;
	struct elliptic_data *elliptic_data;

	major = imajor(inode);
	minor = iminor(inode);

	if (major != elliptic_major || minor >= ELLIPTIC_NUM_DEVICES) {
		EL_PRINT_W("no device found with minor=%d and major=%d",
			   minor, major);
		return -ENODEV;
	}

	dev = &elliptic_devices[minor];
	filp->private_data = dev;

	if (inode->i_cdev != &dev->cdev) {
		EL_PRINT_W("dev pointer mismatch");
		return -ENODEV;
	}

	if (down_interruptible(&dev->sem) != 0) {
		EL_PRINT_E("the device has been opened, unable to open lock");
		return -EINVAL;
	}

	elliptic_data = &dev->el_data;
	spin_lock(&elliptic_data->fifo_isr_spinlock);
	elliptic_data_flush_isr_fifo(elliptic_data);
	spin_unlock(&elliptic_data->fifo_isr_spinlock);

	atomic_set(&elliptic_data->abort_io, 0);
	elliptic_data_reset_debug_counters(elliptic_data);

	/* The sound card may appear after us (module load from userspace). */
	if (!mixer_controls_registered && !elliptic_register_mixer_controls())
		mixer_controls_registered = true;

	EL_PRINT_I("Opened device elliptic%u", minor);
	dev->opened = 1;
	return 0;
}

int elliptic_data_initialize(struct elliptic_data *elliptic_data,
			     size_t queue_size, unsigned int wakeup_timeout,
			     int id)
{
	int is_power_of_two;

	is_power_of_two = (queue_size != 0) && !(queue_size & (queue_size - 1));

	if (is_power_of_two != 1) {
		EL_PRINT_E("non power of 2 fifo size");
		return -EINVAL;
	}

	if (kfifo_alloc(&elliptic_data->fifo_isr, queue_size, GFP_KERNEL)) {
		EL_PRINT_E("failed to allocate fifo isr");
		return -EINVAL;
	}

	atomic_set(&elliptic_data->abort_io, 0);
	spin_lock_init(&elliptic_data->fifo_isr_spinlock);

	elliptic_data->wakeup_timeout = wakeup_timeout;

	mutex_init(&elliptic_data->user_buffer_lock);
	init_waitqueue_head(&elliptic_data->fifo_isr_not_empty);

	return 0;
}

int elliptic_data_cleanup(struct elliptic_data *elliptic_data)
{
	kfifo_free(&elliptic_data->fifo_isr);
	return 0;
}

size_t elliptic_data_pop(struct elliptic_data *elliptic_data,
			 char __user *user_buffer, size_t buffer_size)
{
	int result;
	unsigned long num_copied;
	unsigned int fifo_result;
	unsigned long flags;

	if (buffer_size < ELLIPTIC_MSG_BUF_SIZE) {
		EL_PRINT_E("buffer_size : %lu smaller than %lu",
			   buffer_size, (size_t)ELLIPTIC_MSG_BUF_SIZE);
		return 0;
	}

	result = wait_event_interruptible(elliptic_data->fifo_isr_not_empty,
		(kfifo_is_empty(&elliptic_data->fifo_isr) == 0) ||
		(atomic_read(&elliptic_data->abort_io) == 1));

	if (atomic_read(&elliptic_data->abort_io) == 1) {
		atomic_set(&elliptic_data->abort_io, 0);
		EL_PRINT_D("pop cancelled");
		return 0;
	}

	if (result == 0) {
		spin_lock_irqsave(&elliptic_data->fifo_isr_spinlock, flags);

		fifo_result = kfifo_out(&elliptic_data->fifo_isr,
					elliptic_data->isr_swap_buffer,
					ELLIPTIC_MSG_BUF_SIZE);

		spin_unlock_irqrestore(&elliptic_data->fifo_isr_spinlock,
				       flags);

		if (fifo_result == 0) {
			EL_PRINT_E("failed to copy: fifo isr -> swap buffer %u",
				   fifo_result);
			return 0;
		}

		mutex_lock(&elliptic_data->user_buffer_lock);

		num_copied = copy_to_user(user_buffer,
					  elliptic_data->isr_swap_buffer,
					  ELLIPTIC_MSG_BUF_SIZE);

		mutex_unlock(&elliptic_data->user_buffer_lock);

		if (num_copied != 0) {
			EL_PRINT_E("failed copy to user");
			return 0;
		}
		++elliptic_data->userspace_read_total;
	} else {
		if (-ERESTARTSYS == result)
			EL_PRINT_I("wait interrupted");
		else
			EL_PRINT_E("wait error = %d", result);

		return 0;
	}

	return (size_t)ELLIPTIC_MSG_BUF_SIZE;
}

/* push data to specific device or all devices */
int elliptic_data_push(int deviceid, const char *buffer, size_t buffer_size,
		       elliptic_data_push_t data_source)
{
	size_t available_space;
	size_t space_required;
	size_t zeros_to_pad;
	int err;
	int i;
	int i_max;
	unsigned long flags;
	struct elliptic_device *device;
	struct elliptic_data *elliptic_data;
	unsigned int fifo_result;
	static uint8_t zero_pad_buffer[ELLIPTIC_MSG_BUF_SIZE];

	err = 0;
	fifo_result = 0;

	if (buffer_size > ELLIPTIC_MSG_BUF_SIZE)
		return -EINVAL;

	zeros_to_pad = ELLIPTIC_MSG_BUF_SIZE - buffer_size;

	i = 0;
	i_max = ELLIPTIC_NUM_DEVICES;

	if (deviceid != ELLIPTIC_ALL_DEVICES) {
		/* Copy to specific device */
		i = deviceid;
		i_max = i + 1;
	}

	for (; i < i_max; ++i) {
		device = &elliptic_devices[i];
		elliptic_data = &device->el_data;

		if (!device->opened)
			continue;

		space_required = ELLIPTIC_MSG_BUF_SIZE;

		spin_lock_irqsave(&elliptic_data->fifo_isr_spinlock, flags);
		available_space = kfifo_avail(&elliptic_data->fifo_isr);

		if (available_space < space_required) {
			++elliptic_data->isr_fifo_discard;
			elliptic_data_isr_fifo_pop(elliptic_data,
						   ELLIPTIC_MSG_BUF_SIZE);
		}

		/*
		 * buffer always points to kernel memory: user space callers
		 * (elliptic_us_io write) copy their data first, the ADSP
		 * callback delivers kernel addresses.  Copying from user
		 * inside this spinlock would not be allowed on arm64.
		 */
		fifo_result = kfifo_in(&elliptic_data->fifo_isr, buffer,
				       buffer_size);

		if (fifo_result == 0) {
			spin_unlock_irqrestore(
				&elliptic_data->fifo_isr_spinlock, flags);
			continue;
		}

		if (zeros_to_pad > 0) {
			fifo_result = kfifo_in(&elliptic_data->fifo_isr,
					       zero_pad_buffer, zeros_to_pad);

			if (fifo_result == 0) {
				elliptic_data_isr_fifo_pop(elliptic_data,
							   buffer_size);

				spin_unlock_irqrestore(
					&elliptic_data->fifo_isr_spinlock,
					flags);

				++elliptic_data->isr_fifo_discard;
				continue;
			}
		}

		++elliptic_data->isr_write_total;
		spin_unlock_irqrestore(&elliptic_data->fifo_isr_spinlock,
				       flags);
		wake_up_interruptible(&elliptic_data->fifo_isr_not_empty);
		pm_wakeup_ws_event(wake_source, elliptic_data->wakeup_timeout,
				   false);
	}

	return err;
}

int elliptic_open_port(int portid)
{
	return elliptic_io_open_port(portid);
}

int elliptic_close_port(int portid)
{
	return elliptic_io_close_port(portid);
}

int32_t elliptic_data_write(uint32_t message_id, const char *data,
			    size_t data_size)
{
	int32_t err_dsp;

	err_dsp = elliptic_data_io_write(message_id, data, data_size);
	if (err_dsp)
		EL_PRINT_E("Failed write to DSP");
	return err_dsp;
}

/**
 * device_read - read one 512 byte Elliptic message.
 *
 * @return Number of bytes read.
 */
static ssize_t device_read(struct file *fp, char __user *buff,
			   size_t length, loff_t *ppos)
{
	struct elliptic_device *elliptic_device;
	struct elliptic_data *elliptic_data;

	elliptic_device = (struct elliptic_device *)fp->private_data;
	elliptic_data = (struct elliptic_data *)&elliptic_device->el_data;

	return elliptic_data_pop(elliptic_data, buff, length);
}

/**
 * device_write - forward an Elliptic parameter block to the ADSP engine.
 *
 * @return number of bytes actually written
 */
static ssize_t device_write(struct file *fp, const char __user *buff,
			    size_t length, loff_t *ppos)
{
	ssize_t ret_val;
	u8 *kbuf;
	int32_t err;

	ret_val = 0;
	if (buff == NULL || length == 0)
		return 0;

	if (length > ELLIPTIC_SET_PARAMS_SIZE * sizeof(u32))
		return -EINVAL;

	kbuf = kzalloc(length, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	if (copy_from_user(kbuf, buff, length)) {
		kfree(kbuf);
		return -EFAULT;
	}

	err = elliptic_data_io_write(ELLIPTIC_ULTRASOUND_SET_PARAMS, kbuf,
				     length);
	kfree(kbuf);

	/* vendor semantics: any DSP error is reported as a short write */
	ret_val = err >= 0 ? (ssize_t)length : 0;

	return ret_val;
}

static long device_ioctl(struct file *fp, unsigned int number,
			 unsigned long param)
{
	struct elliptic_device *device;
	struct elliptic_data *elliptic_data;
	unsigned int mirror_hdr[2];
	unsigned int mirror_tag, mirror_payload_size;
	u8 *payload;
	int err;

	device = (struct elliptic_device *)fp->private_data;
	elliptic_data = &device->el_data;

	switch (number) {
	case IOCTL_ELLIPTIC_DATA_IO_CANCEL:
		EL_PRINT_D("IOCTL_ELLIPTIC_CANCEL_READ %ld", param);
		elliptic_data_cancel(elliptic_data);
		break;

	case IOCTL_ELLIPTIC_DATA_IO_MIRROR:
		if (copy_from_user(mirror_hdr, (void __user *)param,
				   sizeof(mirror_hdr)))
			return -EFAULT;
		mirror_tag = mirror_hdr[0];
		mirror_payload_size = mirror_hdr[1];

		if (mirror_tag != MIRROR_TAG || mirror_payload_size == 0 ||
		    mirror_payload_size > ELLIPTIC_SET_PARAMS_SIZE * sizeof(u32)) {
			EL_PRINT_E("TAG or Length is not valid");
			break;
		}

		payload = kzalloc(mirror_payload_size, GFP_KERNEL);
		if (!payload)
			return -ENOMEM;

		if (copy_from_user(payload, (void __user *)(param + 8),
				   mirror_payload_size)) {
			kfree(payload);
			return -EFAULT;
		}

		err = elliptic_data_io_write(ELLIPTIC_ULTRASOUND_SET_PARAMS,
					     payload, mirror_payload_size);
		kfree(payload);

		if (err) {
			EL_PRINT_E("elliptic_data_io_write failed");
			return err;
		}
		break;

	default:
		EL_PRINT_W("UNKNOWN IOCTL number=%d", number);
		break;
	}

	return 0;
}

static unsigned int device_poll(struct file *file,
				struct poll_table_struct *poll_table)
{
	unsigned int mask;
	struct elliptic_device *device;
	struct elliptic_data *elliptic_data;

	mask = 0;
	device = (struct elliptic_device *)file->private_data;
	elliptic_data = &device->el_data;

	poll_wait(file, &elliptic_data->fifo_isr_not_empty, poll_table);

	if (!kfifo_is_empty(&elliptic_data->fifo_isr))
		mask = POLLIN | POLLRDNORM;

	return mask;
}

static int device_close(struct inode *inode, struct file *filp)
{
	struct elliptic_device *device;
	struct elliptic_data *elliptic_data;
	unsigned int minor;

	device = filp->private_data;
	if (device == NULL) {
		EL_PRINT_E("device not found");
		return -ENODEV;
	}

	elliptic_data = &device->el_data;
	minor = iminor(inode);

	device->opened = 0;
	elliptic_data_update_debug_counters(elliptic_data);
	elliptic_data_print_debug_counters(elliptic_data);
	elliptic_data_cancel(elliptic_data);
	up(&device->sem);

	EL_PRINT_I("Closed device elliptic%u", minor);
	return 0;
}

/* defines the file operations provided by the driver */
static const struct file_operations elliptic_fops = {
	.owner = THIS_MODULE,		/* prevents unloading while open */
	.open = device_open,
	.write = device_write,
	.read = device_read,
	.poll = device_poll,
	.unlocked_ioctl = device_ioctl,
	.release = device_close,
};

static int elliptic_device_initialize(struct elliptic_device *elliptic_device,
				      int minor, struct class *class)
{
	dev_t device_number;
	struct device *device;
	int err;

	if (elliptic_device == NULL || class == NULL)
		return -EINVAL;

	device_number = MKDEV(elliptic_major, minor);
	sema_init(&elliptic_device->sem, 1);
	cdev_init(&elliptic_device->cdev, &elliptic_fops);
	elliptic_device->cdev.owner = THIS_MODULE;

	err = cdev_add(&elliptic_device->cdev, device_number, 1);
	if (err) {
		EL_PRINT_E("error %d while trying to add %s%d",
			   err, ELLIPTIC_DEVICENAME, minor);
		return err;
	}

	device = device_create(class, NULL, device_number, NULL,
			       ELLIPTIC_DEVICENAME "%d", minor);
	if (IS_ERR(device)) {
		err = PTR_ERR(device);
		EL_PRINT_E("error %d while trying to create %s%d",
			   err, ELLIPTIC_DEVICENAME, minor);
		cdev_del(&elliptic_device->cdev);
		return err;
	}

	return 0;
}

static void elliptic_device_cleanup(struct elliptic_device *dev, int minor,
				    struct class *class)
{
	device_destroy(class, MKDEV(elliptic_major, minor));
	cdev_del(&dev->cdev);
}

static void elliptic_driver_cleanup(int devices_to_destroy)
{
	int i;

	if (elliptic_devices) {
		for (i = 0; i < devices_to_destroy; ++i) {
			elliptic_data_cleanup(&elliptic_devices[i].el_data);
			elliptic_device_cleanup(&elliptic_devices[i], i,
						elliptic_class);
		}
		kfree(elliptic_devices);
		elliptic_devices = NULL;
	}

	if (elliptic_class) {
		class_destroy(elliptic_class);
		elliptic_class = NULL;
	}

	unregister_chrdev_region(MKDEV(elliptic_major, 0),
				 ELLIPTIC_NUM_DEVICES);
}

static int __init elliptic_driver_init(void)
{
	int err;
	int i;
	int devices_to_destroy;
	dev_t device_number;

	err = alloc_chrdev_region(&device_number, 0, ELLIPTIC_NUM_DEVICES,
				  ELLIPTIC_DEVICENAME);
	if (err < 0) {
		EL_PRINT_E("Failed to allocate cdev region");
		return err;
	}

	devices_to_destroy = 0;
	elliptic_major = MAJOR(device_number);

	elliptic_class = class_create("chardev");
	if (IS_ERR(elliptic_class)) {
		err = PTR_ERR(elliptic_class);
		elliptic_class = NULL;
		EL_PRINT_E("Class creation failed");
		goto fail;
	}

	err = elliptic_initialize_sysfs();
	if (err)
		goto fail;

	elliptic_devices = kzalloc(sizeof(*elliptic_devices) *
				   ELLIPTIC_NUM_DEVICES, GFP_KERNEL);
	if (elliptic_devices == NULL) {
		err = -ENOMEM;
		goto fail;
	}

	for (i = 0; i < ELLIPTIC_NUM_DEVICES; ++i) {
		if (elliptic_device_initialize(&elliptic_devices[i], i,
					       elliptic_class)) {
			devices_to_destroy = i;
			goto fail;
		}

		if (elliptic_data_initialize(&elliptic_devices[i].el_data,
					     ELLIPTIC_DATA_FIFO_SIZE,
					     ELLIPTIC_WAKEUP_TIMEOUT, i)) {
			devices_to_destroy = i;
			goto fail;
		}

		devices_to_destroy = i + 1;
	}

	err = elliptic_data_io_initialize();
	if (err)
		goto fail;

	err = elliptic_userspace_io_driver_init();
	if (err)
		goto fail;

	err = elliptic_userspace_ctrl_driver_init();
	if (err)
		goto fail;

	wake_source = wakeup_source_register(NULL, "elliptic_wake_source");
	if (!wake_source) {
		EL_PRINT_E("failed to allocate wake source");
		err = -ENOMEM;
		goto fail;
	}

	/*
	 * The sound card normally exists already; when it does not, the
	 * controls are registered on the first open() of /dev/elliptic0.
	 */
	if (!elliptic_register_mixer_controls())
		mixer_controls_registered = true;
	else
		EL_PRINT_W("Ultrasound mixer controls deferred until first open");

	EL_PRINT_I("elliptic driver ready");
	return 0;

fail:
	elliptic_userspace_ctrl_driver_exit();
	elliptic_userspace_io_driver_exit();
	elliptic_data_io_cleanup();
	elliptic_cleanup_sysfs();
	elliptic_driver_cleanup(devices_to_destroy);
	return err;
}

static void __exit elliptic_driver_exit(void)
{
	elliptic_unregister_mixer_controls();

	if (wake_source) {
		wakeup_source_unregister(wake_source);
		wake_source = NULL;
	}

	elliptic_cleanup_sysfs();
	elliptic_userspace_io_driver_exit();
	elliptic_userspace_ctrl_driver_exit();
	elliptic_data_io_cleanup();
	elliptic_driver_cleanup(ELLIPTIC_NUM_DEVICES);
}

module_init(elliptic_driver_init);
module_exit(elliptic_driver_exit);

MODULE_AUTHOR("Elliptic Labs");
MODULE_DESCRIPTION("Elliptic Labs ultrasound proximity interface");
MODULE_LICENSE("GPL");
