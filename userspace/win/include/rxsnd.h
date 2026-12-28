/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * rxsnd.h: between mmdevapi.dll and the ELF module win_snd.so: one playing and
 * one recording device, blocks of frames. Mixing and conversion are on the PE
 * side. Both the mingw and the native compiler read this.
 */
#ifndef RANIX_WIN_RXSND_H
#define RANIX_WIN_RXSND_H
#include <stdint.h>
#ifndef RX_SYSV
#define RX_SYSV __attribute__((sysv_abi))
#endif

enum { RXSND_OUT, RXSND_IN };
enum { RXSND_S16 = 1, RXSND_S32, RXSND_FLOAT };         /* native byte order, all 32 bits used */

typedef struct {
	int32_t rate, channels, format;
	int32_t period, buffer;                         /* frames; wanted before open, true after it */
} rx_sndfmt;

typedef struct {
	/* is there a device, and what is it called (UTF-8)? Asked again each time: devices come and go. */
	int (RX_SYSV *there)(int dir, char *name, int n);
	/* NULL = no; the format comes back as the device took it */
	void *(RX_SYSV *open)(int dir, rx_sndfmt *);
	/* playing: waits until so many frames have room; -1 = the device is gone */
	int (RX_SYSV *room)(void *, int frames);
	/* waits for room or data; frames done, -1 = the device is gone */
	int (RX_SYSV *write)(void *, const void *, int frames);
	int (RX_SYSV *read)(void *, void *, int frames);
	/* frames written and not heard yet (recorded and not read yet) */
	int (RX_SYSV *delay)(void *);
	/* times the device ran dry since open */
	int (RX_SYSV *gaps)(void *);
	void (RX_SYSV *close)(void *);
	/* the calling thread is the sound thread: ask for a turn before others */
	void (RX_SYSV *urgent)(void);
} rx_snd_t;

/* const rx_snd_t *rx_snd(void); */
#endif
