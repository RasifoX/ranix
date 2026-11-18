/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIB_IDLIST_H
#define KERNEL_LIB_IDLIST_H

/* Is "<prefix><value>" in a comma separated list (ranix.disk.rw)? "all" matches
 * anything. A GUID (gptdisk:, partuuid:) matches whatever the case of its hex
 * digits, as Linux's root=PARTUUID= does: sgdisk prints them in upper case, the
 * kernel reads them in lower. A drive serial is matched as written. */
int idlist_has(const char *list, const char *prefix, const char *value);

#endif
