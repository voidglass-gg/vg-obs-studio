#pragma once

#include <cinttypes>

// Qualification-only counters. Timestamps refer to the submitted stream,
// position and qpc100ns to the first sample in the last WASAPI packet.
struct WasapiObservation {
	uint64_t packets = 0, frames = 0, silent = 0, discontinuities = 0, errors = 0;
	uint64_t position = 0, qpc = 0, timestamp = 0, last = 0, nonzero = 0, nonzero_ns = 0;
	uint32_t flags = 0, count = 0;

	void Observe(const obs_source_audio &data, uint64_t pos, uint64_t ts, uint32_t f)
	{
		++packets;
		position = pos;
		qpc = ts;
		flags = f;
		count = data.frames;
		timestamp = data.timestamp;
		discontinuities += (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
		errors += (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) != 0;
		const auto at = [&](uint32_t i) {
			return timestamp + util_mul_div64(i, UINT64_C(1000000000), data.samples_per_sec);
		};
		if (count)
			last = at(count - 1);
		if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
			++silent;
		} else if (data.data[0] && data.format == AUDIO_FORMAT_FLOAT) {
			const auto pcm = reinterpret_cast<const float *>(data.data[0]);
			const auto channels = get_audio_channels(data.speakers);
			for (size_t i = size_t(count) * channels; i; --i) {
				if (pcm[i - 1] != 0.0f) {
					const auto offset = uint32_t((i - 1) / channels);
					nonzero = frames + offset + 1;
					nonzero_ns = at(offset);
					break;
				}
			}
		}
		frames += count;
	}

	void Report(const char *source, uint64_t generation, DWORD pid, uint64_t creation, uint32_t rate) const
	{
		blog(LOG_INFO,
		     "[VGWASAPI.end] source=\"%s\" generation=%" PRIu64 " pid=%lu creation=%" PRIu64
		     " packets=%" PRIu64 " frames=%" PRIu64 " rate=%u position=%" PRIu64 " qpc100ns=%" PRIu64
		     " flags=%u lastPacketFrames=%u timestampNs=%" PRIu64 " lastFrameNs=%" PRIu64
		     " nonzeroFrame=%" PRIu64 " nonzeroNs=%" PRIu64 " discontinuities=%" PRIu64
		     " silentPackets=%" PRIu64 " timestampErrors=%" PRIu64,
		     source, generation, pid, creation, packets, frames, rate, position, qpc, flags, count, timestamp,
		     last, nonzero, nonzero_ns, discontinuities, silent, errors);
	}
};
