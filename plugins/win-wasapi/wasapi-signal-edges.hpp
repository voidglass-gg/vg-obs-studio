#pragma once

#include <cstdint>
#include <cstring>

// Private fixture witness. Work on the exact bytes offered to OBS, never
// on a second capture. The temporary history is bounded to one 10 ms window.
struct WasapiSignalEdges {
	static constexpr uint32_t capacity = 64;
	static constexpr uint32_t retained = 32;
	static constexpr uint32_t window = 480;
	static constexpr uint32_t stride = 2 * sizeof(float);
	static_assert(stride == 8);

	struct Edge {
		uint64_t ns, frame;
		uint32_t offset, packet_frames, fingerprint_frames, hash;
		uint32_t previous_hash, previous_frames;
	};
	// Match packets that precede the reset in two independent clients.
	// Retain only timestamps, ranks, sizes and hashes, never packet bytes.
	struct Anchor {
		uint64_t first_ns, first_frame;
		uint32_t frames, hash;
	};
	struct Anchors {
		Anchor packets[retained]{};
		uint32_t size = 0, next = 0;

		void Push(Anchor packet)
		{
			packets[next] = packet;
			next = (next + 1) % retained;
			if (size < retained)
				++size;
		}

		const Anchor &OldestFirst(uint32_t i) const
		{
			return packets[(next + retained - size + i) % retained];
		}
	};
	Edge edges[capacity]{};
	Anchors anchors[capacity]{};
	uint64_t count = 0;
	bool active = false;
	bool invalid = false;

	// nonzero is one-based in this generation. A packet without a new
	// nonzero frame closes the previous edge, even if SILENT was not set.
	void Observe(const uint8_t *pcm, uint32_t n, uint64_t before, uint64_t nonzero, uint64_t ns, uint64_t first_ns)
	{
		// The capture client requests at most five seconds at 48 kHz.
		if (!pcm || !n || n > 5 * 48000 || (nonzero > before && nonzero - before > n)) {
			invalid = true;
			return;
		}
		if (nonzero > before) {
			if (!active)
				++count;
			active = true;
			if (count <= capacity) {
				const uint32_t end = uint32_t(nonzero - before);
				Edge &e = edges[count - 1];
				// Process clients can close a packet apart. Keep the
				// preceding complete window only if ranks are adjacent.
				const bool adjacent = e.fingerprint_frames == window && nonzero == e.frame + window;
				e = {ns, nonzero, end - 1, n, 0, 0, adjacent ? e.hash : 0, adjacent ? window : 0};
				const uint32_t prior = end < window ? window - end : 0;
				if (prior <= buffered) {
					const auto h = Update(2166136261u, history + (buffered - prior) * stride, prior);
					e.hash = Update(h, pcm + size_t(end - (window - prior)) * stride, window - prior);
					e.fingerprint_frames = window;
				}
				// A partial packet's zero suffix belongs to the packet
				// hash but is excluded from the terminal fingerprint.
				const auto hash = n == window && end == window ? e.hash : Update(2166136261u, pcm, n);
				anchors[count - 1].Push({first_ns, before, n, hash});
			}
		} else {
			active = false;
		}
		const uint32_t take = n < window ? n : window;
		const uint32_t keep = buffered < window - take ? buffered : window - take;
		if (keep)
			std::memmove(history, history + (buffered - keep) * stride, keep * stride);
		std::memcpy(history + keep * stride, pcm + size_t(n - take) * stride, take * stride);
		buffered = keep + take;
	}

private:
	uint8_t history[window * stride]{};
	uint32_t buffered = 0;

	static uint32_t Update(uint32_t hash, const uint8_t *pcm, uint32_t frames)
	{
		for (uint32_t i = 0; i < frames * stride; ++i)
			hash = (hash ^ pcm[i]) * 16777619u;
		return hash;
	}
};
