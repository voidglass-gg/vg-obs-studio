#include "../../plugins/win-wasapi/wasapi-clock-observation.hpp"
#include <cstdio>

int main()
{
	WasapiClockObservation c;
	// Device and packet positions progress by exactly 480 frames. The host
	// delivery oscillates by 1 ms around the expected packet time.
	for (uint64_t i = 0; i < 2048; ++i)
		c.Observe(i * 480, 9000000000000ULL + i * 100000, 900000000000000ULL + i * 10000000 + (i % 2) * 1000000,
			  480, 48000, i ? 0 : 1, false, !i);
	if (c.packets != 2048 || c.usable_pairs != 2047 || c.position.gaps || c.position.overlaps ||
	    c.device.gaps || c.device.overlaps || c.late_breaks || c.first_flags != 1 || c.changed_format ||
	    c.supplied.gaps != 1024 * 48 || c.supplied.overlaps != 1023 * 48 || c.supplied.max_gap != 48 ||
	    c.supplied.max_overlap != 48)
		return 1;
	WasapiClockObservation d;
	d.Observe(123, 10000000, 1000000000, 480, 48000, 0, false, false);
	d.Observe(604, 10100000, 1010000000, 480, 48000, 1, false, true);
	d.Observe(1082, 10210000, 1020000000, 480, 48000, 0, false, false);
	if (d.position.gaps != 1 || d.position.overlaps != 2 || d.device.gaps != 48 || d.device.overlaps ||
	    d.supplied.gaps || d.supplied.overlaps || d.late_breaks != 1 || d.usable_pairs != 2)
		return 2;
	d.Observe(0, 0, 1030000000, 480, 48000, 4, true, false);
	d.Observe(2042, 10410000, 1040000000, 480, 48000, 0, false, false);
	if (d.usable_pairs != 2 || d.position.gaps != 1 || d.device.gaps != 48 || d.supplied.gaps)
		return 3;
	d.Observe(2522, 10510000, 1050000000, 480, 44100, 0, false, false);
	if (!d.changed_format)
		return 4;
	std::puts("PASS device positions, clock, supplied timestamps, invalid pairs, discontinuities and format");
	return 0;
}
