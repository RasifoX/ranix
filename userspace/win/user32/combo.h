/* SPDX-License-Identifier: EUPL-1.2 */
/* combo.h: what a combo box, its list and its edit field say to each other */
#ifndef RANIX_WIN_COMBO_H
#define RANIX_WIN_COMBO_H
#define CB_LISTID 1000
#define CB_EDITID 1001
void combo_close(HWND combo, BOOL take, BOOL tell);             /* take: what is chosen in the list counts */
BOOL combo_edit_key(struct wnd *edit, UINT m, WPARAM key);      /* TRUE: the key was for the list */
BOOL combo_edit_wants(const struct wnd *edit, WPARAM key);      /* Enter and Escape while the list is out */
#endif
