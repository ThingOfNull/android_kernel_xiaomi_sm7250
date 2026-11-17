/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal legacy /dev/ion front-end for the downstream qseecom userspace
 * (libion / libQSEEComAPI). Buffers are backed by qcom_tzmem so that they
 * are physically contiguous and accessible to the TEE through an SHM
 * bridge, mirroring the downstream "qsecom" ION heap.
 */
#ifndef __QSEECOM_ION_SHIM_H
#define __QSEECOM_ION_SHIM_H

#include <linux/types.h>

struct dma_buf;

int vg_ion_init(void);
void vg_ion_exit(void);

/*
 * Returns the ION flags recorded at allocation time for buffers exported
 * by this shim. Returns -ENOENT for buffers from other exporters.
 */
int vg_ion_get_flags(struct dma_buf *dmabuf, unsigned long *flags);

/*
 * Downstream dma-buf extension: run @cb when the buffer is released.
 * Only supported for buffers exported by this shim.
 */
typedef int (*vg_ion_dtor_fn)(struct dma_buf *dmabuf, void *data);
int vg_ion_set_destructor(struct dma_buf *dmabuf, vg_ion_dtor_fn cb,
			  void *data);

#endif /* __QSEECOM_ION_SHIM_H */
