#pragma once

#include <cinttypes>
#include <memory>
#include "wasapi-clock-observation.hpp"
#include "wasapi-signal-edges.hpp"

// Qualification-only counters. Timestamps refer to the submitted stream,
// position and qpc100ns to the first sample in the last WASAPI packet.
struct WasapiObservation {
	WasapiClockObservation clock;
	std::unique_ptr<WasapiSignalEdges> edges;
	uint64_t packets = 0, frames = 0, silent = 0, discontinuities = 0, errors = 0;
	uint64_t position = 0, qpc = 0, timestamp = 0, last = 0, nonzero = 0, nonzero_ns = 0;
	uint32_t flags = 0, count = 0;

	void Observe(const obs_source_audio &data, uint64_t pos, uint64_t ts, uint32_t f)
	{
		clock.Observe(pos, ts, data.timestamp, data.frames, data.samples_per_sec, f,
			      (f & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) != 0,
			      (f & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0);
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
		if (edges) {
			if (data.format != AUDIO_FORMAT_FLOAT || data.speakers != SPEAKERS_STEREO ||
			    data.samples_per_sec != 48000 || (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR))
				edges->invalid = true;
			else
				edges->Observe(data.data[0], count, frames, nonzero, nonzero_ns, timestamp);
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
		if (edges && pid && creation) {
			const auto &s = *edges;
			blog(LOG_INFO,
			     "[VGWASAPI.edges] source=\"%s\" generation=%" PRIu64 " pid=%lu creation=%" PRIu64
			     " count=%" PRIu64 " capacity=%u overflow=%d invalid=%d",
			     source, generation, pid, creation, s.count, s.capacity, int(s.count > s.capacity),
			     int(s.invalid));
			for (uint32_t i = 0; i < s.count && i < s.capacity; ++i) {
				const auto &e = s.edges[i];
				blog(LOG_INFO,
				     "[VGWASAPI.edge] source=\"%s\" generation=%" PRIu64 " pid=%lu creation=%" PRIu64
				     " edge=%u nonzeroNs=%" PRIu64 " nonzeroFrame=%" PRIu64
				     " offset=%u packetFrames=%u fingerprintFrames=%u fnv1a32=%u"
				     " previousFrames=%u previousHash=%u terminal=%d",
				     source, generation, pid, creation, i, e.ns, e.frame, e.offset, e.packet_frames,
				     e.fingerprint_frames, e.hash, e.previous_frames, e.previous_hash,
				     int(s.active && i + 1 == s.count));
				const auto &anchors = s.anchors[i];
				for (uint32_t j = 0; j < anchors.size; ++j) {
					const auto &a = anchors.OldestFirst(j);
					blog(LOG_INFO,
					     "[VGWASAPI.anchor] source=\"%s\" generation=%" PRIu64 " pid=%lu creation=%" PRIu64
					     " edge=%u firstNs=%" PRIu64 " firstFrame=%" PRIu64 " frames=%u hash=%u",
					     source, generation, pid, creation, i, a.first_ns, a.first_frame, a.frames,
					     a.hash);
				}
			}
		}
		if (!pid && !creation && clock.packets) {
			blog(LOG_INFO,
			     "[VGWASAPI.clock] source=\"%s\" generation=%" PRIu64 " packets=%" PRIu64
			     " rate=%u firstFlags=%u lateDiscontinuities=%" PRIu64 " pairs=%" PRIu64
			     " changedFormat=%d positionGaps=%" PRIu64 " positionOverlaps=%" PRIu64
			     " deviceGaps=%" PRIu64 " deviceOverlaps=%" PRIu64 " suppliedGaps=%" PRIu64
			     " suppliedOverlaps=%" PRIu64 " maxDeviceGap=%" PRIu64 " maxDeviceOverlap=%" PRIu64,
			     source, generation, clock.packets, clock.rate, clock.first_flags, clock.late_breaks,
			     clock.usable_pairs, (int)clock.changed_format, clock.position.gaps, clock.position.overlaps,
			     clock.device.gaps, clock.device.overlaps, clock.supplied.gaps, clock.supplied.overlaps,
			     clock.device.max_gap, clock.device.max_overlap);
		}
	}
};
