/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * eh.h: the tables of Visual C++ for exceptions, and what eh.c and the half for
 * one width share (eh64.c, eh32.c). In 64-bit code every reference is an offset
 * from the start of the image; in 32-bit code it is an address, which is the
 * same with an image that starts at 0.
 */
#ifndef RANIX_CRT_EH_H
#define RANIX_CRT_EH_H

#define CXX_CODE 0xE06D7363
#define CXX_MAGIC 0x19930520            /* ...20 to ...22: the FuncInfo grew */

struct move { int member, vbtable, vindex; };   /* from an object to one of its bases */
struct type { const void *vft; char *spare; char name[]; };
struct catchable { ULONG props; int type; struct move to; int size, copy; };
#define CT_SIMPLE 1
#define CT_REFERENCE_ONLY 2
#define CT_VIRTUAL_BASE 4
struct catchables { int n, at[]; };
struct throw_info { ULONG attr; int destroy, compat, types; };

struct catcher {
	ULONG adj;
	int type, object, code;
#ifdef _WIN64
	int frame;
#endif
};
#define ADJ_CV 0x07                     /* const, volatile, __unaligned */
#define ADJ_REFERENCE 0x08
#define ADJ_ANY 0x40                    /* catch (...) */
struct try_block { int low, high, catch_high, n, catchers; };
struct unwind { int to, action; };
struct ip_state { ULONG ip; int state; };
struct func_info { ULONG magic; int states, unwinds; ULONG ntry; int tries; ULONG nips;
	int ips;
#ifdef _WIN64
	int help;
#endif
	int spec, flags;
};
#define FI_CXX_ONLY 1                   /* /EHs: catch (...) leaves access violations alone */
#define FI_NOEXCEPT 4

/* a catch block that runs, on the stack of run_catch */
struct active {
	struct active *outer;           /* the one around it in the same frame */
	struct active *prev;            /* and in this thread */
	struct active **slot;           /* in the frame; 32-bit code keeps its state there and has none */
	int block;                      /* index of the try block */
	BOOL left;                      /* by an exception; the frame around it has not been unwound yet */
	EXCEPTION_RECORD *rec, *old_rec;
	CONTEXT *old_ctx;
	void *object, *passing;         /* object of the exception that wants out of the block */
};

#ifdef _WIN64
#define THISCALL __cdecl
#define NPARAMS 4
#define IMAGE_OF(r) ((char *)(r)->ExceptionInformation[3])
#else
#define THISCALL __thiscall             /* members: `this` in ecx */
#define NPARAMS 3
#define IMAGE_OF(r) ((char *)0)
#endif

BOOL is_cxx(const EXCEPTION_RECORD *);
void *object_of(const EXCEPTION_RECORD *);
void enter(struct active *, EXCEPTION_RECORD *, CONTEXT *);
void leave(struct active *, BOOL thrown);
BOOL takes(char *base, const struct catcher *, const EXCEPTION_RECORD *, const struct catchable **with);
void build(char *base, void *to, BOOL reference, void *object, const struct catchable *);
EXPORT DECLSPEC_NORETURN void __cdecl terminate(void);

#endif
