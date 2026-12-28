/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/ino.h>
#include <kernel/lib/string.h>

static uint64_t last;

uint64_t ino_serial_last(void)
{
	return __atomic_load_n(&last, __ATOMIC_ACQUIRE);
}

uint64_t ino_serial(void)
{
	return __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED);
}

uint64_t ino_born(uint64_t serial, int part)
{
	return 1ULL << 62 | serial << 1 | (uint64_t)(part & 1);
}

/* Every step has an inverse, so one name in two directories never gives one
 * number: a path that leads through another task or device than before cannot
 * come out as the same directory by chance. */
uint64_t ino_in(uint64_t dir, const char *name, size_t len)
{
	uint64_t h = dir;
	for (size_t i = 0; i < len; i++) h = (h ^ (uint8_t)name[i]) * 1099511628211ULL;
	h ^= h >> 32;
	h *= 0x9e3779b97f4a7c15ULL;
	h ^= h >> 29;
	return h ? h : 1;   /* 0 says "none" to who reads a listing */
}

vfs_inode_t *ino_lookup(vfs_inode_t *dir, const char *name, vfs_inode_t *in)
{
	if (in && !in->ino) in->ino = ino_in(dir->ino, name, strlen(name));
	return in;
}

int ino_readdir(vfs_inode_t *dir, vfs_dirent_t *out, int r)
{
	if (!r && !out->ino) out->ino = ino_in(dir->ino, out->name, strlen(out->name));
	return r;
}
