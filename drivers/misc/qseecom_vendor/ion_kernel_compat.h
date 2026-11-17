/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal downstream ION/dma-buf helpers used by the qseecom port.
 */
#ifndef __QSEECOM_ION_KERNEL_COMPAT_H
#define __QSEECOM_ION_KERNEL_COMPAT_H

#include <linux/bitmap.h>
#include <linux/dma-buf.h>
#include <linux/ioctl.h>
#include <linux/iosys-map.h>
#include <linux/types.h>

#include "msm_ion_uapi.h"
#include "ion_shim.h"


/* From the AOSP linux/ion.h UAPI, not present in msm_ion.h. */
#ifndef ION_FLAG_CACHED
#define ION_FLAG_CACHED			1
#endif
#ifndef ION_FLAG_CACHED_NEEDS_SYNC
#define ION_FLAG_CACHED_NEEDS_SYNC	2
#endif

static inline unsigned int ion_get_flags_num_vm_elems(unsigned int flags)
{
	unsigned long vm_flags = flags & ION_FLAGS_CP_MASK;

	return (unsigned int)bitmap_weight(&vm_flags, BITS_PER_LONG);
}

int ion_populate_vm_list(unsigned long flags, unsigned int *vm_list,
			 int nelems);

int vg_ion_set_destructor(struct dma_buf *dmabuf, vg_ion_dtor_fn cb,
			  void *data);

/*
 * Upstream dma-buf replaced kmap() with the iosys_map based vmap() API.
 * The qseecom driver only needs a kernel mapping of the whole buffer, so
 * wrap the vmap/vunmap pair.
 */
static inline void *qseecom_dma_buf_vmap(struct dma_buf *dmabuf)
{
	struct iosys_map map;
	int ret;

	ret = dma_buf_vmap(dmabuf, &map);
	if (ret)
		return ERR_PTR(ret);

	return map.vaddr;
}

static inline void qseecom_dma_buf_vunmap(struct dma_buf *dmabuf, void *vaddr)
{
	struct iosys_map map = IOSYS_MAP_INIT_VADDR(vaddr);

	dma_buf_vunmap(dmabuf, &map);
}

#endif /* __QSEECOM_ION_KERNEL_COMPAT_H */
