/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The sound devices' user interface: what /dev/snd/controlC*, pcmC*D*{p,c} and
 * timer exchange with alsa-lib, as numbers. The layouts are the 64-bit ones
 * (every field at its natural alignment); the size of a struct is part of its
 * ioctl's number, so the asserts below are what keeps programs working.
 */
#ifndef DRIVERS_SOUND_SND_ABI_H
#define DRIVERS_SOUND_SND_ABI_H

#include <uapi/types.h>
#include <kernel/ioctl.h>

#define SND_MAJOR            116
#define SND_VERSION(a, b, c) ((a) << 16 | (b) << 8 | (c))
#define SND_CTL_VERSION      SND_VERSION(2, 0, 8)
#define SND_PCM_VERSION      SND_VERSION(2, 0, 15)
#define SND_TIMER_VERSION    SND_VERSION(2, 0, 7)

/* ---- control ---- */

typedef struct {
	int32_t card, pad;
	char    id[16], driver[16], name[32], longname[80], reserved[16];
	char    mixername[80], components[128];
} snd_card_info_t;

enum { SND_ELEM_BOOLEAN = 1, SND_ELEM_INTEGER, SND_ELEM_ENUMERATED, SND_ELEM_BYTES, SND_ELEM_IEC958, SND_ELEM_INTEGER64 };
enum { SND_IFACE_CARD, SND_IFACE_HWDEP, SND_IFACE_MIXER, SND_IFACE_PCM, SND_IFACE_RAWMIDI, SND_IFACE_TIMER, SND_IFACE_SEQ };

#define SND_ACC_READ         (1u << 0)
#define SND_ACC_WRITE        (1u << 1)
#define SND_ACC_RW           (SND_ACC_READ | SND_ACC_WRITE)
#define SND_ACC_VOLATILE     (1u << 2)     /* changes with no event */
#define SND_ACC_TLV_READ     (1u << 4)
#define SND_ACC_TLV_WRITE    (1u << 5)
#define SND_ACC_TLV_COMMAND  (1u << 6)
#define SND_ACC_INACTIVE     (1u << 8)
#define SND_ACC_LOCK         (1u << 9)     /* somebody holds the write lock */
#define SND_ACC_OWNER        (1u << 10)    /* the asking file does */
#define SND_ACC_TLV_CALLBACK (1u << 28)
#define SND_ACC_USER         (1u << 29)    /* made by a program */

#define SND_ELEM_NAME 44
typedef struct {
	uint32_t numid, iface, device, subdevice;
	char     name[SND_ELEM_NAME];
	uint32_t index;
} snd_elem_id_t;

typedef struct {
	uint32_t offset, space, used, count;
	uint64_t pids;                     /* snd_elem_id_t[space] */
	uint8_t  reserved[50];
} __attribute__((aligned(8))) snd_elem_list_t;

typedef struct {
	snd_elem_id_t id;
	uint32_t type, access, count;
	int32_t  owner;                    /* pid of the lock holder, -1 none */
	union {
		struct { int64_t min, max, step; } integer;
		struct {
			uint32_t items, item;
			char     name[64];
			uint64_t names_ptr;        /* ELEM_ADD: the names, NUL separated */
			uint32_t names_length;
		} enumerated;
		uint8_t reserved[128];
	} v;
	uint8_t reserved[64];
} snd_elem_info_t;

typedef struct {
	snd_elem_id_t id;
	uint32_t      indirect, pad;
	union {
		int64_t  integer[128];
		int64_t  integer64[64];
		uint32_t item[128];
		uint8_t  data[512];
		uint8_t  iec958[176];
	} v;
	uint8_t reserved[128];
} snd_elem_value_t;

typedef struct { uint32_t numid, length; } snd_ctl_tlv_t;    /* length bytes follow */

#define SND_EV_VALUE  (1u << 0)
#define SND_EV_INFO   (1u << 1)
#define SND_EV_ADD    (1u << 2)
#define SND_EV_TLV    (1u << 3)
#define SND_EV_REMOVE (~0u)
typedef struct { int32_t type; uint32_t mask; snd_elem_id_t id; } snd_ctl_event_t;

/* TLV types: how a volume's steps read in decibels */
#define SND_TLV_CONTAINER    0
#define SND_TLV_DB_SCALE     1             /* min (1/100 dB), step | mute << 16 */
#define SND_TLV_DB_LINEAR    2
#define SND_TLV_DB_RANGE     3
#define SND_TLV_DB_MINMAX    4             /* min, max (1/100 dB) */
#define SND_TLV_DB_MINMAX_MUTE 5
#define SND_TLV_CHMAP_FIXED  0x101
#define SND_TLV_CHMAP_VAR    0x102
#define SND_TLV_CHMAP_PAIRED 0x103
#define SND_TLV_DB_MUTE      0x10000

/* ---- PCM ---- */

enum { SND_PLAYBACK, SND_CAPTURE };
enum { SND_ACCESS_MMAP_I, SND_ACCESS_MMAP_N, SND_ACCESS_MMAP_COMPLEX, SND_ACCESS_RW_I, SND_ACCESS_RW_N, SND_ACCESS_COUNT };

#define SND_FMT_S8          0
#define SND_FMT_U8          1
#define SND_FMT_S16_LE      2
#define SND_FMT_S16_BE      3
#define SND_FMT_U16_LE      4
#define SND_FMT_U16_BE      5
#define SND_FMT_S24_LE      6              /* in the low three bytes of four */
#define SND_FMT_S32_LE      10
#define SND_FMT_FLOAT_LE    14
#define SND_FMT_IEC958_LE   18
#define SND_FMT_MU_LAW      20
#define SND_FMT_A_LAW       21
#define SND_FMT_S24_3LE     32
#define SND_FMT_S20_3LE     36
#define SND_FMT_S18_3LE     40
#define SND_FMT_DSD_U8      48
#define SND_FMT_COUNT       53
#define SND_FMTBIT(f)       (1ull << (f))

#define SND_INFO_MMAP          0x00000001u
#define SND_INFO_MMAP_VALID    0x00000002u
#define SND_INFO_BATCH         0x00000010u /* the position moves in steps */
#define SND_INFO_SYNC_APPL     0x00000020u /* the driver must hear of every write: no control page to map */
#define SND_INFO_INTERLEAVED   0x00000100u
#define SND_INFO_BLOCK         0x00010000u
#define SND_INFO_RESUME        0x00040000u
#define SND_INFO_PAUSE         0x00080000u
#define SND_INFO_JOINT_DUPLEX  0x00200000u
#define SND_INFO_SYNC_START    0x00400000u
#define SND_INFO_NO_WAKEUP     0x00800000u /* can run with no period interrupts */
#define SND_INFO_LINK_ATIME    0x01000000u

enum {
	SND_ST_OPEN, SND_ST_SETUP, SND_ST_PREPARED, SND_ST_RUNNING, SND_ST_XRUN,
	SND_ST_DRAINING, SND_ST_PAUSED, SND_ST_SUSPENDED, SND_ST_DISCONNECTED,
};

/* mmap offsets: the ring at 0, the two shared words pages above it */
#define SND_MMAP_STATUS_OLD   0x80000000ull
#define SND_MMAP_CONTROL_OLD  0x81000000ull
#define SND_MMAP_STATUS       0x82000000ull
#define SND_MMAP_CONTROL      0x83000000ull

typedef struct {
	uint32_t device, subdevice;
	int32_t  stream, card;
	char     id[64], name[80], subname[32];
	int32_t  dev_class, dev_subclass;
	uint32_t subdevices_count, subdevices_avail;
	uint8_t  sync[16], reserved[64];
} snd_pcm_info_t;

/* hw_params: three masks, then twelve intervals, numbered as the ABI numbers them */
enum {
	SND_P_ACCESS, SND_P_FORMAT, SND_P_SUBFORMAT, SND_P_MASKS,
	SND_P_SAMPLE_BITS = 8, SND_P_FRAME_BITS, SND_P_CHANNELS, SND_P_RATE,
	SND_P_PERIOD_TIME, SND_P_PERIOD_SIZE, SND_P_PERIOD_BYTES, SND_P_PERIODS,
	SND_P_BUFFER_TIME, SND_P_BUFFER_SIZE, SND_P_BUFFER_BYTES, SND_P_TICK_TIME,
	SND_P_END,
};
#define SND_P_INTERVALS (SND_P_END - SND_P_SAMPLE_BITS)

typedef struct { uint32_t bits[8]; } snd_mask_t;

#define SND_IV_OPENMIN 1u                  /* greater than min, not min itself */
#define SND_IV_OPENMAX 2u
#define SND_IV_INTEGER 4u
#define SND_IV_EMPTY   8u
typedef struct { uint32_t min, max, flags; } snd_interval_t;

#define SND_HWP_NO_WAKEUP (1u << 2)

typedef struct {
	uint32_t       flags;
	snd_mask_t     masks[3], mres[5];
	snd_interval_t intervals[12], ires[9];
	uint32_t       rmask, cmask, info, msbits, rate_num, rate_den;
	uint64_t       fifo_size;
	uint8_t        reserved[64];
} snd_hw_params_t;

typedef struct {
	int32_t  tstamp_mode;
	uint32_t period_step, sleep_min, pad;
	uint64_t avail_min, xfer_align, start_threshold, stop_threshold, silence_threshold, silence_size, boundary;
	uint32_t proto, tstamp_type;
	uint8_t  reserved[56];
} snd_sw_params_t;

typedef struct { int64_t sec, nsec; } snd_ts_t;

typedef struct {
	int32_t  state, pad;
	snd_ts_t trigger_tstamp, tstamp;
	uint64_t appl_ptr, hw_ptr;
	int64_t  delay;
	uint64_t avail, avail_max, overrange;
	int32_t  suspended_state;
	uint32_t audio_tstamp_data;
	snd_ts_t audio_tstamp, driver_tstamp;
	uint32_t audio_tstamp_accuracy;
	uint8_t  reserved[20];
} snd_pcm_status_t;

typedef struct {
	int32_t  state, pad;
	uint64_t hw_ptr;
	snd_ts_t tstamp;
	int32_t  suspended_state, pad2;
	snd_ts_t audio_tstamp;
} snd_mmap_status_t;

typedef struct { uint64_t appl_ptr, avail_min; } snd_mmap_control_t;

#define SND_SYNC_HWSYNC    1u
#define SND_SYNC_APPL      2u              /* the driver's appl_ptr out, not the program's in */
#define SND_SYNC_AVAIL_MIN 4u
typedef struct {
	uint32_t flags, pad;
	union { snd_mmap_status_t status; uint8_t reserved[64]; } s;
	union { snd_mmap_control_t control; uint8_t reserved[64]; } c;
} snd_sync_ptr_t;

typedef struct { int64_t result; uint64_t buf, frames; } snd_xferi_t;
typedef struct { uint32_t channel, pad; int64_t offset; uint32_t first, step; } snd_channel_info_t;

enum { SND_TSTAMP_REALTIME, SND_TSTAMP_MONOTONIC, SND_TSTAMP_RAW, SND_TSTAMP_TYPES };

/* ---- timer ---- */

enum { SND_TC_SLAVE, SND_TC_GLOBAL, SND_TC_CARD, SND_TC_PCM };
#define SND_TG_SYSTEM  0
#define SND_TG_HRTIMER 3
#define SND_TF_SLAVE   1u

typedef struct { int32_t dev_class, dev_sclass, card, device, subdevice; } snd_timer_id_t;

typedef struct {
	snd_timer_id_t tid;
	uint32_t flags;
	int32_t  card;
	char     id[64], name[80];
	uint64_t reserved0, resolution, resolution_min, resolution_max;
	uint32_t clients;
	uint8_t  reserved[32];
} snd_timer_ginfo_t;

typedef struct { snd_timer_id_t tid; uint32_t pad; uint64_t num, den; uint8_t reserved[32]; } snd_timer_gparams_t;
typedef struct { snd_timer_id_t tid; uint32_t pad; uint64_t resolution, num, den; uint8_t reserved[32]; } snd_timer_gstatus_t;
typedef struct { snd_timer_id_t id; uint8_t reserved[32]; } snd_timer_select_t;

typedef struct {
	uint32_t flags;
	int32_t  card;
	char     id[64], name[80];
	uint64_t reserved0, resolution;
	uint8_t  reserved[64];
} snd_timer_info_t;

#define SND_TP_AUTO      1u                /* periodic; else one shot */
#define SND_TP_EXCLUSIVE 2u
#define SND_TP_EARLY     4u
typedef struct { uint32_t flags, ticks, queue_size, reserved0, filter; uint8_t reserved[60]; } snd_timer_params_t;
typedef struct { snd_ts_t tstamp; uint32_t resolution, lost, overrun, queue; uint8_t reserved[64]; } snd_timer_status_t;

enum {
	SND_TEV_RESOLUTION, SND_TEV_TICK, SND_TEV_START, SND_TEV_STOP, SND_TEV_CONTINUE, SND_TEV_PAUSE,
	SND_TEV_EARLY, SND_TEV_SUSPEND, SND_TEV_RESUME, SND_TEV_MASTER = 10,   /* + START, STOP...: the master's */
};
typedef struct { uint32_t resolution, ticks; } snd_timer_read_t;
typedef struct { int32_t event, pad; snd_ts_t tstamp; uint32_t val, pad2; } snd_timer_tread_t;

/* ---- the ioctl numbers ---- */

#define SNDCTL_PVERSION      _IOR('U', 0x00, int32_t)
#define SNDCTL_CARD_INFO     _IOR('U', 0x01, snd_card_info_t)
#define SNDCTL_ELEM_LIST     _IOWR('U', 0x10, snd_elem_list_t)
#define SNDCTL_ELEM_INFO     _IOWR('U', 0x11, snd_elem_info_t)
#define SNDCTL_ELEM_READ     _IOWR('U', 0x12, snd_elem_value_t)
#define SNDCTL_ELEM_WRITE    _IOWR('U', 0x13, snd_elem_value_t)
#define SNDCTL_ELEM_LOCK     _IOW('U', 0x14, snd_elem_id_t)
#define SNDCTL_ELEM_UNLOCK   _IOW('U', 0x15, snd_elem_id_t)
#define SNDCTL_SUBSCRIBE     _IOWR('U', 0x16, int32_t)
#define SNDCTL_ELEM_ADD      _IOWR('U', 0x17, snd_elem_info_t)
#define SNDCTL_ELEM_REPLACE  _IOWR('U', 0x18, snd_elem_info_t)
#define SNDCTL_ELEM_REMOVE   _IOWR('U', 0x19, snd_elem_id_t)
#define SNDCTL_TLV_READ      _IOWR('U', 0x1a, snd_ctl_tlv_t)
#define SNDCTL_TLV_WRITE     _IOWR('U', 0x1b, snd_ctl_tlv_t)
#define SNDCTL_TLV_COMMAND   _IOWR('U', 0x1c, snd_ctl_tlv_t)
#define SNDCTL_HWDEP_NEXT    _IOWR('U', 0x20, int32_t)
#define SNDCTL_PCM_NEXT      _IOR('U', 0x30, int32_t)
#define SNDCTL_PCM_INFO      _IOWR('U', 0x31, snd_pcm_info_t)
#define SNDCTL_PCM_PREFER    _IOW('U', 0x32, int32_t)
#define SNDCTL_RAWMIDI_NEXT  _IOWR('U', 0x40, int32_t)
#define SNDCTL_POWER         _IOWR('U', 0xd0, int32_t)
#define SNDCTL_POWER_STATE   _IOR('U', 0xd1, int32_t)

#define SNDPCM_PVERSION      _IOR('A', 0x00, int32_t)
#define SNDPCM_INFO          _IOR('A', 0x01, snd_pcm_info_t)
#define SNDPCM_TSTAMP        _IOW('A', 0x02, int32_t)
#define SNDPCM_TTSTAMP       _IOW('A', 0x03, int32_t)
#define SNDPCM_USER_PVERSION _IOW('A', 0x04, int32_t)
#define SNDPCM_HW_REFINE     _IOWR('A', 0x10, snd_hw_params_t)
#define SNDPCM_HW_PARAMS     _IOWR('A', 0x11, snd_hw_params_t)
#define SNDPCM_HW_FREE       _IO('A', 0x12)
#define SNDPCM_SW_PARAMS     _IOWR('A', 0x13, snd_sw_params_t)
#define SNDPCM_STATUS        _IOR('A', 0x20, snd_pcm_status_t)
#define SNDPCM_DELAY         _IOR('A', 0x21, int64_t)
#define SNDPCM_HWSYNC        _IO('A', 0x22)
#define SNDPCM_SYNC_PTR      _IOWR('A', 0x23, snd_sync_ptr_t)
#define SNDPCM_STATUS_EXT    _IOWR('A', 0x24, snd_pcm_status_t)
#define SNDPCM_CHANNEL_INFO  _IOR('A', 0x32, snd_channel_info_t)
#define SNDPCM_PREPARE       _IO('A', 0x40)
#define SNDPCM_RESET         _IO('A', 0x41)
#define SNDPCM_START         _IO('A', 0x42)
#define SNDPCM_DROP          _IO('A', 0x43)
#define SNDPCM_DRAIN         _IO('A', 0x44)
#define SNDPCM_PAUSE         _IOW('A', 0x45, int32_t)
#define SNDPCM_REWIND        _IOW('A', 0x46, uint64_t)
#define SNDPCM_RESUME        _IO('A', 0x47)
#define SNDPCM_XRUN          _IO('A', 0x48)
#define SNDPCM_FORWARD       _IOW('A', 0x49, uint64_t)
#define SNDPCM_WRITEI        _IOW('A', 0x50, snd_xferi_t)
#define SNDPCM_READI         _IOR('A', 0x51, snd_xferi_t)
#define SNDPCM_WRITEN        _IOW('A', 0x52, snd_xferi_t)
#define SNDPCM_READN         _IOR('A', 0x53, snd_xferi_t)
#define SNDPCM_LINK          _IOW('A', 0x60, int32_t)
#define SNDPCM_UNLINK        _IO('A', 0x61)

#define SNDTIMER_PVERSION    _IOR('T', 0x00, int32_t)
#define SNDTIMER_NEXT        _IOWR('T', 0x01, snd_timer_id_t)
#define SNDTIMER_TREAD       _IOW('T', 0x02, int32_t)
#define SNDTIMER_GINFO       _IOWR('T', 0x03, snd_timer_ginfo_t)
#define SNDTIMER_GPARAMS     _IOW('T', 0x04, snd_timer_gparams_t)
#define SNDTIMER_GSTATUS     _IOWR('T', 0x05, snd_timer_gstatus_t)
#define SNDTIMER_SELECT      _IOW('T', 0x10, snd_timer_select_t)
#define SNDTIMER_INFO        _IOR('T', 0x11, snd_timer_info_t)
#define SNDTIMER_PARAMS      _IOW('T', 0x12, snd_timer_params_t)
#define SNDTIMER_STATUS      _IOR('T', 0x14, snd_timer_status_t)
#define SNDTIMER_START       _IO('T', 0xa0)
#define SNDTIMER_STOP        _IO('T', 0xa1)
#define SNDTIMER_CONTINUE    _IO('T', 0xa2)
#define SNDTIMER_PAUSE       _IO('T', 0xa3)
#define SNDTIMER_TREAD64     _IOW('T', 0xa4, int32_t)

#define SND_ABI_SIZE(type, bytes) _Static_assert(sizeof(type) == (bytes), #type " is part of an ioctl number")
SND_ABI_SIZE(snd_card_info_t, 376);
SND_ABI_SIZE(snd_elem_id_t, 64);
SND_ABI_SIZE(snd_elem_list_t, 80);
SND_ABI_SIZE(snd_elem_info_t, 272);
SND_ABI_SIZE(snd_elem_value_t, 1224);
SND_ABI_SIZE(snd_ctl_event_t, 72);
SND_ABI_SIZE(snd_pcm_info_t, 288);
SND_ABI_SIZE(snd_hw_params_t, 608);
SND_ABI_SIZE(snd_sw_params_t, 136);
SND_ABI_SIZE(snd_pcm_status_t, 152);
SND_ABI_SIZE(snd_sync_ptr_t, 136);
SND_ABI_SIZE(snd_timer_ginfo_t, 248);
SND_ABI_SIZE(snd_timer_gparams_t, 72);
SND_ABI_SIZE(snd_timer_gstatus_t, 80);
SND_ABI_SIZE(snd_timer_info_t, 232);
SND_ABI_SIZE(snd_timer_params_t, 80);
SND_ABI_SIZE(snd_timer_status_t, 96);
SND_ABI_SIZE(snd_timer_tread_t, 32);

#endif
