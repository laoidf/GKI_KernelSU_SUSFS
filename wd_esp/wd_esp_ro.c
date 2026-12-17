// SPDX-License-Identifier: GPL-2.0
/*
 * wd_esp_ro.c - read-only process memory access driver for ESP data reads.
 *
 * Built into the GKI kernel image (not a loadable module, not KPM).
 * Exposes /dev/wd_mem with the same userspace ABI as the previous
 * wd_mem driver so the existing ESP frontend can connect unchanged:
 *
 *   ioctl(fd, WD_IOCTL_INFO, &wd_info)   -> 0
 *   ioctl(fd, WD_IOCTL_REQ,  &wd_req)    -> >0 bytes read (OP_READ)
 *
 * Design constraints (hard requirements):
 *   - READ-ONLY.  access_process_vm() is called with gup_flags == 0.
 *     OP_WRITE always fails with -EACCES; there is no code path that
 *     writes to the target process.
 *   - No KPM, no kprobes, no ftrace, no hooks, no input events, no
 *     page-table modification, no kernel text patching.
 *   - No game injection: it only reads the address/size supplied by the
 *     calling (root) userspace process.
 *
 * All ESP interpretation (camera matrix, actors, loot, vehicles) stays
 * in userspace; the kernel side only provides the raw read channel.
 */

#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/ioctl.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#define WD_MAGIC		0x5744
#define WD_ABI_VER		1
#define WD_DRV_VER		"wd-esp-ro-1.0"

/* Match the frontend's kMaxBytes (16 MiB). */
#define WD_READ_MAX		(16ULL * 1024ULL * 1024ULL)

enum {
	WD_OP_INFO		= 1,
	WD_OP_READ		= 2,
	WD_OP_WRITE		= 3,
	WD_OP_MODULE_BASE	= 4,
	WD_OP_BATCH		= 5,
	WD_OP_VERSION		= 7,
};

struct wd_req {
	__u32	op;
	__s32	pid;
	__u64	addr;
	__u64	size;
	__u64	buf;	/* user buffer */
	__u64	aux;
	__u32	flags;
	__u32	_pad;
};

struct wd_info {
	__u32	abi;
	__u32	caps;
	__u64	reads;
	__u64	writes;
	__u64	errs;
	__u64	bytes_read;
	__u64	bytes_written;
	__u64	direct_ok;
	__u64	gup_ok;
	char	ver[32];
};

_Static_assert(sizeof(struct wd_req) == 48, "wd_req ABI size mismatch");
_Static_assert(sizeof(struct wd_info) == 96, "wd_info ABI size mismatch");

#define WD_CAP_READ		(1U << 0)
/* Deliberately NOT advertised: WRITE, MODBASE, PTE, GHOST. */

#define WD_IOCTL_REQ		_IOWR(WD_MAGIC, 1, struct wd_req)
#define WD_IOCTL_INFO		_IOR(WD_MAGIC, 2, struct wd_info)

static atomic64_t wd_reads = ATOMIC64_INIT(0);
static atomic64_t wd_errs = ATOMIC64_INIT(0);
static atomic64_t wd_bytes_read = ATOMIC64_INIT(0);
static atomic64_t wd_gup_ok = ATOMIC64_INIT(0);

static void wd_fill_info(struct wd_info *info)
{
	memset(info, 0, sizeof(*info));
	info->abi = WD_ABI_VER;
	info->caps = WD_CAP_READ;
	info->reads = atomic64_read(&wd_reads);
	info->errs = atomic64_read(&wd_errs);
	info->bytes_read = atomic64_read(&wd_bytes_read);
	info->gup_ok = atomic64_read(&wd_gup_ok);
	/* writes / bytes_written stay 0: this driver is read-only. */
	strscpy(info->ver, WD_DRV_VER, sizeof(info->ver));
}

static struct task_struct *wd_get_task(s32 pid)
{
	struct pid *p;
	struct task_struct *t;

	if (pid <= 0)
		return NULL;
	p = find_get_pid(pid);
	if (!p)
		return NULL;
	t = get_pid_task(p, PIDTYPE_PID);
	put_pid(p);
	return t;
}

static int wd_read_user(s32 pid, u64 addr, void __user *ubuf, u64 size)
{
	struct task_struct *t;
	void *kbuf;
	int n;

	if (!ubuf || !size || !addr || size > WD_READ_MAX)
		return -EINVAL;

	t = wd_get_task(pid);
	if (!t) {
		atomic64_inc(&wd_errs);
		return -ESRCH;
	}

	kbuf = kvmalloc((size_t)size, GFP_KERNEL);
	if (!kbuf) {
		put_task_struct(t);
		return -ENOMEM;
	}

	/* gup_flags == 0: read-only, no FOLL_WRITE, no FOLL_FORCE. */
	n = access_process_vm(t, (unsigned long)addr, kbuf, (int)size, 0);
	put_task_struct(t);

	if (n <= 0) {
		kvfree(kbuf);
		atomic64_inc(&wd_errs);
		return -EFAULT;
	}
	if (copy_to_user(ubuf, kbuf, (unsigned long)n)) {
		kvfree(kbuf);
		atomic64_inc(&wd_errs);
		return -EFAULT;
	}
	kvfree(kbuf);

	atomic64_inc(&wd_gup_ok);
	atomic64_inc(&wd_reads);
	atomic64_add(n, &wd_bytes_read);
	return n;
}

static long wd_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct wd_req r;
	struct wd_info info;

	(void)f;

	if (cmd == WD_IOCTL_INFO) {
		wd_fill_info(&info);
		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}

	if (cmd != WD_IOCTL_REQ)
		return -ENOTTY;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;

	switch (r.op) {
	case WD_OP_INFO:
	case WD_OP_VERSION:
		wd_fill_info(&info);
		if (copy_to_user((void __user *)(unsigned long)r.buf,
				 &info, sizeof(info)))
			return -EFAULT;
		return 0;
	case WD_OP_READ:
		return wd_read_user(r.pid, r.addr,
				    (void __user *)(unsigned long)r.buf, r.size);
	case WD_OP_WRITE:
		/* Read-only by design: reject every write attempt. */
		atomic64_inc(&wd_errs);
		pr_warn_ratelimited("wd_esp_ro: rejected write op (pid=%d addr=0x%llx size=%llu)\n",
				    r.pid, r.addr, r.size);
		return -EACCES;
	default:
		return -EOPNOTSUPP;
	}
}

static int wd_open(struct inode *inode, struct file *file)
{
	(void)inode;
	(void)file;
	return 0;
}

static const struct file_operations wd_fops = {
	.owner		= THIS_MODULE,
	.open		= wd_open,
	.unlocked_ioctl	= wd_ioctl,
	.llseek		= no_llseek,
};

static struct miscdevice wd_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "wd_mem",
	.fops	= &wd_fops,
	.mode	= 0600,
};

static int __init wd_esp_ro_init(void)
{
	int rc;

	rc = misc_register(&wd_misc);
	if (rc) {
		pr_err("wd_esp_ro: misc_register(/dev/wd_mem) failed: %d\n", rc);
		return rc;
	}

	pr_info("wd_esp_ro: ready, /dev/wd_mem read-only ABI v%d (%s)\n",
		WD_ABI_VER, WD_DRV_VER);
	return 0;
}

static void __exit wd_esp_ro_exit(void)
{
	misc_deregister(&wd_misc);
	pr_info("wd_esp_ro: removed\n");
}

module_init(wd_esp_ro_init);
module_exit(wd_esp_ro_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Read-only ESP process memory access driver (/dev/wd_mem)");
