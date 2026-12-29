/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The cards' displays: what NVIDIA's second core, nvidia-modeset, asks of the
 * system, and /dev/nvidia-modeset. It calls the first core by gpu.c's cards. */
#include "glue.h"
#include <kernel/cmdline.h>
#include <kernel/errno.h>
#include <kernel/fs/devfs.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <kernel/poll.h>
#include <kernel/proc.h>
#include <kernel/time.h>

#include <nv-modeset-interface.h>
#include <nvidia-modeset-os-interface.h>
#include <nvkms.h>
#include <nvkms-ioctl.h>

#define MODESET_MINOR 254

/* One lock for the whole core, as its interface wants: held in every call into it
 * and never by one that it makes. */
static nvk_lock_t core;
static workq_t    later;        /* timers and events, in the order they fall due */
static int        up;

/* ---- its options, at what NVIDIA's own module has without any ---- */

NvBool nvkms_test_fail_alloc_core_channel(enum NvKmsFailAllocCoreChannelMethod m) { (void)m; return NV_FALSE; }
enum NvKmsFrlRateForce nvkms_force_frl_rate(void) { return (enum NvKmsFrlRateForce)0; }
NvBool nvkms_conceal_vrr_caps(void) { return NV_FALSE; }
NvBool nvkms_enhanced_pcon_support(void) { return NV_FALSE; }
NvBool nvkms_output_rounding_fix(void) { return NV_TRUE; }
NvBool nvkms_disable_hdmi_frl(void) { return NV_FALSE; }
NvBool nvkms_disable_vrr_memclk_switch(void) { return NV_FALSE; }
NvBool nvkms_hdmi_deepcolor(void) { return NV_TRUE; }
NvU32  nvkms_max_output_color_bpc(void) { return 10; }
NvBool nvkms_opportunistic_display_sync(void) { return NV_TRUE; }
enum NvKmsDebugForceColorSpace nvkms_debug_force_color_space(void) { return NVKMS_DEBUG_FORCE_COLOR_SPACE_NONE; }
NvBool nvkms_enable_overlay_layers(void) { return NV_TRUE; }
NvBool nvkms_opportunistic_flip_sync(void) { return NV_TRUE; }
NvBool nvkms_debug_logging(void) { return nvk_debug_level == 0; }
NvBool nvkms_allow_write_combining(void) { return NV_TRUE; }

/* ---- not here: a phone's switch, Tegra's sync points, a panel's light ---- */

void   nvkms_extcon_report_hdmi(NvBool on) { (void)on; }
void   nvkms_extcon_report_hdmi_audio(NvBool on) { (void)on; }
NvBool nvkms_kernel_supports_syncpts(void) { return NV_FALSE; }
NvBool nvkms_syncpt_op(enum NvKmsSyncPtOp op, NvKmsSyncPtOpParams *p) { (void)op; (void)p; return NV_FALSE; }
struct nvkms_backlight_device *nvkms_register_backlight(NvU32 gpu, NvU32 display, void *priv, NvU32 now)
{
	(void)gpu; (void)display; (void)priv; (void)now;
	return NULL;
}
void nvkms_unregister_backlight(struct nvkms_backlight_device *b) { (void)b; }

/* ---- memory, text, time ---- */

void *nvkms_alloc(size_t size, NvBool zero)
{
	void *p;
	if (os_alloc_mem(&p, size) != NV_OK) return NULL;
	return zero ? memset(p, 0, size) : p;
}
void nvkms_free(void *p, size_t size) { (void)size; if (p) os_free_mem(p); }
void  *nvkms_memset(void *p, NvU8 c, size_t n) { return memset(p, c, n); }
void  *nvkms_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void  *nvkms_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
int    nvkms_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
size_t nvkms_strlen(const char *s) { return strlen(s); }
int    nvkms_strcmp(const char *a, const char *b) { return strcmp(a, b); }
int nvkms_vsnprintf(char *b, size_t n, const char *fmt, va_list ap) { return kvsnprintf(b, n, fmt, ap); }
int nvkms_snprintf(char *b, size_t n, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int r = kvsnprintf(b, n, fmt, ap);
	va_end(ap);
	return r;
}
void nvkms_log(const int level, const char *gpu, const char *msg)
{
	if (level == NVKMS_LOG_LEVEL_ERROR) kprintf(KERN_ERR "nvidia-modeset: %s%s\n", gpu, msg);
	else if (level == NVKMS_LOG_LEVEL_WARN) kprintf(KERN_WARN "nvidia-modeset: %s%s\n", gpu, msg);
	else kprintf(KERN_INFO "nvidia-modeset: %s%s\n", gpu, msg);
}
struct nvk_given nvk_given;
int nvkms_copyin(void *k, NvU64 u, size_t n)
{
	if (__atomic_load_n(&nvk_given.task, __ATOMIC_ACQUIRE) == task_current() && u == nvk_given.at) {
		if (n != nvk_given.n) return -EFAULT;
		memcpy(k, nvk_given.copy, n);
		return 0;
	}
	return copy_from_user(k, (void *)u, n) ? -EFAULT : 0;
}
int nvkms_copyout(NvU64 u, const void *k, size_t n) { return copy_to_user((void *)u, k, n) ? -EFAULT : 0; }
void nvkms_yield(void) { os_schedule(); }
void nvkms_dump_stack(void) { os_dump_stack(); }
NvU64 nvkms_get_usec(void) { return mono_ns() / 1000; }
void nvkms_usleep(NvU64 us)
{
	if (us < 1000) os_delay_us((NvU32)us);
	else ksleep_ms((us + 500) / 1000);
}

struct nvkms_sema_t { nvk_lock_t l; };
nvkms_sema_handle_t *nvkms_sema_alloc(void)
{
	nvkms_sema_handle_t *s = kmalloc(sizeof(*s));
	if (s) nvk_lock_init(&s->l, 1);
	return s;
}
void nvkms_sema_free(nvkms_sema_handle_t *s) { kfree(s); }
void nvkms_sema_down(nvkms_sema_handle_t *s) { nvk_lock_take(&s->l, 1); }
void nvkms_sema_up(nvkms_sema_handle_t *s) { nvk_lock_give(&s->l, 1); }

/* ---- a pointer that a timer may outlive ---- */

struct nvkms_ref_ptr { uint32_t refs; void *ptr; };    /* ptr: under the core's lock */
struct nvkms_ref_ptr *nvkms_alloc_ref_ptr(void *ptr)
{
	struct nvkms_ref_ptr *r = kmalloc(sizeof(*r));
	if (r) *r = (struct nvkms_ref_ptr){ 1, ptr };
	return r;
}
void nvkms_inc_ref(struct nvkms_ref_ptr *r) { __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED); }
void *nvkms_dec_ref(struct nvkms_ref_ptr *r)
{
	void *p = r->ptr;
	if (!__atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL)) kfree(r);
	return p;
}
void nvkms_free_ref_ptr(struct nvkms_ref_ptr *r)
{
	if (!r) return;
	r->ptr = NULL;
	nvkms_dec_ref(r);
}

/* ---- timers: a call into the core, once, from the queue's thread ---- */

struct nvkms_timer_t {
	work_t w;
	nvkms_timer_proc_t *proc;
	void  *data;
	NvU32  num;
	uint8_t by_ref;         /* data is a ref_ptr, and nobody has the timer's handle */
	uint8_t off, ran;       /* under the core's lock */
};
static long timer_deep(long a, long b, long c)
{
	struct nvkms_timer_t *t = (struct nvkms_timer_t *)a;
	(void)b; (void)c;
	nvk_lock_take(&core, 1);
	void *data = t->by_ref ? nvkms_dec_ref(t->data) : t->data;
	int gone = t->by_ref || t->off;
	if (!t->off && (data || !t->by_ref)) t->proc(data, t->num);
	/* it may have been let go by its own call */
	if (gone || t->off) kfree(t); else t->ran = 1;
	nvk_lock_give(&core, 1);
	return 0;
}
static void timer_run(work_t *w) { nvk_deep(timer_deep, (long)w, 0, 0); }
static struct nvkms_timer_t *timer_new(nvkms_timer_proc_t *proc, void *data, NvU32 num, NvU64 us, int by_ref)
{
	struct nvkms_timer_t *t = kmalloc(sizeof(*t));
	if (!t) return NULL;
	*t = (struct nvkms_timer_t){ .proc = proc, .data = data, .num = num, .by_ref = (uint8_t)by_ref };
	work_init(&t->w, timer_run);
	if (us) work_queue_after(&later, &t->w, us * 1000);
	else work_queue(&later, &t->w);
	return t;
}
nvkms_timer_handle_t *nvkms_alloc_timer(nvkms_timer_proc_t *proc, void *data, NvU32 num, NvU64 us)
{
	return timer_new(proc, data, num, us, 0);
}
NvBool nvkms_alloc_timer_with_ref_ptr(nvkms_timer_proc_t *proc, struct nvkms_ref_ptr *r, NvU32 num, NvU64 us)
{
	nvkms_inc_ref(r);
	if (timer_new(proc, r, num, us, 1)) return NV_TRUE;
	nvkms_dec_ref(r);
	return NV_FALSE;
}
void nvkms_free_timer(nvkms_timer_handle_t *t)      /* under the core's lock */
{
	if (!t) return;
	if (t->ran) kfree(t); else t->off = 1;
}

/* ---- the first core, and its cards ---- */

void nvkms_call_rm(void *ops) { rm_kernel_rmapi_op(&nvk_sp, ops); }
NvU32 nvkms_enumerate_gpus(nv_gpu_info_t *out)
{
	NvU32 n = 0;
	for (int i = 0; i < NVK_MAX_GPUS && n < NV_MAX_GPUS; i++) {
		nvk_gpu_t *g = nvk_gpus[i];
		if (!g || g->minor < 0) continue;
		memset(&out[n], 0, sizeof(out[n]));
		out[n].gpu_id = g->nv.gpu_id;
		out[n].pci_info.domain = g->nv.pci_info.domain;
		out[n].pci_info.bus = g->nv.pci_info.bus;
		out[n].pci_info.slot = g->nv.pci_info.slot;
		out[n].pci_info.function = g->nv.pci_info.function;
		n++;
	}
	return n;
}
NvBool nvkms_open_gpu(NvU32 id, NvBool reset_aware)
{
	nvk_gpu_t *g = nvk_gpu_by_id(id);
	if (!g || nvk_gpu_get(g)) return NV_FALSE;
	if (!reset_aware) rm_set_external_kernel_client_count(&nvk_sp, &g->nv, NV_TRUE);
	return NV_TRUE;
}
void nvkms_close_gpu(NvU32 id, NvBool reset_aware)
{
	nvk_gpu_t *g = nvk_gpu_by_id(id);
	if (!g) return;
	if (!reset_aware) rm_set_external_kernel_client_count(&nvk_sp, &g->nv, NV_FALSE);
	nvk_gpu_put(g);
}

/* ---- who has it open: a program, or a part of the kernel ---- */

struct nvkms_per_open {
	void *data;                     /* the core's; NULL once it is closed */
	struct NvKmsKapiDevice *dev;    /* of the kernel's part, else NULL */
	int   events;
	wait_queue_t wait;
	work_t tell;
};
static long tell_deep(long a, long b, long c)
{
	(void)b; (void)c;
	nvKmsKapiHandleEventQueueChange((struct NvKmsKapiDevice *)a);
	return 0;
}
static void tell_run(work_t *w)
{
	struct nvkms_per_open *o = (struct nvkms_per_open *)((char *)w - __builtin_offsetof(struct nvkms_per_open, tell));
	nvk_deep(tell_deep, (long)o->dev, 0, 0);
}

static struct nvkms_per_open *open_one(enum NvKmsClientType type, struct NvKmsKapiDevice *dev)
{
	struct nvkms_per_open *o = kmalloc(sizeof(*o));
	if (!o) return NULL;
	memset(o, 0, sizeof(*o));
	o->dev = dev;
	wait_queue_init(&o->wait);
	work_init(&o->tell, tell_run);
	nvk_lock_take(&core, 1);
	o->data = nvKmsOpen((NvU32)task_current()->tgid, type, o);
	nvk_lock_give(&core, 1);
	if (o->data) return o;
	kfree(o);
	return NULL;
}
static void close_one(struct nvkms_per_open *o)
{
	nvk_lock_take(&core, 1);
	nvKmsClose(o->data);
	o->data = NULL;
	nvk_lock_give(&core, 1);
	work_cancel_sync(&o->tell);
	kfree(o);
}
static NvBool call(struct nvkms_per_open *o, NvU32 cmd, NvU64 arg, size_t size)
{
	nvk_lock_take(&core, 1);
	NvBool ok = o->data && nvKmsIoctl(o->data, cmd, arg, size);
	nvk_lock_give(&core, 1);
	return ok;
}

void nvkms_event_queue_changed(nvkms_per_open_handle_t *o, NvBool some)
{
	if (o->dev) {
		if (some) work_queue(&later, &o->tell);
		return;
	}
	__atomic_store_n(&o->events, some, __ATOMIC_RELEASE);
	poll_src_wake(&o->wait, POLLIN | POLLPRI);
}

struct nvkms_per_open *nvkms_open_from_kapi(struct NvKmsKapiDevice *dev) { return open_one(NVKMS_CLIENT_KERNEL_SPACE, dev); }
void nvkms_close_from_kapi(struct nvkms_per_open *o) { close_one(o); }
NvBool nvkms_ioctl_from_kapi(struct nvkms_per_open *o, NvU32 cmd, void *arg, const size_t size)
{
	return call(o, cmd, (NvU64)arg, size);
}
/* no suspend waits here, so its lock is always free */
NvBool nvkms_ioctl_from_kapi_try_pmlock(struct nvkms_per_open *o, NvU32 cmd, void *arg, const size_t size)
{
	return call(o, cmd, (NvU64)arg, size);
}
void nvkms_lock_pm_from_kapi(void) {}
void nvkms_unlock_pm_from_kapi(void) {}

/* A sleep: from one to the other no call and no timer comes in, for the lock stays taken */
void nvk_modeset_hold(int on)       /* before a card's own lock, as everywhere */
{
	static int held;
	if (on && up) { nvk_lock_take(&core, 1); held = 1; }
	else if (!on && held) { held = 0; nvk_lock_give(&core, 1); }
}
void nvk_modeset_sleep(NvU32 id) { if (up) nvKmsSuspend(id); }
void nvk_modeset_wake(NvU32 id) { if (up) nvKmsResume(id); }

/* ---- /dev/nvidia-modeset ---- */

static vfs_fops_t fops;

NvBool nvkms_fd_is_nvidia_chardev(int fd)
{
	vfs_file_t *f = fget_locked(task_current()->fds, fd);
	if (!f) return NV_FALSE;
	NvBool is = f->inode && S_ISCHR(f->inode->mode) && f->inode->rdev >> 8 == NVK_MAJOR;
	nvk_fput(f);
	return is;
}
/* Under the core's lock, which a close needs before it frees what this gives. */
void *nvkms_get_per_open_data(int fd)
{
	vfs_file_t *f = fget_locked(task_current()->fds, fd);
	if (!f) return NULL;
	struct nvkms_per_open *o = f->inode && f->inode->fops == &fops ? f->priv : NULL;
	void *data = o ? o->data : NULL;
	nvk_fput(f);
	return data;
}

static long open_deep(long a, long b, long c)
{
	(void)b; (void)c;
	if (!nvk_wait_core() || !up) return -ENODEV;
	struct nvkms_per_open *o = open_one(NVKMS_CLIENT_USER_SPACE, NULL);
	if (!o) return -EPERM;
	((vfs_file_t *)a)->priv = o;
	return 0;
}
static int ms_open(vfs_inode_t *in, vfs_file_t *f, int flags) { (void)in; (void)flags; return nvk_may_open() ? (int)nvk_enter(open_deep, (long)f, 0, 0) : -EACCES; }
static long close_deep(long a, long b, long c) { (void)b; (void)c; close_one((struct nvkms_per_open *)a); return 0; }
static int ms_close(vfs_file_t *f)
{
	if (f->priv) nvk_enter(close_deep, (long)f->priv, 0, 0);
	f->priv = NULL;
	return 0;
}
static long ioctl_deep(long a, long b, long c)
{
	struct NvKmsIoctlParams p;
	if (((uint32_t)b & 0xff) != NVKMS_IOCTL_CMD || (((uint32_t)b >> 16) & 0x3fff) != sizeof(p)) return -ENOTTY;
	if (copy_from_user(&p, (void *)c, sizeof(p))) return -EFAULT;
	return call((struct nvkms_per_open *)a, p.cmd, p.address, p.size) ? 0 : -EPERM;
}
static int ms_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg) { return (int)nvk_enter(ioctl_deep, (long)f->priv, (long)cmd, (long)arg); }
static int ms_poll(vfs_file_t *f)
{
	return __atomic_load_n(&((struct nvkms_per_open *)f->priv)->events, __ATOMIC_ACQUIRE) ? POLLIN | POLLPRI : 0;
}
static struct poll_src *ms_poll_src(vfs_file_t *f) { return &((struct nvkms_per_open *)f->priv)->wait; }
static vfs_fops_t fops = {
	.open = ms_open, .close = ms_close, .ioctl = ms_ioctl, .poll = ms_poll, .poll_src = ms_poll_src,
};

void nvk_modeset_device(void)
{
	devfs_register_device("nvidia-modeset", S_IFCHR | 0600, NVK_MAJOR << 8 | MODESET_MINOR, &fops);
}
/* the first core is up */
void nvk_modeset_start(void)
{
	nvk_lock_init(&core, 1);
	workq_init(&later);
	workq_start(&later, "nv_modeset", 1);
	nvk_lock_take(&core, 1);
	up = nvKmsModuleLoad();
	nvk_lock_give(&core, 1);
	if (!up) kprintf(KERN_ERR "nvidia-modeset: did not start\n");
	else nvk_render_start();
}
