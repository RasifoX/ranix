/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * params.c: RTL_USER_PROCESS_PARAMETERS in the two widths. Between processes
 * the block always travels in its 64-bit form; a 32-bit parent widens its own
 * before it is sent and a 32-bit child narrows what it gets.
 */
#include "standin.h"

#define HEAD64 0x410
#define HEAD32 0x2a0

/* d = 32 bits, p = pointer, handle or size, s = UNICODE_STRING */
static const struct { uint16_t wide, narrow; char kind; } fields[] = {
	{ 0x08, 0x08, 'd' }, { 0x0c, 0x0c, 'd' }, { 0x10, 0x10, 'p' }, { 0x18, 0x14, 'd' }, { 0x20, 0x18, 'p' }, { 0x28, 0x1c, 'p' }, { 0x30, 0x20, 'p' },
	{ 0x38, 0x24, 's' }, { 0x48, 0x2c, 'p' }, { 0x50, 0x30, 's' }, { 0x60, 0x38, 's' }, { 0x70, 0x40, 's' }, { 0x80, 0x48, 'p' },
	{ 0x88, 0x4c, 'd' }, { 0x8c, 0x50, 'd' }, { 0x90, 0x54, 'd' }, { 0x94, 0x58, 'd' }, { 0x98, 0x5c, 'd' }, { 0x9c, 0x60, 'd' }, { 0xa0, 0x64, 'd' },
	{ 0xa4, 0x68, 'd' }, { 0xa8, 0x6c, 'd' }, { 0xb0, 0x70, 's' }, { 0xc0, 0x78, 's' }, { 0xd0, 0x80, 's' }, { 0xe0, 0x88, 's' }, { 0x3f0, 0x290, 'p' },
};

/* old is where the block of `size` bytes lies, the new one has it once more behind its head: what pointed into it follows */
static uint64_t moved(uint64_t v, const void *old, uint64_t size, const uint8_t *to)
{
	uint64_t at = v - (uint64_t)old;
	return at < size ? (uint64_t)to + at : v;
}

uint8_t *params_widen(const void *old, uint32_t size, uint64_t *newsize)
{
	const uint8_t *o = old;
	*newsize = HEAD64 + (uint64_t)size;
	uint8_t *n = size < HEAD32 ? NULL : calloc(1, *newsize);
	if (!n) return NULL;
	memcpy(n + HEAD64, o, size);
	for (size_t i = 0; i < sizeof fields / sizeof *fields; i++) {
		const uint32_t *f = (const void *)(o + fields[i].narrow);
		uint8_t *t = n + fields[i].wide;
		if (fields[i].kind == 'd') memcpy(t, f, 4);
		if (fields[i].kind == 'p') *(uint64_t *)t = moved(*f, o, size, n + HEAD64);
		if (fields[i].kind == 's') { memcpy(t, f, 4); *(uint64_t *)(t + 8) = moved(f[1], o, size, n + HEAD64); }
	}
	((uint32_t *)n)[0] = ((uint32_t *)n)[1] = *newsize;
	return n;
}

uint32_t params_narrow(const void *old)
{
	const uint8_t *o = old;
	uint32_t size = ((const uint32_t *)o)[1];
	uint8_t *n = vm_alloc(0, UP(HEAD32 + (uint64_t)size, PAGE), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE);
	if (!n) die("no room for the parameters of the program");
	memcpy(n + HEAD32, o, size);
	for (size_t i = 0; i < sizeof fields / sizeof *fields; i++) {
		const uint8_t *f = o + fields[i].wide;
		uint32_t *t = (void *)(n + fields[i].narrow);
		if (fields[i].kind == 'd') memcpy(t, f, 4);
		if (fields[i].kind == 'p') *t = moved(*(const uint64_t *)f, o, size, n + HEAD32);
		if (fields[i].kind == 's') { memcpy(t, f, 4); t[1] = moved(*(const uint64_t *)(f + 8), o, size, n + HEAD32); }
	}
	((uint32_t *)n)[0] = ((uint32_t *)n)[1] = HEAD32 + size;
	return (uint32_t)(uintptr_t)n;
}
