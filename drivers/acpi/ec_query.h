/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The two parts of the controller's events that ask nothing of the interpreter
 * (ec_events.c): the question for the next one, and which of its methods tell of a
 * device. Pure, for tests/host_ec_query.c. */
#ifndef RANIX_EC_QUERY_H
#define RANIX_EC_QUERY_H

#define ECQ_OBF     0x01
#define ECQ_IBF     0x02
#define ECQ_EVT     0x20                    /* SCI_EVT: it has something to say */
#define ECQ_ASK     0x84                    /* QR_EC */

typedef struct {
	uint8_t (*in)(uint16_t port);
	void    (*out)(uint16_t port, uint8_t v);
	void    (*pause)(void);             /* some microseconds */
	uint16_t data, ctl;
} ecq_io_t;

static int ecq_wait(const ecq_io_t *io, uint8_t bit, uint8_t want)
{
	for (int i = 0; i < 5000; i++) {
		if ((io->in(io->ctl) & bit) == want) return 0;
		io->pause();
	}
	return -1;
}

/* The number of the event it has waiting, 0 for none; -1 when it does not answer. No
 * other transaction may be under way. Never sleeps. */
static int ecq_next(const ecq_io_t *io)
{
	uint8_t s = io->in(io->ctl);
	if (s == 0xFF || !(s & ECQ_EVT)) return 0;
	if (ecq_wait(io, ECQ_IBF, 0)) return -1;
	if (io->in(io->ctl) & ECQ_OBF) (void)io->in(io->data);      /* an answer nobody took */
	io->out(io->ctl, ECQ_ASK);
	if (ecq_wait(io, ECQ_IBF, 0) || ecq_wait(io, ECQ_OBF, ECQ_OBF)) return -1;
	return io->in(io->data);
}

/* Does this method's code hold a Notify to a device of that name (four letters)? */
static int aml_notifies(const uint8_t *a, uint32_t n, const char name[4])
{
	for (uint32_t i = 0; i < n; i++) {
		if (a[i] != 0x86) continue;     /* NotifyOp */
		uint32_t j = i + 1, segs = 1;
		while (j < n && (a[j] == '\\' || a[j] == '^')) j++;
		if (j < n && a[j] == 0x2E) { segs = 2; j++; }
		else if (j + 1 < n && a[j] == 0x2F) { segs = a[j + 1]; j += 2; }
		if (!segs) continue;
		j += (segs - 1) * 4;
		if (j + 4 <= n && !memcmp(a + j, name, 4)) return 1;
	}
	return 0;
}

#endif
