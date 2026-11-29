// SPDX-License-Identifier: GPL-2.0
/*
 * VLOG262: periodic kernel-log snapshot into the misc partition.
 *
 * Ported from the 5.10 vangogh tree (drivers/soc/qcom/smem.c, V262/V271).
 * Hard resets on vangogh clear DDR, so ramoops/pstore cannot survive them.
 * Instead this writes the printk ring to the misc partition at offset
 * 64 KiB (the BCB only uses the first 2 KiB) every few seconds.  A recovery
 * boot can then read it back with tools/vlog.py.
 *
 * Format: "VLOG262\0" at offset 0, little-endian u64 length at offset 8,
 * log text from offset 16.  vangogh.dump=<first_ms>,<interval_ms> sets the
 * cadence; without the parameter 20 s / 30 s is used.
 */

#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/crc32.h>
#include <linux/dcache.h>
#include <linux/delay.h>
#include <linux/device/class.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <asm/ptrace.h>

#define VLOG_MISC_LABEL		"misc"
#define VLOG_MISC_OFFSET	(64 * 1024)
#define VLOG_MISC_BLOCK		4096
#define VLOG_LOG_MAX		(1 * 1024 * 1024)
#define VLOG_RUNS_MAX		20

/*
 * bdev_release() is the counterpart of bdev_file_open_by_dev() but only
 * declared in block/blk.h in this tree; this driver is built in, so link
 * against it directly instead of pulling in an internal block header.
 */
void bdev_release(struct file *bdev_file);

static char *vlog_buf;
static size_t vlog_len;
static struct delayed_work vlog_dwork;
static struct workqueue_struct *vlog_wq;
/* Skip a periodic misc write when the snapshot is byte-identical to the last
 * one written: the log is unchanged, so the sync write would only wear the
 * eMMC.  crc32 over the snapshot detects this even after the ring wrapped. */
static size_t vlog_last_len;
static u32 vlog_last_crc;
static bool vlog_have_last;
static unsigned int vlog_runs;
static unsigned int vlog_first_ms = 20000;
static unsigned int vlog_interval_ms = 30000;
static unsigned int vlog_runs_max = VLOG_RUNS_MAX;
static DEFINE_MUTEX(vlog_lock);

/* vangogh bring-up: single switch for the SELinux/property diagnostics that
 * are compiled all over the tree.  Off by default; add vg.diag to the kernel
 * cmdline to enable the VGPROP/VGPEER/VGCTX/V73AV/VGOPEN/VGMNT output. */
bool vg_diag_enabled;
EXPORT_SYMBOL_GPL(vg_diag_enabled);

static int __init vg_diag_setup(char *str)
{
	vg_diag_enabled = true;
	return 0;
}
early_param("vg.diag", vg_diag_setup);

static int __init vlog_timing_setup(char *str)
{
	unsigned int first, interval;

	if (str && sscanf(str, "%u,%u", &first, &interval) == 2) {
		vlog_first_ms = first;
		vlog_interval_ms = interval;
	}
	return 0;
}
early_param("vangogh.dump", vlog_timing_setup);

static int __init vlog_runs_setup(char *str)
{
	unsigned int n;

	if (str && sscanf(str, "%u", &n) == 1)
		vlog_runs_max = n;
	return 0;
}
early_param("vangogh.runs", vlog_runs_setup);

/*
 * Match by GPT partition label, not by "sda11": the six UFS LUNs are scanned
 * asynchronously, so sdX letters are not stable across boots and a fixed
 * "sda11" can resolve to another LUN's partition 11 (sde11 = limits).
 */
static int vlog_match_label(struct device *dev, const void *data)
{
	struct block_device *bdev = dev_to_bdev(dev);

	return bdev->bd_meta_info && !strcmp(bdev->bd_meta_info->volname, data);
}

static dev_t vlog_find_misc(void)
{
	static bool reported;
	struct device *d;
	dev_t devt = 0;

	d = class_find_device(&block_class, NULL, VLOG_MISC_LABEL,
			      vlog_match_label);
	if (d) {
		devt = d->devt;
		if (!reported) {
			pr_emerg("VLOG: misc label -> %s (%u:%u)\n", dev_name(d),
				 MAJOR(devt), MINOR(devt));
			reported = true;
		}
		put_device(d);
	}
	return devt;
}

static void vlog_capture(void)
{
	struct kmsg_dump_iter iter;
	size_t len;

	if (!vlog_buf)
		return;

	/* kmsg_dump_get_buffer() fills the buffer with the newest records that
	 * fit, which is what a crash post-mortem needs; walking lines from the
	 * start kept only the first VLOG_LOG_MAX bytes after boot. */
	kmsg_dump_rewind(&iter);
	len = 0;
	if (!kmsg_dump_get_buffer(&iter, true, vlog_buf, VLOG_LOG_MAX, &len))
		len = 0;
	vlog_len = len;
}

static void vlog_write_misc(bool force)
{
	struct file *bdev_file;
	struct block_device *bdev;
	struct buffer_head *bh;
	dev_t devt;
	size_t total, off, blk;
	u32 crc;

	if (!vlog_buf || !vlog_len) {
		pr_debug("VLOG: nothing to dump (buf=%d len=%zu)\n",
			 !!vlog_buf, vlog_len);
		return;
	}

	total = min_t(size_t, vlog_len, VLOG_LOG_MAX);
	crc = crc32(0, vlog_buf, total);
	if (!force && vlog_have_last && total == vlog_last_len &&
	    crc == vlog_last_crc) {
		pr_debug("VLOG: snapshot unchanged (%zu bytes), skip write\n",
			 total);
		return;
	}

	devt = vlog_find_misc();
	if (!devt) {
		pr_emerg("VLOG: misc partition label %s not found\n", VLOG_MISC_LABEL);
		return;
	}

	bdev_file = bdev_file_open_by_dev(devt, BLK_OPEN_READ | BLK_OPEN_WRITE,
					  NULL, NULL);
	if (IS_ERR(bdev_file)) {
		pr_emerg("VLOG: bdev open failed %ld\n", PTR_ERR(bdev_file));
		return;
	}
	bdev = file_bdev(bdev_file);

	blk = VLOG_MISC_OFFSET / VLOG_MISC_BLOCK;

	bh = __getblk(bdev, blk, VLOG_MISC_BLOCK);
	if (!bh)
		goto out_close;
	memset(bh->b_data, 0, VLOG_MISC_BLOCK);
	memcpy(bh->b_data, "VLOG262", 8);
	memcpy(bh->b_data + 8, &total, sizeof(total));
	off = min_t(size_t, VLOG_MISC_BLOCK - 16, total);
	memcpy(bh->b_data + 16, vlog_buf, off);
	set_buffer_uptodate(bh);
	mark_buffer_dirty(bh);
	sync_dirty_buffer(bh);
	brelse(bh);

	blk++;
	while (off < total) {
		size_t n = min_t(size_t, VLOG_MISC_BLOCK, total - off);

		bh = __getblk(bdev, blk++, VLOG_MISC_BLOCK);
		if (!bh)
			break;
		memset(bh->b_data, 0, VLOG_MISC_BLOCK);
		memcpy(bh->b_data, vlog_buf + off, n);
		set_buffer_uptodate(bh);
		mark_buffer_dirty(bh);
		sync_dirty_buffer(bh);
		brelse(bh);
		off += n;
	}
	blkdev_issue_flush(bdev);
	vlog_last_len = total;
	vlog_last_crc = crc;
	vlog_have_last = true;
	pr_info("VLOG: dumped %zu bytes of kmsg to misc\n", total);

out_close:
	bdev_release(bdev_file);
}

static void vlog_dump_fn(struct work_struct *work)
{
	mutex_lock(&vlog_lock);
	vlog_capture();
	vlog_write_misc(false);
	mutex_unlock(&vlog_lock);

	if (vlog_runs < vlog_runs_max) {
		vlog_runs++;
		queue_delayed_work(vlog_wq, &vlog_dwork,
				   msecs_to_jiffies(vlog_interval_ms));
	}
}

static int vlog_reboot_notifier(struct notifier_block *nb,
				unsigned long action, void *data)
{
	if (action != SYS_RESTART)
		return NOTIFY_DONE;

	pr_emerg("VLOG: software reboot requested (%s), dumping kmsg\n",
		 data ? (char *)data : "?");
	mutex_lock(&vlog_lock);
	vlog_capture();
	vlog_write_misc(true);
	mutex_unlock(&vlog_lock);
	return NOTIFY_DONE;
}

static struct notifier_block vlog_reboot_nb = {
	.notifier_call = vlog_reboot_notifier,
};

/*
 * Panic/oops context: other CPUs are stopped and printk is in its atomic
 * state, so this is best effort.  Snapshot the ring (plain memcpy, safe)
 * and try the misc write; if the block layer cannot be used here the reset
 * still leaves the last periodic snapshot behind.
 */
static void vlog_panic_dump(struct kmsg_dumper *dumper,
			    struct kmsg_dump_detail *detail)
{
	if (detail->reason == KMSG_DUMP_UNDEF)
		return;

	vlog_capture();
	/*
	 * The misc write goes through the buffer cache (__getblk), which
	 * BUG()s with IRQs off.  An oops in IRQ-off context (cdsp2, 2026-11-24)
	 * turned that into a second BUG and a hard lockup on CPU3, so neither
	 * restart timer ever ran.  Only write when it is legal; otherwise the
	 * last periodic snapshot stays in misc.
	 */
	if (irqs_disabled() || in_atomic())
		return;
	vlog_write_misc(true);
}

static struct kmsg_dumper vlog_dumper = {
	.max_reason = KMSG_DUMP_MAX,
};

/*
 * vangogh bring-up: dump scheduler state a few seconds after boot so a
 * userspace boot stall can be diagnosed without a working shell.
 * vangogh.tasks=<first_ms>,<interval_ms>,<runs>
 *
 * Prints a compact inventory of early userland tasks, then the full kernel
 * stack of init (all its threads) and of vdc/vold/adbd if present, plus the
 * APSS watchdog registers (0x17c10000, APCS timer layout) so we can tell
 * whether the hardware watchdog is armed and being fed.
 */
static unsigned int vg_task_first_ms;
static unsigned int vg_task_interval_ms;
static unsigned int vg_task_runs_max;
static unsigned int vg_task_runs_done;
static struct delayed_work vg_task_dwork;

static int __init vg_tasks_setup(char *str)
{
	unsigned int first, interval, runs;

	if (str && sscanf(str, "%u,%u,%u", &first, &interval, &runs) == 3) {
		vg_task_first_ms = first;
		vg_task_interval_ms = interval;
		vg_task_runs_max = runs;
	}
	return 0;
}
early_param("vangogh.tasks", vg_tasks_setup);

/*
 * Does the policy that init loaded know the property types the userspace
 * property service is asking about?  libselinux fails a property check with
 * "SELinux permission check failed" when it cannot turn the context string
 * into a SID, and that failure never reaches the /sys/fs/selinux/access
 * node, which is why no AV query shows up in the logs.
 */
static void vg_dump_selinux_types(void)
{
	static const char *const contexts[] = {
		"u:object_r:bootloader_prop:s0",
		"u:object_r:default_prop:s0",
		"u:object_r:cold_boot_done_prop:s0",
		"u:object_r:init_service_status_private_prop:s0",
		"u:object_r:gsid_prop:s0",
		"u:object_r:init_perf_lsm_hooks_prop:s0",
	};
	extern int security_context_str_to_sid(const char *scontext, u32 *sid,
					       gfp_t gfp_flags);
	int i;

	for (i = 0; i < ARRAY_SIZE(contexts); i++) {
		u32 sid = 0;
		int rc = security_context_str_to_sid(contexts[i], &sid,
						     GFP_KERNEL);

		pr_info("VGCTX: %s rc=%d sid=%u\n", contexts[i], rc, sid);
	}
}

static void vg_dump_wdt(void)
{
	void __iomem *base = ioremap(0x17c10000, 0x1000);
	u32 rst, en, sts, bark, bite;

	if (!base) {
		pr_info("VGTASK: wdt ioremap failed\n");
		return;
	}
	rst = readl(base + 0x38);
	en = readl(base + 0x40);
	sts = readl(base + 0x44);
	bark = readl(base + 0x4c);
	bite = readl(base + 0x5c);
	iounmap(base);
	pr_info("VGTASK: wdt rst=%u en=%u sts=%#x bark_ticks=%u bite_ticks=%u\n",
		rst, en, sts, bark, bite);
}

/*
 * Userspace stacks hold the return addresses of the libc syscall wrapper's
 * callers; mapping each plausible word through the task's VMAs yields
 * file+offset pairs that addr2line can resolve against the on-device binary.
 */
static void vg_dump_user_stack(struct task_struct *t, struct mm_struct *mm,
			       struct pt_regs *regs)
{
	unsigned long sp = regs->sp;
	int i;

	for (i = 0; i < 24; i++) {
		unsigned long v = 0, off;
		struct vm_area_struct *vma;

		if (access_process_vm(t, sp + i * 8, &v, sizeof(v), 0) !=
		    sizeof(v))
			break;
		if (v < 0x1000)
			continue;
		mmap_read_lock(mm);
		vma = find_vma(mm, v);
		if (vma && vma->vm_file && (vma->vm_flags & VM_EXEC)) {
			off = v - vma->vm_start +
			      ((unsigned long)vma->vm_pgoff << PAGE_SHIFT);
			pr_info("VGTASK: ustack pid=%d idx=%d val=%#lx file=%s off=%#lx\n",
				t->pid, i, v,
				vma->vm_file->f_path.dentry->d_name.name, off);
		}
		mmap_read_unlock(mm);
	}
}

static void vg_dump_user_argv(struct task_struct *t, struct mm_struct *mm)
{
	char buf[256];
	int n, i;

	if (!mm->arg_start || mm->arg_end <= mm->arg_start)
		return;
	n = access_process_vm(t, mm->arg_start, buf, sizeof(buf) - 1, 0);
	if (n <= 0)
		return;
	buf[n] = '\0';
	for (i = 0; i < n; i++)
		if (!buf[i])
			buf[i] = ' ';
	pr_info("VGTASK: argv pid=%d [%s]\n", t->pid, buf);
}

/* Which fds the blocked task holds: a single polled fd is usually a socket. */
static void vg_dump_files(struct task_struct *t)
{
	char buf[128];
	unsigned int fd = 0;
	struct file *f;

	while ((f = fget_task_next(t, &fd))) {
		const char *p = d_path(&f->f_path, buf, sizeof(buf));

		pr_info("VGTASK: fd pid=%d fd=%u path=%s mode=%#x flags=%#x\n",
			t->pid, fd, IS_ERR(p) ? "?" : p, f->f_mode,
			f->f_flags);
		fput(f);
		fd++;
	}
}

/* Raw record words plus the surrounding page text: shows whether a hit is a
 * real prop_info (serial + value) and which properties were added nearby. */
static void vg_dump_rec_hex(struct task_struct *t, unsigned long rec,
			    size_t hitoff, int n, char *buf)
{
	u32 w[8] = {0};
	char line[129];
	size_t start = hitoff > 128 ? hitoff - 128 : 0;
	size_t end = min_t(size_t, (size_t)n, hitoff + 384);
	size_t i;
	int j = 0;

	access_process_vm(t, rec, w, sizeof(w), 0);
	pr_info("VGTASK: rec pid=%d addr=%#lx %08x %08x %08x %08x %08x %08x %08x %08x\n",
		t->pid, rec, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
	{
		u32 pre[8] = {0}, post[16] = {0};
		unsigned long name = rec + 96;

		access_process_vm(t, name - 32, pre, sizeof(pre), 0);
		access_process_vm(t, name, post, sizeof(post), 0);
		pr_info("VGTASK: hexpre pid=%d %08x %08x %08x %08x %08x %08x %08x %08x\n",
			t->pid, pre[0], pre[1], pre[2], pre[3], pre[4], pre[5],
			pre[6], pre[7]);
		pr_info("VGTASK: hexpost pid=%d %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
			t->pid, post[0], post[1], post[2], post[3], post[4],
			post[5], post[6], post[7], post[8], post[9], post[10],
			post[11], post[12], post[13], post[14], post[15]);
	}

	for (i = start; i < end; i++) {
		char c = buf[i];

		if (c < 0x20 || c > 0x7e)
			c = ' ';
		line[j++] = c;
		if (j == 128) {
			line[j] = '\0';
			pr_info("VGTASK: text pid=%d [%s]\n", t->pid, line);
			j = 0;
		}
	}
	if (j) {
		line[j] = '\0';
		pr_info("VGTASK: text pid=%d [%s]\n", t->pid, line);
	}
}

/*
 * Dump init's serialized property_info (the property->context trie) to misc
 * at 3.5 MiB so it can be parsed offline: it decides whether a property name
 * resolves to a target context at all, and a missing entry makes
 * CheckMacPerms() fail without ever asking the kernel.
 */
#define VG_SER_OFFSET	(3584 * 1024)
#define VG_SER_MAX	(384 * 1024)

static void vg_dump_serinfo(struct task_struct *t, struct mm_struct *mm)
{
	VMA_ITERATOR(vmi, mm, 0);
	struct vm_area_struct *vma;
	unsigned long cand[8], cand_end[8];
	int ncand = 0, i;
	unsigned long start = 0, end = 0;
	struct file *bdev_file;
	struct block_device *bdev;
	struct buffer_head *bh;
	dev_t devt;
	unsigned long addr, off;
	size_t total, done = 0;
	char *vbuf;

	mmap_read_lock(mm);
	for_each_vma(vmi, vma) {
		if (ncand >= 8)
			break;
		if (!vma->vm_file ||
		    strcmp(vma->vm_file->f_path.dentry->d_name.name,
			   "property_info"))
			continue;
		cand[ncand] = vma->vm_start;
		cand_end[ncand] = vma->vm_end;
		ncand++;
	}
	mmap_read_unlock(mm);

	for (i = 0; i < ncand; i++) {
		u32 hdr[6] = {0};

		access_process_vm(t, cand[i], hdr, sizeof(hdr), 0);
		pr_info("VGCTX: candidate %#lx-%#lx ver=%u min=%u size=%u ctx=%#x\n",
			cand[i], cand_end[i], hdr[0], hdr[1], hdr[2], hdr[3]);
		if (!start && hdr[2] && hdr[2] <= (cand_end[i] - cand[i])) {
			start = cand[i];
			end = cand_end[i];
		}
	}

	if (!start) {
		pr_info("VGCTX: property_info vma not found\n");
		return;
	}

	total = min_t(size_t, end - start, VG_SER_MAX);
	vbuf = vmalloc(total);
	if (!vbuf)
		return;

	for (addr = start, off = 0; off < total; addr += 4096) {
		int n = access_process_vm(t, addr, vbuf + off, 4096, 0);

		if (n <= 0)
			break;
		off += n;
	}
	done = off;
	pr_info("VGCTX: property_info vma %#lx-%#lx dumped %zu bytes\n",
		start, end, done);
	if (!done)
		goto out;

	devt = vlog_find_misc();
	if (!devt) {
		pr_info("VGCTX: misc not found\n");
		goto out;
	}
	bdev_file = bdev_file_open_by_dev(devt, BLK_OPEN_READ | BLK_OPEN_WRITE,
					  NULL, NULL);
	if (IS_ERR(bdev_file))
		goto out;
	bdev = file_bdev(bdev_file);

	/* header block: magic + length */
	bh = __getblk(bdev, VG_SER_OFFSET / VLOG_MISC_BLOCK, VLOG_MISC_BLOCK);
	if (!bh)
		goto close;
	memset(bh->b_data, 0, VLOG_MISC_BLOCK);
	memcpy(bh->b_data, "VGPSER01", 8);
	memcpy(bh->b_data + 8, &done, sizeof(done));
	set_buffer_uptodate(bh);
	mark_buffer_dirty(bh);
	sync_dirty_buffer(bh);
	brelse(bh);

	off = 0;
	while (off < done) {
		size_t n = min_t(size_t, VLOG_MISC_BLOCK, done - off);

		bh = __getblk(bdev, VG_SER_OFFSET / VLOG_MISC_BLOCK + 1 +
				   off / VLOG_MISC_BLOCK, VLOG_MISC_BLOCK);
		if (!bh)
			break;
		memset(bh->b_data, 0, VLOG_MISC_BLOCK);
		memcpy(bh->b_data, vbuf + off, n);
		set_buffer_uptodate(bh);
		mark_buffer_dirty(bh);
		sync_dirty_buffer(bh);
		brelse(bh);
		off += n;
	}
	blkdev_issue_flush(bdev);
	pr_info("VGCTX: property_info written to misc at %#x\n", VG_SER_OFFSET);
close:
	bdev_release(bdev_file);
out:
	vfree(vbuf);
}

/* Plain byte search: the property area is full of NULs, so strnstr stops
 * at the first one and never reaches the names. */
static char *vg_memfind(char *hay, size_t hlen, const char *needle, size_t nlen)
{
	size_t i;

	if (!nlen || nlen > hlen)
		return NULL;
	for (i = 0; i + nlen <= hlen; i++)
		if (!memcmp(hay + i, needle, nlen))
			return hay + i;
	return NULL;
}

/*
 * Read the property area of init: every prop_info record is 96 bytes,
 * serial at 0, value[92] at 4, name[] at 96.  Scanning the mappings whose
 * file name ends in "_prop:s0" and printing the value of a few names tells
 * us whether ueventd's SetProperty("ro.cold_boot_done", "true") landed.
 */
static void vg_dump_props(struct task_struct *t, struct mm_struct *mm)
{
	static const char *const needles[] = {
		"ro.cold_boot_done",
		"ro.boottime.init.cold_boot_wait",
		"ro.boot.console",
	};
#define VG_MAX_AREAS 512
	unsigned long *starts, *ends;
	char (*names)[40];
	int nv = 0, i, k, shown = 0;
	static bool list_printed;
	VMA_ITERATOR(vmi, mm, 0);
	struct vm_area_struct *vma;
	char *buf;

	starts = kmalloc_array(VG_MAX_AREAS, sizeof(*starts), GFP_KERNEL);
	ends = kmalloc_array(VG_MAX_AREAS, sizeof(*ends), GFP_KERNEL);
	names = kmalloc_array(VG_MAX_AREAS, sizeof(*names), GFP_KERNEL);
	buf = kmalloc(4096 + 128, GFP_KERNEL);
	if (!starts || !ends || !names || !buf)
		goto out;

	mmap_read_lock(mm);
	for_each_vma(vmi, vma) {
		const char *nm = "anon";

		if (vma->vm_file) {
			nm = vma->vm_file->f_path.dentry->d_name.name;
			if (shown < 8) {
				pr_info("VGTASK: vma pid=%d %#lx-%#lx fl=%#lx file=%s\n",
					t->pid, vma->vm_start, vma->vm_end,
					vma->vm_flags, nm);
				shown++;
			}
		}
		/*
		 * Property areas are file-backed under /dev/__properties__ and
		 * named after their SELinux class.  Anything else (init's heap
		 * included) holds userland copies of the strings, not records.
		 */
		if (nv >= VG_MAX_AREAS || !vma->vm_file ||
		    !strstr(nm, "_prop:s0"))
			continue;
		starts[nv] = vma->vm_start;
		ends[nv] = vma->vm_end;
		strscpy(names[nv], nm, sizeof(names[nv]));
		nv++;
	}
	mmap_read_unlock(mm);

	pr_info("VGTASK: vmas pid=%d prop_areas=%d\n", t->pid, nv);
	if (!nv)
		goto out;

	if (!list_printed) {
		list_printed = true;
		for (i = 0; i < nv; i++)
			pr_info("VGTASK: arealist %d %s %#lx-%#lx\n", i,
				names[i], starts[i], ends[i]);
	}

	for (i = 0; i < nv; i++) {
		unsigned long addr;
		u32 used = 0;

		/* Empty areas only hold the root trie node + dirty backup. */
		if (access_process_vm(t, starts[i], &used, sizeof(used), 0) !=
		    sizeof(used))
			continue;
		if (used <= 112)
			continue;

		for (addr = starts[i]; addr < ends[i]; addr += 4096) {
			int n = access_process_vm(t, addr, buf, 4096 + 128, 0);

			if (n <= 0)
				break;
			for (k = 0; k < ARRAY_SIZE(needles); k++) {
				char *hit = NULL;
				int nl = strlen(needles[k]);
				size_t off = 0;

				while (off + nl <= (size_t)n &&
				       (hit = vg_memfind(buf + off, n - off,
							 needles[k], nl))) {
					unsigned long rec =
						addr + (hit - buf) - 96;
					char val[93];
					int m, j;

					m = access_process_vm(t, rec + 4, val, 92, 0);
					if (m <= 0)
						m = 0;
					for (j = 0; j < m; j++) {
						if (!val[j])
							break;
						if (val[j] < 0x20 || val[j] > 0x7e)
							val[j] = '.';
					}
					val[j] = '\0';
					pr_info("VGTASK: prop pid=%d area=%s name=%s val=%s\n",
						t->pid, names[i], needles[k], val);
					vg_dump_rec_hex(t, rec, hit - buf, n, buf);
					off = (hit - buf) + nl;
				}
			}
		}
	}
out:
	kfree(buf);
	kfree(names);
	kfree(ends);
	kfree(starts);
}

static void vg_dump_user_state(struct task_struct *t)
{
	struct mm_struct *mm = get_task_mm(t);
	struct pt_regs *regs = task_pt_regs(t);
	unsigned long pc = regs ? regs->pc : 0;
	unsigned long off = 0;
	const char *fname = "?";
	long nr = regs ? regs->syscallno : -1;

	if (!mm)
		return;

	if (regs) {
		struct vm_area_struct *vma;

		mmap_read_lock(mm);
		vma = find_vma(mm, pc);
		if (vma && vma->vm_file) {
			fname = vma->vm_file->f_path.dentry->d_name.name;
			off = pc - vma->vm_start +
			      ((unsigned long)vma->vm_pgoff << PAGE_SHIFT);
		}
		mmap_read_unlock(mm);
	}

	/* arm64: ppoll = 73.  x2 points at the __kernel_timespec. */
	if (nr == 73) {
		unsigned long to = regs->regs[2];
		s64 ts[2] = {0, 0};

		if (to && access_process_vm(t, to, ts, sizeof(ts), 0) == sizeof(ts))
			pr_info("VGTASK: user pid=%d comm=%s ppoll timeout=%lld.%09lld nfds=%llu\n",
				t->pid, t->comm, ts[0], ts[1], regs->regs[1]);
		else
			pr_info("VGTASK: user pid=%d comm=%s ppoll timeout=INFINITE nfds=%llu\n",
				t->pid, t->comm, regs->regs[1]);
	}

	pr_info("VGTASK: user pid=%d comm=%s pc=%#lx file=%s off=%#lx syscall=%ld\n",
		t->pid, t->comm, pc, fname, off, nr);
	if (regs)
		vg_dump_user_stack(t, mm, regs);
	vg_dump_user_argv(t, mm);
	vg_dump_files(t);
	if (t->pid == 1) {
		static bool ser_done;

		vg_dump_props(t, mm);
		if (!ser_done) {
			ser_done = true;
			vg_dump_serinfo(t, mm);
		}
	}
	mmput(mm);
}

static void vg_dump_tasks(void)
{
	struct task_struct *g, *t, *list[48];
	int n = 0, i;

	vg_dump_wdt();
	vg_dump_selinux_types();

	/*
	 * Only userspace tasks: full inventory plus a stack for each one.  The
	 * serial console drops bursts, so keeping this list short matters.
	 */
	rcu_read_lock();
	for_each_process_thread(g, t) {
		if ((t->flags & PF_KTHREAD) && t->pid != 76)
			continue;
		pr_info("VGTASK: pid=%-5d state=%d comm=%s\n", t->pid,
			READ_ONCE(t->__state), t->comm);
		if (n < ARRAY_SIZE(list)) {
			get_task_struct(t);
			list[n++] = t;
		}
	}
	rcu_read_unlock();

	for (i = 0; i < n; i++) {
		vg_dump_user_state(list[i]);
		sched_show_task(list[i]);
		put_task_struct(list[i]);
	}
}

static void vg_task_fn(struct work_struct *work)
{
	pr_info("VGTASK: run %u/%u\n", vg_task_runs_done + 1, vg_task_runs_max);
	vg_dump_tasks();

	if (++vg_task_runs_done < vg_task_runs_max)
		queue_delayed_work(vlog_wq, &vg_task_dwork,
				   msecs_to_jiffies(vg_task_interval_ms));
}

/*
 * Replay the printk ring to the console: vangogh.replay=<first_ms>.
 * The serial console drops bytes during the boot burst; replaying the ring
 * with pacing recovers what userspace/ueventd logged in that window.
 */
static unsigned int vg_replay_ms;
static struct delayed_work vg_replay_dwork;

static int __init vg_replay_setup(char *str)
{
	unsigned int t;

	if (str && sscanf(str, "%u", &t) == 1)
		vg_replay_ms = t;
	return 0;
}
early_param("vangogh.replay", vg_replay_setup);

static void vg_replay_fn(struct work_struct *work)
{
	struct kmsg_dump_iter iter;
	char line[1024];
	size_t len;
	unsigned int n = 0;

	pr_info("VGREPLAY: start\n");
	kmsg_dump_rewind(&iter);
	while (kmsg_dump_get_line(&iter, true, line, sizeof(line), &len)) {
		if (!len)
			continue;
		pr_info("%.*s", (int)len, line);
		if ((++n & 0xf) == 0)
			msleep(25);
	}
	pr_info("VGREPLAY: end (%u lines)\n", n);
}


static int __init vlog_init(void)
{
	/*
	 * Userspace messages (init, libc) go through /dev/kmsg and are subject
	 * to printk_ratelimit(); during the boot burst the lines that explain a
	 * failure get dropped.  Raise the burst while this debug build is in use.
	 */
	{
		extern struct ratelimit_state printk_ratelimit_state;

		printk_ratelimit_state.burst = 200000;
	}

	vlog_buf = vzalloc(VLOG_LOG_MAX);
	if (!vlog_buf)
		return -ENOMEM;

	/*
	 * A dedicated workqueue, not system_unbound_wq: the latter is deprecated
	 * and enqueuing on it triggers a "deprecated workqueue" splat.  A single
	 * max_active slot also keeps the dumps serialised alongside vlog_lock.
	 */
	vlog_wq = alloc_workqueue("vlog", WQ_UNBOUND, 1);
	if (!vlog_wq)
		vlog_wq = system_wq;

	INIT_DELAYED_WORK(&vlog_dwork, vlog_dump_fn);
	register_reboot_notifier(&vlog_reboot_nb);
	vlog_dumper.dump = vlog_panic_dump;
	kmsg_dump_register(&vlog_dumper);
	queue_delayed_work(vlog_wq, &vlog_dwork,
			   msecs_to_jiffies(vlog_first_ms));
	pr_info("VLOG: armed, first dump in %u ms, interval %u ms\n",
		vlog_first_ms, vlog_interval_ms);

	if (vg_task_runs_max) {
		INIT_DELAYED_WORK(&vg_task_dwork, vg_task_fn);
		queue_delayed_work(vlog_wq, &vg_task_dwork,
				   msecs_to_jiffies(vg_task_first_ms));
		pr_info("VGTASK: armed, first in %u ms, interval %u ms, runs %u\n",
			vg_task_first_ms, vg_task_interval_ms, vg_task_runs_max);
	}

	if (vg_replay_ms) {
		INIT_DELAYED_WORK(&vg_replay_dwork, vg_replay_fn);
		queue_delayed_work(vlog_wq, &vg_replay_dwork,
				   msecs_to_jiffies(vg_replay_ms));
		pr_info("VGREPLAY: armed in %u ms\n", vg_replay_ms);
	}

	return 0;
}
late_initcall(vlog_init);
