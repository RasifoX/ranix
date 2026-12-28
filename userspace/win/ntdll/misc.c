/* SPDX-License-Identifier: EUPL-1.2 */
/* misc.c: small Rtl families: SIDs, ACLs, security descriptors, bitmaps, random numbers, dates, integers, atoms */
#include "ntdll.h"

/* ---- SIDs ------------------------------------------------------------------------------- */

#define SID_(p) ((SID *)(p))
EXPORT ULONG NTAPI RtlLengthRequiredSid(ULONG n) { return 8 + 4 * n; }
EXPORT ULONG NTAPI RtlLengthSid(PSID s) { return 8 + 4 * SID_(s)->SubAuthorityCount; }
EXPORT BOOLEAN NTAPI RtlValidSid(PSID s) { return s && SID_(s)->Revision == 1 && SID_(s)->SubAuthorityCount <= 15; }
EXPORT BOOLEAN NTAPI RtlEqualSid(PSID a, PSID b) { return SID_(a)->SubAuthorityCount == SID_(b)->SubAuthorityCount && !memcmp(a, b, RtlLengthSid(a)); }
EXPORT BOOLEAN NTAPI RtlEqualPrefixSid(PSID a, PSID b) { return SID_(a)->SubAuthorityCount == SID_(b)->SubAuthorityCount && !memcmp(a, b, RtlLengthSid(a) - 4); }
EXPORT NTSTATUS NTAPI RtlCopySid(ULONG max, PSID d, PSID s) { if (max < RtlLengthSid(s)) return STATUS_BUFFER_TOO_SMALL; memcpy(d, s, RtlLengthSid(s)); return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI RtlInitializeSid(PSID s, PSID_IDENTIFIER_AUTHORITY a, UCHAR n) { SID_(s)->Revision = 1; SID_(s)->SubAuthorityCount = n; SID_(s)->IdentifierAuthority = *a; return STATUS_SUCCESS; }
EXPORT PULONG NTAPI RtlSubAuthoritySid(PSID s, ULONG i) { return &SID_(s)->SubAuthority[i]; }
EXPORT PUCHAR NTAPI RtlSubAuthorityCountSid(PSID s) { return &SID_(s)->SubAuthorityCount; }
EXPORT PSID_IDENTIFIER_AUTHORITY NTAPI RtlIdentifierAuthoritySid(PSID s) { return &SID_(s)->IdentifierAuthority; }
EXPORT PVOID NTAPI RtlFreeSid(PSID s) { rx_free(s); return NULL; }

EXPORT NTSTATUS NTAPI RtlAllocateAndInitializeSid(PSID_IDENTIFIER_AUTHORITY a, UCHAR n, ULONG s0, ULONG s1, ULONG s2, ULONG s3, ULONG s4, ULONG s5, ULONG s6, ULONG s7, PSID *out)
{
	ULONG v[8] = { s0, s1, s2, s3, s4, s5, s6, s7 };
	SID *s;
	if (n > 8) return STATUS_INVALID_SID;
	if (!(s = rx_alloc(8 + 4 * n))) return STATUS_NO_MEMORY;
	RtlInitializeSid(s, a, n);
	memcpy(s->SubAuthority, v, 4 * n);
	*out = s;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlConvertSidToUnicodeString(PUNICODE_STRING u, PSID sid, BOOLEAN make)
{
	char t[256];
	const SID *s = sid;
	ULONG64 a = 0;
	if (!RtlValidSid(sid)) return STATUS_INVALID_SID;
	for (int i = 0; i < 6; i++) a = a << 8 | s->IdentifierAuthority.Value[i];
	int n = rx_snprintf(t, sizeof t, "S-1-%I64u", a);
	for (int i = 0; i < s->SubAuthorityCount; i++) n += rx_snprintf(t + n, sizeof t - n, "-%u", s->SubAuthority[i]);
	if (make) { u->Buffer = rx_alloc(n * 2 + 2); u->MaximumLength = n * 2 + 2; }
	else if (u->MaximumLength < n * 2) return STATUS_BUFFER_OVERFLOW;
	for (int i = 0; i < n; i++) u->Buffer[i] = t[i];
	if (n * 2 + 2 <= u->MaximumLength) u->Buffer[n] = 0;
	u->Length = n * 2;
	return STATUS_SUCCESS;
}

/* ---- ACLs, security descriptors: built and read back, never enforced (Unix permissions decide) ------- */

EXPORT NTSTATUS NTAPI RtlCreateAcl(PACL a, ULONG n, ULONG rev)
{
	if (n < sizeof *a) return STATUS_BUFFER_TOO_SMALL;
	if (rev < 2 || rev > 4 || n > 0xffff) return STATUS_INVALID_PARAMETER;
	*a = (ACL){ .AclRevision = rev, .AclSize = n };
	return STATUS_SUCCESS;
}

static ACE_HEADER *ace_end(PACL a)
{
	BYTE *p = (BYTE *)(a + 1), *end = (BYTE *)a + a->AclSize;
	for (ULONG i = 0; i < a->AceCount; i++) { if (p + 4 > end) return NULL; p += ((ACE_HEADER *)p)->AceSize; }
	return p <= end ? (ACE_HEADER *)p : NULL;
}

EXPORT BOOLEAN NTAPI RtlValidAcl(PACL a) { return a && a->AclRevision >= 2 && a->AclRevision <= 4 && a->AclSize >= sizeof *a && ace_end(a); }
EXPORT BOOLEAN NTAPI RtlFirstFreeAce(PACL a, PVOID *ace) { ACE_HEADER *e = ace_end(a); *ace = e && (BYTE *)e < (BYTE *)a + a->AclSize ? e : NULL; return e != NULL; }

EXPORT NTSTATUS NTAPI RtlGetAce(PACL a, ULONG i, PVOID *ace)
{
	BYTE *p = (BYTE *)(a + 1);
	if (i >= a->AceCount) return STATUS_INVALID_PARAMETER;
	while (i--) p += ((ACE_HEADER *)p)->AceSize;
	*ace = p;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlAddAce(PACL a, ULONG rev, ULONG at, PVOID list, ULONG n)
{
	ACE_HEADER *e = ace_end(a);
	BYTE *p = (BYTE *)(a + 1), *end = (BYTE *)e;
	if (!e) return STATUS_INVALID_ACL;
	if (end + n > (BYTE *)a + a->AclSize) return STATUS_BUFFER_TOO_SMALL;
	ULONG more = 0;
	for (ULONG o = 0; o < n; o += ((ACE_HEADER *)((BYTE *)list + o))->AceSize) more++;
	for (ULONG i = 0; i < at && p < end; i++) p += ((ACE_HEADER *)p)->AceSize;
	memmove(p + n, p, end - p);
	memcpy(p, list, n);
	a->AceCount += more;
	if (rev > a->AclRevision) a->AclRevision = rev;
	return STATUS_SUCCESS;
}

static NTSTATUS add_ace(PACL a, ULONG rev, ULONG flags, ACCESS_MASK mask, PSID sid, BYTE type)
{
	struct { ACE_HEADER h; ACCESS_MASK mask; BYTE sid[68]; } e = { { type, flags, 8 + RtlLengthSid(sid) }, mask, { 0 } };
	if (!RtlValidSid(sid)) return STATUS_INVALID_SID;
	memcpy(e.sid, sid, RtlLengthSid(sid));
	return RtlAddAce(a, rev, MAXDWORD, &e, e.h.AceSize);
}

EXPORT NTSTATUS NTAPI RtlAddAccessAllowedAce(PACL a, ULONG rev, ACCESS_MASK m, PSID s) { return add_ace(a, rev, 0, m, s, ACCESS_ALLOWED_ACE_TYPE); }
EXPORT NTSTATUS NTAPI RtlAddAccessAllowedAceEx(PACL a, ULONG rev, ULONG f, ACCESS_MASK m, PSID s) { return add_ace(a, rev, f, m, s, ACCESS_ALLOWED_ACE_TYPE); }
EXPORT NTSTATUS NTAPI RtlAddAccessDeniedAce(PACL a, ULONG rev, ACCESS_MASK m, PSID s) { return add_ace(a, rev, 0, m, s, ACCESS_DENIED_ACE_TYPE); }
EXPORT NTSTATUS NTAPI RtlAddAccessDeniedAceEx(PACL a, ULONG rev, ULONG f, ACCESS_MASK m, PSID s) { return add_ace(a, rev, f, m, s, ACCESS_DENIED_ACE_TYPE); }
EXPORT NTSTATUS NTAPI RtlAddMandatoryAce(PACL a, ULONG rev, ULONG f, ULONG policy, UCHAR type, PSID s) { return add_ace(a, rev, f, policy, s, type); }

EXPORT NTSTATUS NTAPI RtlDeleteAce(PACL a, ULONG i)
{
	void *p;
	NTSTATUS st = RtlGetAce(a, i, &p);
	ACE_HEADER *end = ace_end(a);
	if (!NT_SUCCESS(st)) return st;
	ULONG n = ((ACE_HEADER *)p)->AceSize;
	memmove(p, (BYTE *)p + n, (BYTE *)end - (BYTE *)p - n);
	a->AceCount--;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlQueryInformationAcl(PACL a, PVOID out, ULONG max, ACL_INFORMATION_CLASS cls)
{
	if (cls == AclRevisionInformation) { if (max < 4) return STATUS_BUFFER_TOO_SMALL; *(ULONG *)out = a->AclRevision; return STATUS_SUCCESS; }
	ACE_HEADER *e = ace_end(a);
	ACL_SIZE_INFORMATION *o = out;
	if (max < sizeof *o) return STATUS_BUFFER_TOO_SMALL;
	*o = (ACL_SIZE_INFORMATION){ a->AceCount, e ? (BYTE *)e - (BYTE *)a : a->AclSize, 0 };
	o->AclBytesFree = a->AclSize - o->AclBytesInUse;
	return STATUS_SUCCESS;
}

#define SD_(p) ((SECURITY_DESCRIPTOR *)(p))
EXPORT NTSTATUS NTAPI RtlCreateSecurityDescriptor(PSECURITY_DESCRIPTOR s, ULONG rev) { if (rev != 1) return STATUS_UNKNOWN_REVISION; memset(s, 0, sizeof(SECURITY_DESCRIPTOR)); SD_(s)->Revision = 1; return STATUS_SUCCESS; }
EXPORT BOOLEAN NTAPI RtlValidSecurityDescriptor(PSECURITY_DESCRIPTOR s) { return s && SD_(s)->Revision == 1; }

/* a field of either form: pointers, or offsets when SE_SELF_RELATIVE is set */
static void *sd_field(PSECURITY_DESCRIPTOR s, int i)
{
	if (SD_(s)->Control & SE_SELF_RELATIVE) { ULONG o = (&((SECURITY_DESCRIPTOR_RELATIVE *)s)->Owner)[i]; return o ? (BYTE *)s + o : NULL; }
	return ((void **)&SD_(s)->Owner)[i];
}

EXPORT ULONG NTAPI RtlLengthSecurityDescriptor(PSECURITY_DESCRIPTOR s)
{
	ULONG n = SD_(s)->Control & SE_SELF_RELATIVE ? sizeof(SECURITY_DESCRIPTOR_RELATIVE) : sizeof(SECURITY_DESCRIPTOR);
	for (int i = 0; i < 4; i++) { void *p = sd_field(s, i); if (p) n += UP(i < 2 ? RtlLengthSid(p) : ((ACL *)p)->AclSize, 4); }
	return n;
}

EXPORT NTSTATUS NTAPI RtlGetControlSecurityDescriptor(PSECURITY_DESCRIPTOR s, PSECURITY_DESCRIPTOR_CONTROL c, PULONG rev) { *c = SD_(s)->Control; *rev = SD_(s)->Revision; return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI RtlSetControlSecurityDescriptor(PSECURITY_DESCRIPTOR s, SECURITY_DESCRIPTOR_CONTROL mask, SECURITY_DESCRIPTOR_CONTROL v) { SD_(s)->Control = (SD_(s)->Control & ~mask) | (v & mask); return STATUS_SUCCESS; }

EXPORT NTSTATUS NTAPI RtlSetDaclSecurityDescriptor(PSECURITY_DESCRIPTOR s, BOOLEAN present, PACL a, BOOLEAN def)
{
	if (SD_(s)->Control & SE_SELF_RELATIVE) return STATUS_INVALID_SECURITY_DESCR;
	SD_(s)->Control = (SD_(s)->Control & ~(SE_DACL_PRESENT | SE_DACL_DEFAULTED)) | (present ? SE_DACL_PRESENT : 0) | (def ? SE_DACL_DEFAULTED : 0);
	SD_(s)->Dacl = present ? a : NULL;
	return STATUS_SUCCESS;
}
EXPORT NTSTATUS NTAPI RtlSetSaclSecurityDescriptor(PSECURITY_DESCRIPTOR s, BOOLEAN present, PACL a, BOOLEAN def)
{
	if (SD_(s)->Control & SE_SELF_RELATIVE) return STATUS_INVALID_SECURITY_DESCR;
	SD_(s)->Control = (SD_(s)->Control & ~(SE_SACL_PRESENT | SE_SACL_DEFAULTED)) | (present ? SE_SACL_PRESENT : 0) | (def ? SE_SACL_DEFAULTED : 0);
	SD_(s)->Sacl = present ? a : NULL;
	return STATUS_SUCCESS;
}
EXPORT NTSTATUS NTAPI RtlGetDaclSecurityDescriptor(PSECURITY_DESCRIPTOR s, PBOOLEAN present, PACL *a, PBOOLEAN def)
{
	*present = !!(SD_(s)->Control & SE_DACL_PRESENT);
	if (*present) { *a = sd_field(s, 3); *def = !!(SD_(s)->Control & SE_DACL_DEFAULTED); }
	return STATUS_SUCCESS;
}
EXPORT NTSTATUS NTAPI RtlGetSaclSecurityDescriptor(PSECURITY_DESCRIPTOR s, PBOOLEAN present, PACL *a, PBOOLEAN def)
{
	*present = !!(SD_(s)->Control & SE_SACL_PRESENT);
	if (*present) { *a = sd_field(s, 2); *def = !!(SD_(s)->Control & SE_SACL_DEFAULTED); }
	return STATUS_SUCCESS;
}
EXPORT NTSTATUS NTAPI RtlSetOwnerSecurityDescriptor(PSECURITY_DESCRIPTOR s, PSID o, BOOLEAN def) { SD_(s)->Owner = o; SD_(s)->Control = (SD_(s)->Control & ~SE_OWNER_DEFAULTED) | (def ? SE_OWNER_DEFAULTED : 0); return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI RtlSetGroupSecurityDescriptor(PSECURITY_DESCRIPTOR s, PSID o, BOOLEAN def) { SD_(s)->Group = o; SD_(s)->Control = (SD_(s)->Control & ~SE_GROUP_DEFAULTED) | (def ? SE_GROUP_DEFAULTED : 0); return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI RtlGetOwnerSecurityDescriptor(PSECURITY_DESCRIPTOR s, PSID *o, PBOOLEAN def) { *o = sd_field(s, 0); *def = !!(SD_(s)->Control & SE_OWNER_DEFAULTED); return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI RtlGetGroupSecurityDescriptor(PSECURITY_DESCRIPTOR s, PSID *o, PBOOLEAN def) { *o = sd_field(s, 1); *def = !!(SD_(s)->Control & SE_GROUP_DEFAULTED); return STATUS_SUCCESS; }

EXPORT NTSTATUS NTAPI RtlAbsoluteToSelfRelativeSD(PSECURITY_DESCRIPTOR s, PSECURITY_DESCRIPTOR out, PULONG len)
{
	ULONG need = sizeof(SECURITY_DESCRIPTOR_RELATIVE), at = need;
	void *f[4];
	for (int i = 0; i < 4; i++) if ((f[i] = sd_field(s, i))) need += UP(i < 2 ? RtlLengthSid(f[i]) : ((ACL *)f[i])->AclSize, 4);
	if (*len < need) { *len = need; return STATUS_BUFFER_TOO_SMALL; }
	SECURITY_DESCRIPTOR_RELATIVE *o = out;
	SECURITY_DESCRIPTOR_CONTROL c = SD_(s)->Control | SE_SELF_RELATIVE;
	memset(o, 0, sizeof *o);
	o->Revision = 1;
	o->Control = c;
	for (int i = 0; i < 4; i++) {
		if (!f[i]) continue;
		ULONG n = i < 2 ? RtlLengthSid(f[i]) : ((ACL *)f[i])->AclSize;
		memcpy((BYTE *)out + at, f[i], n);
		(&o->Owner)[i] = at;
		at += UP(n, 4);
	}
	*len = need;
	return STATUS_SUCCESS;
}
EXPORT NTSTATUS NTAPI RtlMakeSelfRelativeSD(PSECURITY_DESCRIPTOR s, PSECURITY_DESCRIPTOR out, PULONG len) { return RtlAbsoluteToSelfRelativeSD(s, out, len); }

/* ---- bitmaps ---------------------------------------------------------------------------------------------- */

static BOOL bit(const RTL_BITMAP *b, ULONG i) { return b->Buffer[i / 32] >> (i & 31) & 1; }
static void flip(RTL_BITMAP *b, ULONG at, ULONG n, BOOL v) { for (; n && at < b->SizeOfBitMap; n--, at++) { if (v) b->Buffer[at / 32] |= 1u << (at & 31); else b->Buffer[at / 32] &= ~(1u << (at & 31)); } }
static ULONG run(const RTL_BITMAP *b, ULONG n, ULONG hint, BOOL v)
{
	for (int pass = 0; pass < 2; pass++) {
		ULONG got = 0, i = pass ? 0 : hint, end = pass ? (hint + n < b->SizeOfBitMap ? hint + n : b->SizeOfBitMap) : b->SizeOfBitMap;
		for (; i < end; i++) { if (bit(b, i) == v) { if (++got == n) return i + 1 - n; } else got = 0; }
	}
	return ~0u;
}
EXPORT VOID NTAPI RtlInitializeBitMap(PRTL_BITMAP b, PULONG buf, ULONG n) { b->SizeOfBitMap = n; b->Buffer = buf; }
EXPORT VOID NTAPI RtlSetBits(PRTL_BITMAP b, ULONG at, ULONG n) { flip(b, at, n, TRUE); }
EXPORT VOID NTAPI RtlClearBits(PRTL_BITMAP b, ULONG at, ULONG n) { flip(b, at, n, FALSE); }
EXPORT VOID NTAPI RtlSetAllBits(PRTL_BITMAP b) { memset(b->Buffer, 0xff, UP(b->SizeOfBitMap, 32) / 8); }
EXPORT VOID NTAPI RtlClearAllBits(PRTL_BITMAP b) { memset(b->Buffer, 0, UP(b->SizeOfBitMap, 32) / 8); }
EXPORT BOOLEAN NTAPI RtlTestBit(PRTL_BITMAP b, ULONG i) { return i < b->SizeOfBitMap && bit(b, i); }
EXPORT ULONG NTAPI RtlFindClearBits(PRTL_BITMAP b, ULONG n, ULONG hint) { return run(b, n, hint, FALSE); }
EXPORT ULONG NTAPI RtlFindSetBits(PRTL_BITMAP b, ULONG n, ULONG hint) { return run(b, n, hint, TRUE); }
EXPORT ULONG NTAPI RtlFindClearBitsAndSet(PRTL_BITMAP b, ULONG n, ULONG hint) { ULONG i = run(b, n, hint, FALSE); if (i != ~0u) flip(b, i, n, TRUE); return i; }
EXPORT ULONG NTAPI RtlFindSetBitsAndClear(PRTL_BITMAP b, ULONG n, ULONG hint) { ULONG i = run(b, n, hint, TRUE); if (i != ~0u) flip(b, i, n, FALSE); return i; }
EXPORT BOOLEAN NTAPI RtlAreBitsSet(PRTL_BITMAP b, ULONG at, ULONG n) { if (!n || at + n > b->SizeOfBitMap) return FALSE; for (; n; n--, at++) if (!bit(b, at)) return FALSE; return TRUE; }
EXPORT BOOLEAN NTAPI RtlAreBitsClear(PRTL_BITMAP b, ULONG at, ULONG n) { if (!n || at + n > b->SizeOfBitMap) return FALSE; for (; n; n--, at++) if (bit(b, at)) return FALSE; return TRUE; }
EXPORT ULONG NTAPI RtlNumberOfSetBits(PRTL_BITMAP b) { ULONG n = 0; for (ULONG i = 0; i < b->SizeOfBitMap; i++) n += bit(b, i); return n; }
EXPORT ULONG NTAPI RtlNumberOfClearBits(PRTL_BITMAP b) { return b->SizeOfBitMap - RtlNumberOfSetBits(b); }

/* ---- random numbers, checksums ------------------------------------------------------------------------------- */

EXPORT ULONG NTAPI RtlUniform(PULONG seed) { return *seed = (ULONG)((*seed * 0x7fffffedull + 0x7fffffc3) % 0x7fffffff); }
EXPORT ULONG NTAPI RtlRandomEx(PULONG seed) { ULONG v; lx(LX_getrandom, &v, 4, 0); *seed = RtlUniform(seed); return v & 0x7fffffff; }
EXPORT ULONG NTAPI RtlRandom(PULONG seed) { return RtlRandomEx(seed); }
/* ours: what SystemFunction036, BCryptGenRandom, rand_s and CryptGenRandom give */
EXPORT BOOLEAN NTAPI RtxRandom(PVOID p, SIZE_T n)
{
	for (BYTE *b = p; n; ) { LONG_PTR k = lx(LX_getrandom, b, n > 1 << 20 ? 1 << 20 : n, 0); if (k == -4) continue; if (k <= 0) return FALSE; b += k; n -= k; }
	return TRUE;
}

EXPORT DWORD NTAPI RtlComputeCrc32(DWORD crc, const BYTE *p, INT n)
{
	crc = ~crc;
	for (; n > 0; n--) { crc ^= *p++; for (int i = 0; i < 8; i++) crc = crc >> 1 ^ (crc & 1 ? 0xedb88320u : 0); }
	return ~crc;
}

/* ---- dates: 100 ns since 1601 ------------------------------------------------------------------------------------ */

typedef struct { SHORT Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday; } TIME_FIELDS;

/* days to a date and back, by eras of 400 years that begin on 1 March: the leap day is then the last of the year */
EXPORT VOID NTAPI RtlTimeToTimeFields(const LARGE_INTEGER *t, TIME_FIELDS *f)
{
	LONG64 ms = t->QuadPart / 10000, day = ms / 86400000, rest = ms % 86400000;
	if (rest < 0) { rest += 86400000; day--; }
	f->Milliseconds = rest % 1000; rest /= 1000;
	f->Second = rest % 60; rest /= 60;
	f->Minute = rest % 60;
	f->Hour = rest / 60;
	f->Weekday = (day + 1) % 7;
	LONG64 z = day + 584694;      /* 1601-01-01 is day 584694 counted from 0000-03-01 */
	LONG64 era = z / 146097, doe = z % 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
	f->Day = doy - (153 * mp + 2) / 5 + 1;
	f->Month = mp < 10 ? mp + 3 : mp - 9;
	f->Year = yoe + era * 400 + (f->Month <= 2);
}

EXPORT BOOLEAN NTAPI RtlTimeFieldsToTime(const TIME_FIELDS *f, PLARGE_INTEGER t)
{
	static const BYTE len[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	int y = f->Year, m = f->Month, d = f->Day;
	if (y < 1601 || y > 30827 || m < 1 || m > 12 || d < 1 || d > len[m - 1] + (m == 2 && !(y % 4) && (y % 100 || !(y % 400)))) return FALSE;
	if (f->Hour < 0 || f->Hour > 23 || f->Minute < 0 || f->Minute > 59 || f->Second < 0 || f->Second > 59 || f->Milliseconds < 0 || f->Milliseconds > 999) return FALSE;
	y -= m <= 2;
	LONG64 era = y / 400, yoe = y % 400, doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1, day = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 584694;
	t->QuadPart = (((day * 24 + f->Hour) * 60 + f->Minute) * 60 + f->Second) * 10000000ll + f->Milliseconds * 10000ll;
	return TRUE;
}

EXPORT VOID NTAPI RtlSecondsSince1970ToTime(ULONG s, PLARGE_INTEGER t) { t->QuadPart = s * 10000000ll + 116444736000000000ll; }
EXPORT BOOLEAN NTAPI RtlTimeToSecondsSince1970(const LARGE_INTEGER *t, PULONG s) { LONG64 v = (t->QuadPart - 116444736000000000ll) / 10000000; *s = v; return v >= 0 && v <= 0xffffffff; }

/* seconds east of UTC at a time (100 ns since 1601, UTC), from the zone file of the system */
struct zone { LONG64 at; LONG off; BOOL dst; char name[8]; };
static struct zone *zones;
static ULONG nzones;

static LONG64 be(const BYTE *p, int n) { LONG64 v = (signed char)*p; for (int i = 1; i < n; i++) v = v << 8 | p[i]; return v; }

static void zone_load(void)
{
	static RTL_RUN_ONCE once;
	void *ctx;
	if (RtlRunOnceBeginInitialize(&once, 0, &ctx) != STATUS_PENDING) return;
	char path[300];
	const char *tz = unix_env("TZ");
	if (tz && *tz == ':') tz++;
	if (tz && *tz && *tz != '/') rx_snprintf(path, sizeof path, "/usr/share/zoneinfo/%s", tz);
	else rx_snprintf(path, sizeof path, "%s", tz && *tz ? tz : "/etc/localtime");
	int f = lx(LX_open, path, 0x80000, 0);
	SIZE_T max = 65536, n = 0;
	BYTE *b = rx_alloc(max);
	LONG_PTR k;
	while (f >= 0 && n < max && (k = lx(LX_read, f, b + n, max - n)) > 0) n += k;
	if (f >= 0) lx(LX_close, f);
	if (n > 44 && !memcmp(b, "TZif", 4)) {
		/* version 2 and later: a second block with 64-bit times follows the first */
		const BYTE *h = b;
		int w = 4;
		if (b[4] >= '2') { ULONG c[6]; for (int i = 0; i < 6; i++) c[i] = be(b + 20 + i * 4, 4); h = b + 44 + c[3] * 5 + c[4] * 6 + c[5] + c[2] * 8 + c[1] + c[0]; w = 8; }
		ULONG nt = be(h + 32, 4), ny = be(h + 36, 4);
		const BYTE *times = h + 44, *idx = times + nt * w, *types = idx + nt, *names = types + ny * 6;
		if (names < b + n) {
			struct zone *z = rx_alloc((nt + 1) * sizeof *z);
			for (ULONG i = 0; i <= nt; i++) {
				const BYTE *y = types + (i ? idx[i - 1] : 0) * 6;
				z[i].at = i ? be(times + (i - 1) * w, w) : LLONG_MIN;
				z[i].off = be(y, 4);
				z[i].dst = y[4];
				rx_snprintf(z[i].name, sizeof z[i].name, "%s", (const char *)names + y[5]);
			}
			nzones = nt + 1;
			zones = z;
		}
	}
	rx_free(b);
	RtlRunOnceComplete(&once, 0, NULL);
}

/* ours, for kernel32 and the C runtimes. *change gets the next change after that time, or 0 */
EXPORT LONG NTAPI RtxZoneOffset(LONG64 utc, BOOL *dst, const char **name, LONG64 *change)
{
	LONG64 s = (utc - 116444736000000000ll) / 10000000;
	zone_load();
	ULONG lo = 0, hi = nzones;
	if (dst) *dst = FALSE;
	if (name) *name = "UTC";
	if (change) *change = 0;
	if (!nzones) return 0;
	while (hi - lo > 1) { ULONG m = (lo + hi) / 2; if (zones[m].at <= s) lo = m; else hi = m; }
	if (dst) *dst = zones[lo].dst;
	if (name) *name = zones[lo].name;
	if (change && hi < nzones) *change = zones[hi].at * 10000000 + 116444736000000000ll;
	return zones[lo].off;
}

EXPORT NTSTATUS NTAPI RtlSystemTimeToLocalTime(const LARGE_INTEGER *u, PLARGE_INTEGER l) { l->QuadPart = u->QuadPart + RtxZoneOffset(u->QuadPart, NULL, NULL, NULL) * 10000000ll; return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI RtlLocalTimeToSystemTime(const LARGE_INTEGER *l, PLARGE_INTEGER u)
{
	LONG64 g = l->QuadPart - RtxZoneOffset(l->QuadPart, NULL, NULL, NULL) * 10000000ll;
	u->QuadPart = l->QuadPart - RtxZoneOffset(g, NULL, NULL, NULL) * 10000000ll;
	return STATUS_SUCCESS;
}

/* ---- odds and ends --------------------------------------------------------------------------------------------------- */

#define COOKIE ((ULONG_PTR)0x5a3c96e1d2b47f08ull)
#define TURN (sizeof(PVOID) * 8 - 17)
EXPORT PVOID NTAPI RtlEncodePointer(PVOID p) { ULONG_PTR v = (ULONG_PTR)p ^ COOKIE; return (void *)(v << 17 | v >> TURN); }
EXPORT PVOID NTAPI RtlDecodePointer(PVOID p) { ULONG_PTR v = (ULONG_PTR)p; return (void *)((v >> 17 | v << TURN) ^ COOKIE); }
EXPORT PVOID NTAPI RtlEncodeSystemPointer(PVOID p) { return RtlEncodePointer(p); }
EXPORT PVOID NTAPI RtlDecodeSystemPointer(PVOID p) { return RtlDecodePointer(p); }
EXPORT ULONGLONG __cdecl RtlUlonglongByteSwap(ULONGLONG v) { return __builtin_bswap64(v); }
EXPORT ULONG __cdecl RtlUlongByteSwap(ULONG v) { return __builtin_bswap32(v); }
EXPORT USHORT __cdecl RtlUshortByteSwap(USHORT v) { return __builtin_bswap16(v); }
EXPORT SIZE_T NTAPI RtlCompareMemory(const VOID *a, const VOID *b, SIZE_T n) { SIZE_T i = 0; while (i < n && ((const BYTE *)a)[i] == ((const BYTE *)b)[i]) i++; return i; }
EXPORT VOID NTAPI (RtlMoveMemory)(VOID *d, const VOID *s, SIZE_T n) { memmove(d, s, n); }
EXPORT VOID NTAPI (RtlCopyMemory)(VOID *d, const VOID *s, SIZE_T n) { memmove(d, s, n); }
EXPORT VOID NTAPI (RtlZeroMemory)(VOID *d, SIZE_T n) { memset(d, 0, n); }
EXPORT VOID NTAPI (RtlFillMemory)(VOID *d, SIZE_T n, BYTE c) { memset(d, c, n); }
EXPORT BOOLEAN NTAPI RtlIsCurrentThreadAttachExempt(void) { return FALSE; }
EXPORT NTSTATUS NTAPI RtlWow64EnableFsRedirectionEx(ULONG v, PULONG old) { (void)v; if (old) *old = 0; return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI RtlWow64EnableFsRedirection(BOOLEAN v) { (void)v; return STATUS_SUCCESS; }
EXPORT VOID NTAPI RtlAssert(PVOID what, PVOID file, ULONG line, PCHAR msg) { RtxLog("assertion failed: %s, %s:%u %s", what, file, line, msg ? msg : ""); }
EXPORT NTSTATUS NTAPI NtQueryTimerResolution(PULONG min, PULONG max, PULONG now) { *min = 156250; *max = 5000; *now = 5000; return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI NtSetTimerResolution(ULONG want, BOOLEAN set, PULONG now) { (void)want; (void)set; *now = 5000; return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI NtSetDebugFilterState(ULONG a, ULONG b, BOOLEAN c) { (void)a; (void)b; (void)c; return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI NtPowerInformation(ULONG cls, PVOID in, ULONG inlen, PVOID out, ULONG max)
{
	(void)in; (void)inlen;
	if (cls == 11) {                        /* ProcessorInformation: number, max, current, limit MHz, idle states */
		struct { ULONG n, max, now, limit, idlemax, idle; } *o = out;
		ULONG k = rx_peb()->NumberOfProcessors;
		if (max < k * sizeof *o) return STATUS_BUFFER_TOO_SMALL;
		for (ULONG i = 0; i < k; i++) { o[i].n = i; o[i].max = o[i].now = o[i].limit = 2400; o[i].idlemax = o[i].idle = 0; }
		return STATUS_SUCCESS;
	}
	if (out) memset(out, 0, max);
	return STATUS_NOT_SUPPORTED;
}
EXPORT NTSTATUS NTAPI NtInitiatePowerAction(ULONG a, ULONG b, ULONG c, BOOLEAN d) { (void)a; (void)b; (void)c; (void)d; return STATUS_PRIVILEGE_NOT_HELD; }
EXPORT ULONG NTAPI RtlGetNtGlobalFlags(void) { return 0; }
EXPORT ULONG NTAPI EtwEventRegister(LPCGUID a, PVOID b, PVOID c, ULONG64 *h) { (void)a; (void)b; (void)c; *h = 1; return 0; }
EXPORT ULONG NTAPI EtwEventUnregister(ULONG64 h) { (void)h; return 0; }
EXPORT ULONG NTAPI EtwEventWrite(ULONG64 h, PVOID a, ULONG b, PVOID c) { (void)h; (void)a; (void)b; (void)c; return 0; }
EXPORT ULONG NTAPI EtwEventSetInformation(ULONG64 h, ULONG a, PVOID b, ULONG c) { (void)h; (void)a; (void)b; (void)c; return 0; }
EXPORT BOOLEAN NTAPI EtwEventEnabled(ULONG64 h, PVOID a) { (void)h; (void)a; return FALSE; }
EXPORT BOOLEAN NTAPI EtwEventProviderEnabled(ULONG64 h, UCHAR a, ULONG64 b) { (void)h; (void)a; (void)b; return FALSE; }
EXPORT NTSTATUS NTAPI LdrVerifyImageMatchesChecksum(HANDLE a, PVOID b, PVOID c, PULONG d) { (void)a; (void)b; (void)c; (void)d; return STATUS_SUCCESS; }
