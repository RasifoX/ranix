/* SPDX-License-Identifier: EUPL-1.2 */
/* guids.cpp: the ids of all interfaces, defined once for the whole module */
#define INITGUID
#include "wincompat.h"

#include <d3d10.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <dxgidebug.h>

const GUID IID_IUnknown = { 0, 0, 0, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 } };
