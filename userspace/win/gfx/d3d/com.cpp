/* SPDX-License-Identifier: EUPL-1.2 */
/* com.cpp: private data of objects, see com.h */
#include "com.h"

#include <dxgi1_6.h>

namespace rxd3d {

HRESULT PrivateData::Get(REFGUID guid, UINT *size, void *data)
{
	if (!size)
		return E_INVALIDARG;
	std::lock_guard<std::mutex> hold(lock);
	for (Item &i : items) {
		if (i.guid != guid)
			continue;
		const UINT need = i.object ? (UINT)sizeof i.object : (UINT)i.bytes.size(), room = *size;
		*size = need;
		if (!data)
			return S_OK;
		if (room < need)
			return DXGI_ERROR_MORE_DATA;
		if (i.object) {
			i.object->AddRef();
			memcpy(data, &i.object, sizeof i.object);
		} else {
			memcpy(data, i.bytes.data(), need);
		}
		return S_OK;
	}
	*size = 0;
	return DXGI_ERROR_NOT_FOUND;
}

void PrivateData::Remove(REFGUID guid)
{
	IUnknown *old = nullptr;
	{
		std::lock_guard<std::mutex> hold(lock);
		for (size_t i = 0; i < items.size(); i++)
			if (items[i].guid == guid) {
				old = items[i].object;
				items.erase(items.begin() + (ptrdiff_t)i);
				break;
			}
	}
	if (old)	// may call back
		old->Release();
}

HRESULT PrivateData::Set(REFGUID guid, UINT size, const void *data)
{
	Remove(guid);
	if (!data)
		return S_OK;
	std::lock_guard<std::mutex> hold(lock);
	items.push_back({ guid, std::vector<uint8_t>((const uint8_t *)data, (const uint8_t *)data + size), nullptr });
	return S_OK;
}

HRESULT PrivateData::SetInterface(REFGUID guid, const IUnknown *object)
{
	IUnknown *p = const_cast<IUnknown *>(object);
	if (p)
		p->AddRef();
	Remove(guid);
	if (!p)
		return S_OK;
	std::lock_guard<std::mutex> hold(lock);
	items.push_back({ guid, {}, p });
	return S_OK;
}

void PrivateData::Clear()
{
	std::vector<Item> old;
	{
		std::lock_guard<std::mutex> hold(lock);
		old.swap(items);
	}
	for (Item &i : old)
		if (i.object)
			i.object->Release();
}

}
