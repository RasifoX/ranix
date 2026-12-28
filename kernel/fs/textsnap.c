/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* textsnap: the open-file copy of a synthetic text file (see textsnap.h) */
#include <kernel/fs/textsnap.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>

void textsnap_init(textsnap_t *sn)
{
	*sn = (textsnap_t){ .lock = MUTEX_INIT };
}

void textsnap_drop(textsnap_t *sn)
{
	if (sn && sn->phys) buddy_free(sn->phys, sn->order);
	if (sn) { sn->phys = 0; sn->len = 0; }
}

/* Render into one page, then into twice the room while the output fills it.
 * At max_order, or when memory runs out, what fit is kept. */
static int textsnap_render(textsnap_t *sn, textsnap_fill_t fill, void *arg, int max_order)
{
	textsnap_drop(sn);
	for (int order = 0; ; order++) {
		uint64_t phys = (uint64_t)buddy_alloc(order);
		int last = order >= max_order;
		if (!phys) {
			if (!order) return -ENOMEM;
			order--;   /* no room for more: keep what the smaller one holds */
			phys = (uint64_t)buddy_alloc(order);
			if (!phys) return -ENOMEM;
			last = 1;
		}
		size_t sz = (size_t)TEXTSNAP_PAGE << order;
		int n = fill(arg, (char *)PHYS_TO_VIRT(phys), sz);
		if (n < 0) { buddy_free(phys, order); return n; }
		if ((size_t)n < sz || last) {
			sn->phys = phys; sn->order = order; sn->len = (size_t)n < sz ? n : (int)sz;
			return 0;
		}
		buddy_free(phys, order);
	}
}

static ssize_t read_locked(textsnap_t *sn, vfs_file_t *f, void *ubuf, size_t len,
                           textsnap_fill_t fill, void *arg, int max_order)
{
	off_t pos = __atomic_load_n(&f->pos, __ATOMIC_RELAXED);   /* once: an lseek beside a read moves it */
	if (pos == 0 || !sn->phys) {
		int r = textsnap_render(sn, fill, arg, max_order);
		if (r < 0) return r;
	}
	if (pos < 0 || pos >= (off_t)sn->len) return 0;
	size_t avail = (size_t)(sn->len - pos);
	if (len > avail) len = avail;
	if (fop_copy_to(ubuf, (char *)PHYS_TO_VIRT(sn->phys) + pos, len) != 0) return -EFAULT;
	f->pos = pos + (off_t)len;
	return (ssize_t)len;
}

ssize_t textsnap_read(textsnap_t *sn, vfs_file_t *f, void *ubuf, size_t len,
                      textsnap_fill_t fill, void *arg, int max_order)
{
	if (mutex_lock_killable(&sn->lock)) return -EINTR;
	ssize_t r = read_locked(sn, f, ubuf, len, fill, arg, max_order);
	mutex_unlock(&sn->lock);
	return r;
}
