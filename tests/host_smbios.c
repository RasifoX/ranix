/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The SMBIOS reader on tables made here, whole, wrong and cut off at every length (built with -fsanitize=address). */
#include "../arch/x86_64/mach-pc/smbios.c"
#include <stdlib.h>
static int bad;
#define IS(i, want) do { if (strcmp(vals[i], want)) { printf("FAIL %s: '%s'\n", fields[i].name, vals[i]); bad = 1; } } while (0)
static const uint8_t table[] = {
	0, 0x18, 0, 0, 1, 2, 0, 0, 3, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 'A','c','m','e',0, '1','.','2',0, '0','1','/','0','2','/','2','6',0, 0,
	1, 0x1B, 1, 0, 1, 2, 9, 3, 0x33,0x22,0x11,0x00,0x55,0x44,0x77,0x66,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff, 6, 0, 4,
	' ','M','a','k','e',' ','r',' ',0, 'B','o','o','k',':','1','\n',0, 'S','N',0, 'F','a','m',0, 0,
	1, 0x08, 9, 0, 1, 1, 1, 1, 'n','o',0, 0,                /* a second of the type does not count */
	3, 0x09, 2, 0, 0, 0x8A, 0, 0, 0, 0, 0,                  /* no strings; the lock bit is not the type */
	127, 4, 3, 0, 0, 0,
};
int main(void)
{
	char m[512];
	take_table(table, sizeof table, 0x0300);
	IS(0, "Acme"); IS(1, "1.2"); IS(2, "01/02/26"); IS(3, "Make r"); IS(4, "Book:1."); IS(5, ""); IS(6, "SN");
	IS(CHASSIS_TYPE, "10"); IS(18, "Fam"); IS(UUID, "00112233-4455-6677-8899-aabbccddeeff"); IS(7, "");
	modalias(m, sizeof m);
	if (strcmp(m, "dmi:bvnAcme:bvr1.2:bd01/02/26:svnMaker:pnBook1.:pvr:rvn:rn:rvr:cvn:ct10:cvr:sku:")) { printf("FAIL modalias %s\n", m); bad = 1; }
	for (int cap = 16; cap < 100; cap++) { char *p = malloc((size_t)cap); int n = modalias(p, cap); if (n >= cap || p[n]) { printf("FAIL modalias cap %d\n", cap); bad = 1; } free(p); }
	for (uint32_t n = 0; n <= sizeof table; n++)            /* cut off, and each byte turned */
		for (int x = 0; x < 256; x += 15) {
			uint8_t *t = malloc(n + 1);
			memcpy(t, table, n);
			if (n) t[(n * 7u + (uint32_t)x) % n] ^= (uint8_t)x;
			uint8_t *u = malloc(n ? n : 1); memcpy(u, t, n);
			take_table(u, n, 0x0204); free(u); free(t);
		}
	uint8_t e[32] = "_SM_"; uint32_t len, ver;
	e[5] = 31; e[6] = 2; e[7] = 8; memcpy(e + 16, "_DMI_", 5); e[22] = 0x34; e[23] = 0x12; e[26] = 0xF; 
	uint8_t s = 0; for (int i = 16; i < 31; i++) s = (uint8_t)(s + e[i]);
	e[21] = (uint8_t)-s;
	if (entry_point(e, 32, &len, &ver) != 0xF0000 || len != 0x1234 || ver != 0x0208) { puts("FAIL entry point"); bad = 1; }
	e[21]++;
	if (entry_point(e, 32, &len, &ver)) { puts("FAIL entry point with a wrong sum"); bad = 1; }
	if (!bad) puts("smbios: OK");
	return bad;
}
