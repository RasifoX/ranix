/* SPDX-License-Identifier: EUPL-1.2 */
/* dx.h: what the Direct3D DLLs share. The work is done in win_d3d.so. */
#ifndef RANIX_WIN_DX_H
#define RANIX_WIN_DX_H

#define COBJMACROS
#include <windows.h>
#include "rxgfx.h"

#define EXPORT __declspec(dllexport)

/* the functions of win_d3d.so, loaded on the first call; NULL when the system cannot draw */
const RXG_D3D *dx(void);

#endif
