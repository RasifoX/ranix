/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Input devices: the file side of /dev/input/eventN and /dev/input/jsN (open,
 * read, write, poll, ioctl). Included by drivers/input/input_dev.c, not built
 * alone. The ioctls answer as Linux's drivers/input/evdev.c does: the sizes
 * returned, ENOENT for a missing phys or uniq, EBUSY for a second grab, EINVAL
 * for a type the device cannot have, ENODEV once revoked or gone.
 */

#define IOC_DIR(c)  ((c) >> 30)
#define IOC_TYPE(c) (((c) >> 8) & 0xff)
#define IOC_NR(c)   ((c) & 0xff)
#define IOC_SIZE(c) (((c) >> 16) & 0x3fff)

static int idev_open(vfs_inode_t *in, vfs_file_t *f, int js)
{
	input_dev_t *d = in->priv;
	ev_client_t *c = kmalloc(sizeof *c);
	if (!c) return -ENOMEM;
	memset(c, 0, sizeof *c);
	c->dev = d;
	c->js = js;
	uint64_t g = spin_lock_irq(&g_idev_lock);
	int ok = d->present;
	if (ok) d->opens++;
	spin_unlock_irq(&g_idev_lock, g);
	if (!ok) {
		kfree(c);
		return -ENODEV;
	}
	uint64_t fl = spin_lock_irq(&d->lock);
	if (js) {                                  /* the state as it is, marked init */
		for (uint32_t k = 0; k < INPUT_DEV_KEYS; k++) {
			if (!bit(d->info.keybits, k)) continue;
			struct input_event e = { .type = EV_KEY, .code = (uint16_t)k, .value = bit(d->keystate, k) };
			cl_push_js(d, c, &e, 0x80);
		}
		for (uint16_t a = 0; a < 64; a++) {
			if (!(d->info.absbits >> a & 1)) continue;
			struct input_event e = { .type = EV_ABS, .code = a, .value = d->absval[a] };
			cl_push_js(d, c, &e, 0x80);
		}
	}
	c->next = d->clients;
	d->clients = c;
	spin_unlock_irq(&d->lock, fl);
	f->priv = c;
	return 0;
}

static int evd_open(vfs_inode_t *in, vfs_file_t *f, int flags) { (void)flags; return idev_open(in, f, 0); }
static int jsd_open(vfs_inode_t *in, vfs_file_t *f, int flags) { (void)flags; return idev_open(in, f, 1); }

static int idev_close(vfs_file_t *f)
{
	ev_client_t *c = f->priv;
	if (!c) return 0;
	input_dev_t *d = c->dev;
	uint64_t fl = spin_lock_irq(&d->lock);
	for (ev_client_t **p = &d->clients; *p; p = &(*p)->next)
		if (*p == c) { *p = c->next; break; }
	if (d->grab == c) d->grab = 0;
	spin_unlock_irq(&d->lock, fl);
	uint64_t g = spin_lock_irq(&g_idev_lock);
	d->opens--;
	spin_unlock_irq(&g_idev_lock, g);
	kfree(c);
	f->priv = 0;
	return 0;
}

static ssize_t idev_read(vfs_file_t *f, void *buf, size_t len)
{
	ev_client_t *c = f->priv;
	input_dev_t *d = c->dev;
	size_t rec = c->js ? sizeof(struct js_event) : sizeof(struct input_event);
	if (len < rec) return -EINVAL;
	uint8_t k[16 * sizeof(struct input_event)];
	size_t max = len < sizeof k ? len : sizeof k, n = 0;
	uint64_t fl = spin_lock_irq(&d->lock);
	while (c->head == c->tail || c->revoked) {
		if (!d->present || c->revoked) { spin_unlock_irq(&d->lock, fl); return -ENODEV; }
		if (f->flags & O_NONBLOCK) { spin_unlock_irq(&d->lock, fl); return -EAGAIN; }
		if (task_has_actionable_signal()) { spin_unlock_irq(&d->lock, fl); return -EINTR; }
		sleep_on_locked(&d->wq, &d->lock, fl);
		fl = spin_lock_irq(&d->lock);
	}
	while (c->head != c->tail && n + rec <= max) {
		if (c->js) memcpy(k + n, &c->jq[c->tail], rec);
		else       memcpy(k + n, &c->q[c->tail], rec);
		c->tail = (c->tail + 1) % CL_RING;
		n += rec;
	}
	spin_unlock_irq(&d->lock, fl);
	return fop_copy_to(buf, k, n) ? -EFAULT : (ssize_t)n;
}

/* Events written to an evdev node go to the device as if its driver had
 * reported them (Linux's input_inject_event): an LED a compositor sets, or a
 * test's keys. They reach this node's readers, not the console. */
static ssize_t evd_write(vfs_file_t *f, const void *buf, size_t len)
{
	ev_client_t *c = f->priv;
	input_dev_t *d = c->dev;
	if (len < sizeof(struct input_event)) return -EINVAL;
	if (!d->present || c->revoked) return -ENODEV;
	size_t done = 0;
	while (done + sizeof(struct input_event) <= len) {
		struct input_event e;
		if (fop_copy_from(&e, (const uint8_t *)buf + done, sizeof e)) return done ? (ssize_t)done : -EFAULT;
		if (e.type == EV_SYN && e.code == 0) input_dev_sync(d);
		else if (e.type != EV_SYN) input_dev_report(d, e.type, e.code, e.value);
		done += sizeof e;
	}
	return (ssize_t)done;
}

static int idev_poll(vfs_file_t *f)
{
	ev_client_t *c = f->priv;
	int in = c->head != c->tail;
	if (!c->dev->present || c->revoked) return (in && !c->revoked ? POLLIN_SET : 0) | POLLERR | POLLHUP;
	return (in ? POLLIN_SET : 0) | POLLOUT_SET;
}
static struct poll_src *idev_poll_src(vfs_file_t *f) { return &((ev_client_t *)f->priv)->dev->wq; }

/* Copy n bytes of src to the caller, at most the size the request carries.
 * Returns the bytes copied, as Linux's evdev does. */
static int put_var(uint64_t arg, uint32_t cmd, const void *src, size_t n)
{
	size_t sz = IOC_SIZE(cmd);
	if (n > sz) n = sz;
	return copy_to_user((void *)(uintptr_t)arg, src, n) ? -EFAULT : (int)n;
}

/* A string as str_to_user: with its NUL, cut to the request; ENOENT when none */
static int put_str(uint64_t arg, uint32_t cmd, const char *s)
{
	if (!s[0]) return -ENOENT;
	return put_var(arg, cmd, s, strlen(s) + 1);
}

/* EVIOCGBIT(type): the device's bits of that type, BITS_TO_LONGS(TYPE_MAX)
 * longs, EINVAL for a type evdev does not describe (EV_REP among them) */
static int evd_bits(input_dev_t *d, uint32_t cmd, uint64_t arg)
{
	uint64_t one = 0, z[2] = {0, 0};
	switch (IOC_NR(cmd) - 0x20) {
	case 0:            one = d->evbits; break;
	case EV_KEY:       return put_var(arg, cmd, d->info.keybits, sizeof d->info.keybits);
	case INPUT_EV_REL: one = d->info.relbits; break;
	case EV_ABS:       one = d->info.absbits; break;
	case INPUT_EV_MSC: one = d->info.mscbits; break;
	case INPUT_EV_SW:  one = d->info.swbits; break;
	case INPUT_EV_LED: one = d->info.ledbits; break;
	case INPUT_EV_SND: break;
	case INPUT_EV_FF:  return put_var(arg, cmd, z, 16);   /* FF_MAX 0x7f: two longs */
	default:           return -EINVAL;
	}
	return put_var(arg, cmd, &one, 8);
}

/* EVIOCGMTSLOTS: an axis' number in, its value in each slot out after it, as many
 * as the request has room for */
static int evd_mtslots(input_dev_t *d, uint32_t cmd, uint64_t arg)
{
	uint32_t code = 0;
	int32_t v[INPUT_MT_SLOTS] = { 0 };
	int n = (int)(IOC_SIZE(cmd) / 4) - 1;
	if (!d->mtslots || n < 0) return -EINVAL;
	if (copy_from_user(&code, (const void *)(uintptr_t)arg, 4)) return -EFAULT;
	if (!is_mt(d, code)) return -EINVAL;
	if (n > d->mtslots) n = d->mtslots;
	uint64_t fl = spin_lock_irq(&d->lock);
	for (int s = 0; s < n; s++) v[s] = d->mtval[s][code - INPUT_ABS_MT_FIRST];
	spin_unlock_irq(&d->lock, fl);
	return n && copy_to_user((void *)(uintptr_t)(arg + 4), v, (size_t)n * 4) ? -EFAULT : 0;
}

static int evd_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	ev_client_t *c = f->priv;
	input_dev_t *d = c->dev;
	void *ua = (void *)(uintptr_t)arg;
	if (c->revoked || !d->present) return -ENODEV;
	if (IOC_TYPE(cmd) != 'E') return -EINVAL;
	uint32_t nr = IOC_NR(cmd);
	/* the fixed-size requests first, by their whole number */
	switch (cmd) {
	case 0x80044501: { int v = 0x010001; return copy_to_user(ua, &v, 4) ? -EFAULT : 0; }   /* GVERSION */
	case 0x80084502: {                                                                     /* GID */
		uint16_t id[4] = { d->info.bustype, d->info.vendor, d->info.product, d->info.version };
		return copy_to_user(ua, id, 8) ? -EFAULT : 0;
	}
	case 0x80084503: {                                                                     /* GREP */
		if (!d->info.rep) return -ENOSYS;
		int r[2] = { d->rep[0], d->rep[1] };
		return copy_to_user(ua, r, 8) ? -EFAULT : 0;
	}
	case 0x40084503: {                                                                     /* SREP */
		int r[2];
		if (!d->info.rep) return -ENOSYS;
		if (copy_from_user(r, ua, 8)) return -EFAULT;
		uint64_t fl = spin_lock_irq(&d->lock);
		d->rep[0] = r[0];
		d->rep[1] = r[1];
		spin_unlock_irq(&d->lock, fl);
		return 0;
	}
	case 0x80044584: { int z = 0; return copy_to_user(ua, &z, 4) ? -EFAULT : 0; }          /* GEFFECTS */
	case 0x40044590: {                                                                     /* GRAB */
		uint64_t fl = spin_lock_irq(&d->lock);
		int r = 0;
		if (arg) { if (d->grab) r = -EBUSY; else d->grab = c; }
		else if (d->grab == c) d->grab = 0;
		else r = -EINVAL;
		spin_unlock_irq(&d->lock, fl);
		return r;
	}
	case 0x40044591: {                                                                     /* REVOKE */
		if (arg) return -EINVAL;
		uint64_t fl = spin_lock_irq(&d->lock);
		c->revoked = 1;
		if (d->grab == c) d->grab = 0;
		c->head = c->tail = 0;
		spin_unlock_irq(&d->lock, fl);
		poll_src_gone(&d->wq);
		return 0;
	}
	case 0x400445a0: {                                                                     /* SCLOCKID */
		int id;
		if (copy_from_user(&id, ua, 4)) return -EFAULT;
		int k = id == 0 ? 0 : id == 1 ? 1 : id == 7 ? 2 : -1;    /* REALTIME, MONOTONIC, BOOTTIME */
		if (k < 0) return -EINVAL;
		uint64_t fl = spin_lock_irq(&d->lock);
		if (c->clk != k) {                     /* the queued times are on the old clock */
			int had = c->head != c->tail;
			c->clk = k;
			c->head = c->tail = 0;
			if (had) {
				struct input_event e = { .type = EV_SYN, .code = 3, .value = 0 };
				ev_time_t t;
				ev_now(&t);
				e.time.tv_sec = t.sec[k];
				e.time.tv_usec = t.usec[k];
				cl_put(c, &e);
			}
		}
		spin_unlock_irq(&d->lock, fl);
		return 0;
	}
	}
	if (IOC_DIR(cmd) != 2) return -EINVAL;
	if (nr >= 0x20 && nr < 0x40) return evd_bits(d, cmd, arg);
	if (nr >= 0x40 && nr < 0x80) {                                        /* GABS */
		uint32_t a = nr - 0x40;
		if (!d->info.absbits) return -EINVAL;
		int32_t ai[6] = { 0 };
		if (d->info.absbits >> a & 1) {
			ai[0] = d->absval[a]; ai[1] = d->info.absmin[a]; ai[2] = d->info.absmax[a];
			ai[3] = d->info.absfuzz[a]; ai[4] = d->info.absflat[a];
			ai[5] = d->info.absres[a];
		}
		return put_var(arg, cmd, ai, sizeof ai) < 0 ? -EFAULT : 0;
	}
	switch (nr) {
	case 0x06: return put_str(arg, cmd, d->info.name);                    /* GNAME */
	case 0x07: return put_str(arg, cmd, d->info.phys);                    /* GPHYS */
	case 0x08: return put_str(arg, cmd, d->info.uniq);                    /* GUNIQ */
	case 0x09: { uint64_t p = d->info.propbits; return put_var(arg, cmd, &p, 8); }   /* GPROP */
	case 0x0a: return evd_mtslots(d, cmd, arg);                           /* GMTSLOTS */
	case 0x18: case 0x19: case 0x1a: case 0x1b: {                         /* GKEY, GLED, GSND, GSW */
		uint64_t s[INPUT_DEV_KEYS / 64] = { 0 };
		uint64_t fl = spin_lock_irq(&d->lock);
		if (nr == 0x18) memcpy(s, d->keystate, sizeof s);
		else if (nr == 0x19) s[0] = d->ledstate;
		else if (nr == 0x1b) s[0] = d->swstate;
		spin_unlock_irq(&d->lock, fl);
		return put_var(arg, cmd, s, nr == 0x18 ? sizeof s : 8);
	}
	}
	return -EINVAL;
}

static int jsd_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	ev_client_t *c = f->priv;
	input_dev_t *d = c->dev;
	void *ua = (void *)(uintptr_t)arg;
	if (IOC_TYPE(cmd) != 'j') return -EINVAL;
	int nb = js_index(d->info.keybits, INPUT_DEV_KEYS), na = js_index(&d->info.absbits, 64);
	switch (IOC_NR(cmd)) {
	case 0x01: { uint32_t v = 0x020100; return copy_to_user(ua, &v, 4) ? -EFAULT : 0; }   /* GVERSION */
	case 0x11: { uint8_t v = (uint8_t)na; return copy_to_user(ua, &v, 1) ? -EFAULT : 0; } /* GAXES */
	case 0x12: { uint8_t v = (uint8_t)nb; return copy_to_user(ua, &v, 1) ? -EFAULT : 0; } /* GBUTTONS */
	case 0x13: return put_var(arg, cmd, d->info.name, strlen(d->info.name) + 1);           /* GNAME */
	case 0x32: {                                                                         /* GAXMAP */
		uint8_t m[64] = {0};
		for (int a = 0, i = 0; a < 64; a++) if (d->info.absbits >> a & 1) m[i++] = (uint8_t)a;
		return put_var(arg, cmd, m, sizeof m) < 0 ? -EFAULT : 0;
	}
	case 0x34: {                                                                         /* GBTNMAP */
		uint16_t *m = kmalloc(1024);
		if (!m) return -ENOMEM;
		memset(m, 0, 1024);
		for (int k = 0, i = 0; k < INPUT_DEV_KEYS && i < 512; k++) if (bit(d->info.keybits, k)) m[i++] = (uint16_t)k;
		int r = put_var(arg, cmd, m, 1024) < 0 ? -EFAULT : 0;
		kfree(m);
		return r;
	}
	}
	return -EINVAL;
}

static vfs_fops_t evd_fops = {
	.takes_async = 1,
	.open = evd_open, .close = idev_close, .read = idev_read, .write = evd_write,
	.poll = idev_poll, .poll_src = idev_poll_src, .ioctl = evd_ioctl,
};
static vfs_fops_t jsd_fops = {
	.takes_async = 1,
	.open = jsd_open, .close = idev_close, .read = idev_read, .ioctl = jsd_ioctl,
	.poll = idev_poll, .poll_src = idev_poll_src,
};
