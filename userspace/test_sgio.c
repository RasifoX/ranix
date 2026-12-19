/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SG_IO on a SATA disk, as Linux's sd + libata answer it. smartctl, hdparm
 * and udev's ata_id/scsi_id send SCSI commands to /dev/sdX with SG_IO
 * (struct sg_io_hdr, 'S'); libata translates them for the ATA disk (SAT):
 * INQUIRY says vendor "ATA" and the model from IDENTIFY, ATA PASS-THROUGH
 * runs IDENTIFY and SMART, an unknown opcode is CHECK CONDITION / ILLEGAL
 * REQUEST / INVALID COMMAND OPERATION CODE. /dev/bsg/H:C:T:L takes the
 * version 4 header ('Q') and the disk node refuses it (EINVAL). Without
 * CAP_SYS_RAWIO only the safe commands go: INQUIRY yes, ATA PASS-THROUGH EPERM.
 * Ranix had no SG_IO: smartctl -i said "INQUIRY failed".
 * Checks on /dev/sda (QEMU's AHCI disk in the suite): INQUIRY model, ATA_16
 * and ATA_12 IDENTIFY model, both the same and the same as
 * /sys/block/sda/device/model if present, VPD 80 serial, VPD 89 IDENTIFY
 * copy, READ CAPACITY(16), SMART RETURN STATUS in descriptor sense, an
 * unknown opcode, v4, EPERM. On a machine whose /dev/sda is not an ATA disk
 * (a virtual server's) the SATA part is skipped and the test says so.
 * Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/bsg.h>
#include <linux/capability.h>
#include <linux/fs.h>
#include <scsi/sg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); bad = 1; } while (0)

/* one v3 command; returns the ioctl result, fills status and sense */
static int sg3(int fd, const uint8_t *cdb, int cdb_len, void *buf, int len, uint8_t *sense, int *sense_len,
               int *status)
{
	struct sg_io_hdr h;
	memset(&h, 0, sizeof h);
	h.interface_id = 'S';
	h.dxfer_direction = len ? SG_DXFER_FROM_DEV : SG_DXFER_NONE;
	h.cmd_len = (unsigned char)cdb_len;
	h.cmdp = (unsigned char *)cdb;
	h.dxferp = buf;
	h.dxfer_len = (unsigned)len;
	h.sbp = sense;
	h.mx_sb_len = 64;
	h.timeout = 10000;
	int r = ioctl(fd, SG_IO, &h);
	if (status) *status = h.status;
	if (sense_len) *sense_len = h.sb_len_wr;
	return r;
}

/* trimmed copy of n bytes */
static void trim(char *out, const char *in, int n)
{
	while (n > 0 && (in[n - 1] == ' ' || in[n - 1] == 0)) n--;
	int s = 0;
	while (s < n && in[s] == ' ') s++;
	memcpy(out, in + s, (size_t)(n - s));
	out[n - s] = 0;
}

/* ATA PASS-THROUGH IDENTIFY DEVICE, 16 or 12 byte form */
static int pt_identify(int fd, int sixteen, uint16_t *id)
{
	uint8_t c[16] = { 0 };
	if (sixteen) {
		c[0] = 0x85; c[1] = 4 << 1;     /* PIO data-in */
		c[2] = 0x0E;                     /* t_dir in, byt_blok, length in COUNT */
		c[6] = 1; c[14] = 0xEC;
	} else {
		c[0] = 0xA1; c[1] = 4 << 1; c[2] = 0x0E; c[4] = 1; c[9] = 0xEC;
	}
	uint8_t sense[64];
	int st = -1, sl = 0;
	if (sg3(fd, c, sixteen ? 16 : 12, id, 512, sense, &sl, &st) != 0) return -errno;
	return st;
}

static void model_of(const uint16_t *id, char *out)
{
	char raw[40];
	for (int i = 0; i < 20; i++) { raw[2 * i] = (char)(id[27 + i] >> 8); raw[2 * i + 1] = (char)id[27 + i]; }
	trim(out, raw, 40);
}

static void check_bsg(const uint8_t *inq)
{
	DIR *d = opendir("/dev/bsg");
	struct dirent *e;
	char path[300] = "";
	while (d && (e = readdir(d)))
		if (e->d_name[0] != '.') { snprintf(path, sizeof path, "/dev/bsg/%s", e->d_name); break; }
	if (d) closedir(d);
	if (!path[0]) { FAIL("no /dev/bsg node for the disk"); return; }
	int fd = open(path, O_RDWR);
	if (fd < 0) { FAIL("open %s: %s", path, strerror(errno)); return; }
	uint8_t cdb[6] = { 0x12, 0, 0, 0, 96, 0 }, buf[96] = { 0 }, sense[32];
	struct sg_io_v4 h;
	memset(&h, 0, sizeof h);
	h.guard = 'Q';
	h.request_len = 6; h.request = (uintptr_t)cdb;
	h.din_xfer_len = 96; h.din_xferp = (uintptr_t)buf;
	h.max_response_len = sizeof sense; h.response = (uintptr_t)sense;
	h.timeout = 10000;
	if (ioctl(fd, SG_IO, &h) != 0) FAIL("SG_IO v4 INQUIRY on %s: %s", path, strerror(errno));
	else if (h.device_status || memcmp(buf + 8, inq + 8, 8)) FAIL("v4 INQUIRY: status %u vendor %.8s", h.device_status, buf + 8);
	struct sg_io_hdr v3;
	memset(&v3, 0, sizeof v3);
	v3.interface_id = 'S';
	errno = 0;
	if (ioctl(fd, SG_IO, &v3) != -1 || errno != EINVAL) FAIL("v3 header on bsg: errno %d, want EINVAL", errno);
	close(fd);
}

/* without CAP_SYS_RAWIO: INQUIRY goes, ATA PASS-THROUGH is EPERM */
static void check_perm(int fd)
{
	pid_t c = fork();
	if (c == 0) {
		struct __user_cap_header_struct hd = { _LINUX_CAPABILITY_VERSION_3, 0 };
		struct __user_cap_data_struct cd[2];
		if (syscall(SYS_capget, &hd, cd)) _exit(2);
		cd[0].effective &= ~(1u << CAP_SYS_RAWIO);
		if (syscall(SYS_capset, &hd, cd)) _exit(2);
		uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 }, buf[512];
		int st = -1;
		if (sg3(fd, inq, 6, buf, 36, NULL, NULL, &st) != 0 || st) _exit(3);
		uint16_t id[256];
		int r = pt_identify(fd, 1, id);
		_exit(r == -EPERM ? 0 : 4);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st))
		FAIL("without CAP_SYS_RAWIO: child %d (3: INQUIRY refused, 4: ATA_16 not EPERM)", WEXITSTATUS(st));
}

static void check_sata(int fd, const uint8_t *inq)
{
	char inq_model[17], m16[41], m12[41];
	trim(inq_model, (const char *)inq + 16, 16);
	static uint16_t id[256], id12[256];
	int r = pt_identify(fd, 1, id);
	if (r != 0) { FAIL("ATA_16 IDENTIFY: %d", r); return; }
	model_of(id, m16);
	r = pt_identify(fd, 0, id12);
	if (r != 0) FAIL("ATA_12 IDENTIFY: %d", r);
	model_of(id12, m12);
	if (strcmp(m16, m12)) FAIL("ATA_16 model '%s', ATA_12 '%s'", m16, m12);
	char first16[17];   /* INQUIRY's product is the model's first 16 characters */
	trim(first16, m16, (int)(strlen(m16) < 16 ? strlen(m16) : 16));
	if (!m16[0] || strcmp(first16, inq_model)) FAIL("IDENTIFY model '%s', INQUIRY product '%s'", m16, inq_model);
	else printf("model '%s' (INQUIRY '%s')\n", m16, inq_model);
	char sysm[64] = "";
	FILE *f = fopen("/sys/block/sda/device/model", "r");
	if (f) {
		if (fgets(sysm, sizeof sysm, f)) { char t[64]; trim(t, sysm, (int)strcspn(sysm, "\n")); strcpy(sysm, t); }
		fclose(f);
		if (strcmp(sysm, inq_model)) FAIL("sysfs model '%s', INQUIRY '%s'", sysm, inq_model);
	}

	uint8_t buf[600], sense[64];
	int st = -1, sl = 0;
	uint8_t vpd80[6] = { 0x12, 1, 0x80, 0, 64, 0 };
	char sn[21], snid[21], raw[20];
	if (sg3(fd, vpd80, 6, buf, 64, sense, &sl, &st) || st) FAIL("VPD 80: status %d", st);
	else {
		trim(sn, (char *)buf + 4, buf[3]);
		for (int i = 0; i < 10; i++) { raw[2 * i] = (char)(id[10 + i] >> 8); raw[2 * i + 1] = (char)id[10 + i]; }
		trim(snid, raw, 20);
		if (strcmp(sn, snid)) FAIL("VPD 80 serial '%s', IDENTIFY '%s'", sn, snid);
	}
	uint8_t vpd89[6] = { 0x12, 1, 0x89, 0x02, 0x3C, 0 };
	if (sg3(fd, vpd89, 6, buf, 572, sense, &sl, &st) || st) FAIL("VPD 89: status %d", st);
	else if (buf[56] != 0xEC || memcmp(buf + 60, id, 54 * 2)) FAIL("VPD 89 does not carry the IDENTIFY data");

	uint8_t rc16[16] = { 0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0, 0 };
	uint64_t bytes = 0;
	ioctl(fd, BLKGETSIZE64, &bytes);
	if (sg3(fd, rc16, 16, buf, 32, sense, &sl, &st) || st) FAIL("READ CAPACITY(16): status %d", st);
	else {
		uint64_t last = 0;
		for (int i = 0; i < 8; i++) last = (last << 8) | buf[i];
		uint32_t bl = (uint32_t)buf[8] << 24 | buf[9] << 16 | buf[10] << 8 | buf[11];
		if ((last + 1) * bl != bytes) FAIL("READ CAPACITY(16): %llu x %u, disk is %llu bytes",
		                                   (unsigned long long)last + 1, bl, (unsigned long long)bytes);
	}

	/* SMART RETURN STATUS with CK_COND: registers back in the ATA Status Return descriptor */
	uint8_t smart[16] = { 0x85, 3 << 1, 0x20, 0, 0xDA, 0, 0, 0, 0, 0, 0x4F, 0, 0xC2, 0, 0xB0, 0 };
	if (sg3(fd, smart, 16, NULL, 0, sense, &sl, &st)) FAIL("SMART RETURN STATUS: %s", strerror(errno));
	else if (st != 2 || sl < 22 || sense[0] != 0x72 || sense[8] != 0x09)
		FAIL("SMART RETURN STATUS: status %d sense %02x len %d desc %02x", st, sense[0], sl, sense[8]);
	else if (!((sense[17] == 0x4F && sense[19] == 0xC2) || (sense[17] == 0xF4 && sense[19] == 0x2C)))
		FAIL("SMART RETURN STATUS: lba mid/high %02x/%02x", sense[17], sense[19]);

	uint8_t badop[6] = { 0xC7, 0, 0, 0, 0, 0 };
	if (sg3(fd, badop, 6, NULL, 0, sense, &sl, &st)) FAIL("unknown opcode: %s", strerror(errno));
	else {
		int key = sense[0] >= 0x72 ? sense[1] & 0xF : sense[2] & 0xF;
		int asc = sense[0] >= 0x72 ? sense[2] : sense[12];
		if (st != 2 || key != 5 || asc != 0x20) FAIL("unknown opcode: status %d key %d asc %02x", st, key, asc);
	}

}

/* what holds for any SCSI disk: v4 refused on the disk node, the bsg node
 * answers INQUIRY with the same vendor, the command filter without RAWIO */
static void check_any(int fd, const uint8_t *inq)
{
	struct sg_io_v4 v4;
	memset(&v4, 0, sizeof v4);
	v4.guard = 'Q';
	errno = 0;
	if (ioctl(fd, SG_IO, &v4) != -1 || errno != EINVAL) FAIL("v4 header on the disk node: errno %d, want EINVAL", errno);
	check_bsg(inq);
	check_perm(fd);
}

int main(void)
{
	/* sata0: what Ranix called the AHCI disk before it took Linux's sd names */
	int fd = open("/dev/sda", O_RDONLY | O_NONBLOCK);
	if (fd < 0) fd = open("/dev/sata0", O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		printf("SKIP: no /dev/sda: these checks need a SATA disk\nOK\n");
		return 0;
	}
	int v = 0;
	if (ioctl(fd, SG_GET_VERSION_NUM, &v) != 0 || v < 30000) FAIL("SG_GET_VERSION_NUM: %d (%s)", v, strerror(errno));
	uint8_t inq[96] = { 0 }, cdb[6] = { 0x12, 0, 0, 0, 96, 0 }, sense[64];
	int st = -1;
	if (sg3(fd, cdb, 6, inq, 96, sense, NULL, &st) != 0) FAIL("INQUIRY: %s", strerror(errno));
	else if (st) FAIL("INQUIRY status %d", st);
	else if ((inq[0] & 0x1F) != 0) FAIL("INQUIRY: device type %d, want 0 (disk)", inq[0] & 0x1F);
	else {
		check_any(fd, inq);
		if (memcmp(inq + 8, "ATA     ", 8))
			printf("SKIP: /dev/sda is '%.8s', not an ATA disk: the SATA checks need a real SATA disk\n", inq + 8);
		else
			check_sata(fd, inq);
	}
	close(fd);
	printf(bad ? "FAILED\n" : "OK\n");
	return bad;
}
