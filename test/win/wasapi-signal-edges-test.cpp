#include "../../plugins/win-wasapi/wasapi-signal-edges.hpp"
#include <cstdio>

int main()
{
	// Golden values from independent packed little-endian stereo floats
	// (i + 1/2, -i - 1/4). End is exclusive. Exercise every packet split.
	float pcm[1500][2]{};
	for (int i = 0; i < 1457; ++i) {
		pcm[i][0] = float(i) + 0.5f;
		pcm[i][1] = -float(i) - 0.25f;
	}
	const auto at = [&](uint32_t i) { return reinterpret_cast<const uint8_t *>(pcm[i]); };
	for (uint32_t split = 1; split < 480; ++split) {
		WasapiSignalEdges s;
		s.Observe(at(0), split, 0, split, 10);
		if (!s.active || s.count != 1 || s.edges[0].fingerprint_frames)
			return 1;
		s.Observe(at(split), 480 - split, split, 480, 20);
		if (s.edges[0].hash != 3132947474u || s.edges[0].fingerprint_frames != 480)
			return 2;
		s.Observe(at(480), 1, 480, 481, 30);
		if (s.edges[0].hash != 1692263301u)
			return 3;
		s.Observe(at(481), 479, 481, 960, 40);
		if (s.edges[0].hash != 2658351557u || s.edges[0].offset != 478)
			return 4;
		s.Observe(at(960), 540, 960, 1457, 50);
		if (s.count != 1 || s.invalid || !s.active || s.edges[0].hash != 3387057837u ||
		    s.edges[0].packet_frames != 540 || s.edges[0].offset != 496)
			return 5;
		s.Observe(at(1457), 43, 1500, 1457, 50);
		s.Observe(at(1457), 43, 1543, 1457, 50);
		if (s.active || s.count != 1 || s.edges[0].frame != 1457 || s.edges[0].ns != 50)
			return 6;
		// A terminal active packet remains visible and must not overwrite
		// an earlier edge, even if the bounded witness fills up.
		for (uint32_t i = 0; i < s.capacity; ++i) {
			const uint64_t before = 1586 + i * 481;
			s.Observe(at(1457), 1, before, 1457, 50);
			s.Observe(at(0), 480, before + 1, before + 481, 60);
		}
		if (!s.active || s.count != s.capacity + 1 || s.edges[0].hash != 3387057837u ||
		    s.edges[s.capacity - 1].hash != 3132947474u || s.invalid)
			return 7;
	}
	WasapiSignalEdges s;
	s.Observe(at(0), 480, 0, 480, 10);
	s.Observe(at(480), 480, 480, 960, 20);
	if (s.edges[0].previous_frames != 480 || s.edges[0].previous_hash != 3132947474u ||
	    s.edges[0].hash != 2658351557u)
		return 9;
	s.Observe(at(960), 540, 960, 1457, 30);
	if (s.edges[0].previous_frames != 0)
		return 10;
	s.Observe(nullptr, 480, 0, 0, 0);
	if (!s.invalid || s.count != 1)
		return 8;
	std::puts("PASS 479 stereo splits, short history, partial end, silence, restart, terminal and overflow");
	return 0;
}
