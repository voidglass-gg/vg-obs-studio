// Standalone Windows integration test. Requires the matching helper next to
// this executable and a single physical Intel GPU. No Recorder or capture.
#include "../QSV_Encoder.h"
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <vector>

using Encoder = std::unique_ptr<qsv_t, decltype(&qsv_encoder_close)>;

static Encoder open_avc()
{
	qsv_param_t params{};
	params.nTargetUsage = MFX_TARGETUSAGE_BALANCED;
	params.nWidth = 1280;
	params.nHeight = 720;
	params.nFpsNum = 30;
	params.nFpsDen = 1;
	params.nAsyncDepth = 4;
	params.nTargetBitRate = 6000;
	params.nCodecProfile = MFX_PROFILE_AVC_HIGH;
	params.nRateControl = MFX_RATECONTROL_CBR;
	params.nKeyIntSec = 2;
	params.nbFrames = 2;
	params.VideoFormat = 5;
	params.ColourPrimaries = params.TransferCharacteristics = params.MatrixCoefficients = 1;
	return Encoder(qsv_encoder_open(&params, QSV_CODEC_AVC, false), qsv_encoder_close);
}

static void reject_other_luid()
{
	auto &luid = adapters[adapter_index].luid;
	const auto original = luid;
	luid ^= 0x100000000ULL;
	const auto other = open_avc();
	luid = original;
	if (other)
		throw std::runtime_error("unexpected substitute on wrong LUID");
}

static void check_allocator()
{
	mfxFrameAllocRequest request{};
	request.Type = MFX_MEMTYPE_EXTERNAL_FRAME | MFX_MEMTYPE_FROM_ENCODE | WILL_WRITE;
	request.Info.FourCC = MFX_FOURCC_NV12;
	request.Info.Height = 720;
	request.NumFrameSuggested = 2;
	mfxFrameAllocResponse batch{};
	// Invalid width, after allocation of the per-surface slots.
	if (simple_alloc(&request, &request, &batch) != MFX_ERR_MEMORY_ALLOC || batch.mids || batch.NumFrameActual)
		throw std::runtime_error("partial allocation escaped");
	request.Info.Width = 1280;
	request.Type |= WILL_WRITE;
	if (simple_alloc(&request, &request, &batch) != MFX_ERR_NONE || !batch.mids || batch.NumFrameActual != 2)
		throw std::runtime_error("surface allocation failed");
	if (simple_free(&batch, &batch) != MFX_ERR_INVALID_HANDLE || !batch.mids)
		throw std::runtime_error("other owner freed surfaces");
	mfxFrameData data{};
	if (simple_lock(&request, batch.mids[0], &data) != MFX_ERR_NONE || !data.Y || !data.U)
		throw std::runtime_error("write mapping failed");
	data.Y[0] = 16;
	if (simple_unlock(&request, batch.mids[0], &data) != MFX_ERR_NONE || data.Y ||
	    simple_free(&request, &batch) != MFX_ERR_NONE || batch.mids || batch.NumFrameActual ||
	    simple_free(&request, &batch) != MFX_ERR_NONE)
		throw std::runtime_error("surface cleanup failed");
	puts("PASS partial allocation, wrong owner, map/unmap and repeated release");
}

static void encode(const Encoder &encoder)
{
	if (!encoder)
		throw std::runtime_error("open failed");
	uint8_t *sps = nullptr, *pps = nullptr;
	uint16_t sps_size = 0, pps_size = 0;
	qsv_encoder_headers(encoder.get(), &sps, &pps, &sps_size, &pps_size);
	if (!sps || !pps || !sps_size || !pps_size)
		throw std::runtime_error("no AVC headers");

	std::vector<uint8_t> y(1280 * 720, 16);
	std::vector<uint8_t> uv(1280 * 360, 128);
	for (uint64_t frame = 0; frame < 32; ++frame) {
		mfxBitstream *bs = nullptr;
		if (qsv_encoder_encode(encoder.get(), frame * 3000, y.data(), uv.data(), 1280, 1280, &bs) < 0)
			throw std::runtime_error("encode failed");
		if (bs && bs->Data && bs->DataLength > 0) {
			printf("PASS AVC packet (%u bytes)\n", unsigned(bs->DataLength));
			return;
		}
	}
	throw std::runtime_error("no AVC packet");
}

int main()
try {
	adapter_count = MAX_ADAPTERS;
	check_adapters(adapters, &adapter_count);
	size_t matches = 0;
	for (size_t i = 0; i < adapter_count; ++i) {
		if (adapters[i].is_intel) {
			++matches;
			adapter_index = i;
		}
	}
	if (matches != 1 || !adapters[adapter_index].luid)
		throw std::runtime_error("expected a single physical Intel adapter");

	auto first = open_avc();
	if (!first)
		throw std::runtime_error("initial open failed");
	check_allocator();
	reject_other_luid();
	auto second = open_avc();
	if (!second)
		throw std::runtime_error("second open failed");
	encode(first);
	first.reset();
	encode(second);
	second.reset();
	reject_other_luid();
	encode(open_avc());
	puts("PASS refusal with and without live sibling, encode, close and reopen");
	return 0;
} catch (const std::exception &error) {
	fprintf(stderr, "FAIL %s\n", error.what());
	return 1;
}
