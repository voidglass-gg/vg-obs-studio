#include "common_directx11.h"

#include <obs.h>
#include <obs-encoder.h>
#include <map>

// The plugin serializes open/encode/close under g_QsvLock. The last encoder
// releases this pair after its oneVPL session has closed.
static CComPtr<ID3D11Device> g_pD3D11Device;
static CComPtr<ID3D11DeviceContext> g_pD3D11Ctx;

std::map<mfxMemId *, mfxHDL> allocResponses;
std::map<mfxHDL, mfxFrameAllocResponse> allocDecodeResponses;
std::map<mfxHDL, int> allocDecodeRefCount;

typedef struct {
	mfxMemId memId;
	mfxMemId memIdStage;
	mfxU16 rw;
} CustomMemId;

static CComPtr<IDXGIAdapter1> find_intel_adapter(uint64_t expected_luid)
{
	CComPtr<IDXGIFactory1> factory;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
		return nullptr;
	}

	CComPtr<IDXGIAdapter1> result;
	for (UINT i = 0;; ++i) {
		CComPtr<IDXGIAdapter1> adapter;
		const auto hr = factory->EnumAdapters1(i, &adapter);
		if (hr == DXGI_ERROR_NOT_FOUND) {
			return result;
		}
		DXGI_ADAPTER_DESC1 desc{};
		if (i >= MAX_ADAPTERS || FAILED(hr) || !adapter || FAILED(adapter->GetDesc1(&desc))) {
			return nullptr;
		}
		if (desc.VendorId != INTEL_VENDOR_ID) {
			continue;
		}
		if (result || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
		    memcmp(&desc.AdapterLuid, &expected_luid, sizeof(expected_luid))) {
			return nullptr;
		}
		result = adapter;
	}
}

mfxStatus CreateHWDevice(uint64_t expected_luid, mfxHDL *deviceHandle)
{
	const auto adapter = find_intel_adapter(expected_luid);
	if (!adapter) {
		return MFX_ERR_DEVICE_FAILED;
	}

	static constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
						       D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
	CComPtr<ID3D11Device> device;
	CComPtr<ID3D11DeviceContext> context;
	if (FAILED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, _countof(levels),
				     D3D11_SDK_VERSION, &device, nullptr, &context))) {
		return MFX_ERR_DEVICE_FAILED;
	}

	CComQIPtr<ID3D10Multithread> multithread(context);
	if (!multithread) {
		return MFX_ERR_DEVICE_FAILED;
	}
	multithread->SetMultithreadProtected(true);
	g_pD3D11Device.Attach(device.Detach());
	g_pD3D11Ctx.Attach(context.Detach());
	*deviceHandle = g_pD3D11Device.p;
	return MFX_ERR_NONE;
}

bool MatchesIntelDevice(mfxSession session, mfxHDL handle, uint64_t expected_luid)
{
	mfxIMPL impl{};
	if (MFXQueryIMPL(session, &impl) != MFX_ERR_NONE || (impl & 0x0f00) != MFX_IMPL_VIA_D3D11) {
		return false;
	}
	switch (MFX_IMPL_BASETYPE(impl)) {
	case MFX_IMPL_HARDWARE:
	case MFX_IMPL_HARDWARE2:
	case MFX_IMPL_HARDWARE3:
	case MFX_IMPL_HARDWARE4:
		break;
	default:
		return false;
	}

	// Use the device accepted by SetHandle. The tested Intel 2.15 runtime
	// returns that same pointer without an extra reference from GetHandle.
	mfxPlatform platform{};
	if (!handle || MFXVideoCORE_QueryPlatform(session, &platform) != MFX_ERR_NONE || !platform.DeviceId) {
		return false;
	}
	CComQIPtr<IDXGIDevice> dxgi(static_cast<ID3D11Device *>(handle));
	CComPtr<IDXGIAdapter> adapter;
	DXGI_ADAPTER_DESC desc{};
	return dxgi && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc)) &&
	       desc.VendorId == INTEL_VENDOR_ID && desc.DeviceId == platform.DeviceId &&
	       !memcmp(&desc.AdapterLuid, &expected_luid, sizeof(expected_luid));
}

void CleanupHWDevice()
{
	g_pD3D11Ctx.Release();
	g_pD3D11Device.Release();
}

//
// Intel Media SDK memory allocator entrypoints....
//
static void free_surfaces(mfxFrameAllocResponse *response);

static mfxStatus allocate_surfaces(mfxFrameAllocRequest *request, mfxFrameAllocResponse *response)
{
	HRESULT hRes;

	// Determine surface format
	DXGI_FORMAT format;
	if (MFX_FOURCC_NV12 == request->Info.FourCC) {
		format = DXGI_FORMAT_NV12;
	} else if (MFX_FOURCC_RGB4 == request->Info.FourCC) {
		format = DXGI_FORMAT_B8G8R8A8_UNORM;
	} else if (MFX_FOURCC_YUY2 == request->Info.FourCC) {
		format = DXGI_FORMAT_YUY2;
	} else if (MFX_FOURCC_P8 == request->Info.FourCC) { //|| MFX_FOURCC_P8_TEXTURE == request->Info.FourCC
		format = DXGI_FORMAT_P8;
	} else if (MFX_FOURCC_P010 == request->Info.FourCC) {
		format = DXGI_FORMAT_P010;
	} else {
		format = DXGI_FORMAT_UNKNOWN;
	}

	if (DXGI_FORMAT_UNKNOWN == format) {
		return MFX_ERR_UNSUPPORTED;
	}
	if (!request->NumFrameSuggested) {
		return MFX_ERR_MEMORY_ALLOC;
	}

	// Allocate custom container to keep texture and stage buffers for each surface
	// Container also stores the intended read and/or write operation.
	CustomMemId **mids = (CustomMemId **)calloc(request->NumFrameSuggested, sizeof(CustomMemId *));
	if (!mids) {
		return MFX_ERR_MEMORY_ALLOC;
	}
	// calloc leaves every not-yet-built slot null. The caller owns even a
	// partially allocated batch and can release it on any failed D3D call.
	response->mids = (mfxMemId *)mids;
	response->NumFrameActual = request->NumFrameSuggested;

	for (int i = 0; i < request->NumFrameSuggested; i++) {
		mids[i] = (CustomMemId *)calloc(1, sizeof(CustomMemId));
		if (!mids[i]) {
			return MFX_ERR_MEMORY_ALLOC;
		}
		mids[i]->rw = request->Type & 0xF000; // Set intended read/write operation
	}

	request->Type = request->Type & 0x0FFF;

	// because P8 data (bitstream) for h264 encoder should be allocated by CreateBuffer()
	// but P8 data (MBData) for MPEG2 encoder should be allocated by CreateTexture2D()
	if (request->Info.FourCC == MFX_FOURCC_P8) {
		D3D11_BUFFER_DESC desc = {0};

		desc.ByteWidth = request->Info.Width * request->Info.Height;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		desc.MiscFlags = 0;
		desc.StructureByteStride = 0;

		ID3D11Buffer *buffer = 0;
		hRes = g_pD3D11Device->CreateBuffer(&desc, 0, &buffer);
		if (FAILED(hRes)) {
			return MFX_ERR_MEMORY_ALLOC;
		}

		mids[0]->memId = reinterpret_cast<ID3D11Texture2D *>(buffer);
	} else {
		D3D11_TEXTURE2D_DESC desc = {0};

		desc.Width = request->Info.Width;
		desc.Height = request->Info.Height;
		desc.MipLevels = 1;
		desc.ArraySize = 1; // number of subresources is 1 in this case
		desc.Format = format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_DECODER;
		desc.MiscFlags = 0;
		//desc.MiscFlags            = D3D11_RESOURCE_MISC_SHARED;

		if ((MFX_MEMTYPE_FROM_VPPIN & request->Type) && (DXGI_FORMAT_B8G8R8A8_UNORM == desc.Format)) {
			desc.BindFlags = D3D11_BIND_RENDER_TARGET;
			if (desc.ArraySize > 2) {
				return MFX_ERR_MEMORY_ALLOC;
			}
		}

		if ((MFX_MEMTYPE_FROM_VPPOUT & request->Type) ||
		    (MFX_MEMTYPE_VIDEO_MEMORY_PROCESSOR_TARGET & request->Type)) {
			desc.BindFlags = D3D11_BIND_RENDER_TARGET;
			if (desc.ArraySize > 2) {
				return MFX_ERR_MEMORY_ALLOC;
			}
		}

		if (DXGI_FORMAT_P8 == desc.Format) {
			desc.BindFlags = 0;
		}

		ID3D11Texture2D *pTexture2D;

		// Create surface textures
		for (size_t i = 0; i < request->NumFrameSuggested / desc.ArraySize; i++) {
			hRes = g_pD3D11Device->CreateTexture2D(&desc, NULL, &pTexture2D);

			if (FAILED(hRes)) {
				return MFX_ERR_MEMORY_ALLOC;
			}

			mids[i]->memId = pTexture2D;
		}

		desc.ArraySize = 1;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (mids[0]->rw & WILL_WRITE) {
			desc.CPUAccessFlags |= D3D11_CPU_ACCESS_WRITE;
		}
		desc.BindFlags = 0;
		desc.MiscFlags = 0;
		//desc.MiscFlags        = D3D11_RESOURCE_MISC_SHARED;

		// Create surface staging textures
		for (size_t i = 0; i < request->NumFrameSuggested; i++) {
			hRes = g_pD3D11Device->CreateTexture2D(&desc, NULL, &pTexture2D);

			if (FAILED(hRes)) {
				return MFX_ERR_MEMORY_ALLOC;
			}

			mids[i]->memIdStage = pTexture2D;
		}
	}

	return MFX_ERR_NONE;
}

mfxStatus simple_alloc(mfxHDL pthis, mfxFrameAllocRequest *request, mfxFrameAllocResponse *response)
{
	mfxStatus sts = MFX_ERR_NONE;

	if (request->Type & MFX_MEMTYPE_SYSTEM_MEMORY) {
		return MFX_ERR_UNSUPPORTED;
	}

	if (allocDecodeResponses.find(pthis) != allocDecodeResponses.end() &&
	    MFX_MEMTYPE_EXTERNAL_FRAME & request->Type && MFX_MEMTYPE_FROM_DECODE & request->Type) {
		// Memory for this request was already allocated during manual allocation stage. Return saved response
		//   When decode acceleration device (DXVA) is created it requires a list of d3d surfaces to be passed.
		//   Therefore Media SDK will ask for the surface info/mids again at Init() stage, thus requiring us to return the saved response
		//   (No such restriction applies to Encode or VPP)
		*response = allocDecodeResponses[pthis];
		allocDecodeRefCount[pthis]++;
	} else {
		mfxFrameAllocResponse batch{};
		sts = allocate_surfaces(request, &batch);
		if (sts != MFX_ERR_NONE) {
			free_surfaces(&batch);
			return sts;
		}
		try {
			if (MFX_MEMTYPE_EXTERNAL_FRAME & request->Type && MFX_MEMTYPE_FROM_DECODE & request->Type) {
				// Decode alloc response handling
				allocDecodeResponses[pthis] = batch;
				allocDecodeRefCount[pthis]++;
			} else {
				// Encode and VPP alloc response handling
				allocResponses[batch.mids] = pthis;
			}
		} catch (const std::bad_alloc &) {
			if (MFX_MEMTYPE_EXTERNAL_FRAME & request->Type && MFX_MEMTYPE_FROM_DECODE & request->Type) {
				allocDecodeResponses.erase(pthis);
			}
			free_surfaces(&batch);
			return MFX_ERR_MEMORY_ALLOC;
		}
		response->mids = batch.mids;
		response->NumFrameActual = batch.NumFrameActual;
	}

	return sts;
}

mfxStatus simple_lock(mfxHDL pthis, mfxMemId mid, mfxFrameData *ptr)
{
	pthis; // To suppress warning for this unused parameter

	HRESULT hRes = S_OK;

	D3D11_TEXTURE2D_DESC desc = {0};
	D3D11_MAPPED_SUBRESOURCE lockedRect = {0};

	CustomMemId *memId = (CustomMemId *)mid;
	ID3D11Texture2D *pSurface = (ID3D11Texture2D *)memId->memId;
	ID3D11Texture2D *pStage = (ID3D11Texture2D *)memId->memIdStage;

	D3D11_MAP mapType = D3D11_MAP_READ;
	UINT mapFlags = D3D11_MAP_FLAG_DO_NOT_WAIT;

	if (NULL == pStage) {
		hRes = g_pD3D11Ctx->Map(pSurface, 0, mapType, mapFlags, &lockedRect);
		desc.Format = DXGI_FORMAT_P8;
	} else {
		pSurface->GetDesc(&desc);
		if (memId->rw & WILL_WRITE) {
			mapType = (memId->rw & WILL_READ) ? D3D11_MAP_READ_WRITE : D3D11_MAP_WRITE;
		}

		// copy data only in case of user wants to read from stored surface
		if (memId->rw & WILL_READ) {
			g_pD3D11Ctx->CopySubresourceRegion(pStage, 0, 0, 0, 0, pSurface, 0, NULL);
		}

		do {
			hRes = g_pD3D11Ctx->Map(pStage, 0, mapType, mapFlags, &lockedRect);
			if (S_OK != hRes && DXGI_ERROR_WAS_STILL_DRAWING != hRes) {
				return MFX_ERR_LOCK_MEMORY;
			}
		} while (DXGI_ERROR_WAS_STILL_DRAWING == hRes);
	}

	if (FAILED(hRes)) {
		return MFX_ERR_LOCK_MEMORY;
	}

	switch (desc.Format) {
	case DXGI_FORMAT_NV12:
		ptr->Pitch = (mfxU16)lockedRect.RowPitch;
		ptr->Y = (mfxU8 *)lockedRect.pData;
		ptr->U = (mfxU8 *)lockedRect.pData + desc.Height * lockedRect.RowPitch;
		ptr->V = ptr->U + 1;
		break;
	case DXGI_FORMAT_B8G8R8A8_UNORM:
		ptr->Pitch = (mfxU16)lockedRect.RowPitch;
		ptr->B = (mfxU8 *)lockedRect.pData;
		ptr->G = ptr->B + 1;
		ptr->R = ptr->B + 2;
		ptr->A = ptr->B + 3;
		break;
	case DXGI_FORMAT_YUY2:
		ptr->Pitch = (mfxU16)lockedRect.RowPitch;
		ptr->Y = (mfxU8 *)lockedRect.pData;
		ptr->U = ptr->Y + 1;
		ptr->V = ptr->Y + 3;
		break;
	case DXGI_FORMAT_P8:
		ptr->Pitch = (mfxU16)lockedRect.RowPitch;
		ptr->Y = (mfxU8 *)lockedRect.pData;
		ptr->U = 0;
		ptr->V = 0;
		break;
	case DXGI_FORMAT_P010:
		ptr->Pitch = (mfxU16)lockedRect.RowPitch;
		ptr->PitchHigh = 0;
		ptr->Y = (mfxU8 *)lockedRect.pData;
		ptr->U = (mfxU8 *)lockedRect.pData + desc.Height * lockedRect.RowPitch;
		ptr->V = ptr->U + 2;
		break;
	default:
		g_pD3D11Ctx->Unmap(pStage ? pStage : pSurface, 0);
		return MFX_ERR_LOCK_MEMORY;
	}

	return MFX_ERR_NONE;
}

mfxStatus simple_unlock(mfxHDL pthis, mfxMemId mid, mfxFrameData *ptr)
{
	pthis; // To suppress warning for this unused parameter

	CustomMemId *memId = (CustomMemId *)mid;
	ID3D11Texture2D *pSurface = (ID3D11Texture2D *)memId->memId;
	ID3D11Texture2D *pStage = (ID3D11Texture2D *)memId->memIdStage;

	if (NULL == pStage) {
		g_pD3D11Ctx->Unmap(pSurface, 0);
	} else {
		g_pD3D11Ctx->Unmap(pStage, 0);
		// copy data only in case of user wants to write to stored surface
		if (memId->rw & WILL_WRITE) {
			g_pD3D11Ctx->CopySubresourceRegion(pSurface, 0, 0, 0, 0, pStage, 0, NULL);
		}
	}

	if (ptr) {
		ptr->Pitch = 0;
		ptr->U = ptr->V = ptr->Y = 0;
		ptr->A = ptr->R = ptr->G = ptr->B = 0;
	}

	return MFX_ERR_NONE;
}

mfxStatus simple_copytex(mfxHDL pthis, mfxMemId mid, void *tex, mfxU64 lock_key, mfxU64 *next_key)
{
	pthis; // To suppress warning for this unused parameter
	struct encoder_texture *ptex = (struct encoder_texture *)tex;

	CustomMemId *memId = (CustomMemId *)mid;
	ID3D11Texture2D *pSurface = (ID3D11Texture2D *)memId->memId;

	IDXGIKeyedMutex *km;
	ID3D11Texture2D *input_tex;
	HRESULT hr;

	hr = g_pD3D11Device->OpenSharedResource((HANDLE)(uintptr_t)ptex->handle, IID_ID3D11Texture2D,
						(void **)&input_tex);
	if (FAILED(hr)) {
		return MFX_ERR_INVALID_HANDLE;
	}

	hr = input_tex->QueryInterface(IID_IDXGIKeyedMutex, (void **)&km);
	if (FAILED(hr)) {
		input_tex->Release();
		return MFX_ERR_INVALID_HANDLE;
	}

	input_tex->SetEvictionPriority(DXGI_RESOURCE_PRIORITY_MAXIMUM);

	km->AcquireSync(lock_key, INFINITE);

	D3D11_TEXTURE2D_DESC desc = {0};
	input_tex->GetDesc(&desc);
	D3D11_BOX SrcBox = {0, 0, 0, desc.Width, desc.Height, 1};
	g_pD3D11Ctx->CopySubresourceRegion(pSurface, 0, 0, 0, 0, input_tex, 0, &SrcBox);

	km->ReleaseSync(*next_key);

	km->Release();
	input_tex->Release();

	return MFX_ERR_NONE;
}

mfxStatus simple_gethdl(mfxHDL pthis, mfxMemId mid, mfxHDL *handle)
{
	pthis; // To suppress warning for this unused parameter

	if (NULL == handle) {
		return MFX_ERR_INVALID_HANDLE;
	}

	mfxHDLPair *pPair = (mfxHDLPair *)handle;
	CustomMemId *memId = (CustomMemId *)mid;

	pPair->first = memId->memId; // surface texture
	pPair->second = 0;

	return MFX_ERR_NONE;
}

static void free_surfaces(mfxFrameAllocResponse *response)
{
	if (response->mids) {
		for (mfxU32 i = 0; i < response->NumFrameActual; i++) {
			if (response->mids[i]) {
				CustomMemId *mid = (CustomMemId *)response->mids[i];
				ID3D11Texture2D *pSurface = (ID3D11Texture2D *)mid->memId;
				ID3D11Texture2D *pStage = (ID3D11Texture2D *)mid->memIdStage;

				if (pSurface) {
					pSurface->Release();
				}
				if (pStage) {
					pStage->Release();
				}

				free(mid);
			}
		}
		free(response->mids);
		response->mids = NULL;
		response->NumFrameActual = 0;
	}
}

mfxStatus simple_free(mfxHDL pthis, mfxFrameAllocResponse *response)
{
	if (NULL == response) {
		return MFX_ERR_NULL_PTR;
	}
	if (!response->mids) {
		return MFX_ERR_NONE;
	}

	const auto owner = allocResponses.find(response->mids);
	if (owner == allocResponses.end()) {
		// Decode free response handling
		const auto decode = allocDecodeResponses.find(pthis);
		if (decode == allocDecodeResponses.end() || decode->second.mids != response->mids) {
			return MFX_ERR_INVALID_HANDLE;
		}
		if (--allocDecodeRefCount[pthis] == 0) {
			free_surfaces(response);
			allocDecodeResponses.erase(pthis);
			allocDecodeRefCount.erase(pthis);
		}
	} else {
		// Encode and VPP free response handling
		if (owner->second != pthis) {
			return MFX_ERR_INVALID_HANDLE;
		}
		allocResponses.erase(owner);
		free_surfaces(response);
	}

	return MFX_ERR_NONE;
}
