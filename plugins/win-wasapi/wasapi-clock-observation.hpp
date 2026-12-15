#pragma once

#include <cstdint>

// Qualification only. Three views of the same delivered packets. No audio,
// timestamps, delay or device options are changed by the measurement.
struct WasapiClockObservation {
	struct Spans {
		uint64_t end = 0, gaps = 0, overlaps = 0, max_gap = 0, max_overlap = 0;
		bool seen = false;

		void Observe(uint64_t begin, uint32_t count)
		{
			if (seen && begin > end) {
				const uint64_t gap = begin - end;
				gaps += gap;
				if (gap > max_gap)
					max_gap = gap;
			} else if (seen) {
				const uint64_t overlap = end - begin;
				overlaps += overlap;
				if (overlap > max_overlap)
					max_overlap = overlap;
			}
			end = begin + count;
			seen = true;
		}
	};

	Spans position, device, supplied;
	uint64_t packets = 0, usable_pairs = 0, late_breaks = 0;
	uint32_t first_flags = 0, rate = 0;
	bool changed_format = false;

	static uint64_t FrameAt(uint64_t ticks, uint32_t hz, uint32_t sample_rate)
	{
		return (ticks / hz) * sample_rate + ((ticks % hz) * sample_rate + hz / 2) / hz;
	}

	void Observe(uint64_t pos, uint64_t qpc100ns, uint64_t submitted_ns, uint32_t frames, uint32_t sample_rate,
		     uint32_t flags, bool timestamp_error, bool discontinuity)
	{
		if (!packets) {
			first_flags = flags;
			rate = sample_rate;
		} else if (discontinuity) {
			++late_breaks;
		}
		++packets;
		if (rate != sample_rate || !sample_rate || !frames) {
			changed_format = true;
			return;
		}
		supplied.Observe(FrameAt(submitted_ns, 1000000000, rate), frames);
		// Invalidate both sides of an untrustworthy hardware timestamp.
		if (!qpc100ns || timestamp_error) {
			device.seen = position.seen = false;
			return;
		}
		if (device.seen)
			++usable_pairs;
		position.Observe(pos, frames);
		device.Observe(FrameAt(qpc100ns, 10000000, rate), frames);
	}
};
