// SPDX-License-Identifier: GPL-2.0-only
/*
 * scm_call2()/scm_call2_noretry() compatibility wrappers for the downstream
 * qseecom driver, built on top of the upstream Qualcomm SCM driver.
 */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>

#include "scm_compat.h"

int scm_call2(u32 fn_id, struct scm_desc *desc)
{
	if (!desc)
		return -EINVAL;

	return qcom_scm_vendor_call(fn_id, desc->arginfo, desc->args, desc->ret);
}
EXPORT_SYMBOL_GPL(scm_call2);

/*
 * The upstream SCM driver already performs the retry-on-busy handling that
 * the downstream noretry variant opts out of; keep both entry points but
 * share the implementation.
 */
int scm_call2_noretry(u32 fn_id, struct scm_desc *desc)
{
	return scm_call2(fn_id, desc);
}
EXPORT_SYMBOL_GPL(scm_call2_noretry);
