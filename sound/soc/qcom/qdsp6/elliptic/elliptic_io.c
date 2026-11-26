// SPDX-License-Identifier: GPL-2.0-only
/*
 * Elliptic Labs ultrasound proximity driver - ADSP glue.
 *
 * Copyright Elliptic Labs
 * Copyright (C) 2021 XiaoMi, Inc.
 *
 * Combines the vendor io_modules/msm/elliptic_data_msm_io.c (AP -> ADSP
 * parameter and pseudo port plumbing, now routed through the exported
 * q6afe ultrasound helpers) with io_modules/userspace/elliptic_data_
 * userspace_{io,ctrl}.c (the two extra character devices) and the APR
 * response demultiplexer of dsp/apr_elliptic.c.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/semaphore.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/kdev_t.h>
#include <linux/types.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/errno.h>

#include "elliptic.h"

/* Provided by sound/soc/qcom/qdsp6/q6afe.c */
int q6afe_ultrasound_set_param(u16 port_id, u32 module_id, u32 param_id,
			       const void *data, u32 len);
int q6afe_ultrasound_pseudo_port(u16 port_id, bool start);
int q6afe_register_ultrasound_cb(int (*cb)(const void *payload, u32 size));

/* ------------------------------------------------------------------ */
/* AP -> ADSP                                                          */
/* ------------------------------------------------------------------ */

static int32_t ultrasound_apr_set_parameter(int32_t port_id, uint32_t param_id,
					    u8 *user_params, int32_t length)
{
	u32 module_id;

	if (port_id == ELLIPTIC_PORT_ID)
		module_id = ELLIPTIC_ULTRASOUND_MODULE_TX;
	else
		module_id = ELLIPTIC_ULTRASOUND_MODULE_RX;

	if (length < 0 || length > ELLIPTIC_SET_PARAMS_SIZE * sizeof(u32))
		return -EINVAL;

	return q6afe_ultrasound_set_param(port_id, module_id, param_id,
					  user_params, length);
}

int elliptic_io_open_port(int portid)
{
	if (portid == ULTRASOUND_RX_PORT_ID)
		return q6afe_ultrasound_pseudo_port(ELLIPTIC_AFE_RX_PSEUDOPORT,
						    true);

	return q6afe_ultrasound_pseudo_port(ELLIPTIC_AFE_TX_PSEUDOPORT, true);
}

int elliptic_io_close_port(int portid)
{
	if (portid == ULTRASOUND_RX_PORT_ID)
		return q6afe_ultrasound_pseudo_port(ELLIPTIC_AFE_RX_PSEUDOPORT,
						    false);

	return q6afe_ultrasound_pseudo_port(ELLIPTIC_AFE_TX_PSEUDOPORT, false);
}

int32_t elliptic_data_io_write(uint32_t message_id, const char *data,
			       size_t data_size)
{
	return ultrasound_apr_set_parameter(ELLIPTIC_PORT_ID, message_id,
					    (u8 *)data, (int32_t)data_size);
}

int32_t elliptic_data_io_transact(uint32_t message_id, const char *data,
				  size_t data_size, char *output_data,
				  size_t output_data_size)
{
	pr_err("%s : unimplemented\n", __func__);
	return -EINVAL;
}

/* ------------------------------------------------------------------ */
/* ADSP -> AP : unsolicited US frames                                  */
/* ------------------------------------------------------------------ */

static int32_t process_version_msg(uint32_t *payload, uint32_t payload_size)
{
	struct elliptic_shared_data_block *data_block;
	size_t copy_size;

	pr_debug("[ELUS]: %s() size:%d\n", __func__, payload_size);

	if (payload_size < ELLIPTIC_VERSION_INFO_SIZE)
		return -1;

	data_block = elliptic_get_shared_obj(ELLIPTIC_OBJ_ID_VERSION_INFO);
	if (!data_block)
		return -1;

	copy_size = min_t(size_t, data_block->size,
			  (size_t)ELLIPTIC_VERSION_INFO_SIZE);
	memcpy(data_block->buffer, &payload[3], copy_size);

	return (int32_t)copy_size;
}

static int32_t process_branch_msg(uint32_t *payload, uint32_t payload_size)
{
	struct elliptic_shared_data_block *data_block;
	size_t copy_size;

	pr_debug("[ELUS]: %s() size:%d\n", __func__, payload_size);

	if (payload_size < ELLIPTIC_BRANCH_INFO_SIZE)
		return -1;

	data_block = elliptic_get_shared_obj(ELLIPTIC_OBJ_ID_BRANCH_INFO);
	if (!data_block)
		return -1;

	copy_size = min_t(size_t, data_block->size,
			  (size_t)ELLIPTIC_BRANCH_INFO_MAX_SIZE);
	memcpy(data_block->buffer, &payload[3], copy_size);

	return (int32_t)copy_size;
}

static int32_t process_tag_msg(uint32_t *payload, uint32_t payload_size)
{
	struct elliptic_shared_data_block *data_block;
	size_t copy_size;

	pr_debug("[ELUS]: %s() size:%d\n", __func__, payload_size);

	if (payload_size < ELLIPTIC_TAG_INFO_SIZE)
		return -1;

	data_block = elliptic_get_shared_obj(ELLIPTIC_OBJ_ID_TAG_INFO);
	if (!data_block)
		return -1;

	copy_size = min_t(size_t, data_block->size,
			  (size_t)ELLIPTIC_TAG_INFO_SIZE);
	memcpy(data_block->buffer, &payload[3], copy_size);

	return (int32_t)copy_size;
}

static int32_t process_calibration_msg(uint32_t *payload,
				       uint32_t payload_size)
{
	struct elliptic_shared_data_block *data_block;
	size_t copy_size;

	pr_debug("[ELUS]: %s() size:%d\n", __func__, payload_size);

	if (payload_size < ELLIPTIC_CALIBRATION_DATA_SIZE)
		return -1;

	data_block = elliptic_get_shared_obj(ELLIPTIC_OBJ_ID_CALIBRATION_DATA);
	if (!data_block)
		return -1;

	copy_size = min_t(size_t, data_block->size,
			  (size_t)ELLIPTIC_CALIBRATION_DATA_SIZE);
	memcpy(data_block->buffer, &payload[3], copy_size);
	elliptic_set_calibration_data((u8 *)&payload[3], copy_size);

	return (int32_t)copy_size;
}

static int32_t process_calibration_v2_msg(uint32_t *payload,
					  uint32_t payload_size)
{
	struct elliptic_shared_data_block *data_block;
	size_t copy_size;

	pr_debug("[ELUS]: %s() size:%d\n", __func__, payload_size);

	if (payload_size < ELLIPTIC_CALIBRATION_V2_DATA_SIZE)
		return -1;

	data_block = elliptic_get_shared_obj(
		ELLIPTIC_OBJ_ID_CALIBRATION_V2_DATA);
	if (!data_block)
		return -1;

	copy_size = min_t(size_t, data_block->size,
			  (size_t)ELLIPTIC_CALIBRATION_V2_DATA_SIZE);
	memcpy(data_block->buffer, &payload[3], copy_size);
	elliptic_set_calibration_data((u8 *)&payload[3], copy_size);

	return (int32_t)copy_size;
}

static int32_t process_ml_msg(uint32_t *payload, uint32_t payload_size)
{
	struct elliptic_shared_data_block *data_block;
	size_t copy_size;

	pr_debug("[ELUS]: %s() size:%d\n", __func__, payload_size);

	if (payload_size < ELLIPTIC_ML_DATA_SIZE)
		return -1;

	data_block = elliptic_get_shared_obj(ELLIPTIC_OBJ_ID_ML_DATA);
	if (!data_block)
		return -1;

	copy_size = min_t(size_t, data_block->size,
			  (size_t)ELLIPTIC_ML_DATA_SIZE);
	memcpy(data_block->buffer, &payload[3], copy_size);

	return (int32_t)copy_size;
}

static int32_t process_diagnostics_msg(uint32_t *payload,
				       uint32_t payload_size)
{
	struct elliptic_shared_data_block *data_block;
	size_t copy_size;

	pr_debug("[ELUS]: %s() size:%d\n", __func__, payload_size);

	if (payload_size < ELLIPTIC_DIAGNOSTICS_DATA_SIZE)
		return -1;

	data_block = elliptic_get_shared_obj(ELLIPTIC_OBJ_ID_DIAGNOSTICS_DATA);
	if (!data_block)
		return -1;

	copy_size = min_t(size_t, data_block->size,
			  (size_t)ELLIPTIC_DIAGNOSTICS_DATA_SIZE);
	memcpy(data_block->buffer, &payload[3], copy_size);

	return (int32_t)copy_size;
}

static int32_t process_sensorhub_msg(uint32_t *payload, uint32_t payload_size)
{
	pr_debug("[ELUS]: %s, paramId:%u, size:%d\n",
		 __func__, payload[1], payload_size);
	return 0;
}

int32_t elliptic_process_apr_payload(uint32_t *payload)
{
	uint32_t payload_size;
	int32_t ret = -1;

	if (payload[0] != ELLIPTIC_ULTRASOUND_MODULE_TX) {
		pr_debug("[ELUS]: Invalid Ultrasound Module ID %d\n",
			 payload[0]);
		return ret;
	}

	/*
	 * payload format
	 *   payload[0] = Module ID
	 *   payload[1] = Param ID
	 *   payload[2] = LSB - payload size, MSB - reserved
	 *   payload[3] = US data payload starts from here
	 */
	payload_size = payload[2] & 0xFFFF;

	switch (payload[1]) {
	case ELLIPTIC_ULTRASOUND_PARAM_ID_ENGINE_VERSION:
		ret = process_version_msg(payload, payload_size);
		break;
	case ELLIPTIC_ULTRASOUND_PARAM_ID_BUILD_BRANCH:
		ret = process_branch_msg(payload, payload_size);
		break;
	case ELLIPTIC_ULTRASOUND_PARAM_ID_TAG:
		ret = process_tag_msg(payload, payload_size);
		break;
	case ELLIPTIC_ULTRASOUND_PARAM_ID_CALIBRATION_DATA:
		ret = process_calibration_msg(payload, payload_size);
		break;
	case ELLIPTIC_ULTRASOUND_PARAM_ID_CALIBRATION_V2_DATA:
		ret = process_calibration_v2_msg(payload, payload_size);
		break;
	case ELLIPTIC_ULTRASOUND_PARAM_ID_ML_DATA:
		ret = process_ml_msg(payload, payload_size);
		break;
	case ELLIPTIC_ULTRASOUND_PARAM_ID_DIAGNOSTICS_DATA:
		ret = process_diagnostics_msg(payload, payload_size);
		break;
	case ELLIPTIC_ULTRASOUND_PARAM_ID_SENSORHUB:
		ret = process_sensorhub_msg(payload, payload_size);
		break;
	case ELLIPTIC_ULTRASOUND_PARAM_ID_ENGINE_DATA:
		ret = elliptic_data_push(ELLIPTIC_ALL_DEVICES,
					 (const char *)&payload[3],
					 (size_t)payload_size,
					 ELLIPTIC_DATA_PUSH_FROM_KERNEL);
		if (ret != 0) {
			pr_err("[ELUS] : failed to push apr payload to elliptic device");
			return ret;
		}
		ret = payload_size;
		break;
	default:
		pr_debug("[ELUS] : elliptic_process_apr_payload, Illegal paramId:%u",
			 payload[1]);
		break;
	}

	return ret;
}

static int elliptic_apr_callback(const void *payload, u32 size)
{
	if (!payload || size < 4 * sizeof(u32))
		return -EINVAL;

	return elliptic_process_apr_payload((uint32_t *)payload);
}

int elliptic_data_io_initialize(void)
{
	return q6afe_register_ultrasound_cb(elliptic_apr_callback);
}

int elliptic_data_io_cleanup(void)
{
	return q6afe_register_ultrasound_cb(NULL);
}

/* ------------------------------------------------------------------ */
/* userspace -> kernel data injection device (/dev/elliptic_us_io)      */
/* ------------------------------------------------------------------ */

#define USERSPACE_IO_DEVICE_NAME "elliptic_us_io"

static dev_t elliptic_userspace_major;
static bool userspace_io_initialized;

struct elliptic_userspace_device {
	struct cdev cdev;
	struct semaphore sem;
};

static struct elliptic_userspace_device io_device;

static int us_io_open(struct inode *inode, struct file *filp)
{
	if (inode->i_cdev != &io_device.cdev) {
		pr_warn("elliptic : dev pointer mismatch\n");
		return -ENODEV;
	}

	if (down_interruptible(&io_device.sem) != 0)
		return -EEXIST;

	EL_PRINT_I("Opened device %s", USERSPACE_IO_DEVICE_NAME);
	return 0;
}

static ssize_t us_io_write(struct file *fp, const char __user *buff,
			   size_t length, loff_t *ppos)
{
	char *kbuf;
	int push_result;

	if (!length || length > ELLIPTIC_MSG_BUF_SIZE)
		return -EINVAL;

	kbuf = kmalloc(length, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	if (copy_from_user(kbuf, buff, length)) {
		kfree(kbuf);
		return -EFAULT;
	}

	push_result = elliptic_data_push(ELLIPTIC_ALL_DEVICES, kbuf, length,
					 ELLIPTIC_DATA_PUSH_FROM_USERSPACE);

	kfree(kbuf);

	return push_result == 0 ? (ssize_t)length : (ssize_t)(-1);
}

static int us_io_close(struct inode *inode, struct file *filp)
{
	up(&io_device.sem);
	EL_PRINT_I("Closed device %s", USERSPACE_IO_DEVICE_NAME);
	return 0;
}

static const struct file_operations elliptic_userspace_fops = {
	.owner = THIS_MODULE,
	.open = us_io_open,
	.write = us_io_write,
	.release = us_io_close,
};

int elliptic_userspace_io_driver_init(void)
{
	struct device *device;
	dev_t device_number;
	int err;

	err = alloc_chrdev_region(&device_number, 0, 1,
				  USERSPACE_IO_DEVICE_NAME);
	if (err < 0) {
		pr_err("failed to allocate chrdev region\n");
		return err;
	}

	elliptic_userspace_major = MAJOR(device_number);
	device_number = MKDEV(elliptic_userspace_major, 0);
	device = device_create(elliptic_get_class(), NULL, device_number, NULL,
			       USERSPACE_IO_DEVICE_NAME);
	if (IS_ERR(device)) {
		err = PTR_ERR(device);
		unregister_chrdev_region(device_number, 1);
		pr_err("Failed to create the device\n");
		return err;
	}

	cdev_init(&io_device.cdev, &elliptic_userspace_fops);
	io_device.cdev.owner = THIS_MODULE;
	err = cdev_add(&io_device.cdev, device_number, 1);
	if (err) {
		EL_PRINT_W("error %d while trying to add %s", err,
			   USERSPACE_IO_DEVICE_NAME);
		device_destroy(elliptic_get_class(), device_number);
		unregister_chrdev_region(device_number, 1);
		return err;
	}

	sema_init(&io_device.sem, 1);
	userspace_io_initialized = true;
	return 0;
}

void elliptic_userspace_io_driver_exit(void)
{
	dev_t device_number;

	if (!userspace_io_initialized)
		return;

	device_number = MKDEV(elliptic_userspace_major, 0);
	device_destroy(elliptic_get_class(), device_number);
	cdev_del(&io_device.cdev);
	unregister_chrdev_region(device_number, 1);
	userspace_io_initialized = false;
}

/* ------------------------------------------------------------------ */
/* kernel -> userspace mirror device (/dev/elliptic_us_ctrl_io)         */
/* ------------------------------------------------------------------ */

#define USERSPACE_CTRL_IO_DEVICE_NAME "elliptic_us_ctrl_io"

static dev_t elliptic_userspace_ctrl_major;
static bool userspace_ctrl_initialized;

struct elliptic_userspace_ctrl_device {
	struct cdev cdev;
	struct semaphore sem;
	int ping_pong_idx;
	size_t ping_pong_buffer_size[2];
	uint8_t ping_pong_buffer[2][ELLIPTIC_MSG_BUF_SIZE];
	wait_queue_head_t data_available;
	struct mutex data_lock;
	atomic_t data_state;
};

static struct elliptic_userspace_ctrl_device ctrl_device;

static uint8_t *get_ping_buffer(struct elliptic_userspace_ctrl_device *dev,
				size_t *data_size)
{
	if (data_size != NULL)
		*data_size = dev->ping_pong_buffer_size[dev->ping_pong_idx];

	return dev->ping_pong_buffer[dev->ping_pong_idx];
}

static uint8_t *get_pong_buffer(struct elliptic_userspace_ctrl_device *dev,
				size_t *data_size)
{
	if (data_size != NULL)
		*data_size =
			dev->ping_pong_buffer_size[1 - dev->ping_pong_idx];

	return dev->ping_pong_buffer[1 - dev->ping_pong_idx];
}

static void set_pong_buffer_size(struct elliptic_userspace_ctrl_device *dev,
				 size_t data_size)
{
	dev->ping_pong_buffer_size[1 - dev->ping_pong_idx] = data_size;
}

static void swap_ping_pong(struct elliptic_userspace_ctrl_device *dev)
{
	dev->ping_pong_idx = 1 - dev->ping_pong_idx;
}

static int us_ctrl_open(struct inode *inode, struct file *filp)
{
	if (inode->i_cdev != &ctrl_device.cdev) {
		pr_warn("elliptic : dev pointer mismatch\n");
		return -ENODEV;
	}

	if (down_interruptible(&ctrl_device.sem) != 0)
		return -EEXIST;

	EL_PRINT_I("Opened device %s", USERSPACE_CTRL_IO_DEVICE_NAME);
	return 0;
}

static ssize_t us_ctrl_read(struct file *fp, char __user *buff,
			    size_t user_buf_length, loff_t *ppos)
{
	size_t bytes_read = 0;
	unsigned long copy_result;
	uint8_t *ping_buffer;
	int result;

	if (user_buf_length < ELLIPTIC_MSG_BUF_SIZE)
		EL_PRINT_E("user space buffer user_buf_length too small : %zu",
			   user_buf_length);

	result = wait_event_interruptible(ctrl_device.data_available,
			atomic_read(&ctrl_device.data_state) != 0);
	if (result == 0) {
		const int state = atomic_read(&ctrl_device.data_state);

		if (state > 0) {
			result = mutex_lock_interruptible(
				&ctrl_device.data_lock);
			if (result == 0) {
				swap_ping_pong(&ctrl_device);

				ping_buffer = get_ping_buffer(&ctrl_device,
							      &bytes_read);

				if (bytes_read > user_buf_length) {
					EL_PRINT_E("ping buffer size %zu larger than user buffer",
						   bytes_read);
					goto fail;
				}

				copy_result = copy_to_user(buff, ping_buffer,
							   bytes_read);
				if (copy_result > 0) {
					EL_PRINT_E("Failed copy to user");
					goto fail;
				}

				atomic_set(&ctrl_device.data_state, 0);
				mutex_unlock(&ctrl_device.data_lock);
			} else if (result == -EINTR) {
				EL_PRINT_E("lock interrupted");
			} else {
				EL_PRINT_E("lock error = %d", result);
			}
		} else {
			EL_PRINT_W("state = %d", state);
			atomic_set(&ctrl_device.data_state, 0);
		}
	} else if (result == -ERESTARTSYS) {
		EL_PRINT_E("interrupted");
	} else {
		EL_PRINT_E("wait_event error = %d", result);
	}

	return bytes_read;

fail:
	atomic_set(&ctrl_device.data_state, 0);
	mutex_unlock(&ctrl_device.data_lock);
	return 0;
}

static int us_ctrl_close(struct inode *inode, struct file *filp)
{
	up(&ctrl_device.sem);
	EL_PRINT_I("Closed device %s", USERSPACE_CTRL_IO_DEVICE_NAME);
	return 0;
}

static const struct file_operations elliptic_userspace_ctrl_fops = {
	.owner = THIS_MODULE,
	.open = us_ctrl_open,
	.read = us_ctrl_read,
	.release = us_ctrl_close,
};

int elliptic_userspace_ctrl_driver_init(void)
{
	struct device *device;
	dev_t device_number;
	int err;

	err = alloc_chrdev_region(&device_number, 0, 1,
				  USERSPACE_CTRL_IO_DEVICE_NAME);
	if (err < 0) {
		pr_err("failed to allocate chrdev region\n");
		return err;
	}

	elliptic_userspace_ctrl_major = MAJOR(device_number);
	device_number = MKDEV(elliptic_userspace_ctrl_major, 0);
	device = device_create(elliptic_get_class(), NULL, device_number, NULL,
			       USERSPACE_CTRL_IO_DEVICE_NAME);
	if (IS_ERR(device)) {
		err = PTR_ERR(device);
		unregister_chrdev_region(device_number, 1);
		EL_PRINT_E("Failed to create the device");
		return err;
	}

	cdev_init(&ctrl_device.cdev, &elliptic_userspace_ctrl_fops);
	ctrl_device.cdev.owner = THIS_MODULE;
	err = cdev_add(&ctrl_device.cdev, device_number, 1);
	if (err) {
		EL_PRINT_W("error %d while trying to add %s", err,
			   USERSPACE_CTRL_IO_DEVICE_NAME);
		device_destroy(elliptic_get_class(), device_number);
		unregister_chrdev_region(device_number, 1);
		return err;
	}

	sema_init(&ctrl_device.sem, 1);
	mutex_init(&ctrl_device.data_lock);
	init_waitqueue_head(&ctrl_device.data_available);
	userspace_ctrl_initialized = true;
	return 0;
}

void elliptic_userspace_ctrl_driver_exit(void)
{
	dev_t device_number;

	if (!userspace_ctrl_initialized)
		return;

	device_number = MKDEV(elliptic_userspace_ctrl_major, 0);
	device_destroy(elliptic_get_class(), device_number);
	cdev_del(&ctrl_device.cdev);
	unregister_chrdev_region(device_number, 1);
	userspace_ctrl_initialized = false;
}

int32_t elliptic_userspace_ctrl_write(uint32_t message_id, const char *data,
				      size_t data_size)
{
	uint8_t *pong_buffer;

	if (!userspace_ctrl_initialized)
		return -ENODEV;

	if (data_size > ELLIPTIC_MSG_BUF_SIZE) {
		EL_PRINT_E("data size : %zu larger than buf size : %zu",
			   data_size, (size_t)ELLIPTIC_MSG_BUF_SIZE);
		return -EINVAL;
	}

	mutex_lock(&ctrl_device.data_lock);
	pong_buffer = get_pong_buffer(&ctrl_device, NULL);
	set_pong_buffer_size(&ctrl_device, data_size);
	memcpy(pong_buffer, data, data_size);
	wake_up_interruptible(&ctrl_device.data_available);
	atomic_set(&ctrl_device.data_state, 1);
	mutex_unlock(&ctrl_device.data_lock);

	return 0;
}
