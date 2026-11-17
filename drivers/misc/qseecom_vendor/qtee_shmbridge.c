// SPDX-License-Identifier: GPL-2.0-only
/*
 * qtee_shmbridge compatibility layer for the downstream qseecom driver,
 * implemented on top of the upstream qcom_tzmem allocator.
 *
 * The downstream driver uses qtee_shmbridge_allocate_shm()/free_shm() for
 * buffers handed to the TEE and registers memory ranges as SHM bridges.
 * Upstream qcom_tzmem already provides the same guarantees (physically
 * contiguous, non-cached memory, registered as SHM bridge when the
 * platform supports it since QCOM_TZMEM_MODE_SHMBRIDGE is selected), so
 * the helpers below simply wrap it.
 */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/types.h>

#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>

#include "qtee_shmbridge.h"
#include "qseecomi.h"

/* Upper bound for buffers shared with the TEE (TA images and requests). */
#define QTEE_SHM_POOL_MAX_SIZE	(64 * SZ_1M)

#define SHM_NUM_VM_SHIFT	9
#define SHM_VM_MASK		0xFFFF
#define SHM_PERM_MASK		0x7
#define VM_BITS			16
#define PERM_BITS		3
#define MAXSHMVMS		4

struct qtee_bridge_entry {
	struct list_head list;
	phys_addr_t paddr;
	size_t size;
	u64 handle;
};

static LIST_HEAD(qtee_bridge_list);
static DEFINE_MUTEX(qtee_bridge_lock);
static struct qcom_tzmem_pool *qtee_tz_pool;
static DEFINE_MUTEX(qtee_pool_lock);

static struct qcom_tzmem_pool *qtee_get_pool(void)
{
	struct qcom_tzmem_pool_config cfg = {
		.policy = QCOM_TZMEM_POLICY_ON_DEMAND,
		.max_size = QTEE_SHM_POOL_MAX_SIZE,
	};
	struct qcom_tzmem_pool *pool;

	mutex_lock(&qtee_pool_lock);
	if (!qtee_tz_pool) {
		pool = qcom_tzmem_pool_new(&cfg);
		if (IS_ERR(pool))
			qtee_tz_pool = ERR_PTR(-ENOMEM);
		else
			qtee_tz_pool = pool;
	}
	pool = qtee_tz_pool;
	mutex_unlock(&qtee_pool_lock);

	return IS_ERR(pool) ? NULL : pool;
}

bool qtee_shmbridge_is_enabled(void)
{
	/*
	 * qcom_tzmem itself decides whether the SHM bridge can be enabled;
	 * a failed bridge creation is reported by qcom_tzmem at alloc time.
	 */
	return true;
}

int32_t qtee_shmbridge_query(phys_addr_t paddr)
{
	struct qtee_bridge_entry *e;

	mutex_lock(&qtee_bridge_lock);
	list_for_each_entry(e, &qtee_bridge_list, list) {
		if (paddr >= e->paddr && paddr < e->paddr + e->size) {
			mutex_unlock(&qtee_bridge_lock);
			return 0;
		}
	}
	mutex_unlock(&qtee_bridge_lock);

	return -ENOENT;
}

int32_t qtee_shmbridge_register(phys_addr_t paddr, size_t size,
				uint32_t *ns_vmid_list, uint32_t *ns_vm_perm_list,
				uint32_t ns_vmid_num, uint32_t tz_perm,
				uint64_t *handle)
{
	struct qtee_bridge_entry *entry;
	u64 ns_perms = 0, ns_vmids = 0, h = 0;
	int ret, i;

	if (!handle || !ns_vmid_list || !ns_vm_perm_list ||
	    ns_vmid_num > MAXSHMVMS)
		return -EINVAL;

	if (!size)
		return -EINVAL;

	if (!qtee_shmbridge_query(paddr))
		return -EEXIST;

	for (i = 0; i < ns_vmid_num; i++) {
		ns_perms = (ns_perms << PERM_BITS) |
			   (ns_vm_perm_list[i] & SHM_PERM_MASK);
		ns_vmids = (ns_vmids << VM_BITS) |
			   (ns_vmid_list[i] & SHM_VM_MASK);
	}

	ret = qcom_scm_shm_bridge_create(paddr | ns_perms,
					 paddr | (u64)tz_perm,
					 size | ((u64)ns_vmid_num << SHM_NUM_VM_SHIFT),
					 ns_vmids, &h);
	if (ret)
		return ret;

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry) {
		qcom_scm_shm_bridge_delete(h);
		return -ENOMEM;
	}

	entry->paddr = paddr;
	entry->size = size;
	entry->handle = h;

	mutex_lock(&qtee_bridge_lock);
	list_add_tail(&entry->list, &qtee_bridge_list);
	mutex_unlock(&qtee_bridge_lock);

	*handle = h;
	return 0;
}

int32_t qtee_shmbridge_deregister(uint64_t handle)
{
	struct qtee_bridge_entry *e, *tmp;
	int ret = 0;

	mutex_lock(&qtee_bridge_lock);
	list_for_each_entry_safe(e, tmp, &qtee_bridge_list, list) {
		if (e->handle == handle) {
			list_del(&e->list);
			kfree(e);
			break;
		}
	}
	mutex_unlock(&qtee_bridge_lock);

	ret = qcom_scm_shm_bridge_delete(handle);

	return ret;
}

int32_t qtee_shmbridge_allocate_shm(size_t size, struct qtee_shm *shm)
{
	struct qcom_tzmem_pool *pool = qtee_get_pool();
	void *ptr;

	if (!shm)
		return -EINVAL;

	ptr = qcom_tzmem_alloc(pool, size, GFP_KERNEL);
	if (!ptr)
		return -ENOMEM;

	shm->vaddr = ptr;
	shm->paddr = qcom_tzmem_to_phys(ptr);
	shm->size = size;

	return 0;
}

void qtee_shmbridge_free_shm(struct qtee_shm *shm)
{
	if (!shm || !shm->vaddr)
		return;

	qcom_tzmem_free(shm->vaddr);
	shm->vaddr = NULL;
	shm->paddr = 0;
	shm->size = 0;
}
