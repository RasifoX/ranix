/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef TEXTSNAP_H
#define TEXTSNAP_H

#include <kernel/sync.h>
#include <kernel/vfs.h>

/* The text of a synthetic file (/proc, cgroupfs) as an open file keeps it, as
 * Linux's seq_file: rendered whole when read from offset 0, kept with the open
 * file, and later reads go on from the copy, so a long list is never cut at a
 * buffer's size and a reader that takes it in pieces sees one consistent
 * text. The renderer is given one page first and twice the room while its
 * output fills what it got, up to TEXTSNAP_PAGE << max_order.
 *
 * Several tasks may read one open file at once: read() holds the file's position,
 * pread and splice do not. The text has a lock of its own, held from the rendering
 * to the end of the copy, so none renders anew under another that still copies.
 * Whoever embeds a textsnap_t makes it as the file is opened, not at the first
 * read: two first reads would each make one. */
#define TEXTSNAP_PAGE 4096

typedef struct { uint64_t phys; int order; int len; mutex_t lock; } textsnap_t;

/* fill renders the whole text into buf (sz bytes) and returns its length; a
 * length of sz (or more) means it did not fit. Negative: an error to return. */
typedef int (*textsnap_fill_t)(void *arg, char *buf, size_t sz);

ssize_t textsnap_read(textsnap_t *sn, vfs_file_t *f, void *ubuf, size_t len,
                      textsnap_fill_t fill, void *arg, int max_order);
void    textsnap_init(textsnap_t *sn);
void    textsnap_drop(textsnap_t *sn);   /* at the last close: the rendered text, kept until here */

#endif
