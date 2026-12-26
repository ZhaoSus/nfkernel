/*
 * dfm private gyro injection.
 *
 * This is an dfm-only feature. It deliberately does not touch the
 * enenkernel 'D' ioctl ABI; control uses a private 'D' ioctl on the already
 * installed driver fd. The sensor rewrite is installed lazily on first use so
 * module load stays as small as the known-good build.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/socket.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/version.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/string.h>
#include <linux/path.h>
#include <linux/dcache.h>
#include <asm/ptrace.h>

#include "dfm_gyro.h"
#include "compat.h"
#include "mem.h"

#define DFM_GYRO_EVENT_SIZE	0x68u
/* HAL sensors_event_t.version must be sizeof(sensors_event_t), not 1. */
#define DFM_GYRO_EVENT_VERSION	0x68u
#define DFM_GYRO_TYPE_HAL	0x08u
#define DFM_GYRO_DATA_OFF	0x18u
#define DFM_GYRO_TYPE_CAL	4
#define DFM_GYRO_TYPE_UNCAL	16
#define DFM_GYRO_IOV_MAX	16u
#define DFM_GYRO_MAXACTIVE	256

/* nofault helpers are not exported by all GKI kernels; resolve via compat. */
static long dfm_gyro_copy_from_user(void *dst, const void __user *src,
				    size_t size)
{
	if (!dfm_copy_from_user_nofault)
		return -EOPNOTSUPP;
	return dfm_copy_from_user_nofault(dst, src, size);
}

static long dfm_gyro_copy_to_user(void __user *dst, const void *src,
				  size_t size)
{
	if (!dfm_copy_to_user_nofault)
		return -EOPNOTSUPP;
	return dfm_copy_to_user_nofault(dst, src, size);
}

struct dfm_gyro_ctx {
	bool flat;
	pid_t tgid;
	void __user *buf;
	unsigned long len;
	struct iovec __user *iov;
	unsigned int iovlen;
};

static struct mutex sensor_state_mutex;
static bool dfm_gyro_registered;
static bool dfm_gyro_enabled;
static pid_t dfm_gyro_tgid;
/* Reference to the task selected by SET.  Numeric tgids are recycled; pointer
 * identity against this held task (the ref prevents task_struct reuse) keeps
 * the kretprobe from rewriting a different process that later gets the pid. */
static struct task_struct *dfm_gyro_target_task;

static bool dfm_gyro_target_alive(const struct task_struct *task)
{
	if (!task)
		return false;
	return pid_alive(task) &&
	       !(READ_ONCE(task->flags) & PF_EXITING) &&
	       !READ_ONCE(task->exit_state);
}

static bool dfm_gyro_target_is_current(void)
{
	struct task_struct *target = READ_ONCE(dfm_gyro_target_task);

	return target && current->group_leader == target;
}
static u32 dfm_gyro_x_bits;
static u32 dfm_gyro_y_bits;
static atomic64_t dfm_gyro_processed = ATOMIC64_INIT(0);
static atomic64_t dfm_gyro_rewritten = ATOMIC64_INIT(0);
static atomic64_t dfm_gyro_entries = ATOMIC64_INIT(0);
static u32 dfm_gyro_samples[8][3];
static u32 dfm_gyro_sample_count;

/*
 * Delta Force and several Tencent FPS builds use SensorDirectChannel: the HAL
 * writes sensors_event_t records straight into an ashmem mapping of the game
 * process, bypassing read/recvmsg.  The kretprobe path above cannot see that
 * traffic.  Direct mode finds the ashmem queue and rewrites +0x18/+0x1c in
 * every gyroscope record.  It only starts when the private D48 ioctl enables
 * it, so module load is unaffected.
 */
#define DFM_GYRO_DIRECT_MAX_RANGES	32
#define DFM_GYRO_DIRECT_MAX_BYTES	(256u * 1024u)
#define DFM_GYRO_DIRECT_INTERVAL_MS	8
/* Give the normal read/recvmsg path one short window to prove itself.  Only
 * when it produces no rewrite at all do we start the 8ms shared-memory scan. */
#define DFM_GYRO_FALLBACK_GRACE_MS	500u
#define DFM_GYRO_FALLBACK_RETRY_MS	2000u

struct dfm_gyro_direct_range {
	unsigned long start;
	unsigned long len;
	bool writable;
	bool ahb;
};

static struct task_struct *dfm_gyro_direct_task;
static unsigned long dfm_gyro_direct_base;
static unsigned long dfm_gyro_direct_base_off;
static bool dfm_gyro_direct_base_known;
static unsigned long dfm_gyro_direct_len;
static void *dfm_gyro_direct_buf;
static bool dfm_gyro_direct_active;
static struct delayed_work dfm_gyro_direct_work;
static atomic64_t dfm_gyro_direct_writes = ATOMIC64_INIT(0);
static atomic64_t dfm_gyro_direct_events = ATOMIC64_INIT(0);
static unsigned int dfm_gyro_direct_fail_streak;
static unsigned int dfm_gyro_direct_idle_scans;
static u64 dfm_gyro_direct_last_ts;
static atomic64_t dfm_gyro_primary_mark = ATOMIC64_INIT(0);
static atomic64_t dfm_gyro_direct_mark = ATOMIC64_INIT(0);
static struct delayed_work dfm_gyro_fallback_work;

static void dfm_gyro_direct_work_fn(struct work_struct *work);
static void dfm_gyro_direct_release_resources(void);
static void dfm_gyro_fallback_work_fn(struct work_struct *work);

static struct kretprobe dfm_gyro_probes[3];

static int dfm_gyro_entry_0(struct kretprobe_instance *ri, struct pt_regs *regs);
static int dfm_gyro_entry_1(struct kretprobe_instance *ri, struct pt_regs *regs);
static int dfm_gyro_entry_2(struct kretprobe_instance *ri, struct pt_regs *regs);

struct dfm_gyro_candidate {
	const char *name;
	bool flat;
	kretprobe_handler_t entry;
	u8 buf_reg;
	u8 len_reg;
};

static const struct dfm_gyro_candidate dfm_gyro_candidates[] = {
	/* __arm64_sys_recvmsg(fd, msg, flags): x0 is the wrapper's pt_regs
	 * pointer, so the user arguments are x1=msg, x2=flags.  The non-flat
	 * path must read the msghdr from x1, not x2. */
	{ "__arm64_sys_recvmsg",  false, dfm_gyro_entry_0, 1, 0 },
	/* __arm64_sys_recvfrom(fd, buf, len, flags, addr, addrlen): x1/x2. */
	{ "__arm64_sys_recvfrom", true,  dfm_gyro_entry_1, 1, 2 },
	/* __arm64_sys_read(fd, buf, count): x1/x2. */
	{ "__arm64_sys_read",     true,  dfm_gyro_entry_2, 1, 2 },
};

static bool dfm_gyro_probe_live[ARRAY_SIZE(dfm_gyro_candidates)];

static bool dfm_gyro_direct_path(struct vm_area_struct *vma)
{
	const char *name;
	const char *parent = NULL;

	if (!vma->vm_file || !vma->vm_file->f_path.dentry)
		return false;
	name = vma->vm_file->f_path.dentry->d_name.name;
	if (!name)
		return false;
	if (vma->vm_file->f_path.dentry->d_parent)
		parent = vma->vm_file->f_path.dentry->d_parent->d_name.name;
	if (strstr(name, "ashmem") || strstr(name, "memfd") ||
	    strstr(name, "dmabuf") || strstr(name, "gralloc") ||
	    strstr(name, "dma_heap"))
		return true;
	/* /dev/dma_heap/system and similar: the dentry basename is "system",
	 * the parent directory is what identifies the dma-heap mapping. */
	return parent && (strstr(parent, "dma_heap") ||
			  strstr(parent, "dmabuf") ||
			  strstr(parent, "gralloc"));
}

static bool dfm_gyro_direct_is_ahb(struct vm_area_struct *vma)
{
	const char *name;

	if (!vma->vm_file || !vma->vm_file->f_path.dentry)
		return false;
	name = vma->vm_file->f_path.dentry->d_name.name;
	return name && strstr(name, "AHardwareBuffer");
}

static struct task_struct *dfm_gyro_direct_get_task(pid_t tgid)
{
	struct task_struct *task;
	struct pid *pid;

	rcu_read_lock();
	pid = find_vpid(tgid);
	task = pid ? pid_task(pid, PIDTYPE_PID) : NULL;
	if (task)
		get_task_struct(task);
	rcu_read_unlock();
	return task;
}

static bool dfm_gyro_event_at(const void *buf, unsigned long len,
			      unsigned long off, u64 *timestamp)
{
	u32 sensor, type;
	u64 ts;

	if (off + DFM_GYRO_EVENT_SIZE > len)
		return false;
	memcpy(&sensor, (const char *)buf + off + 0x04, sizeof(sensor));
	memcpy(&type, (const char *)buf + off + 0x08, sizeof(type));
	memcpy(&ts, (const char *)buf + off + 0x10, sizeof(ts));
	if (!sensor || !ts)
		return false;
	if (type != DFM_GYRO_TYPE_CAL && type != DFM_GYRO_TYPE_UNCAL)
		return false;
	*timestamp = ts;
	return true;
}

static bool dfm_gyro_range_has_event(struct task_struct *task,
				     unsigned long start, unsigned long len,
				     unsigned long *base_off)
{
	void *buf;
	unsigned long off;
	long n;
	bool found = false;

	buf = kvmalloc(len, GFP_KERNEL);
	if (!buf)
		return false;
	/*
	 * AHardwareBuffer/dma-buf queues are VM_PFNMAP; access_process_vm()
	 * uses GUP and can fail, so probe with the page-table alias first.
	 * This is the same path the worker uses to read events.
	 */
	if (mem_read_kernel(dfm_gyro_tgid, start, buf, len) == 0)
		n = (long)len;
	else if (dfm_access_process_vm)
		n = dfm_access_process_vm(task, start, buf, (int)len, 0);
	else
		n = -EOPNOTSUPP;
	if (n >= (int)(2 * DFM_GYRO_EVENT_SIZE)) {
		/* Vendor HALs do not all set sensors_event_t.version and the
		 * direct queue may start at a non-zero mapping offset.  Locate
		 * two consecutive valid records instead of trusting version. */
		for (off = 0; off + 2 * DFM_GYRO_EVENT_SIZE <= (unsigned long)n;
		     off += 4) {
			u64 t1, t2;

			if (!dfm_gyro_event_at(buf, (unsigned long)n, off, &t1))
				continue;
			if (!dfm_gyro_event_at(buf, (unsigned long)n,
					       off + DFM_GYRO_EVENT_SIZE, &t2))
				continue;
			if (t2 < t1)
				continue;
			*base_off = off;
			found = true;
			break;
		}
	}
	kvfree(buf);
	return found;
}

/* Find one ashmem/memfd mapping in the target that is large enough to hold a
 * sensor event queue.  Prefer a mapping that already contains a gyro event. */
static int dfm_gyro_direct_find_range(struct task_struct *task,
				      unsigned long *start,
				      unsigned long *len,
				      unsigned long *base_off,
				      bool *base_known)
{
	struct dfm_gyro_direct_range ranges[DFM_GYRO_DIRECT_MAX_RANGES];
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	unsigned int nr = 0;
	unsigned int i;
	unsigned long bytes;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
	struct vma_iterator vmi;
#endif

	mm = get_task_mm(task);
	if (!mm)
		return -ESRCH;
	mmap_read_lock(mm);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
	vma_iter_init(&vmi, mm, 0);
	for_each_vma(vmi, vma) {
		if (nr >= ARRAY_SIZE(ranges))
			break;
#else
	for (vma = mm->mmap; vma && nr < ARRAY_SIZE(ranges); vma = vma->vm_next) {
#endif
		/* The app may map the direct report read-only; HAL owns the
		 * writable side.  Include read-only shared mappings and use
		 * FOLL_FORCE for the rewrite. */
		if (!(vma->vm_flags & VM_SHARED) || !(vma->vm_flags & VM_READ))
			continue;
		if (!dfm_gyro_direct_path(vma))
			continue;
		bytes = vma->vm_end - vma->vm_start;
		if (bytes < DFM_GYRO_EVENT_SIZE)
			continue;
		if (bytes > DFM_GYRO_DIRECT_MAX_BYTES)
			bytes = DFM_GYRO_DIRECT_MAX_BYTES -
				(DFM_GYRO_DIRECT_MAX_BYTES % DFM_GYRO_EVENT_SIZE);
		ranges[nr].start = vma->vm_start;
		ranges[nr].len = bytes;
		ranges[nr].writable = !!(vma->vm_flags & VM_WRITE);
		ranges[nr].ahb = dfm_gyro_direct_is_ahb(vma);
		nr++;
	}
	mmap_read_unlock(mm);
	mmput(mm);

	for (i = 0; i < nr; i++) {
		/* Prefer a writable mapping of the same queue if the app keeps
		 * both a read-only consumer view and a writable view. */
		if (!ranges[i].writable)
			continue;
		if (dfm_gyro_range_has_event(task, ranges[i].start,
					     ranges[i].len, base_off)) {
			*start = ranges[i].start;
			*len = ranges[i].len;
			*base_known = true;
			return 0;
		}
	}
	for (i = 0; i < nr; i++) {
		if (dfm_gyro_range_has_event(task, ranges[i].start,
					     ranges[i].len, base_off)) {
			*start = ranges[i].start;
			*len = ranges[i].len;
			*base_known = true;
			return 0;
		}
	}
	/* Never guess a "likely" queue.  A graphics dma-buf often has the
	 * same alignment and is much larger than a sensor queue; attaching to
	 * it gains nothing and risks touching unrelated display memory.  Only
	 * a mapping whose bytes already decode as two consecutive gyroscope
	 * records is accepted.  If the game creates the direct channel after
	 * SET, a later SET retries (throttled below). */

	return -ENOENT;
}

/* Read the target queue, rewrite every gyroscope event's x/y.  Runs from a
 * workqueue, so access_process_vm() may sleep. */
static int dfm_gyro_direct_scan_range(struct task_struct *task,
				      unsigned long start, unsigned long len,
				      unsigned long base_off,
				      void *buf, int *events)
{
	int n;
	unsigned long off;
	u64 newest = 0;

	/*
	 * AHardwareBuffer/dma-buf mappings are VM_PFNMAP; get_user_pages()
	 * through access_process_vm() can fail on them.  Try the page-table
	 * alias first: it reaches the same shared pages without GUP.
	 */
	if (mem_read_kernel(dfm_gyro_tgid, start, buf, len) == 0) {
		n = (int)len;
	} else if (dfm_access_process_vm) {
		n = dfm_access_process_vm(task, start, buf, (int)len, 0);
		if (n < (int)DFM_GYRO_EVENT_SIZE)
			return -EFAULT;
	} else {
		return -EOPNOTSUPP;
	}

	for (off = base_off; off + DFM_GYRO_EVENT_SIZE <= (unsigned long)n;
	     off += DFM_GYRO_EVENT_SIZE) {
		u64 timestamp, xy;

		if (!dfm_gyro_event_at(buf, (unsigned long)n, off, &timestamp))
			continue;
		/* The queue is a ring: old events stay in the buffer.  Only
		 * rewrite events newer than the last one seen, otherwise we
		 * burn power on stale records and never enter the idle cadence. */
		if (timestamp <= READ_ONCE(dfm_gyro_direct_last_ts))
			continue;
		atomic64_inc(&dfm_gyro_direct_events);
		(*events)++;
		xy = ((u64)READ_ONCE(dfm_gyro_y_bits) << 32) |
		     (u64)READ_ONCE(dfm_gyro_x_bits);
		if (mem_write_kernel(dfm_gyro_tgid, start + off + DFM_GYRO_DATA_OFF,
				     &xy, sizeof(xy)) == 0 ||
		    (dfm_access_process_vm &&
		     dfm_access_process_vm(task, start + off + DFM_GYRO_DATA_OFF,
					   &xy, sizeof(xy),
					   FOLL_WRITE | FOLL_FORCE) == (int)sizeof(xy))) {
			atomic64_inc(&dfm_gyro_direct_writes);
			if (timestamp > newest)
				newest = timestamp;
		}
	}
	if (newest > READ_ONCE(dfm_gyro_direct_last_ts))
		WRITE_ONCE(dfm_gyro_direct_last_ts, newest);
	return 0;
}

static void dfm_gyro_direct_work_fn(struct work_struct *work)
{
	void *buf = (void *)READ_ONCE(dfm_gyro_direct_buf);
	int events = 0;
	bool wrote = false;

	if (!READ_ONCE(dfm_gyro_direct_active) ||
	    !READ_ONCE(dfm_gyro_enabled))
		return;
	if (!dfm_gyro_direct_task)
		return;
	/* If the normal syscall path produced a rewrite after this speculative
	 * fallback was started, the primary path is alive: retire the scanner.
	 * The watchdog/stop path reclaims its task reference and buffer. */
	if (atomic64_read(&dfm_gyro_rewritten) !=
	    atomic64_read(&dfm_gyro_direct_mark)) {
		WRITE_ONCE(dfm_gyro_direct_active, false);
		return;
	}
	/* mem_read_kernel()/mem_write_kernel() resolve the target by numeric
	 * tgid.  Once this task exits, that pid may be reused by an unrelated
	 * process and the next scan would touch its memory at our old address.
	 * The held task reference makes this check safe. */
	if (!pid_alive(dfm_gyro_direct_task) ||
	    (READ_ONCE(dfm_gyro_direct_task->flags) & PF_EXITING) ||
	    READ_ONCE(dfm_gyro_direct_task->exit_state)) {
		/* Retire only; direct_start()/direct_stop() release the task
		 * reference and buffer under sensor_state_mutex.  Freeing them from
		 * this worker could race the watchdog calling direct_start(). */
		WRITE_ONCE(dfm_gyro_direct_active, false);
		return;
	}
	if (buf) {
		u64 writes_before = (u64)atomic64_read(&dfm_gyro_direct_writes);
		int ret;

		/* The game may create the direct channel after SET.  Keep looking
		 * for the real queue base instead of scanning from offset 0 forever.
		 * Never write before a real event has been located: otherwise a
		 * random 0x68-byte window in an unrelated shared graphics mapping
		 * could satisfy the loose record check and be corrupted. */
		if (!READ_ONCE(dfm_gyro_direct_base_known)) {
			unsigned long detected = 0;

			if (dfm_gyro_range_has_event(dfm_gyro_direct_task,
						     dfm_gyro_direct_base,
						     dfm_gyro_direct_len,
						     &detected)) {
				WRITE_ONCE(dfm_gyro_direct_base_off, detected);
				WRITE_ONCE(dfm_gyro_direct_base_known, true);
				WRITE_ONCE(dfm_gyro_direct_last_ts, 0);
				dfm_gyro_direct_fail_streak = 0;
				dfm_gyro_direct_idle_scans = 0;
			} else {
				if (++dfm_gyro_direct_idle_scans >= 128) {
					WRITE_ONCE(dfm_gyro_direct_active, false);
					return;
				}
				if (READ_ONCE(dfm_gyro_direct_active))
					schedule_delayed_work(&dfm_gyro_direct_work,
							      msecs_to_jiffies(100));
				return;
			}
		}
		ret = dfm_gyro_direct_scan_range(dfm_gyro_direct_task,
						 dfm_gyro_direct_base,
						 dfm_gyro_direct_len,
						 dfm_gyro_direct_base_off,
						 buf, &events);
		wrote = atomic64_read(&dfm_gyro_direct_writes) != (s64)writes_before;
		if (ret) {
			if (++dfm_gyro_direct_fail_streak >= 64) {
				WRITE_ONCE(dfm_gyro_direct_active, false);
				return;
			}
		} else {
			dfm_gyro_direct_fail_streak = 0;
			if (wrote)
				dfm_gyro_direct_idle_scans = 0;
			else if (++dfm_gyro_direct_idle_scans >= 128) {
				/* Candidate mapping was unrelated; retire and let the
				 * watchdog/stop path reclaim the resources. */
				WRITE_ONCE(dfm_gyro_direct_active, false);
				return;
			}
		}
	}
	if (READ_ONCE(dfm_gyro_direct_active))
		schedule_delayed_work(&dfm_gyro_direct_work,
				      msecs_to_jiffies(wrote ?
					DFM_GYRO_DIRECT_INTERVAL_MS : 100));
}

static void dfm_gyro_direct_release_resources(void)
{
	if (dfm_gyro_direct_task) {
		put_task_struct(dfm_gyro_direct_task);
		dfm_gyro_direct_task = NULL;
	}
	if (dfm_gyro_direct_buf) {
		kvfree(dfm_gyro_direct_buf);
		dfm_gyro_direct_buf = NULL;
	}
	dfm_gyro_direct_base = 0;
	dfm_gyro_direct_base_off = 0;
	dfm_gyro_direct_base_known = false;
	dfm_gyro_direct_len = 0;
	dfm_gyro_direct_fail_streak = 0;
	dfm_gyro_direct_idle_scans = 0;
	dfm_gyro_direct_last_ts = 0;
}

static void dfm_gyro_direct_stop(void)
{
	WRITE_ONCE(dfm_gyro_direct_active, false);
	cancel_delayed_work_sync(&dfm_gyro_direct_work);
	dfm_gyro_direct_release_resources();
}

static int dfm_gyro_direct_start(pid_t tgid)
{
	struct task_struct *task;
	unsigned long start = 0, len = 0, base_off = 0;
	bool base_known = false;
	void *buf;
	int ret;

	if (READ_ONCE(dfm_gyro_direct_active))
		return 0;
	/* A previous worker may have stopped itself after repeated failures;
	 * its task/buffer are still owned here until the next start/stop. */
	if (dfm_gyro_direct_task || dfm_gyro_direct_buf)
		dfm_gyro_direct_stop();

	task = dfm_gyro_direct_get_task(tgid);
	if (!task)
		return -ESRCH;

	ret = dfm_gyro_direct_find_range(task, &start, &len, &base_off, &base_known);
	if (ret) {
		put_task_struct(task);
		return ret;
	}

	buf = kvmalloc(len, GFP_KERNEL);
	if (!buf) {
		put_task_struct(task);
		return -ENOMEM;
	}

	dfm_gyro_direct_task = task;
	dfm_gyro_direct_base = start;
	dfm_gyro_direct_base_off = base_off;
	dfm_gyro_direct_base_known = base_known;
	dfm_gyro_direct_len = len;
	dfm_gyro_direct_buf = buf;
	dfm_gyro_direct_fail_streak = 0;
	dfm_gyro_direct_idle_scans = 0;
	dfm_gyro_direct_last_ts = 0;
	atomic64_set(&dfm_gyro_direct_mark, atomic64_read(&dfm_gyro_rewritten));
	WRITE_ONCE(dfm_gyro_direct_active, true);
	schedule_delayed_work(&dfm_gyro_direct_work,
			      msecs_to_jiffies(DFM_GYRO_DIRECT_INTERVAL_MS));
	return 0;
}

/*
 * Delayed, low-frequency watchdog for the shared-memory fallback.
 *
 * Primary path: kretprobe on the sensor read/recvmsg syscalls.  The watchdog
 * stays queued every 2s while enabled and instead of scanning, just refreshes
 * its mark when primary rewrites advance (no scanner is started).  If primary
 * produces nothing during the grace window, or later goes silent again, the
 * old SensorDirectChannel scanner is started.  A later primary rewrite makes
 * dfm_gyro_direct_work_fn() retire the scanner immediately; this watchdog
 * reclaims its resources and stays armed in case primary goes silent again.
 *
 * We must never take sensor_state_mutex with a plain lock here: disable/remove
 * holds it while cancel_delayed_work_sync() waits for this callback.  Losing
 * mutex_trylock() to a brief QUERY/SET therefore requeues instead of exiting.
 */
static void dfm_gyro_fallback_work_fn(struct work_struct *work)
{
	s64 now;

	(void)work;
	if (!mutex_trylock(&sensor_state_mutex)) {
		/* QUERY / same-target SET only hold the lock briefly.  Losing this
		 * attempt must not stop the watchdog: reschedule and retry.  All
		 * stop paths use cancel_delayed_work_sync(), which also cancels a
		 * self-requeue done by this running callback. */
		if (READ_ONCE(dfm_gyro_enabled))
			mod_delayed_work(system_wq, &dfm_gyro_fallback_work,
					 msecs_to_jiffies(100));
		return;
	}
	if (!READ_ONCE(dfm_gyro_enabled) ||
	    !READ_ONCE(dfm_gyro_registered) ||
	    !dfm_gyro_target_alive(READ_ONCE(dfm_gyro_target_task)))
		goto out_unlock;

	now = atomic64_read(&dfm_gyro_rewritten);
	if (now != atomic64_read(&dfm_gyro_primary_mark)) {
		/* Primary delivered a rewrite: update the mark and let a direct
		 * worker that may have been started retire itself.  Keep watching
		 * though -- one primary rewrite does not guarantee the syscall path
		 * stays in use (the game may switch to SensorDirectChannel later). */
		atomic64_set(&dfm_gyro_primary_mark, now);
		/* The retired scanner leaves its task/buffer for this serialized
		 * path to reclaim (it never frees them from the worker itself). */
		if (!READ_ONCE(dfm_gyro_direct_active))
			dfm_gyro_direct_stop();
	} else if (!READ_ONCE(dfm_gyro_direct_active)) {
		/* Also reclaims the task/buffer of a scanner that just retired. */
		(void)dfm_gyro_direct_start(READ_ONCE(dfm_gyro_tgid));
	}

	/* Continuous watchdog while the feature is enabled and the target lives.
	 * It retries direct_start after an idle/failed scanner retired and picks
	 * the fallback up again if the primary path goes silent after having
	 * worked once. */
	if (READ_ONCE(dfm_gyro_enabled) && READ_ONCE(dfm_gyro_registered) &&
	    dfm_gyro_target_alive(READ_ONCE(dfm_gyro_target_task)))
		mod_delayed_work(system_wq, &dfm_gyro_fallback_work,
				 msecs_to_jiffies(DFM_GYRO_FALLBACK_RETRY_MS));
out_unlock:
	mutex_unlock(&sensor_state_mutex);
}

static void dfm_gyro_fallback_start_locked(void)
{
	atomic64_set(&dfm_gyro_primary_mark, atomic64_read(&dfm_gyro_rewritten));
	mod_delayed_work(system_wq, &dfm_gyro_fallback_work,
			 msecs_to_jiffies(DFM_GYRO_FALLBACK_GRACE_MS));
}

static void dfm_gyro_fallback_stop_locked(void)
{
	cancel_delayed_work_sync(&dfm_gyro_fallback_work);
}

static int dfm_gyro_read32(struct iovec *iov, unsigned int n,
			   unsigned long off, u32 *out)
{
	unsigned int i;
	unsigned long base = 0;
	u32 val;

	for (i = 0; i < n; i++) {
		unsigned long len = iov[i].iov_len;
		void __user *p;

		if (len > ULONG_MAX - base)
			return -EFAULT;
		/* A 4-byte field must fit entirely inside one iovec segment;
		 * segments are not guaranteed to be contiguous in user memory. */
		if (len >= sizeof(val) && off >= base &&
		    off - base <= len - sizeof(val)) {
			/* MTE heap pointers carry a top-byte tag; untag before
			 * handing the address to the nofault copy helper. */
			p = (void __user *)untagged_addr(
				(unsigned long)((char __user *)iov[i].iov_base +
						(off - base)));
			if (dfm_gyro_copy_from_user(&val, (u32 __user *)p,
						    sizeof(val)))
				return -EFAULT;
			*out = val;
			return 0;
		}
		base += len;
	}
	return -EFAULT;
}

static int dfm_gyro_write64(struct iovec *iov, unsigned int n,
			    unsigned long off, u64 val)
{
	unsigned int i;
	unsigned long base = 0;

	for (i = 0; i < n; i++) {
		unsigned long len = iov[i].iov_len;
		void __user *p;

		if (len > ULONG_MAX - base)
			return -EFAULT;
		/* x/y must be one contiguous 8-byte field in a single segment;
		 * otherwise a two-step write could leave x modified if y faults. */
		if (len >= sizeof(val) && off >= base &&
		    off - base <= len - sizeof(val)) {
			p = (void __user *)untagged_addr(
				(unsigned long)((char __user *)iov[i].iov_base +
						(off - base)));
			return dfm_gyro_copy_to_user((u64 __user *)p, &val,
						     sizeof(val));
		}
		base += len;
	}
	return -EFAULT;
}

static void dfm_gyro_capture(struct iovec *iov, unsigned int n,
			     unsigned long total)
{
	u32 s[3];
	unsigned int slot;

	if (READ_ONCE(dfm_gyro_sample_count) >= ARRAY_SIZE(dfm_gyro_samples))
		return;
	/* Only sample buffers made of complete ASensorEvent records and
	 * reasonably sized; ordinary file/network reads are ignored. */
	if (total < DFM_GYRO_EVENT_SIZE || total % DFM_GYRO_EVENT_SIZE)
		return;
	if (total > DFM_GYRO_EVENT_SIZE * 64ul)
		return;
	if (dfm_gyro_read32(iov, n, 0, &s[0]) ||
	    dfm_gyro_read32(iov, n, 4, &s[1]) ||
	    dfm_gyro_read32(iov, n, 8, &s[2]))
		return;
	slot = READ_ONCE(dfm_gyro_sample_count);
	if (slot >= ARRAY_SIZE(dfm_gyro_samples))
		return;
	dfm_gyro_samples[slot][0] = s[0];
	dfm_gyro_samples[slot][1] = s[1];
	dfm_gyro_samples[slot][2] = s[2];
	WRITE_ONCE(dfm_gyro_sample_count, slot + 1);
}

static void dfm_gyro_rewrite(struct iovec *iov, unsigned int n,
			     unsigned long total)
{
	unsigned long off;

	for (off = 0; off + DFM_GYRO_EVENT_SIZE <= total;
	     off += DFM_GYRO_EVENT_SIZE) {
		u32 type = 0;
		bool found = false;

		/* 只认 HAL ASensorEvent 的 type@+0x08。不要用 +0x04 的
		 * NDK 猜测回退：HAL 的 sensor id 也可能是 4/16，会把
		 * 加速度计/磁力计误判成陀螺仪，产生改写副作用。
		 */
		if (!dfm_gyro_read32(iov, n, off + DFM_GYRO_TYPE_HAL, &type) &&
		    (type == DFM_GYRO_TYPE_CAL || type == DFM_GYRO_TYPE_UNCAL))
			found = true;
		if (!found)
			continue;

		atomic64_inc(&dfm_gyro_processed);
		/* Write x/y as one 64-bit pair so a fault cannot leave x half-updated. */
		if (dfm_gyro_write64(iov, n, off + DFM_GYRO_DATA_OFF,
				     ((u64)READ_ONCE(dfm_gyro_y_bits) << 32) |
				     (u64)READ_ONCE(dfm_gyro_x_bits)))
			continue;
		atomic64_inc(&dfm_gyro_rewritten);
	}
}

/*
 * __arm64_sys_* entry takes a struct pt_regs * in x0. The real syscall
 * arguments live in the pointed-to user register frame.
 */
static int dfm_gyro_entry(struct kretprobe_instance *ri, struct pt_regs *regs,
			  unsigned int idx)
{
	struct dfm_gyro_ctx *ctx = (struct dfm_gyro_ctx *)ri->data;
	struct pt_regs *ur;
	struct user_msghdr umh;

	memset(ctx, 0, sizeof(*ctx));
	if (!READ_ONCE(dfm_gyro_enabled) || !READ_ONCE(dfm_gyro_registered))
		return 1;

	if (!dfm_gyro_target_is_current())
		return 1;

	ur = (struct pt_regs *)regs->regs[0];
	if (!ur || !user_mode(ur))
		return 1;

	/* A target switch may race an in-flight syscall; remember the
	 * originating process so the return handler cannot rewrite a buffer
	 * belonging to the old target with the new target's x/y. */
	ctx->tgid = current->tgid;
	atomic64_inc(&dfm_gyro_entries);

	if (dfm_gyro_candidates[idx].flat) {
		ctx->flat = true;
		/* Android 14+ MTE heap pointers carry a top-byte tag.  The
		 * nofault copy helpers do not strip it on every KMI, so keep the
		 * canonical user address in the context. */
		ctx->buf = (void __user *)untagged_addr(
			ur->regs[dfm_gyro_candidates[idx].buf_reg]);
		ctx->len = (unsigned long)ur->regs[dfm_gyro_candidates[idx].len_reg];
		if (!ctx->buf || ctx->len < DFM_GYRO_EVENT_SIZE)
			return 1;
		/* Do not require len to be an exact multiple: games may pass a
		 * larger read buffer; rewrite only complete events. */
		return 0;
	}

	/* __arm64_sys_recvmsg(fd, msg, flags): the wrapper's pt_regs pointer
	 * is x0, so the user msghdr pointer is x1; x2 is the flags value. */
	if (dfm_gyro_copy_from_user(&umh,
			(void __user *)untagged_addr(ur->regs[1]), sizeof(umh)))
		return 1;
	if (!umh.msg_iov || !umh.msg_iovlen || umh.msg_iovlen > DFM_GYRO_IOV_MAX)
		return 1;

	ctx->flat = false;
	ctx->iov = (struct iovec __user *)untagged_addr(
		(unsigned long)umh.msg_iov);
	ctx->iovlen = (unsigned int)umh.msg_iovlen;
	return 0;
}

static int dfm_gyro_entry_0(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	return dfm_gyro_entry(ri, regs, 0);
}

static int dfm_gyro_entry_1(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	return dfm_gyro_entry(ri, regs, 1);
}

static int dfm_gyro_entry_2(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	return dfm_gyro_entry(ri, regs, 2);
}

static int dfm_gyro_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct dfm_gyro_ctx *ctx = (struct dfm_gyro_ctx *)ri->data;
	struct iovec iov[DFM_GYRO_IOV_MAX];
	unsigned long total;
	long ret;

	if (!ctx->flat && !ctx->iov)
		return 0;

	ret = (long)regs_return_value(regs);
	if (ret <= 0)
		return 0;
	/* DISABLE may race an in-flight syscall; don't rewrite after disable. */
	if (!READ_ONCE(dfm_gyro_enabled))
		return 0;
	/* Do not rewrite the old target's buffer after a target switch, nor a
	 * recycled pid that now belongs to an unrelated process. */
	if (!dfm_gyro_target_is_current())
		return 0;
	total = (unsigned long)ret;

	if (ctx->flat) {
		struct iovec one;

		if (total > ctx->len)
			return 0;
		one.iov_base = ctx->buf;
		one.iov_len = total;
		dfm_gyro_capture(&one, 1, total);
		dfm_gyro_rewrite(&one, 1, total);
		return 0;
	}

	if (!ctx->iovlen || ctx->iovlen > DFM_GYRO_IOV_MAX)
		return 0;
	if (dfm_gyro_copy_from_user(iov, ctx->iov,
				   ctx->iovlen * sizeof(struct iovec)))
		return 0;

	dfm_gyro_capture(iov, ctx->iovlen, total);
	dfm_gyro_rewrite(iov, ctx->iovlen, total);
	return 0;
}

static void dfm_gyro_unregister_locked(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(dfm_gyro_probes); i++) {
		if (dfm_gyro_probe_live[i]) {
			unregister_kretprobe(&dfm_gyro_probes[i]);
			dfm_gyro_probe_live[i] = false;
		}
	}
	WRITE_ONCE(dfm_gyro_registered, false);
}

static int dfm_gyro_register_locked(void)
{
	unsigned int i;
	unsigned int live = 0;
	int ret;

	if (READ_ONCE(dfm_gyro_registered))
		return 0;

	for (i = 0; i < ARRAY_SIZE(dfm_gyro_candidates); i++) {
		struct kretprobe *probe = &dfm_gyro_probes[i];

		dfm_gyro_probe_live[i] = false;
		memset(probe, 0, sizeof(*probe));
		probe->kp.symbol_name = dfm_gyro_candidates[i].name;
		probe->entry_handler = dfm_gyro_candidates[i].entry;
		probe->handler = dfm_gyro_ret;
		probe->maxactive = DFM_GYRO_MAXACTIVE;
		probe->data_size = sizeof(struct dfm_gyro_ctx);

		ret = register_kretprobe(probe);
		if (ret)
			continue;
		dfm_gyro_probe_live[i] = true;
		live++;
	}

	if (!live)
		return -ENOENT;
	WRITE_ONCE(dfm_gyro_registered, true);
	return 0;
}

int dfm_gyro_init(void)
{
	mutex_init(&sensor_state_mutex);
	INIT_DELAYED_WORK(&dfm_gyro_direct_work, dfm_gyro_direct_work_fn);
	INIT_DELAYED_WORK(&dfm_gyro_fallback_work, dfm_gyro_fallback_work_fn);
	dfm_gyro_direct_task = NULL;
	dfm_gyro_direct_buf = NULL;
	dfm_gyro_direct_base = 0;
	dfm_gyro_direct_base_off = 0;
	dfm_gyro_direct_base_known = false;
	dfm_gyro_direct_len = 0;
	dfm_gyro_direct_fail_streak = 0;
	dfm_gyro_direct_idle_scans = 0;
	dfm_gyro_direct_last_ts = 0;
	atomic64_set(&dfm_gyro_primary_mark, 0);
	atomic64_set(&dfm_gyro_direct_mark, 0);
	WRITE_ONCE(dfm_gyro_direct_active, false);
	atomic64_set(&dfm_gyro_direct_events, 0);
	atomic64_set(&dfm_gyro_direct_writes, 0);
	dfm_gyro_registered = false;
	dfm_gyro_enabled = false;
	dfm_gyro_tgid = 0;
	WRITE_ONCE(dfm_gyro_target_task, NULL);
	atomic64_set(&dfm_gyro_processed, 0);
	atomic64_set(&dfm_gyro_rewritten, 0);
	atomic64_set(&dfm_gyro_entries, 0);
	memset(dfm_gyro_probe_live, 0, sizeof(dfm_gyro_probe_live));
	memset(dfm_gyro_samples, 0, sizeof(dfm_gyro_samples));
	WRITE_ONCE(dfm_gyro_sample_count, 0);
	return 0;
}

void dfm_gyro_exit(void)
{
	mutex_lock(&sensor_state_mutex);
	WRITE_ONCE(dfm_gyro_enabled, false);
	dfm_gyro_fallback_stop_locked();
	dfm_gyro_direct_stop();
	dfm_gyro_unregister_locked();
	{
		struct task_struct *target = READ_ONCE(dfm_gyro_target_task);

		WRITE_ONCE(dfm_gyro_target_task, NULL);
		if (target)
			put_task_struct(target);
	}
	mutex_unlock(&sensor_state_mutex);
	mutex_destroy(&sensor_state_mutex);
}

long dfm_gyro_ioctl(void __user *arg)
{
	struct dfm_gyro_req req;
	long ret = 0;
	bool same_target = false;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (req.abi_version != DFM_GYRO_ABI_VERSION)
		return -EPROTO;

	mutex_lock(&sensor_state_mutex);
	switch (req.cmd) {
	case DFM_GYRO_CMD_SET:
		if (req.pid <= 0) {
			ret = -EINVAL;
			break;
		}
		/* gyro_update() calls SET repeatedly with the same target.  Keep
		 * the existing probes/direct worker alive and only change x/y;
		 * otherwise every update would cancel and rescan the queue. */
		same_target = READ_ONCE(dfm_gyro_tgid) == req.pid &&
			      READ_ONCE(dfm_gyro_enabled) &&
			      READ_ONCE(dfm_gyro_registered) &&
			      dfm_gyro_target_alive(READ_ONCE(dfm_gyro_target_task));
		if (same_target) {
			WRITE_ONCE(dfm_gyro_x_bits, req.x_bits);
			WRITE_ONCE(dfm_gyro_y_bits, req.y_bits);
			break;
		}
		{
			struct task_struct *replacement =
				dfm_gyro_direct_get_task(req.pid);
			struct task_struct *previous;

			if (!replacement) {
				ret = -ESRCH;
				break;
			}
			WRITE_ONCE(dfm_gyro_x_bits, req.x_bits);
			WRITE_ONCE(dfm_gyro_y_bits, req.y_bits);
			dfm_gyro_fallback_stop_locked();
			dfm_gyro_direct_stop();
			previous = READ_ONCE(dfm_gyro_target_task);
			WRITE_ONCE(dfm_gyro_target_task, replacement);
			if (previous)
				put_task_struct(previous);
		}
		WRITE_ONCE(dfm_gyro_tgid, req.pid);
		WRITE_ONCE(dfm_gyro_sample_count, 0);
		memset(dfm_gyro_samples, 0, sizeof(dfm_gyro_samples));
		WRITE_ONCE(dfm_gyro_enabled, true);
		ret = dfm_gyro_register_locked();
		if (ret)
			WRITE_ONCE(dfm_gyro_enabled, false);
		if (!ret)
			dfm_gyro_fallback_start_locked();
		break;
	case DFM_GYRO_CMD_ENABLE:
		if (READ_ONCE(dfm_gyro_tgid) <= 0) {
			ret = -EINVAL;
			break;
		}
		WRITE_ONCE(dfm_gyro_enabled, true);
		ret = dfm_gyro_register_locked();
		if (ret)
			WRITE_ONCE(dfm_gyro_enabled, false);
		if (!ret)
			dfm_gyro_fallback_start_locked();
		break;
	case DFM_GYRO_CMD_DISABLE:
		WRITE_ONCE(dfm_gyro_enabled, false);
		dfm_gyro_fallback_stop_locked();
		dfm_gyro_direct_stop();
		dfm_gyro_unregister_locked();
		break;
	case DFM_GYRO_CMD_REMOVE:
		WRITE_ONCE(dfm_gyro_enabled, false);
		dfm_gyro_fallback_stop_locked();
		dfm_gyro_direct_stop();
		dfm_gyro_unregister_locked();
		WRITE_ONCE(dfm_gyro_tgid, 0);
		{
			struct task_struct *target = READ_ONCE(dfm_gyro_target_task);

			WRITE_ONCE(dfm_gyro_target_task, NULL);
			if (target)
				put_task_struct(target);
		}
		break;
	case DFM_GYRO_CMD_QUERY:
		break;
	default:
		ret = -EINVAL;
		break;
	}

	req.enable = READ_ONCE(dfm_gyro_enabled);
	req.active = READ_ONCE(dfm_gyro_registered);
	req.pid = READ_ONCE(dfm_gyro_tgid);
	req.processed = (u32)atomic64_read(&dfm_gyro_processed);
	req.rewritten = (u32)atomic64_read(&dfm_gyro_rewritten);
	req.reserved[0] = 0;
	{
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(dfm_gyro_probes); i++)
			if (dfm_gyro_probe_live[i])
				req.reserved[0] |= 1u << i;
	}
	req.reserved[1] = (u32)atomic64_read(&dfm_gyro_entries);
	req.reserved[2] = (dfm_copy_from_user_nofault ? 1u : 0u) |
			  (dfm_copy_to_user_nofault ? 2u : 0u) |
			  (READ_ONCE(dfm_gyro_direct_active) ? 4u : 0u);
	req.sample_count = READ_ONCE(dfm_gyro_sample_count);
	memcpy(req.samples, dfm_gyro_samples, sizeof(req.samples));
	req.direct_events = (u32)atomic64_read(&dfm_gyro_direct_events);
	req.direct_writes = (u32)atomic64_read(&dfm_gyro_direct_writes);
	req.direct_addr = (u64)dfm_gyro_direct_base;
	mutex_unlock(&sensor_state_mutex);

	if (ret)
		return ret;
	if (copy_to_user(arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}
