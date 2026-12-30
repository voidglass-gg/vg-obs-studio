#define ONEVPL_EXPERIMENTAL
#include <vpl/mfxstructures.h>
#include <vpl/mfxadapter.h>
#include <vpl/mfxvideo++.h>
#include "../vpl-session.hpp"

#include <util/windows/ComPtr.hpp>

#include <dxgi.h>

#include <algorithm>
#include <charconv>
#include <memory>
#include <vector>

#ifdef _MSC_VER
extern "C" __declspec(dllexport) DWORD NvOptimusEnablement = 1;
extern "C" __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
#endif

struct adapter_caps {
	bool is_intel = false;
	bool is_dgpu = false;
	bool supports_av1 = false;
	bool supports_hevc = false;
};

static bool has_encoder(mfxSession session, mfxU32 codec_id)
{
	mfxVideoParam video_param{};
	video_param.mfx.CodecId = codec_id;
	video_param.mfx.FrameInfo.FourCC = MFX_FOURCC_NV12;
	video_param.mfx.FrameInfo.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
	video_param.mfx.FrameInfo.Width = MSDK_ALIGN16(1280);
	video_param.mfx.FrameInfo.Height = MSDK_ALIGN16(720);
	const auto status = MFXVideoENCODE_Query(session, &video_param, &video_param);
	if (status != MFX_ERR_NONE && status != MFX_ERR_UNSUPPORTED) {
		throw "QSV capability unknown";
	}
	return status == MFX_ERR_NONE;
}

// A discrete GPU preference may change DXGI order in this process. Require
// the same set of adapters. Never substitute an ordinal for an unknown LUID.
static size_t find_intel_adapter(std::vector<uint64_t> &order)
{
	ComPtr<IDXGIFactory1> factory;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
		throw "CreateDXGIFactory1 failed";
	}

	const bool standalone = order.empty();
	size_t intel = MAX_ADAPTERS;
	std::vector<uint64_t> seen;
	for (UINT i = 0;; ++i) {
		ComPtr<IDXGIAdapter1> adapter;
		const auto hr = factory->EnumAdapters1(i, &adapter);
		if (hr == DXGI_ERROR_NOT_FOUND) {
			break;
		}
		DXGI_ADAPTER_DESC1 desc{};
		if (i >= MAX_ADAPTERS || FAILED(hr) || !adapter || FAILED(adapter->GetDesc1(&desc))) {
			throw "Incomplete DXGI inventory";
		}
		uint64_t luid;
		memcpy(&luid, &desc.AdapterLuid, sizeof(luid));
		if (!luid || std::find(seen.begin(), seen.end(), luid) != seen.end()) {
			throw "Invalid DXGI LUID";
		}
		seen.push_back(luid);
		if (standalone) {
			order.push_back(luid);
		}
		const auto index = std::find(order.begin(), order.end(), luid);
		if (index == order.end()) {
			throw "DXGI inventory changed";
		}
		if (desc.VendorId == INTEL_VENDOR_ID) {
			if (intel != MAX_ADAPTERS || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
				throw "Ambiguous Intel adapter";
			}
			intel = size_t(index - order.begin());
		}
	}
	if (seen.size() != order.size() || intel == MAX_ADAPTERS) {
		throw "No unique Intel adapter in matching DXGI inventory";
	}
	return intel;
}

static void get_adapter_caps(mfxLoader loader, mfxSession m_session, adapter_caps &caps)
{
	mfxHDL raw = nullptr;
	const auto status = MFXEnumImplementations(loader, 0, MFX_IMPLCAPS_IMPLDESCSTRUCTURE, &raw);
	auto release = [loader](mfxImplDescription *p) {
		MFXDispReleaseImplDescription(loader, p);
	};
	std::unique_ptr<mfxImplDescription, decltype(release)> idesc(static_cast<mfxImplDescription *>(raw), release);
	if (status != MFX_ERR_NONE || !idesc || idesc->VendorID != INTEL_VENDOR_ID ||
	    idesc->Impl != MFX_IMPL_TYPE_HARDWARE || (idesc->Enc.NumCodecs && !idesc->Enc.Codecs)) {
		throw "QSV implementation unavailable";
	}

	caps.is_intel = true;
	caps.is_dgpu = idesc->Dev.MediaAdapterType == MFX_MEDIA_DISCRETE;
	mfxEncoderDescription *enc = &idesc->Enc;
	if (enc->NumCodecs != 0) {
		for (int codec = 0; codec < enc->NumCodecs; codec++) {
			if (enc->Codecs[codec].CodecID == MFX_CODEC_AV1) {
				caps.supports_av1 = true;
			}
#if ENABLE_HEVC
			if (enc->Codecs[codec].CodecID == MFX_CODEC_HEVC) {
				caps.supports_hevc = true;
			}
#endif
		}
	} else {
		// Encoder information is not available before TGL for VPL, so the MSDK legacy approach is taken
		caps.supports_av1 = has_encoder(m_session, MFX_CODEC_AV1);
#if ENABLE_HEVC
		caps.supports_hevc = has_encoder(m_session, MFX_CODEC_HEVC);
#endif
	}
	if (MFXDispReleaseImplDescription(loader, idesc.release()) != MFX_ERR_NONE) {
		throw "QSV descriptor release failed";
	}
}

#define CHECK_TIMEOUT_MS 10000

DWORD WINAPI TimeoutThread(LPVOID param)
{
	HANDLE hMainThread = (HANDLE)param;

	DWORD ret = WaitForSingleObject(hMainThread, CHECK_TIMEOUT_MS);
	if (ret == WAIT_TIMEOUT) {
		TerminateProcess(GetCurrentProcess(), STATUS_TIMEOUT);
	}

	CloseHandle(hMainThread);

	return 0;
}

int main(int argc, char *argv[])
try {
	HANDLE hMainThread;
	if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &hMainThread, 0, FALSE,
			     DUPLICATE_SAME_ACCESS)) {
		throw "Cannot monitor QSV probe";
	}
	HANDLE hThread = CreateThread(NULL, 0, TimeoutThread, hMainThread, 0, nullptr);
	if (!hThread) {
		CloseHandle(hMainThread);
		throw "Cannot start QSV probe watchdog";
	}
	CloseHandle(hThread);

	if (argc > MAX_ADAPTERS + 1) {
		throw "Too many DXGI adapters";
	}
	std::vector<uint64_t> order;
	for (int i = 1; i < argc; ++i) {
		uint64_t luid{};
		const char *end = argv[i] + strlen(argv[i]);
		const auto result = std::from_chars(argv[i], end, luid, 16);
		if (result.ec != std::errc{} || result.ptr != end || !luid) {
			throw "Invalid DXGI LUID argument";
		}
		order.push_back(luid);
	}

	const size_t intel = find_intel_adapter(order);
	adapter_caps results[MAX_ADAPTERS]{};
	VplSession session;
	if (session.open() != MFX_ERR_NONE) {
		throw "QSV session unavailable";
	}
	auto m_session = session.get();
	get_adapter_caps(session.loader(), m_session, results[intel]);
	if (session.close() != MFX_ERR_NONE) {
		throw "QSV session close failed";
	}

	for (unsigned idx = 0; idx < order.size(); ++idx) {
		const auto &caps = results[idx];
		printf("[%u]\n", idx);
		printf("is_intel=%s\n", caps.is_intel ? "true" : "false");
		printf("is_dgpu=%s\n", caps.is_dgpu ? "true" : "false");
		printf("supports_av1=%s\n", caps.supports_av1 ? "true" : "false");
		printf("supports_hevc=%s\n", caps.supports_hevc ? "true" : "false");
	}

	return 0;
} catch (const char *text) {
	printf("[error]\nstring=%s\n", text);
	return 1;
}
