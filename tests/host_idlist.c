/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ranix.disk.rw matching (kernel/lib/idlist.c): a GUID in either case, a serial
 * as written, nothing by a prefix of an identity. 11-18: a USB image built with
 * the GUID as sgdisk prints it (upper case) booted with its own stick read-only. */
#include <stdio.h>
#include <kernel/lib/idlist.h>

static int fails;
#define T(cond, what) do { if (!(cond)) { printf("FAIL: %s\n", what); fails++; } } while (0)

int main(void)
{
	const char *g = "e90d1818-f0f3-4796-8621-d845a309856c";
	T(idlist_has("gptdisk:E90D1818-F0F3-4796-8621-D845A309856C", "gptdisk:", g), "upper-case gptdisk");
	T(idlist_has("gptdisk:e90d1818-f0f3-4796-8621-d845a309856c", "gptdisk:", g), "lower-case gptdisk");
	T(idlist_has("serial:x,partuuid:33D8ED96-47CB-4487-BAAA-37B34CA97675", "partuuid:",
	             "33d8ed96-47cb-4487-baaa-37b34ca97675"), "partuuid later in the list");
	T(!idlist_has("serial:abc", "serial:", "ABC"), "a serial is matched as written");
	T(idlist_has("serial:ABC", "serial:", "ABC"), "a serial as written");
	T(!idlist_has("gptdisk:e90d1818", "gptdisk:", g), "a prefix of the GUID is not the disk");
	T(!idlist_has("partuuid:e90d1818-f0f3-4796-8621-d845a309856c", "gptdisk:", g), "a partuuid is not a gptdisk");
	T(!idlist_has("", "gptdisk:", g), "empty list");
	T(idlist_has("all", "serial:", "x"), "all");
	T(!idlist_has("gptdisk:", "gptdisk:", ""), "an empty identity never matches");
	printf(fails ? "host_idlist: %d FAIL\n" : "host_idlist: OK\n", fails);
	return fails != 0;
}
