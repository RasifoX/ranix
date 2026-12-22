/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The sound core, between the sound drivers and the /dev/snd files.
 *
 * A driver makes a card, gives it PCM devices (each with a playback and a
 * capture side of one or more substreams) and control elements, and registers
 * it. The core then owns everything programs see: the nodes, the state machine
 * of a stream, its ring buffer and positions, mapping, polling, the parameters
 * a program negotiates, events, /proc/asound and /sys/class/sound. The driver
 * says what the hardware can do, starts and stops it, and tells where it is.
 *
 * Locks. snd_lock (a spinlock, interrupts off) covers every stream's state and
 * position: streams of different cards can be linked to start together, and all
 * that happens under it is a few register accesses, so one lock serves all.
 * snd_reg_lock (a mutex) covers the cards and who has what open. A card's
 * ctl_lock (a mutex) covers its control elements and their values. Order:
 * snd_reg_lock, a substream's cfg, ctl_lock, snd_lock.
 */
#ifndef DRIVERS_SOUND_SND_H
#define DRIVERS_SOUND_SND_H

#include <uapi/types.h>
#include <kernel/device.h>
#include <kernel/errno.h>
#include <kernel/kout.h>
#include <kernel/sync.h>
#include <kernel/vfs.h>
#include "snd_abi.h"

#define SND_CARDS     8          /* cards at a time */
#define SND_POLL_IN   0x0041     /* what a poll method answers, poll(2)'s bits */
#define SND_POLL_OUT  0x0104
#define SND_POLL_ERR  0x0008
#define SND_PCM_SUBS  8          /* substreams of one direction of a PCM device, at most */

struct snd_card;
struct snd_pcm;
struct snd_sub;
struct snd_elem;
struct snd_timer;

/* ---- device nodes ---- */

#define SND_MINOR_TIMER 33       /* where programs that make the node by hand look for it */
enum { SND_NODE_CONTROL, SND_NODE_PCM, SND_NODE_HWDEP, SND_NODE_RAWMIDI, SND_NODE_TIMER, SND_NODE_SEQ };

/* A /dev/snd file: a device of class sound, below its card's. The files opened on
 * it find it by its number, so an inode that outlives it opens nothing. */
typedef struct snd_node {
	device_t dev;                    /* "pcmC0D0p" */
	char  path[28];                  /* below /dev: "snd/pcmC0D0p" */
	int   minor, kind, dir;
	struct snd_card *card;           /* NULL: the timer, the sequencer */
	void *obj;                       /* the PCM device; the card for a control node */
} snd_node_t;

void snd_node_owner(device_t *d);                /* who may open a sound node, until a device manager says */

/* All with snd_reg_lock held. minor < 0: the next free one. NULL: none, or no memory */
snd_node_t *snd_node_add(struct snd_card *card, const char *name, int kind, int minor, int dir,
                         void *obj, vfs_fops_t *fops);
void        snd_node_del(snd_node_t *n);                 /* NULL: nothing */
snd_node_t *snd_node_of(dev_t rdev);                     /* what is behind an inode now, or NULL */
snd_node_t *snd_node_from(int minor);                    /* the first at this minor or after it, or NULL */

/* ---- cards ---- */

/* A text file of a card under /proc/asound/cardN */
typedef struct snd_proc_file {
	struct snd_proc_file *next;
	char  name[24];
	void (*show)(kout_t *o, void *priv);
	void *priv;
} snd_proc_file_t;

/* A level a program set, and the value it came to */
typedef struct { int level[2]; int64_t value[2]; } snd_level_t;

typedef struct snd_card {
	device_t dev;                    /* "card0"; its references are what keeps the card: open files, nodes */
	int   number;
	const char *module;              /* what Linux calls its driver's module: "snd_hda_intel" */
	char  id[16], driver[16], shortname[32], longname[80], mixername[80], components[128];
	char  base[128];                 /* without a parent device: the path in sysfs of what it is on */
	int   registered, gone;
	void *priv;
	void (*release)(struct snd_card *);   /* frees priv */

	struct snd_pcm *pcms;            /* by device number */
	snd_node_t *ctl_node;

	mutex_t  ctl_lock;
	struct snd_elem *elems, **elems_end;
	uint32_t nelems, last_numid;
	struct snd_ctl_file *ctl_files;  /* under ctl_ev_lock */

	snd_proc_file_t *proc;
	device_t *oss[2];                /* /dev/dsp and /dev/mixer */
	uint32_t mix_changes;
	snd_level_t levels[4];           /* snd_mixer.c; ctl_lock */
} snd_card_t;

/* A card on the device parent, or at the sysfs path base ("/devices/pci0000:00/
 * 0000:00:1b.0"), or on neither (a virtual one). id: a wish, made of letters and
 * digits and unique by the core; NULL takes it from shortname at registration. */
snd_card_t *snd_card_new(const char *id, const char *driver, device_t *parent, const char *base);
int   snd_card_register(snd_card_t *c);
void  snd_card_gone(snd_card_t *c);       /* the device left: streams stop, nodes go, the last close frees it */
void  snd_card_proc(snd_card_t *c, const char *name, void (*show)(kout_t *, void *), void *priv);
snd_card_t *snd_card_at(int number);      /* registered and there; snd_reg_lock held */
int   snd_card_get(snd_card_t *c);        /* one more reference; -ENODEV when it is gone */
void  snd_card_put(snd_card_t *c);
extern mutex_t snd_reg_lock;
extern spinlock_t snd_lock;

/* ---- PCM ---- */

/* One way the hardware can run: any of these formats, with that many channels,
 * at a rate of the list (or, with no list, anything from min to max). */
typedef struct {
	uint64_t formats;
	uint32_t ch_min, ch_max;
	uint32_t rate_min, rate_max;
	const uint32_t *rates;
	int      nrates;
} snd_conf_t;

/* What a substream can do; the driver's open() fills it */
typedef struct {
	uint32_t info;                   /* SND_INFO_* */
	const snd_conf_t *confs;         /* any one of these */
	int      nconfs;
	uint32_t buffer_bytes_max;
	uint32_t period_bytes_min, period_bytes_max;
	uint32_t periods_min, periods_max;
	uint32_t bytes_step;             /* period and buffer are multiples of it; 0: any */
	uint32_t period_us_min, buffer_us_max;   /* 0: any */
	int      periods_integer;        /* the buffer is a whole number of periods */
	uint32_t fifo_size;
	uint32_t msbits32;               /* how many bits of a 32-bit sample it uses, 0: all */
} snd_hw_t;

enum { SND_TRIG_START, SND_TRIG_STOP, SND_TRIG_PAUSE, SND_TRIG_RELEASE };

#define SND_POS_XRUN 0xFFFFFFFFu         /* pointer(): the hardware ran dry */

typedef struct {
	int      (*open)(struct snd_sub *s);
	void     (*close)(struct snd_sub *s);
	int      (*hw_params)(struct snd_sub *s);        /* rate, format, ring and the rest are set */
	void     (*hw_free)(struct snd_sub *s);
	int      (*prepare)(struct snd_sub *s);          /* may sleep; position back to 0 */
	int      (*trigger)(struct snd_sub *s, int cmd); /* snd_lock held */
	/* frames into the ring; snd_lock held. NULL: the driver copies (snd_sub_take, snd_sub_give) */
	uint32_t (*pointer)(struct snd_sub *s);
	/* optional: a group of linked streams, all of this card, at one instant; snd_lock held */
	int      (*trigger_group)(struct snd_sub **s, int n, int cmd);
	void     (*moved)(struct snd_sub *s);            /* the program's position changed; snd_lock held */
} snd_pcm_ops_t;

typedef struct snd_sub {
	struct snd_pcm *pcm;
	int   dir, number;
	int   users, closing;            /* files on it, more than one with O_APPEND; the last one is leaving */
	int32_t pid;                     /* who opened it */
	mutex_t cfg;                     /* one of hw_params, hw_free, prepare at a time */
	void *priv;                      /* the driver's */

	snd_hw_t hw;
	/* the agreed parameters, valid from state SETUP on */
	int      access, format, no_wakeup;
	uint32_t rate, channels, sample_bits, frame_bytes;
	uint32_t period, periods, buffer;       /* frames, count, frames */
	uint32_t period_us, msbits;
	uint64_t boundary;               /* positions run 0..boundary-1 */
	snd_sw_params_t sw;
	int      tstamp_type;

	/* the ring */
	uint8_t *area;
	uint64_t area_phys;
	uint32_t area_bytes;
	int      area_order;             /* what was allocated; the area is kept from one setup to the next */
	int      area_users;             /* copies running outside snd_lock */

	/* two pages a program may map: what we tell it (a copy, never read back), what it tells us */
	snd_mmap_status_t  *status;
	snd_mmap_control_t *control;
	uint64_t status_phys, control_phys;

	/* under snd_lock */
	int      state, suspended_state; /* SND_ST_* */
	uint64_t hw_ptr;                 /* how far the hardware is, 0..boundary-1 */
	uint64_t hw_base;                /* hw_ptr where this lap of the ring began */
	uint64_t tick_ptr;               /* the last end of a period its timer was told of */
	uint64_t laps;                   /* times hw_ptr passed boundary */
	uint64_t seen_ns;                /* when the hardware's position was last read */
	uint64_t moved, moved_seen;      /* a driver that copies: frames since prepare, and how many hw_ptr has */
	uint64_t trigger_ns;             /* when it started, stopped or paused */
	int64_t  delay;                  /* frames between the ring and the ear, from the driver */
	uint64_t avail_max;
	uint64_t want;                   /* read and write wait for this many frames, 0: nobody does */
	uint64_t quiet_from, quiet_len;  /* silence written past the program's position */
	uint32_t xruns;
	wait_queue_t wait;               /* who reads, writes or polls it */
	wait_queue_t *also;              /* told too: a /dev/dsp file polls both its streams on one head */
	struct snd_sub *link;            /* ring of the streams that start and stop together; itself when alone */
	struct snd_timer *timer;         /* its period clock in /dev/snd/timer */
} snd_sub_t;

typedef struct snd_pcm {
	struct snd_pcm *next;
	snd_card_t *card;
	int   device;
	char  id[64], name[80];
	uint32_t ring_max;               /* the longest ring it can have, bytes, for /proc/asound; the driver's */
	const snd_pcm_ops_t *ops;
	void *priv;
	int   nsubs[2];
	snd_sub_t *subs[2];
	snd_node_t *node[2];
} snd_pcm_t;

snd_pcm_t *snd_pcm_new(snd_card_t *c, int device, const char *id, int nplay, int ncap,
                       const snd_pcm_ops_t *ops, void *priv);
/* The hardware finished a period of s. From interrupt handlers; not under snd_lock. */
void snd_pcm_period(snd_sub_t *s);
/* The hardware lost the stream: XRUN. Not under snd_lock. */
void snd_pcm_lost(snd_sub_t *s);
/* For a driver that moves the frames itself, snd_lock held: how many it may have now
 * (playback: what the program wrote and has not gone yet), and frames from the ring to
 * it or back. s->delay is its to keep: frames on their way after the ring. */
uint64_t snd_sub_ready(const snd_sub_t *s);
void     snd_sub_take(snd_sub_t *s, uint8_t *to, uint32_t frames);
void     snd_sub_give(snd_sub_t *s, const uint8_t *from, uint32_t frames);
extern vfs_fops_t snd_pcm_fops;
void snd_pcm_free(snd_pcm_t *p);
void snd_pcm_gone(snd_pcm_t *p);         /* the card left */
void snd_pcm_hold(int on);               /* no stream is set up for as long as it is on: the machine sleeps */
void snd_pcm_suspend(snd_pcm_t *p);      /* its streams stop, for that */
int  snd_pcm_fill_info(snd_pcm_t *p, snd_pcm_info_t *i);   /* i's stream and subdevice asked for */
const char *snd_state_name(int state);

/* A substream for a kernel user (the OSS nodes): what the file operations do.
 * flags: O_NONBLOCK, O_APPEND. */
int  snd_sub_open(snd_pcm_t *p, int dir, int flags, snd_sub_t **out);
void snd_sub_close(snd_sub_t *s);
int  snd_sub_hw_params(snd_sub_t *s, snd_hw_params_t *p);
int  snd_sub_hw_free(snd_sub_t *s);
int  snd_sub_prepare(snd_sub_t *s);
int  snd_sub_drain(snd_sub_t *s, int nonblock);
int  snd_sub_drop(snd_sub_t *s);
int  snd_sub_wait(snd_sub_t *s, uint32_t frames);     /* until that many can be moved */
/* Moves frames between the ring and wherever copy finds the other side: n frames
 * at ring, done frames into the call. How many went, or an errno when none did. */
typedef int (*snd_copy_t)(snd_sub_t *s, uint8_t *ring, uint64_t done, uint32_t n, void *ctx);
int64_t snd_sub_transfer(snd_sub_t *s, uint64_t frames, int nonblock, snd_copy_t copy, void *ctx);

/* Inside the PCM code (snd_pcm.c has them, snd_pcm_io.c uses them); snd_lock held */
static inline int snd_sub_running(const snd_sub_t *s)
{ return s->state == SND_ST_RUNNING || (s->state == SND_ST_DRAINING && s->dir == SND_PLAYBACK); }
uint64_t snd_sub_appl(const snd_sub_t *s);
void     snd_sub_set_appl(snd_sub_t *s, uint64_t to);
uint64_t snd_sub_avail(const snd_sub_t *s);
int64_t  snd_sub_filled(const snd_sub_t *s);     /* frames between the two positions the hardware has to go */
int      snd_sub_sync(snd_sub_t *s);             /* read the hardware's position; an errno for a state with none */
int      snd_sub_start(snd_sub_t *s);
void     snd_sub_stop(snd_sub_t *s, int state);
int      snd_sub_pause(snd_sub_t *s, int on);
void     snd_sub_quiet(snd_sub_t *s, int all);
void     snd_sub_wake(snd_sub_t *s);
void     snd_sub_publish(snd_sub_t *s);
void     snd_stamp(uint64_t mono, int type, snd_ts_t *ts);
uint64_t snd_sub_frames_ns(const snd_sub_t *s, uint64_t frames);

/* ---- parameters ---- */

int  snd_params_refine(snd_sub_t *s, snd_hw_params_t *p);
int  snd_params_choose(snd_sub_t *s, snd_hw_params_t *p);   /* one value each */
int  snd_format_bits(int fmt);           /* a sample in memory, bits; 0 for what has none */
int  snd_format_width(int fmt);          /* its significant bits */
void snd_format_silence(int fmt, uint8_t *to, size_t bytes);
const char *snd_format_name(int fmt);
const char *snd_access_name(int access);
static inline uint32_t snd_params_value(const snd_hw_params_t *p, int which)
{ return p->intervals[which - SND_P_SAMPLE_BITS].min; }

/* ---- controls ---- */

/* A control element, or count of them that differ only in index. get and put
 * run under the card's ctl_lock; put returns 1 when it changed something, which
 * the core tells everybody. info may be NULL for the common kinds (min..max of
 * the type below). */
typedef struct snd_elem {
	struct snd_elem *next;
	snd_card_t *card;
	snd_elem_id_t id;                /* the first of count */
	uint32_t type, access, values;   /* values: how many each element has */
	uint32_t count;
	int64_t  min, max, step;
	const char *const *items;        /* enumerated: min 0, max the count of names */
	const uint32_t *tlv;             /* type, bytes, data */
	int  (*info)(struct snd_elem *e, uint32_t idx, snd_elem_info_t *i);
	int  (*get)(struct snd_elem *e, uint32_t idx, snd_elem_value_t *v);
	int  (*put)(struct snd_elem *e, uint32_t idx, const snd_elem_value_t *v);
	int  (*tlv_read)(struct snd_elem *e, uint32_t *buf, uint32_t bytes);  /* bytes written or -errno */
	int  priv;
	void *ptr;
	void (*free)(struct snd_elem *e);
	void **owner;                    /* per index: the file holding the write lock */
	int32_t *owner_pid;
} snd_elem_t;

/* A copy of e joins the card; NULL when memory is short or its name is taken */
snd_elem_t *snd_ctl_add(snd_card_t *c, const snd_elem_t *e);
int  snd_ctl_remove(snd_card_t *c, snd_elem_t *e);              /* ctl_lock held */
snd_elem_t *snd_ctl_find(snd_card_t *c, const snd_elem_id_t *id, uint32_t *idx);  /* ctl_lock held */
/* Tells every subscriber that element idx of e changed (SND_EV_*) */
void snd_ctl_notify(snd_card_t *c, uint32_t mask, const snd_elem_t *e, uint32_t idx);
void snd_ctl_free_all(snd_card_t *c);
void snd_ctl_gone(snd_card_t *c);
extern vfs_fops_t snd_ctl_fops;
int  snd_ctl_watched(snd_card_t *c);      /* a program is subscribed to its changes */

/* ---- channel maps (snd_chmap.c) ---- */

enum { SND_POS_UNKNOWN, SND_POS_NA, SND_POS_MONO, SND_POS_FL, SND_POS_FR, SND_POS_RL, SND_POS_RR, SND_POS_FC,
       SND_POS_LFE, SND_POS_SL, SND_POS_SR, SND_POS_RC, SND_POS_FLC, SND_POS_FRC, SND_POS_RLC, SND_POS_RRC,
       SND_POS_FLW, SND_POS_FRW, SND_POS_FLH, SND_POS_FCH, SND_POS_FRH, SND_POS_TC, SND_POS_TFL, SND_POS_TFR,
       SND_POS_TFC, SND_POS_TRL, SND_POS_TRR, SND_POS_TRC, SND_POS_TFLC, SND_POS_TFRC, SND_POS_TSL, SND_POS_TSR,
       SND_POS_LLFE, SND_POS_RLFE, SND_POS_BC, SND_POS_BLC, SND_POS_BRC, SND_POS_LAST = SND_POS_BRC };
typedef struct { uint8_t channels, at[15]; } snd_chmap_t;
/* The element for one direction of p, with maps that stay where they are */
int snd_pcm_chmaps(snd_pcm_t *p, int dir, const snd_chmap_t *maps, int n, uint32_t channels_max);
int snd_pcm_usual_chmaps(snd_pcm_t *p, int dir, uint32_t channels_max);

/* ---- timers ---- */

void snd_timer_init(void);               /* /dev/snd/timer, with the first card; snd_reg_lock held */
struct snd_timer *snd_timer_for_sub(snd_sub_t *s);
void snd_timer_drop(struct snd_timer *t);          /* its stream is going: users see an error */
/* snd_lock held: n periods of ns each went by; the stream started or stopped (SND_TEV_START...) */
void snd_timer_tick(struct snd_timer *t, uint32_t n, uint64_t ns);
void snd_timer_event(struct snd_timer *t, int event, uint64_t ns);
void snd_timer_list(kout_t *o);          /* /proc/asound/timers */

/* ---- the older interface: snd_oss.c, snd_mixer.c ---- */

void snd_oss_register(snd_card_t *c);     /* /dev/dsp and /dev/mixer of a card; snd_reg_lock held */
void snd_oss_gone(snd_card_t *c);
extern vfs_fops_t snd_mixer_fops;
void snd_level_init(void);

#endif
