/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* USB mass storage (Bulk-Only Transport, SCSI) for every host controller.
 * The controller gives bulk transfers and their recovery; this file gives the
 * protocol, the block device (usb0, usb1, ... one pool for all controllers),
 * unplugging, and reading the partitions. */
#ifndef DRIVERS_USB_USB_BOT_H
#define DRIVERS_USB_USB_BOT_H

#include <uapi/types.h>

#define USB_BOT_XFER_OK     0
#define USB_BOT_XFER_STALL (-1)
#define USB_BOT_XFER_ERROR (-2)   /* timeout or transaction error */

struct usb_bot;

typedef struct usb_bot_ops {
	/* one bulk transfer of len bytes at phys (the cmd or data buffer below);
	 * *got is what moved; USB_BOT_XFER_* */
	int  (*bulk)(struct usb_bot *b, int in, uint64_t phys, uint32_t len, uint32_t *got);
	/* the endpoint after an error: halt cleared on both sides, toggle reset */
	void (*recover)(struct usb_bot *b, int in, int stalled);
	/* Bulk-Only Mass Storage Reset and both endpoints' halts cleared */
	int  (*reset)(struct usb_bot *b);       /* 0, or -1: the device did not take it */
	/* its port reset, the device addressed and configured as before; NULL: cannot */
	int  (*restart)(struct usb_bot *b);
	/* the controller's lock: every transfer and its enumeration hold it */
	void (*lock)(void);
	void (*unlock)(void);
	const char *name;         /* "xhci", "uhci": log lines */
} usb_bot_ops_t;

typedef struct usb_bot {
	const usb_bot_ops_t *ops;
	void     *hc;               /* the controller's device */
	uint8_t  *cmd;              /* CBW at 0, CSW at 64, sense at 96: 128 bytes, DMA-able */
	uint64_t  cmd_phys;
	uint8_t  *data;             /* the data stage */
	uint64_t  data_phys;
	uint8_t   write_back;       /* a volatile write cache, on (mode page 8) */
	uint32_t  data_max;         /* its size, a multiple of 4096 */
	uint32_t  tag, blk;
	uint32_t  failed;           /* transfers lost in a row */
	uint16_t  lost_code;        /* how the last one ended: the controller's code, 0: no answer at all */
	uint16_t  mbit;             /* its port's speed, 0: not known */
	uint8_t   given_up;         /* commands given up in a row */
	uint8_t   dead;             /* it did not come back: commands fail at once */
	uint64_t  said;             /* when the log last had one, usb_now() */
	uint32_t  wait_ms;          /* bulk's time limit for a slow command; 0: the controller's own */
	char      serial[48];
	struct usb_bot_disk *disk;  /* the block device it backs, NULL if none */
} usb_bot_t;

/* The configuration's Bulk-Only interface (class 8, subclass 6, protocol 0x50)
 * and its two bulk endpoints. found 0 when there is none; uas_only when the
 * device offers only UAS. */
typedef struct {
	int      found, uas_only;
	uint8_t  iface;
	uint8_t  ep_in, ep_out;
	uint16_t mps_in, mps_out;
	uint8_t  burst_in, burst_out;
} usb_bot_desc_t;

void usb_bot_find(const uint8_t *cfg, uint32_t total, usb_bot_desc_t *m);

/* After SET_CONFIGURATION, endpoints ready, caller holding its lock: INQUIRY,
 * capacity, a name, the block device. 0; USB_BOT_NO_MEDIUM for a card reader
 * with no card (said in the log already); -1 with nothing registered. */
#define USB_BOT_NO_MEDIUM (-2)
int  usb_bot_attach(usb_bot_t *b);
/* Pulled (caller holding its lock): the name stays, reads fail. */
void usb_bot_detach(usb_bot_t *b);
/* Partitions of disks just attached; from a thread, no lock held. */
void usb_bot_probe(void);

#endif
