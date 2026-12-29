/* SPDX-License-Identifier: EUPL-1.2 */
/* loader.h: between loader.c, image.c, tls.c and apiset.c */
#ifndef RANIX_WIN_LOADER_H
#define RANIX_WIN_LOADER_H

/* how to look for a DLL without a path: the flags of LoadLibraryEx, and the directory of the DLL that is being loaded */
struct search {
	ULONG flags;
	const WCHAR *loaddir;           /* ends with a backslash, or NULL */
};

const char *apiset_host(const WCHAR *);
BOOL apiset_is_core(const WCHAR *name);
BOOL dll_known(const WCHAR *);

/* image.c */
void *image_dir(void *base, int which, ULONG *size);
void *stub_missing(const char *dll, const char *name);
void *stub_trace(struct module *, const char *name, void *fn);

/* tls.c */
NTSTATUS tls_add(struct module *);
void tls_del(struct module *);

/* called with every module that has just been bound, and by the thread code */
void tls_callbacks(struct module *, ULONG reason, void *reserved);

#endif
