/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compatibility layer between the downstream qseecom driver and the
 * upstream Qualcomm SCM interface.
 *
 * Downstream code calls scm_call2() with a function id that packs the
 * owning entity (bits 29:24), the service (bits 15:8) and the command
 * (bits 7:0), plus a descriptor that matches the upstream layout
 * (arginfo, 10 args, 3 results).
 */
#ifndef __QSEECOM_SCM_COMPAT_H
#define __QSEECOM_SCM_COMPAT_H

#include <linux/types.h>
#include <linux/firmware/qcom/qcom_scm.h>

#define MAX_SCM_ARGS	10
#define MAX_SCM_RETS	3

/* SIP service ids used by qseecom (downstream include/soc/qcom/scm.h) */
#define SCM_SVC_INFO		0x06
#define SCM_SVC_ES		0x10
#define SCM_SVC_TZSCHEDULER	0xFC

#define SCM_SIP_FNID(s, c) (((((s) & 0xFF) << 8) | ((c) & 0xFF)) | 0x02000000)

/* Downstream arginfo construction (include/soc/qcom/scm.h). */
#define SCM_ARGS_IMPL(num, a, b, c, d, e, f, g, h, i, j, ...) (\
			(((a) & 0xff) << 4) | \
			(((b) & 0xff) << 6) | \
			(((c) & 0xff) << 8) | \
			(((d) & 0xff) << 10) | \
			(((e) & 0xff) << 12) | \
			(((f) & 0xff) << 14) | \
			(((g) & 0xff) << 16) | \
			(((h) & 0xff) << 18) | \
			(((i) & 0xff) << 20) | \
			(((j) & 0xff) << 22) | \
			(num & 0xffff))

#define SCM_ARGS(...) SCM_ARGS_IMPL(__VA_ARGS__, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)

struct scm_desc {
	u32 arginfo;
	u64 args[MAX_SCM_ARGS];
	u64 ret[MAX_SCM_RETS];
};

int scm_call2(u32 fn_id, struct scm_desc *desc);
int scm_call2_noretry(u32 fn_id, struct scm_desc *desc);

#endif /* __QSEECOM_SCM_COMPAT_H */
