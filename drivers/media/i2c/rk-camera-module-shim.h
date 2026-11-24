/* Local shim: replaces Rockchip <linux/rk-camera-module.h> for mainline port.
 * Only the symbols actually referenced by the ported ov16a1q.c are defined.
 * These are NOT the upstream/Rockchip ABI; they exist solely so the existing
 * driver logic compiles as an out-of-tree v4l2-subdev module. [源码已核实]
 */
#ifndef __RK_CAMERA_MODULE_SHIM_H__
#define __RK_CAMERA_MODULE_SHIM_H__

#include <linux/ioctl.h>
#include <linux/types.h>
#include <media/mipi-csi2.h>

#ifndef REG_NULL
#define REG_NULL 0xFFFF
#endif
#ifndef PAD0
#define PAD0 0
#endif
#ifndef PAD_MAX
#define PAD_MAX 1
#endif

#define NO_HDR		0
#define HDR_NORMAL_VC	0

/* mainline removed the CSI2 virtual-channel flag; value unused by port */
#ifndef V4L2_MBUS_CSI2_CHANNEL_0
#define V4L2_MBUS_CSI2_CHANNEL_0	0
#endif

/* DT property names (kept identical to Rockchip convention) */
#define RKMODULE_CAMERA_MODULE_INDEX	"rockchip,camera-module-index"
#define RKMODULE_CAMERA_MODULE_FACING	"rockchip,camera-module-facing"
#define RKMODULE_CAMERA_MODULE_NAME	"rockchip,camera-module-name"
#define RKMODULE_CAMERA_LENS_NAME	"rockchip,camera-module-lens-name"

struct rkmodule_inf {
	struct {
		char sensor[64];
		char module[64];
		char lens[64];
	} base;
};

struct rkmodule_hdr_cfg {
	__u32 hdr_mode;
	struct {
		__u32 mode;
	} esp;
};

struct rkmodule_awb_cfg {
	__u32 enable;
};

#define RKMODULE_GET_MODULE_INFO	_IOR('V', 0x01, struct rkmodule_inf)
#define RKMODULE_SET_QUICK_STREAM	_IOW('V', 0x02, __u32)
#define RKMODULE_GET_HDR_CFG		_IOR('V', 0x03, struct rkmodule_hdr_cfg)
#define RKMODULE_SET_HDR_CFG		_IOW('V', 0x04, struct rkmodule_hdr_cfg)
#define RKMODULE_AWB_CFG		_IOW('V', 0x05, struct rkmodule_awb_cfg)

#endif /* __RK_CAMERA_MODULE_SHIM_H__ */
