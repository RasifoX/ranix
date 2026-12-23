/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the promise stage (extents.c) writes, so that cutpower.c can tell it: a log
 * p_wal that grows, a database p_db whose pages are written over in turn, version
 * i by step i, and a new file pNNN a step. Each is fsynced, then promised:
 * host_mark(PROMISE_*, the bytes of p_wal, the version, the file's number).
 * Nothing is promised of p_idle, but what is there of it are the bytes of a p_wal.
 * PROMISE_WHOLE, by the stages on a full disk: the files w001 to that number, once
 * fsynced, are whole for as long as they are there at all. */
#define PROMISE_WAL   1
#define PROMISE_DB    2
#define PROMISE_NEW   3
#define PROMISE_WHOLE 4
#define PROMISES      5
#define WHOLE_SIZE    20000
#define DB_PAGES    16
#define DB_PSIZE    4096

static inline uint8_t  wal_byte(uint32_t at) { return (uint8_t)(at * 31 + (at >> 8) * 7 + 1); }
static inline uint32_t db_page(uint32_t v) { return v * 5 % DB_PAGES; }
static inline uint8_t  db_byte(uint32_t v, uint32_t k) { return (uint8_t)(v * 17 + k); }
static inline uint32_t new_size(uint32_t i) { return i * 787 % 9000 + 1; }
static inline uint8_t  new_byte(uint32_t i, uint32_t k) { return (uint8_t)(i * 13 + k * 3 + 1); }
