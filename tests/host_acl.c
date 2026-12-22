/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/acl.c: the examples and rules of acl(5). userspace/test_posixacl.c
 * holds the kernel to the same rules with real files and users. */
#include <stdio.h>
#include <string.h>
#include <kernel/lib/acl.h>

static int fails;
#define T(cond, what) do { if (!(cond)) { printf("FAIL: %s\n", what); fails++; } } while (0)
#define NONE 0xffffffffu

typedef struct { uint32_t ver; acl_entry_t e[12]; } acl_t;
#define LEN(n) (4u + 8u * (unsigned)(n))

static int groups[4], ngroups;
static int in_group(const void *t, uint32_t g)
{
	(void)t;
	for (int i = 0; i < ngroups; i++) if ((uint32_t)groups[i] == g) return 1;
	return 0;
}

static int grants(const acl_t *a, int n, uint32_t uid, int g0, int g1, unsigned want)
{
	ngroups = 0;
	if (g0 >= 0) groups[ngroups++] = g0;
	if (g1 >= 0) groups[ngroups++] = g1;
	return acl_grants(a, LEN(n), uid, 50, in_group, NULL, want);
}

int main(void)
{
	/* user::rw- user:7:rw- user:8:--- group::r-- group:60:-w- group:61:r-x mask::rw- other::r-- */
	acl_t a = { 2, { { ACL_USER_OBJ, 6, NONE }, { ACL_USER, 6, 7 }, { ACL_USER, 0, 8 }, { ACL_GROUP_OBJ, 4, NONE },
	                 { ACL_GROUP, 2, 60 }, { ACL_GROUP, 5, 61 }, { ACL_MASK, 6, NONE }, { ACL_OTHER, 4, NONE } } };
	T(acl_valid(&a, LEN(8)), "a full ACL is valid");
	T(grants(&a, 8, 7, -1, -1, 6), "a named user gets their own");
	T(!grants(&a, 8, 8, 50, 60, 4), "a named user is held to it, whatever their groups");
	T(grants(&a, 8, 9, 50, -1, 4) && !grants(&a, 8, 9, 50, -1, 2), "the owning group");
	T(grants(&a, 8, 9, 60, -1, 2) && !grants(&a, 8, 9, 60, -1, 4), "a named group, not other's");
	T(!grants(&a, 8, 9, 50, 60, 6), "two groups with a part each do not make the whole");
	T(!grants(&a, 8, 9, 61, -1, 1), "the mask withholds a named group's x");
	T(grants(&a, 8, 9, 61, -1, 4), "and leaves its r");
	T(grants(&a, 8, 9, 99, -1, 4) && !grants(&a, 8, 9, 99, -1, 2), "everyone else");

	uint32_t m = 04711;
	T(acl_to_mode(&a, LEN(8), &m) == 0 && m == 04664, "the group class of the mode is the mask");
	acl_t b = a;
	acl_set_mode(&b, LEN(8), 0750);
	T(b.e[0].perm == 7 && b.e[6].perm == 5 && b.e[7].perm == 0, "chmod: owner, mask, other");
	T(b.e[3].perm == 4 && b.e[1].perm == 6, "chmod leaves the owning group and the names");

	acl_t s = { 2, { { ACL_USER_OBJ, 7, NONE }, { ACL_GROUP_OBJ, 5, NONE }, { ACL_OTHER, 1, NONE } } };
	m = 0;
	T(acl_valid(&s, LEN(3)) && acl_to_mode(&s, LEN(3), &m) == 1 && m == 0751, "three entries are a mode");
	acl_set_mode(&s, LEN(3), 0640);
	T(s.e[1].perm == 4, "chmod without a mask sets the owning group");

	/* a default ACL and open(..., 0640): what both allow */
	acl_t d = a;
	d.e[6].perm = 7;
	m = 0640;
	T(acl_limit(&d, LEN(8), &m) == 0 && m == 0640, "a new file's mode");
	T(d.e[6].perm == 4 && d.e[7].perm == 0 && d.e[3].perm == 4, "and its ACL");
	m = 0777;
	T(acl_limit(&d, LEN(8), &m) == 0 && m == 0640, "a mode does not add to the ACL");

	/* what is not one */
	T(acl_count(3) == -1 && acl_count(11) == -1 && acl_count(4) == 0 && acl_count(12) == 1, "lengths");
	T(!acl_valid(&a, LEN(7)), "no other entry");
	T(!acl_valid(&a, LEN(0)), "empty");
	b = a; b.ver = 1;          T(!acl_valid(&b, LEN(8)), "version 1");
	b = a; b.e[1].id = NONE;   T(!acl_valid(&b, LEN(8)), "a named user without a name");
	b = a; b.e[0].perm = 8;    T(!acl_valid(&b, LEN(8)), "a permission that is none");
	b = a; b.e[6].tag = ACL_GROUP; b.e[6].id = 1; T(!acl_valid(&b, LEN(8)), "names without a mask");
	b = a; b.e[3].tag = ACL_USER; b.e[3].id = 1;  T(!acl_valid(&b, LEN(8)), "no owning group");
	b = a; b.e[1].tag = ACL_USER_OBJ; T(!acl_valid(&b, LEN(8)), "two owners");
	b = a; b.e[0] = a.e[1]; b.e[1] = a.e[0]; T(!acl_valid(&b, LEN(8)), "out of order");
	b = a; b.e[7].tag = 0x40;  T(!acl_valid(&b, LEN(8)), "an unknown tag");
	printf(fails ? "host_acl: %d FAIL\n" : "host_acl: OK\n", fails);
	return fails != 0;
}
