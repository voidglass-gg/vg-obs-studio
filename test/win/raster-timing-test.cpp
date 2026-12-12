#include <obs.h>
#include <obs-audio-sample-clock.h>
#include <media-io/video-frame.h>
#include <util/platform.h>
#include <util/util_uint64.h>
#include <windows.h>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>

// Only initialize the libobs core (the raw video worker uses its profiler).
// No graphics device, capture module, source or encoder is opened.
struct Samples {
	std::mutex mutex;
	std::condition_variable ready;
	std::array<uint64_t, 4> pts{}, raster{};
	size_t count = 0;
};

static void receive(void *data, video_data *frame)
{
	auto &s = *static_cast<Samples *>(data);
	std::lock_guard<std::mutex> guard(s.mutex);
	if (s.count < s.pts.size()) {
		s.pts[s.count] = frame->timestamp;
		s.raster[s.count++] = frame->raster_timestamp;
	}
	s.ready.notify_one();
}

int main()
{
	obs_pcm_clock pcm{};
	obs_pcm_observe(&pcm, 0, 1024, 12000000000ULL);
	obs_pcm_observe(&pcm, 1024, 1024, 17000000000ULL);
	if (obs_pcm_lookup(&pcm, -1024, 48000) || obs_pcm_lookup(&pcm, 2048, 48000) ||
	    obs_pcm_lookup(&pcm, 48, 48000) != 12001000000ULL || obs_pcm_lookup(&pcm, 1072, 48000) != 17001000000ULL)
		return 1;
	LARGE_INTEGER freq, before, after;
	if (!QueryPerformanceFrequency(&freq) || !QueryPerformanceCounter(&before))
		return 1;
	const uint64_t obs_ns = os_gettime_ns();
	if (!QueryPerformanceCounter(&after) || obs_ns < util_mul_div64(before.QuadPart, 1000000000, freq.QuadPart) ||
	    obs_ns > util_mul_div64(after.QuadPart, 1000000000, freq.QuadPart))
		return 1;
	if (!obs_startup("en-US", nullptr, nullptr))
		return 1;
	video_output_info info{};
	info.name = "raw raster unit";
	info.format = VIDEO_FORMAT_BGRA;
	info.fps_num = 100;
	info.fps_den = 1;
	info.width = info.height = 8;
	info.cache_size = 3;
	video_t *output = nullptr;
	if (video_output_open(&output, &info) != VIDEO_OUTPUT_SUCCESS)
		return 1;
	Samples s;
	bool ok = video_output_connect(output, nullptr, receive, &s);
	video_frame frame{};
	constexpr uint64_t first = 8000000000ULL, step = 10000000ULL;
	constexpr uint64_t original = first - step;
	if (ok && video_output_lock_frame_with_raster(output, &frame, 3, first, original))
		video_output_unlock_frame(output);
	if (ok && video_output_lock_frame(output, &frame, 1, first + 3 * step))
		video_output_unlock_frame(output);
	{
		std::unique_lock<std::mutex> lock(s.mutex);
		ok = ok && s.ready.wait_for(lock, std::chrono::seconds(3), [&] { return s.count == 4; });
		for (size_t i = 0; ok && i < 4; ++i)
			ok = s.pts[i] == first + step * i && s.raster[i] == (i < 3 ? original : 0);
	}
	video_output_disconnect(output, receive, &s);
	video_output_close(output);
	obs_shutdown();
	return ok ? 0 : 2;
}
