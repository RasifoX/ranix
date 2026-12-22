/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Line disciplines (ldisc.h): the table TIOCSETD chooses from, and the calls
 * between a terminal line and the discipline on it.
 *
 * A discipline's data goes away in its close(), so a change first stops new
 * calls (changing) and waits for the ones inside (users); only then is close()
 * called. A read or write that meets a change waits for its end. Bytes that come
 * in meanwhile are dropped: they belong to neither side. The spinlock is only
 * held to count, never across a call.
 * /proc/tty/ldiscs lists the table.
 *
 * N_NULL is here too: a line that is put aside. What comes in meanwhile is
 * dropped; Linux holds some of it for the next discipline.
 */
#include <kernel/tty/ldisc.h>
#include <kernel/termios_abi.h>
#include <kernel/kout.h>
#include <kernel/proc.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/lib/string.h>

static ssize_t null_read(tty_line_t *l, void *buf, size_t n) { (void)l; (void)buf; (void)n; return -EOPNOTSUPP; }
static ssize_t null_write(tty_line_t *l, const void *buf, size_t n) { (void)l; (void)buf; (void)n; return -EOPNOTSUPP; }
static const tty_ldisc_t null_ldisc = { .num = N_NULL, .name = "n_null", .read = null_read, .write = null_write };

static const tty_ldisc_t *ldiscs[TTY_LDISC_MAX] = { [N_NULL] = &null_ldisc };

void tty_ldisc_register(const tty_ldisc_t *d)
{
	if (d->num > N_TTY && d->num < TTY_LDISC_MAX) __atomic_store_n(&ldiscs[d->num], d, __ATOMIC_RELEASE);
}

static const tty_ldisc_t *ldisc_find(int num)
{
	return num > N_TTY && num < TTY_LDISC_MAX ? __atomic_load_n(&ldiscs[num], __ATOMIC_ACQUIRE) : NULL;
}

/* "name" padded to 10, a blank, the number in two places: Linux's columns */
int tty_ldiscs_list(char *buf, int size)
{
	kout_t o;
	kout_init(&o, buf, (size_t)size);
	for (int i = N_TTY; i < TTY_LDISC_MAX; i++) {
		const tty_ldisc_t *d = ldisc_find(i);
		if (!d && i != N_TTY) continue;
		size_t end = o.len + 11;
		kout_s(&o, d ? d->name : "n_tty");
		do kout_c(&o, ' '); while (o.len < end && o.len + 1 < o.cap);
		if (i < 10) kout_c(&o, ' ');
		kout_u(&o, (uint64_t)i);
		kout_c(&o, '\n');
	}
	return (int)o.len;
}

void tty_line_init(tty_line_t *l, const tty_line_ops_t *ops, void *tty, struct poll_src *pollers)
{
	memset(l, 0, sizeof *l);
	l->lock = (spinlock_t)SPINLOCK_INIT;
	l->set_lock = (mutex_t)MUTEX_INIT;
	wait_queue_init(&l->idle);
	l->ops = ops;
	l->tty = tty;
	l->pollers = pollers;
}

/* ---- calls into the discipline ---- */

/* The discipline, held until line_unref; NULL for N_TTY or during a change */
static const tty_ldisc_t *line_ref(tty_line_t *l)
{
	uint64_t f = spin_lock_irq(&l->lock);
	const tty_ldisc_t *d = l->changing ? NULL : l->disc;
	if (d) l->users++;
	spin_unlock_irq(&l->lock, f);
	return d;
}

/* The same for a program's call, which may sleep: after the change. NULL: N_TTY */
static const tty_ldisc_t *line_ref_wait(tty_line_t *l)
{
	if (!tty_line_taken(l)) return NULL;
	uint64_t f = spin_lock_irq(&l->lock);
	while (l->changing) {
		sleep_on_locked(&l->idle, &l->lock, f);
		f = spin_lock_irq(&l->lock);
	}
	const tty_ldisc_t *d = l->disc;
	if (d) l->users++;
	spin_unlock_irq(&l->lock, f);
	return d;
}

static void line_unref(tty_line_t *l)
{
	uint64_t f = spin_lock_irq(&l->lock);
	int last = --l->users == 0 && l->changing;
	if (last) wake_up(&l->idle);       /* under the lock: once it is dropped the line may be gone */
	spin_unlock_irq(&l->lock, f);
}

int tty_line_receive(tty_line_t *l, const uint8_t *p, size_t n)
{
	if (!tty_line_taken(l)) return 0;
	const tty_ldisc_t *d = line_ref(l);
	if (!d) return 1;                  /* being changed: nobody's bytes */
	if (d->receive && n) d->receive(l, p, n);
	line_unref(l);
	return 1;
}

void tty_line_damaged(tty_line_t *l)
{
	const tty_ldisc_t *d = tty_line_taken(l) ? line_ref(l) : NULL;
	if (!d) return;
	if (d->damaged) d->damaged(l);
	line_unref(l);
}

void tty_line_wakeup(tty_line_t *l)
{
	const tty_ldisc_t *d = tty_line_taken(l) ? line_ref(l) : NULL;
	if (!d) return;
	if (d->wakeup) d->wakeup(l);
	line_unref(l);
}

int tty_line_read(tty_line_t *l, void *buf, size_t n, ssize_t *ret)
{
	const tty_ldisc_t *d = line_ref_wait(l);
	if (!d) return 0;
	*ret = d->read ? d->read(l, buf, n) : -EIO;
	line_unref(l);
	return 1;
}

int tty_line_write_file(tty_line_t *l, const void *buf, size_t n, ssize_t *ret)
{
	const tty_ldisc_t *d = line_ref_wait(l);
	if (!d) return 0;
	*ret = d->write ? d->write(l, buf, n) : -EIO;
	line_unref(l);
	return 1;
}

int tty_line_poll(tty_line_t *l, int *ret)
{
	const tty_ldisc_t *d = tty_line_taken(l) ? line_ref(l) : NULL;
	if (!d) {                          /* N_TTY; during a change: nothing ready, look again later */
		*ret = 0;
		return tty_line_taken(l);
	}
	*ret = d->poll ? d->poll(l) : 0;
	line_unref(l);
	return 1;
}

/* ---- changing it ---- */

/* From the current discipline to d (NULL: N_TTY). set_lock held. When d does not
 * open, the old one is opened again, as on Linux; if that fails too, N_TTY. */
static int line_change(tty_line_t *l, const tty_ldisc_t *d)
{
	const tty_ldisc_t *old = l->disc;
	uint64_t f = spin_lock_irq(&l->lock);
	l->changing = 1;
	while (l->users) {
		sleep_on_locked(&l->idle, &l->lock, f);
		f = spin_lock_irq(&l->lock);
	}
	spin_unlock_irq(&l->lock, f);

	if (old && old->close) old->close(l);
	l->data = NULL;
	int r = d && d->open ? d->open(l) : 0;
	if (r) {
		l->data = NULL;
		d = old && (!old->open || old->open(l) == 0) ? old : NULL;
	}
	f = spin_lock_irq(&l->lock);
	__atomic_store_n(&l->disc, d, __ATOMIC_RELEASE);
	spin_unlock_irq(&l->lock, f);
	if (l->ops->changed) l->ops->changed(l->tty, d ? d->num : N_TTY);
	f = spin_lock_irq(&l->lock);
	l->changing = 0;
	wake_up(&l->idle);
	spin_unlock_irq(&l->lock, f);
	poll_src_wake(l->pollers, POLL_ANY);
	return r;
}

/* ---- hung up where nothing may sleep ---- */

/* Lines whose discipline the thread is to take off. It starts with the first
 * discipline anybody chooses: without one there is nothing to take off. */
static struct {
	spinlock_t   lock;
	wait_queue_t wq;
	tty_line_t  *first;
	int          started;
} hung = { .lock = SPINLOCK_INIT, .wq = WAIT_QUEUE_INIT };

/* set_lock held: N_TTY again if l was hung up, by whoever comes here first (the
 * thread, the next TIOCSETD, the last close) */
static void hangup_finish(tty_line_t *l)
{
	uint64_t f = spin_lock_irq(&hung.lock);
	int was = l->hanging;
	for (tty_line_t **p = &hung.first; was && *p; p = &(*p)->hang_next)
		if (*p == l) { *p = l->hang_next; break; }
	l->hanging = 0;
	spin_unlock_irq(&hung.lock, f);
	if (was && l->disc) line_change(l, NULL);
}

static void hangup_thread(void)
{
	for (;;) {
		uint64_t f = spin_lock_irq(&hung.lock);
		while (!hung.first) {
			sleep_on_locked(&hung.wq, &hung.lock, f);
			f = spin_lock_irq(&hung.lock);
		}
		tty_line_t *l = hung.first;        /* lines are kept for ever */
		spin_unlock_irq(&hung.lock, f);
		mutex_lock(&l->set_lock);
		hangup_finish(l);
		mutex_unlock(&l->set_lock);
	}
}

static int hangup_ready(void)
{
	uint64_t f = spin_lock_irq(&hung.lock);
	int start = !hung.started;
	hung.started = 1;
	spin_unlock_irq(&hung.lock, f);
	if (!start || proc_create("ldisc", hangup_thread) > 0) return 0;
	hung.started = 0;
	return -ENOMEM;
}

void tty_line_hangup_soon(tty_line_t *l, int again)
{
	uint64_t f = spin_lock_irq(&hung.lock);
	if (!again) l->dead = 1;
	if (hung.started && !l->hanging) {
		l->hanging = 1;
		l->hang_next = hung.first;
		hung.first = l;
		wake_up(&hung.wq);
	}
	spin_unlock_irq(&hung.lock, f);
}

/* ---- TIOCSETD ---- */

static int line_set(tty_line_t *l, int num)
{
	const tty_ldisc_t *d = ldisc_find(num);
	if (num != N_TTY && !d) return -EINVAL;     /* Linux: its module cannot be loaded */
	if (d && hangup_ready()) return -ENOMEM;
	if (mutex_lock_killable(&l->set_lock)) return -EINTR;
	hangup_finish(l);
	int r = l->dead ? -EIO : l->disc == d ? 0 : line_change(l, d);
	mutex_unlock(&l->set_lock);
	return r;
}

/* The ioctls Linux's N_TTY answers and not the terminal's driver */
static int is_termios_ioctl(uint32_t cmd)
{
	switch (cmd) {
	case 0x5401: case 0x5402: case 0x5403: case 0x5404:    /* TCGETS, TCSETS, TCSETSW, TCSETSF */
	case TCGETS2: case TCSETS2: case TCSETSW2: case TCSETSF2:
	case TCGETA: case TCSETA: case TCSETAW: case TCSETAF:
	case 0x540A: case 0x540B:                              /* TCXONC, TCFLSH */
	case 0x5411: case 0x541B:                              /* TIOCOUTQ, FIONREAD */
		return 1;
	}
	return 0;
}

int tty_line_ioctl(tty_line_t *l, uint32_t cmd, uint64_t arg, int *ret)
{
	int num;
	if (cmd == TIOCGETD) {
		const tty_ldisc_t *d = __atomic_load_n(&l->disc, __ATOMIC_ACQUIRE);
		num = d ? d->num : N_TTY;
		*ret = l->dead ? -EIO : copy_to_user((void *)(uintptr_t)arg, &num, sizeof num) ? -EFAULT : 0;
		return 1;
	}
	if (cmd == TIOCSETD) {
		*ret = copy_from_user(&num, (const void *)(uintptr_t)arg, sizeof num) ? -EFAULT : line_set(l, num);
		return 1;
	}
	const tty_ldisc_t *d = line_ref_wait(l);
	if (!d) return 0;
	int r = d->ioctl ? d->ioctl(l, cmd, arg) : -ENOIOCTLCMD;
	if (r == -ENOIOCTLCMD && !d->termios && is_termios_ioctl(cmd)) r = d->ioctl ? -ENOTTY : -EINVAL;
	line_unref(l);
	if (r == -ENOIOCTLCMD) return 0;
	*ret = r;
	return 1;
}

void tty_line_release(tty_line_t *l)
{
	if (!tty_line_taken(l) && !l->hanging) return;
	mutex_lock(&l->set_lock);
	hangup_finish(l);
	if (l->disc) line_change(l, NULL);
	mutex_unlock(&l->set_lock);
}

void tty_line_hangup(tty_line_t *l)
{
	mutex_lock(&l->set_lock);
	l->dead = 1;
	hangup_finish(l);
	if (l->disc) line_change(l, NULL);
	mutex_unlock(&l->set_lock);
}

void tty_line_revive(tty_line_t *l)
{
	l->dead = 0;
}
