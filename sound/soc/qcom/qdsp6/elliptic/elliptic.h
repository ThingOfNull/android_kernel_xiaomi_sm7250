/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Elliptic Labs ultrasound proximity driver.
 *
 * Originally part of the Qualcomm vendor techpack/audio tree
 * (techpack/audio/dsp/elliptic + techpack/audio/include/elliptic),
 * Copyright Elliptic Labs, Copyright (C) 2021 XiaoMi, Inc.
 *
 * Ported to the mainline qdsp6 (sound/soc/qcom/qdsp6) framework for
 * SM7250 / vangogh on Linux 7.3.
 *
 * The character device ABI below (ioctl numbers, read/write semantics,
 * mixer control names and value ranges) is consumed by the closed source
 * vendor sensors HAL (sensors.elliptic.so) and must not be changed.
 */

#ifndef __SND_SOC_QCOM_QDSP6_ELLIPTIC_H__
#define __SND_SOC_QCOM_QDSP6_ELLIPTIC_H__

#include <linux/types.h>
#include <linux/kfifo.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/semaphore.h>
#include <linux/ioctl.h>

#define ELLIPTIC_DEVICENAME "elliptic"
#define ELLIPTIC_NUM_DEVICES 2

/* ---- character device ABI (must match the vendor driver) ---- */
#define IOCTL_ELLIPTIC_APP	197
#define MIRROR_TAG		0x3D0A4842

#define IOCTL_ELLIPTIC_DATA_IO_CANCEL \
	_IO(IOCTL_ELLIPTIC_APP, 2)

#define IOCTL_ELLIPTIC_ACTIVATE_ENGINE \
	_IOW(IOCTL_ELLIPTIC_APP, 3, int)

#define IOCTL_ELLIPTIC_SET_RAMP_DOWN \
	_IO(IOCTL_ELLIPTIC_APP, 4)

#define IOCTL_ELLIPTIC_SYSTEM_CONFIGURATION \
	_IOW(IOCTL_ELLIPTIC_APP, 5, int)

#define IOCTL_ELLIPTIC_DATA_IO_MIRROR \
	_IOW(IOCTL_ELLIPTIC_APP, 117, unsigned char *)

/* ---- data io ---- */
#define ELLIPTIC_DATA_IO_AP_TO_DSP 0
#define ELLIPTIC_DATA_IO_DSP_TO_AP 1

#define ELLIPTIC_DATA_IO_READ_OK 0
#define ELLIPTIC_DATA_IO_READ_BUSY 1
#define ELLIPTIC_DATA_IO_READ_CANCEL 2

#define ELLIPTIC_MSG_BUF_SIZE 512

/* wake source timeout in ms */
#define ELLIPTIC_WAKEUP_TIMEOUT 250

#define ELLIPTIC_DATA_FIFO_SIZE (PAGE_SIZE)

#define ULTRASOUND_RX_PORT_ID  0
#define ULTRASOUND_TX_PORT_ID  1

/* Elliptic Labs ultrasound module commands (param id of SET_PARAMS) */
#define ELLIPTIC_ULTRASOUND_DISABLE		0
#define ELLIPTIC_ULTRASOUND_ENABLE		1
#define ELLIPTIC_ULTRASOUND_SET_PARAMS		2
#define ELLIPTIC_ULTRASOUND_GET_PARAMS		3
#define ELLIPTIC_ULTRASOUND_RAMP_DOWN		4

/* param ids of the unsolicited responses coming from the ADSP module */
#define ELLIPTIC_ULTRASOUND_PARAM_ID_ENGINE_DATA		3
#define ELLIPTIC_ULTRASOUND_PARAM_ID_CALIBRATION_DATA		11
#define ELLIPTIC_ULTRASOUND_PARAM_ID_ENGINE_VERSION		12
#define ELLIPTIC_ULTRASOUND_PARAM_ID_BUILD_BRANCH		14
#define ELLIPTIC_ULTRASOUND_PARAM_ID_CALIBRATION_V2_DATA	15
#define ELLIPTIC_ULTRASOUND_PARAM_ID_SENSORHUB			16
#define ELLIPTIC_ULTRASOUND_PARAM_ID_DIAGNOSTICS_DATA		17
#define ELLIPTIC_ULTRASOUND_PARAM_ID_TAG			18
#define ELLIPTIC_ULTRASOUND_PARAM_ID_ML_DATA			19

#define ELLIPTIC_DATA_READ_BUSY		0
#define ELLIPTIC_DATA_READ_OK		1
#define ELLIPTIC_DATA_READ_CANCEL	2

#define ELLIPTIC_ALL_DEVICES		(-1)
#define ELLIPTIC_DEVICE_0		0
#define ELLIPTIC_DEVICE_1		1

enum elliptic_message_id {
	ELLIPTIC_MESSAGE_PAYLOAD,	/* Input to AP */
	ELLIPTIC_MESSAGE_RAW,		/* Output from AP */
	ELLIPTIC_MESSAGE_CALIBRATION,
	ELLIPTIC_MESSAGE_CALIBRATION_V2,
	ELLIPTIC_MESSAGE_DIAGNOSTICS,
	ELLIPTIC_MAX_MESSAGE_IDS
};

typedef enum {
	ELLIPTIC_DATA_PUSH_FROM_KERNEL,
	ELLIPTIC_DATA_PUSH_FROM_USERSPACE
} elliptic_data_push_t;

struct elliptic_data {
	/* wake lock timeout */
	unsigned int wakeup_timeout;

	/* members for top half interrupt handling */
	struct kfifo fifo_isr;
	spinlock_t fifo_isr_spinlock;
	wait_queue_head_t fifo_isr_not_empty;
	struct mutex user_buffer_lock;

	/* buffer to swap data from isr fifo to userspace */
	uint8_t isr_swap_buffer[ELLIPTIC_MSG_BUF_SIZE];

	atomic_t abort_io;

	/* debug counters, reset between open/close */
	uint32_t isr_fifo_discard;

	/* debug counters, persistent */
	uint32_t isr_fifo_discard_total;
	uint32_t userspace_read_total;
	uint32_t isr_write_total;
};

struct elliptic_device {
	int opened;
	struct cdev cdev;
	struct semaphore sem;
	struct elliptic_data el_data;
};

/* ---- ADSP interface (implemented in elliptic_io.c) ---- */
#define ELLIPTIC_SET_PARAMS_SIZE	114
#define ELLIPTIC_ULTRASOUND_MODULE_TX	0x0F010201
#define ELLIPTIC_ULTRASOUND_MODULE_RX	0x0FF10202
#define ULTRASOUND_OPCODE		0x0FF10204

/* The port the ADSP ultrasound engine is attached to. */
#define ELLIPTIC_PORT_ID		0xB039	/* TX_CODEC_DMA_TX_4 */

/* Pseudo ports of the ADSP ultrasound module (vendor afe codes). */
#define ELLIPTIC_AFE_RX_PSEUDOPORT	0x8001
#define ELLIPTIC_AFE_TX_PSEUDOPORT	0x8002

struct afe_ultrasound_set_params_t {
	uint32_t payload[ELLIPTIC_SET_PARAMS_SIZE];
} __packed;

/* ---- shared data objects ---- */
#define ELLIPTIC_OBJ_ID_CALIBRATION_DATA	1
#define ELLIPTIC_OBJ_ID_VERSION_INFO		2
#define ELLIPTIC_OBJ_ID_BRANCH_INFO		3
#define ELLIPTIC_OBJ_ID_CALIBRATION_V2_DATA	4
#define ELLIPTIC_OBJ_ID_DIAGNOSTICS_DATA	5
#define ELLIPTIC_OBJ_ID_TAG_INFO		6
#define ELLIPTIC_OBJ_ID_ML_DATA			7

#define ELLIPTIC_SYSTEM_CONFIGURATION_SIZE	96
#define ELLIPTIC_CALIBRATION_DATA_SIZE		64
#define ELLIPTIC_CALIBRATION_V2_DATA_SIZE	448
#define ELLIPTIC_DIAGNOSTICS_DATA_SIZE		448
#define ELLIPTIC_DIAGNOSTICS_U32_DATA_VALUES	(ELLIPTIC_DIAGNOSTICS_DATA_SIZE >> 2)
#define ELLIPTIC_SENSOR_DATA_SIZE		68
#define ELLIPTIC_SENSOR_U32_DATA_VALUES		(ELLIPTIC_SENSOR_DATA_SIZE >> 2)
#define ELLIPTIC_VERSION_INFO_SIZE		16
#define ELLIPTIC_BRANCH_INFO_SIZE		32
#define ELLIPTIC_BRANCH_INFO_MAX_SIZE		128
#define ELLIPTIC_TAG_INFO_SIZE			32
#define ELLIPTIC_ML_DATA_SIZE			432

/* register ids used as the "reg" of the two register based controls */
#define ELLIPTIC_CALIBRATION			1
#define ELLIPTIC_SYSTEM_CONFIGURATION		0

/* bits (shift) inside the ELLIPTIC_CALIBRATION register */
#define ELLIPTIC_CALIBRATION_STATE		0
#define ELLIPTIC_CALIBRATION_PROFILE		1
#define ELLIPTIC_ULTRASOUND_GAIN		2

/* bits (shift) inside the ELLIPTIC_SYSTEM_CONFIGURATION register */
#define ELLIPTIC_SYSTEM_CONFIGURATION_LATENCY			0
#define ELLIPTIC_SYSTEM_CONFIGURATION_SENSITIVITY		1
#define ELLIPTIC_SYSTEM_CONFIGURATION_SPEAKER_SCALING		2
#define ELLIPTIC_SYSTEM_CONFIGURATION_MICROPHONE_INDEX		3
#define ELLIPTIC_SYSTEM_CONFIGURATION_OPERATION_MODE		4
#define ELLIPTIC_SYSTEM_CONFIGURATION_OPERATION_MODE_FLAGS	5
#define ELLIPTIC_SYSTEM_CONFIGURATION_LOG_LEVEL			6
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_0		7
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_1		8
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_2		9
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_3		10
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_4		11
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_5		12
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_6		13
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_7		14
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_8		15
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_9		16
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_10		17
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_11		18
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_12		19
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_13		20
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_14		21
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_15		22
#define ELLIPTIC_SYSTEM_CONFIGURATION_SUSPEND			23
#define ELLIPTIC_SYSTEM_CONFIGURATION_INPUT_ENABLED		24
#define ELLIPTIC_SYSTEM_CONFIGURATION_OUTPUT_ENABLED		25
#define ELLIPTIC_SYSTEM_CONFIGURATION_EXTERNAL_EVENT		26
#define ELLIPTIC_SYSTEM_CONFIGURATION_CALIBRATION_METHOD	27
#define ELLIPTIC_SYSTEM_CONFIGURATION_DEBUG_MODE		28
#define ELLIPTIC_SYSTEM_CONFIGURATION_NUMBER_OF_RUNS		29
#define ELLIPTIC_SYSTEM_CONFIGURATION_CONTEXT			30
#define ELLIPTIC_SYSTEM_CONFIGURATION_CAPTURE			31
#define ELLIPTIC_SYSTEM_CONFIGURATION_INPUT_CHANNELS		32
#define ELLIPTIC_SYSTEM_CONFIGURATION_REPORT_NONE		33

#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_COUNT 16
#define ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_MAX_VALUE 0x7FFFFFFF
#define ELLIPTIC_SYSTEM_CONFIGURATION_MAX_CONTEXT_VALUE	0x7FFFFFFF

struct elliptic_engine_version_info {
	uint32_t major;
	uint32_t minor;
	uint32_t build;
	uint32_t revision;
};

struct elliptic_shared_data_block {
	uint32_t object_id;
	size_t size;
	void *buffer;
};

enum elliptic_system_configuration_parameter_type {
	ESCPT_SPEAKER_SCALING = 1,
	ESCPT_CHANNEL_SENSITIVITY,
	ESCPT_LATENCY,
	ESCPT_MICROPHONE_INDEX,
	ESCPT_OPERATION_MODE,
	ESCPT_OPERATION_MODE_FLAGS,
	ESCPT_COMPONENT_GAIN_CHANGE,
	ESCPT_CALIBRATION_STATE,
	ESCPT_ENGINE_VERSION,
	ESCPT_CALIBRATION_PROFILE,
	ESCPT_ULTRASOUND_GAIN,
	ESCPT_LOG_LEVEL,
	ESCPT_BUILD_BRANCH,	/* 13 */

	ESCPT_FSELECTION,
	ESCPT_ENGINE_DIAGNOSTICS,
	ESCPT_ENGINE_CUSTOM_SETTING_0,
	ESCPT_ENGINE_CUSTOM_SETTING_1,
	ESCPT_ENGINE_CUSTOM_SETTING_2,
	ESCPT_ENGINE_CUSTOM_SETTING_3,
	ESCPT_ENGINE_CUSTOM_SETTING_4,
	ESCPT_ENGINE_CUSTOM_SETTING_5,
	ESCPT_ENGINE_CUSTOM_SETTING_6,
	ESCPT_ENGINE_CUSTOM_SETTING_7,
	ESCPT_ENGINE_CUSTOM_SETTING_8,
	ESCPT_ENGINE_CUSTOM_SETTING_9,
	ESCPT_ENGINE_CUSTOM_SETTING_10,
	ESCPT_ENGINE_CUSTOM_SETTING_11,
	ESCPT_ENGINE_CUSTOM_SETTING_12,
	ESCPT_ENGINE_CUSTOM_SETTING_13,
	ESCPT_ENGINE_CUSTOM_SETTING_14,
	ESCPT_ENGINE_CUSTOM_SETTING_15,
	ESCPT_SUSPEND,		/* 32 */
	ESCPT_INPUT_ENABLED,
	ESCPT_OUTPUT_ENABLED,
	ESCPT_EXTERNAL_EVENT,
	ESCPT_ENGINE_TAG,	/* 36 */
	ESCPT_CALIBRATION_METHOD,
	ESCPT_DEBUG_MODE,
	ESCPT_NUMBER_OF_RUNS,
	ESCPT_CONTEXT,
	ESCPT_CAPTURE,
	ESCPT_INPUT_CHANNELS,
};

struct elliptic_system_configuration_parameters_cache {
	int32_t speaker_scaling[2];
	int32_t sensitivity;
	int32_t latency;
	int32_t microphone_index;
	int32_t operation_mode;
	int32_t operation_mode_flags;
	int32_t component_gain_change;
	int32_t calibration_state;
	int32_t engine_version;
	int32_t calibration_profile;
	int32_t ultrasound_gain;
	int32_t log_level;
	int32_t custom_settings[ELLIPTIC_SYSTEM_CONFIGURATION_CUSTOM_SETTING_COUNT];
	int32_t engine_suspend;
	int32_t input_enabled;
	int32_t output_enabled;
	int32_t external_event;
	int32_t calibration_method;
	int32_t debug_mode;
	int32_t number_of_runs;
	int32_t context;
	int32_t capture;
	int32_t input_channels;
};

/* ---- sysfs ---- */
#define ELLIPTIC_SYSFS_ENGINE_FOLDER "engine"
#define ELLIPTIC_SYSFS_ROOT_FOLDER "elliptic"

/* ---- logging ---- */
#define EL_PRINT_E(string, arg...) \
	pr_err("[ELUS] : (%s) : " string "\n", __func__, ##arg)

#define EL_PRINT_W(string, arg...) \
	pr_warn("[ELUS] : (%s) : " string "\n", __func__, ##arg)

#define EL_PRINT_I(string, arg...) \
	pr_info("[ELUS] : (%s) : " string "\n", __func__, ##arg)

#define EL_PRINT_D(string, arg...) \
	pr_debug("[ELUS] : (%s) : " string "\n", __func__, ##arg)

/* ---- prototypes ---- */

/* elliptic.c : core data fifo + device bookkeeping */
int elliptic_data_initialize(struct elliptic_data *elliptic_data,
			     size_t max_queue_size, unsigned int wakeup_timeout,
			     int id);
int elliptic_data_cleanup(struct elliptic_data *elliptic_data);
void elliptic_data_reset_debug_counters(struct elliptic_data *elliptic_data);
void elliptic_data_update_debug_counters(struct elliptic_data *elliptic_data);
void elliptic_data_print_debug_counters(struct elliptic_data *elliptic_data);
size_t elliptic_data_pop(struct elliptic_data *elliptic_data,
			 char __user *buffer, size_t buffer_size);
void elliptic_data_cancel(struct elliptic_data *elliptic_data);
int elliptic_data_push(int deviceid, const char *buffer, size_t buffer_size,
		       elliptic_data_push_t data_source);
int32_t elliptic_data_write(uint32_t message_id, const char *data,
			    size_t data_size);
int elliptic_notify_gain_change_msg(int component_id, int gaindb);

/* elliptic_io.c : ADSP glue + userspace io devices */
int elliptic_data_io_initialize(void);
int elliptic_data_io_cleanup(void);
int32_t elliptic_data_io_write(uint32_t message_id, const char *data,
			       size_t data_size);
int32_t elliptic_data_io_transact(uint32_t message_id, const char *data,
				  size_t data_size, char *output_data,
				  size_t output_data_size);
int elliptic_io_open_port(int portid);
int elliptic_io_close_port(int portid);
int elliptic_open_port(int portid);
int elliptic_close_port(int portid);
int32_t elliptic_process_apr_payload(uint32_t *payload);
int elliptic_userspace_io_driver_init(void);
void elliptic_userspace_io_driver_exit(void);
int elliptic_userspace_ctrl_driver_init(void);
void elliptic_userspace_ctrl_driver_exit(void);
int32_t elliptic_userspace_ctrl_write(uint32_t message_id, const char *data,
				      size_t data_size);
struct class *elliptic_get_class(void);

/* elliptic_mixer.c */
extern int elliptic_card_index;
int elliptic_register_mixer_controls(void);
void elliptic_unregister_mixer_controls(void);
struct elliptic_shared_data_block *elliptic_get_shared_obj(uint32_t object_id);
void elliptic_set_calibration_data(uint8_t *calib_data, size_t size);
int elliptic_trigger_version_msg(void);
int elliptic_trigger_branch_msg(void);
int elliptic_trigger_tag_msg(void);
int elliptic_trigger_diagnostics_msg(void);
extern struct elliptic_system_configuration_parameters_cache
	elliptic_system_configuration_cache;

/* elliptic_sysfs.c */
int elliptic_initialize_sysfs(void);
void elliptic_cleanup_sysfs(void);

#endif /* __SND_SOC_QCOM_QDSP6_ELLIPTIC_H__ */
