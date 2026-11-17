// SPDX-License-Identifier: GPL-2.0-only
/*
 * Legacy /dev/ion front-end backed by qcom_tzmem.
 *
 * The vendor keymaster/qseecom userspace (libion + libQSEEComAPI) allocates
 * its shared buffers through /dev/ion and hands the resulting dma-buf fds
 * to /dev/qseecom. There is no ION in the upstream kernel, so this shim
 * implements the small subset of the legacy ABI that libion uses
 * (ION_IOC_NEW_ALLOC / ION_IOC_ABI_VERSION / ION_IOC_HEAP_QUERY) on top of
 * qcom_tzmem, which gives us physically contiguous memory that is already
 * registered with the TEE through an SHM bridge.
 */

#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/fdtable.h>
#include <linux/ioctl.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#include <linux/firmware/qcom/qcom_tzmem.h>

#include "ion_shim.h"

#define VG_ION_POOL_MAX_SIZE	(64 * SZ_1M)

#define ION_IOC_MAGIC		'I'

struct vg_ion_new_allocation_data {
	__u64 len;
	__u32 heap_id_mask;
	__u32 flags;
	__u32 fd;
	__u32 unused;
};

#define MAX_HEAP_NAME 32
struct vg_ion_heap_data {
	char name[MAX_HEAP_NAME];
	__u32 type;
	__u32 heap_id;
	__u32 reserved0;
	__u32 reserved1;
	__u32 reserved2;
};

struct vg_ion_heap_query {
	__u32 cnt;
	__u32 reserved0;
	__u64 heaps;
	__u32 reserved1;
	__u32 reserved2;
};

struct vg_ion_handle_data {
	int handle;
};

#define ION_IOC_NEW_ALLOC \
	_IOWR(ION_IOC_MAGIC, 0, struct vg_ion_new_allocation_data)
#define ION_IOC_FREE \
	_IOWR(ION_IOC_MAGIC, 1, struct vg_ion_handle_data)
#define ION_IOC_HEAP_QUERY \
	_IOWR(ION_IOC_MAGIC, 8, struct vg_ion_heap_query)
#define ION_IOC_ABI_VERSION \
	_IOR(ION_IOC_MAGIC, 9, __u32)

#define VG_ION_ABI_VERSION_MODULAR_HEAPS 2

struct vg_ion_buffer {
	struct dma_buf *dmabuf;
	void *vaddr;
	phys_addr_t paddr;
	size_t size;
	unsigned long flags;
	int vmap_cnt;
	vg_ion_dtor_fn dtor;
	void *dtor_data;
};

static struct qcom_tzmem_pool *vg_ion_pool;
static DEFINE_MUTEX(vg_ion_pool_lock);

static struct qcom_tzmem_pool *vg_ion_get_pool(void)
{
	struct qcom_tzmem_pool_config cfg = {
		/*
		 * STATIC policy: allocate the whole pool once, at first use,
		 * instead of growing it on demand.  Runtime growth calls
		 * dma_alloc_coherent() + qcom_scm_shm_bridge_create(), i.e.
		 * an SCM call into the TEE.  When the TEE is itself blocked
		 * waiting for qseecomd to service an RPMB request, that SCM
		 * call can never complete: qseecomd cannot allocate the SHM
		 * it needs, cannot answer the TEE, and the whole system goes
		 * silent (observed at t≈26-28 s, 2026-11-17).
		 */
		.policy = QCOM_TZMEM_POLICY_STATIC,
		.initial_size = VG_ION_POOL_MAX_SIZE,
		.max_size = VG_ION_POOL_MAX_SIZE,
	};
	struct qcom_tzmem_pool *pool;

	mutex_lock(&vg_ion_pool_lock);
	if (!vg_ion_pool) {
		pool = qcom_tzmem_pool_new(&cfg);
		if (IS_ERR(pool))
			vg_ion_pool = ERR_PTR(-ENOMEM);
		else
			vg_ion_pool = pool;
	}
	pool = vg_ion_pool;
	mutex_unlock(&vg_ion_pool_lock);

	return IS_ERR(pool) ? NULL : pool;
}

static int vg_ion_attach(struct dma_buf *dmabuf,
			 struct dma_buf_attachment *attachment)
{
	struct vg_ion_buffer *buf = dmabuf->priv;
	struct sg_table *table;
	int ret;

	table = kzalloc(sizeof(*table), GFP_KERNEL);
	if (!table)
		return -ENOMEM;

	ret = sg_alloc_table(table, 1, GFP_KERNEL);
	if (ret) {
		kfree(table);
		return ret;
	}

	/*
	 * Importers that build their own IOMMU mappings (e.g. msm_gpu) walk
	 * sg->length/sg_phys(), so the entry needs a real page with a length.
	 * qcom_tzmem memory is not guaranteed to be in the linear map, so
	 * virt_to_page() cannot be used here, but the buffer comes from
	 * dma_alloc_coherent() and is physically contiguous, which makes
	 * pfn_to_page(PHYS_PFN(paddr)) valid.  Keep the DMA address/length
	 * populated as well for importers that consume the DMA view.
	 */
	sg_set_page(table->sgl, pfn_to_page(PHYS_PFN(buf->paddr)), buf->size, 0);
	sg_dma_address(table->sgl) = buf->paddr;
	sg_dma_len(table->sgl) = buf->size;
	pr_debug("vgion attach: buf=%zu paddr=%pa sg_len=%#x page=%px\n",
		 buf->size, &buf->paddr, table->sgl->length,
		 sg_page(table->sgl));

	attachment->priv = table;

	return 0;
}

static void vg_ion_detach(struct dma_buf *dmabuf,
			  struct dma_buf_attachment *attachment)
{
	struct sg_table *table = attachment->priv;

	if (!table)
		return;

	sg_free_table(table);
	kfree(table);
	attachment->priv = NULL;
}

static struct sg_table *
vg_ion_map_dma_buf(struct dma_buf_attachment *attachment,
		   enum dma_data_direction direction)
{
	struct sg_table *table = attachment->priv;

	pr_debug("vgion map: nents=%u dma=%pad len=%u\n",
		 table->nents, &sg_dma_address(table->sgl),
		 sg_dma_len(table->sgl));

	return table;
}

static void vg_ion_unmap_dma_buf(struct dma_buf_attachment *attachment,
				 struct sg_table *table,
				 enum dma_data_direction direction)
{
	/* Nothing was mapped; the DMA address is the buffer paddr. */
}

static int vg_ion_begin_cpu_access(struct dma_buf *dmabuf,
				   enum dma_data_direction direction)
{
	/* Memory from qcom_tzmem is coherent; no cache maintenance needed. */
	return 0;
}

static int vg_ion_end_cpu_access(struct dma_buf *dmabuf,
				 enum dma_data_direction direction)
{
	return 0;
}

static int vg_ion_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct vg_ion_buffer *buf = dmabuf->priv;
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT;
	unsigned long size = vma->vm_end - vma->vm_start;
	pgprot_t prot;

	prot = pgprot_writecombine(vma->vm_page_prot);

	/*
	 * Honour the user offset and the VMA length.  Remapping the whole
	 * buffer regardless of the requested range made remap_pfn_range()
	 * walk PTEs outside the VMA; when those belonged to another mapping,
	 * remap_pte_range() hit BUG_ON(!pte_none()) (mm/memory.c:3055) and
	 * the CPU died in the oops, stalling RCU and init (vorbis decoder
	 * mmap at t=29.7s, 2026-11-16).
	 */
	if (off >= buf->size)
		return -EINVAL;
	if (size > buf->size - off)
		size = buf->size - off;
	if (!size)
		return 0;

	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);

	return remap_pfn_range(vma, vma->vm_start,
			       PHYS_PFN(buf->paddr + off), size, prot);
}

static int vg_ion_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct vg_ion_buffer *buf = dmabuf->priv;

	iosys_map_set_vaddr(map, buf->vaddr);

	return 0;
}

static void vg_ion_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	iosys_map_clear(map);
}

static void vg_ion_release(struct dma_buf *dmabuf)
{
	struct vg_ion_buffer *buf = dmabuf->priv;

	if (buf->dtor)
		buf->dtor(dmabuf, buf->dtor_data);

	qcom_tzmem_free(buf->vaddr);
	kfree(buf);
}

static const struct dma_buf_ops vg_ion_dmabuf_ops = {
	.attach = vg_ion_attach,
	.detach = vg_ion_detach,
	.map_dma_buf = vg_ion_map_dma_buf,
	.unmap_dma_buf = vg_ion_unmap_dma_buf,
	.begin_cpu_access = vg_ion_begin_cpu_access,
	.end_cpu_access = vg_ion_end_cpu_access,
	.mmap = vg_ion_mmap,
	.vmap = vg_ion_vmap,
	.vunmap = vg_ion_vunmap,
	.release = vg_ion_release,
};

int vg_ion_get_flags(struct dma_buf *dmabuf, unsigned long *flags)
{
	struct vg_ion_buffer *buf;

	if (!dmabuf || !flags || dmabuf->ops != &vg_ion_dmabuf_ops)
		return -ENOENT;

	buf = dmabuf->priv;
	*flags = buf->flags;

	return 0;
}
EXPORT_SYMBOL_GPL(vg_ion_get_flags);

int vg_ion_set_destructor(struct dma_buf *dmabuf, vg_ion_dtor_fn cb,
			  void *data)
{
	struct vg_ion_buffer *buf;

	if (!dmabuf || dmabuf->ops != &vg_ion_dmabuf_ops)
		return -ENOENT;

	buf = dmabuf->priv;
	buf->dtor = cb;
	buf->dtor_data = data;

	return 0;
}
EXPORT_SYMBOL_GPL(vg_ion_set_destructor);

static int vg_ion_alloc(size_t len, unsigned int flags, int *fd)
{
	struct vg_ion_buffer *buf;
	struct qcom_tzmem_pool *pool;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct dma_buf *dmabuf;
	void *vaddr;
	int ret;

	if (!len || !fd)
		return -EINVAL;

	pool = vg_ion_get_pool();
	if (!pool)
		return -ENOMEM;

	vaddr = qcom_tzmem_alloc(pool, PAGE_ALIGN(len), GFP_KERNEL);
	if (!vaddr)
		return -ENOMEM;

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf) {
		qcom_tzmem_free(vaddr);
		return -ENOMEM;
	}

	buf->vaddr = vaddr;
	buf->paddr = qcom_tzmem_to_phys(vaddr);
	buf->size = PAGE_ALIGN(len);
	buf->flags = flags;
	pr_debug("vgion alloc: len=%zu size=%zu vaddr=%px paddr=%pa\n",
		 len, buf->size, vaddr, &buf->paddr);

	exp_info.ops = &vg_ion_dmabuf_ops;
	exp_info.size = buf->size;
	exp_info.flags = O_RDWR;
	exp_info.priv = buf;

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		qcom_tzmem_free(vaddr);
		kfree(buf);
		return ret;
	}

	buf->dmabuf = dmabuf;
	*fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	if (*fd < 0) {
		dma_buf_put(dmabuf);
		return *fd;
	}

	return 0;
}

static long vg_ion_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	struct vg_ion_new_allocation_data alloc;
	struct vg_ion_heap_query query;
	__u32 version = VG_ION_ABI_VERSION_MODULAR_HEAPS;
	int fd, ret;

	switch (cmd) {
	case ION_IOC_NEW_ALLOC:
		if (copy_from_user(&alloc, uarg, sizeof(alloc)))
			return -EFAULT;

		ret = vg_ion_alloc(alloc.len, alloc.flags, &fd);
		if (ret)
			return ret;

		alloc.fd = fd;
		alloc.unused = 0;
		if (copy_to_user(uarg, &alloc, sizeof(alloc))) {
			close_fd(fd);
			return -EFAULT;
		}
		return 0;

	case ION_IOC_ABI_VERSION:
		if (copy_to_user(uarg, &version, sizeof(version)))
			return -EFAULT;
		return 0;

	case ION_IOC_HEAP_QUERY:
		if (copy_from_user(&query, uarg, sizeof(query)))
			return -EFAULT;
		/* No discrete heaps are advertised by this shim. */
		query.cnt = 0;
		if (copy_to_user(uarg, &query, sizeof(query)))
			return -EFAULT;
		return 0;

	case ION_IOC_FREE:
		/*
		 * Not implemented: libion probes this ioctl to tell legacy
		 * from modular-heap ION. ENOTTY selects the modular path,
		 * which is the one implemented here.
		 */
		return -ENOTTY;

	default:
		return -ENOTTY;
	}
}

static const struct file_operations vg_ion_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = vg_ion_ioctl,
	.compat_ioctl = vg_ion_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice vg_ion_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &vg_ion_fops,
	.mode = 0666,
};

int vg_ion_init(void)
{
	return misc_register(&vg_ion_misc);
}

void vg_ion_exit(void)
{
	misc_deregister(&vg_ion_misc);
}

static int __init vg_ion_modinit(void)
{
	return vg_ion_init();
}

static void __exit vg_ion_modexit(void)
{
	vg_ion_exit();
}

module_init(vg_ion_modinit);
module_exit(vg_ion_modexit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Legacy /dev/ion front-end backed by qcom_tzmem");
