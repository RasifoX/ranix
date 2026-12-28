/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * com.h: what all our COM objects share. Every method has the Windows calling
 * convention, so programs call straight into this module.
 */
#ifndef RANIX_WIN_D3D_COM_H
#define RANIX_WIN_D3D_COM_H

#include "wincompat.h"

#include <mutex>
#include <vector>

#define METHOD STDMETHODCALLTYPE

namespace rxd3d {

// data that programs hang on objects: bytes, or an interface that lives as long as the object
class PrivateData {
public:
	~PrivateData() { Clear(); }
	HRESULT Get(REFGUID guid, UINT *size, void *data);
	HRESULT Set(REFGUID guid, UINT size, const void *data);
	HRESULT SetInterface(REFGUID guid, const IUnknown *);
	void Clear();

private:
	struct Item { GUID guid; std::vector<uint8_t> bytes; IUnknown *object; };
	void Remove(REFGUID guid);
	std::mutex lock;
	std::vector<Item> items;
};

// *out = p, seen as interface I, with a reference of its own
template<class I> inline HRESULT Give(I *p, void **out)
{
	p->AddRef();
	*out = p;
	return S_OK;
}

}

#endif
