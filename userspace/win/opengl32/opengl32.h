/* SPDX-License-Identifier: EUPL-1.2 */
/* opengl32.h: between opengl32.c, font.c and the generated thunks */
#ifndef RANIX_WIN_OPENGL32_H
#define RANIX_WIN_OPENGL32_H

#define EXPORT __declspec(dllexport)
#define RX_SYSV __attribute__((sysv_abi))

/* what a slot holds until OpenGL is there: without a current context every function does nothing */
RX_SYSV unsigned long long gl_nothing(void);

struct gl_entry {
	const char *name, *providers;
	void *thunk;
	unsigned slot;                  /* the exported functions come first */
};
extern const struct gl_entry gl_entries[];      /* sorted by name */
extern const unsigned gl_nentries, gl_nexported;
extern void *gl_slot[];

#endif
