/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A socket call's iovecs are checked before any length is summed or copied,
 * as Linux's import_iovec. An outside report: on 32-bit mips the lengths of a
 * datagram's iovecs added up with no check, three of them (each within the 2 GB
 * user limit) wrapped the sum to 16, and sendmsg copied the first into a
 * 16-byte buffer. This checks, on any architecture:
 * - a length negative as ssize_t is EINVAL, for sendmsg and recvmsg, before
 *   anything else looks at it (it was EFAULT, from access_ok, or a wrap);
 * - a gathered datagram of several pieces still arrives whole and in order;
 * - sendmmsg takes the same check.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static int fails;
#define FAILF(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

int main(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) { puts("FAIL socketpair"); return 1; }
	char buf[64] = "abcdefgh";
	struct iovec iov[3];
	struct msghdr m = { .msg_iov = iov };

	/* a negative length after a good one: the wrap's shape */
	iov[0] = (struct iovec){ buf, 0x20 };
	iov[1] = (struct iovec){ buf, (size_t)-0x10 };
	m.msg_iovlen = 2;
	errno = 0;
	ssize_t r = sendmsg(sv[0], &m, 0);
	if (r != -1 || errno != EINVAL) FAILF("sendmsg with a negative iov length: %zd errno %d, want EINVAL", r, errno);
	errno = 0;
	r = recvmsg(sv[1], &m, MSG_DONTWAIT);
	if (r != -1 || errno != EINVAL) FAILF("recvmsg with a negative iov length: %zd errno %d, want EINVAL", r, errno);
	struct mmsghdr mm = { .msg_hdr = m };
	errno = 0;
	int n = sendmmsg(sv[0], &mm, 1, 0);
	if (n != -1 || errno != EINVAL) FAILF("sendmmsg with a negative iov length: %d errno %d, want EINVAL", n, errno);

	/* three pieces, one datagram */
	iov[0] = (struct iovec){ "ab", 2 };
	iov[1] = (struct iovec){ "cd", 2 };
	iov[2] = (struct iovec){ "ef", 2 };
	m.msg_iovlen = 3;
	if (sendmsg(sv[0], &m, 0) != 6) FAILF("gathered sendmsg: %s", strerror(errno));
	char got[16] = "";
	if (recv(sv[1], got, sizeof got, 0) != 6 || memcmp(got, "abcdef", 6)) FAILF("gathered datagram arrived as '%.6s'", got);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
