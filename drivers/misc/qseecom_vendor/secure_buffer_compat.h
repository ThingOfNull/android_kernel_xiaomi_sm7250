/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal VMID/permission definitions copied from the downstream
 * include/soc/qcom/secure_buffer.h, used by the qseecom port.
 */
#ifndef __QSEECOM_SECURE_BUFFER_COMPAT_H
#define __QSEECOM_SECURE_BUFFER_COMPAT_H

#include <linux/types.h>

enum vmid {
	VMID_HLOS = 0x3,
	VMID_CP_TOUCH = 0x8,
	VMID_CP_BITSTREAM = 0x9,
	VMID_CP_PIXEL = 0xA,
	VMID_CP_NON_PIXEL = 0xB,
	VMID_CP_CAMERA = 0xD,
	VMID_HLOS_FREE = 0xE,
	VMID_MSS_MSA = 0xF,
	VMID_MSS_NONMSA = 0x10,
	VMID_CP_SEC_DISPLAY = 0x11,
	VMID_CP_APP = 0x12,
	VMID_WLAN = 0x18,
	VMID_WLAN_CE = 0x19,
	VMID_CP_SPSS_SP = 0x1A,
	VMID_CP_CAMERA_PREVIEW = 0x1D,
	VMID_CP_SPSS_SP_SHARED = 0x22,
	VMID_CP_SPSS_HLOS_SHARED = 0x24,
	VMID_CP_CDSP = 0x2A,
	VMID_NAV = 0x2B,
	VMID_LAST,
	VMID_INVAL = -1
};

#define PERM_READ	0x4
#define PERM_WRITE	0x2
#define PERM_EXEC	0x1

/* Copied from the downstream drivers/soc/qcom/secure_buffer.c. */
static inline u32 msm_secure_get_vmid_perms(u32 vmid)
{
	if (vmid == VMID_CP_SEC_DISPLAY)
		return PERM_READ;
	else if (vmid == VMID_CP_CDSP)
		return PERM_READ | PERM_WRITE | PERM_EXEC;
	else
		return PERM_READ | PERM_WRITE;
}

#endif /* __QSEECOM_SECURE_BUFFER_COMPAT_H */
