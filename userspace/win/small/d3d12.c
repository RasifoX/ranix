/* SPDX-License-Identifier: EUPL-1.2 */
/* d3d12.dll: no card has a driver for it here. Programs ask and take Direct3D 11. */
#include "small.h"
#define UNSUPPORTED ((HRESULT)0x887a0004)
EXPORT HRESULT WINAPI D3D12CreateDevice(void *card, int level, REFIID iid, void **out) { (void)card; (void)level; (void)iid; if (out) *out = NULL; return UNSUPPORTED; }
EXPORT HRESULT WINAPI D3D12GetDebugInterface(REFIID iid, void **out) { (void)iid; if (out) *out = NULL; return UNSUPPORTED; }
EXPORT HRESULT WINAPI D3D12EnableExperimentalFeatures(UINT n, const IID *iids, void *c, UINT *s) { (void)n; (void)iids; (void)c; (void)s; return UNSUPPORTED; }
EXPORT HRESULT WINAPI D3D12SerializeRootSignature(const void *d, int v, void **blob, void **err) { (void)d; (void)v; if (blob) *blob = NULL; if (err) *err = NULL; return UNSUPPORTED; }
EXPORT HRESULT WINAPI D3D12SerializeVersionedRootSignature(const void *d, void **blob, void **err) { return D3D12SerializeRootSignature(d, 0, blob, err); }
EXPORT HRESULT WINAPI D3D12CreateRootSignatureDeserializer(LPCVOID p, SIZE_T n, REFIID iid, void **out) { (void)p; (void)n; (void)iid; if (out) *out = NULL; return UNSUPPORTED; }
DLL_MAIN
