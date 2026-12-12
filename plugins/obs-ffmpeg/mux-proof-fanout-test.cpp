// Exercise one live AAC encoder across overlapping physical files without a device.
#include <obs.h>
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
static const char session[] = "ef67d19d-432a-46a9-90f2-a57f9bdc5810";
static const char epoch[] = "3253fae5-e507-4ecb-a00f-00989303598f";

static void check(bool valid, const char *why)
{
	if (!valid)
		throw std::runtime_error(why);
}

struct Row {
	const char *stage;
	uint64_t ordinal, origin, observed;
	int64_t sample, pts, dts;
	std::vector<uint8_t> payload;
};

struct Route {
	const char *name;
	int output_id, generation;
	obs_output_t *output = nullptr;
	std::vector<Row> rows;
	std::atomic<int> stop{999};
};

static bool silence(void *param, uint64_t start, uint64_t, uint64_t *timestamp, uint32_t, audio_output_data *)
{
	static_cast<std::vector<uint64_t> *>(param)->push_back(start);
	*timestamp = start;
	return true;
}

static void record(void *param, const encoder_packet &p, bool accepted)
{
	auto &route = *static_cast<Route *>(param);
	route.rows.push_back({accepted ? "sent" : "offered", p.proof_ordinal, p.audio_input_origin_ns, p.audio_sample_timestamp,
			      p.audio_encoder_pts, p.pts, p.dts});
	if (accepted)
		route.rows.back().payload.assign(p.data, p.data + p.size);
}

static void offer(obs_output_t *, encoder_packet *p, encoder_packet_time *, void *param)
{
	record(param, *p, false);
}

static void sent(void *param, const encoder_packet *p)
{
	record(param, *p, true);
}

static void stopped(void *param, calldata_t *event)
{
	static_cast<Route *>(param)->stop.store(static_cast<int>(calldata_int(event, "code")));
}

static void create(Route &r, const fs::path &directory, audio_t *audio, obs_encoder_t *encoder, const char *clock,
		   bool association, long long frequency, bool optional = false)
{
	auto *settings = obs_data_create();
	const auto path = directory / (std::string(r.name) + ".mka");
	check(!fs::exists(path), "fixture file already exists");
	obs_data_set_string(settings, "path", path.u8string().c_str());
	obs_data_set_string(settings, "muxer_settings", "avoid_negative_ts=disabled");
	obs_data_set_string(settings, "voidglass_proof_session", session);
	obs_data_set_string(settings, "voidglass_proof_epoch", clock);
	obs_data_set_int(settings, "voidglass_proof_output", r.output_id);
	obs_data_set_int(settings, "voidglass_proof_generation", r.generation);
	obs_data_set_bool(settings, "voidglass_mux_association", association);
	if (frequency > 0) {
		obs_data_set_bool(settings, "voidglass_temporal_index", true);
		obs_data_set_int(settings, "voidglass_temporal_frequency", frequency);
		obs_data_set_bool(settings, "voidglass_temporal_only", optional);
	}
	r.output = obs_output_create("voidglass_mka_muxer", r.name, settings, nullptr);
	obs_data_release(settings);
	check(r.output != nullptr, "create MKA output");
	obs_output_set_media(r.output, nullptr, audio);
	obs_output_set_audio_encoder(r.output, encoder, 0);
	obs_output_add_packet_callback(r.output, offer, &r);
	calldata_t cd;
	calldata_init(&cd);
	calldata_set_ptr(&cd, "callback", reinterpret_cast<void *>(sent));
	calldata_set_ptr(&cd, "param", &r);
	bool observer = proc_handler_call(obs_output_get_proc_handler(r.output), "voidglass_set_packet_observer", &cd);
	calldata_free(&cd);
	check(observer, "set output observer");
	signal_handler_connect(obs_output_get_signal_handler(r.output), "stop", stopped, &r);
}

static void stop(Route &r)
{
	obs_output_stop(r.output);
	for (int i = 0; r.stop == 999 && i < 500; ++i)
		std::this_thread::sleep_for(10ms);
	check(r.stop == 0, "output did not successfully finalize");
}

int main(int argc, char **argv)
{
	try {
		const bool fallback = argc == 3 && std::string(argv[2]) == "temporal-fallback";
		const bool temporal = fallback || (argc == 3 && std::string(argv[2]) == "temporal");
		const bool association = temporal || (argc == 3 && std::string(argv[2]) == "association");
		check(argc == 2 || association, "usage: voidglass-mux-proof-fanout NEW-EVIDENCE-DIRECTORY [association|temporal|temporal-fallback]");
		LARGE_INTEGER frequency{};
		if (temporal)
			check(QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0, "QPC frequency unavailable");
		const auto directory = fs::absolute(fs::u8path(argv[1]));
		fs::create_directories(directory);
		wchar_t exe[32768];
		check(GetModuleFileNameW(nullptr, exe, 32768) > 0, "executable path");
		const auto runtime = fs::path(exe).parent_path().parent_path().parent_path();
		check(obs_startup("en-US", nullptr, nullptr), "start core");
		obs_audio_info ai{48000, SPEAKERS_STEREO};
		check(obs_reset_audio(&ai), "global audio");
		obs_module_t *module = nullptr;
		const auto dll = (runtime / "obs-plugins/64bit/obs-ffmpeg.dll").u8string();
		const auto data = (runtime / "data/obs-plugins/obs-ffmpeg").u8string();
		check(obs_open_module(&module, dll.c_str(), data.c_str()) == MODULE_SUCCESS && obs_init_module(module),
		      "load obs-ffmpeg");
		obs_post_load_modules();
		std::vector<uint64_t> raw;
		audio_t *audio = nullptr;
		audio_output_info info{"fanout silence", 48000, AUDIO_FORMAT_FLOAT_PLANAR, SPEAKERS_STEREO, silence, &raw};
		check(audio_output_open(&audio, &info) == AUDIO_OUTPUT_SUCCESS, "software PCM mixer");
		auto *config = obs_data_create();
		obs_data_set_int(config, "bitrate", 128);
		auto *aac = obs_audio_encoder_create("ffmpeg_aac", "one shared AAC", config, 0, nullptr);
		obs_data_release(config);
		check(aac != nullptr, "shared AAC encoder");
		obs_encoder_set_audio(aac, audio);
		Route first{"main-g1", 71, 1}, mirror{"mirror-g1", 72, 1}, next{"main-g2", 71, 2}, wrong{"wrong", 73, 1};
		for (Route *r : {&first, &mirror, &next})
			create(*r, directory, audio, aac, epoch, association, frequency.QuadPart);
		create(wrong, directory, audio, aac, "998d524b-6975-4db4-b6bc-4e8dafc498e7", association, frequency.QuadPart);
		check(obs_output_start(first.output), "start first generation");
		check(obs_output_start(mirror.output), "start duplicated output");
		const auto priming = obs_encoder_get_priming_samples(aac);
		check(!obs_output_start(wrong.output), "incorrect epoch was accepted");
		const std::string rejected = obs_output_get_last_error(wrong.output);
		check(rejected.find("session or clock epoch") != std::string::npos, "wrong error for epoch");
		Route optional{"optional-scope", 74, 1};
		if (fallback) {
			create(optional, directory, audio, aac, "998d524b-6975-4db4-b6bc-4e8dafc498e7", true,
			       frequency.QuadPart, true);
			check(obs_output_start(optional.output), "optional observation blocked an ordinary shared-encoder output");
		}
		std::this_thread::sleep_for(1000ms);
		if (fallback) {
			stop(optional);
			obs_output_release(optional.output);
			check(!optional.rows.empty() && fs::file_size(directory / "optional-scope.mka") &&
			      !fs::exists(directory / "optional-scope.mka.vgp") && !fs::exists(directory / "optional-scope.mka.vgassoc"),
			      "missing ordinary media or foreign clock identity indexed");
		}
		stop(first);
		check(obs_output_start(next.output), "start second generation");
		std::this_thread::sleep_for(1000ms);
		stop(next);
		stop(mirror);
		for (Route *r : {&first, &mirror, &next, &wrong})
			obs_output_release(r->output);
		obs_encoder_release(aac);
		audio_output_close(audio);
		obs_shutdown();

		std::ofstream input(directory / "raw.csv");
		input << "block,start_ns\n";
		for (size_t i = 0; i < raw.size(); ++i)
			input << i << ',' << raw[i] << '\n';
		std::ofstream packets(directory / "routes.csv");
		packets << "file,output,generation,stage,ordinal,sample_zero,observed,sample,pts,dts,payload_offset,payload_size\n";
		for (const Route *r : {&first, &mirror, &next}) {
			std::ofstream bytes(directory / (std::string(r->name) + ".post-pipe.bin"), std::ios::binary);
			for (const auto &row : r->rows) {
				packets << r->name << ',' << r->output_id << ',' << r->generation << ',' << row.stage << ','
					<< row.ordinal << ',' << row.origin << ',' << row.observed << ',' << row.sample << ','
					<< row.pts << ',' << row.dts << ',' << bytes.tellp() << ',' << row.payload.size() << '\n';
				if (!row.payload.empty())
					bytes.write(reinterpret_cast<const char *>(row.payload.data()), row.payload.size());
			}
			bytes.close();
			check(bytes.good(), "write accepted AAC payload");
		}
		std::ofstream terminal(directory / "terminal.txt");
		if (temporal)
			terminal << "frequency_hz=" << frequency.QuadPart << '\n';
		terminal << "session=" << session << "\nepoch=" << epoch << "\npriming=" << priming
			 << "\nmain-g1=" << first.stop << "\nmirror-g1=" << mirror.stop << "\nmain-g2=" << next.stop
			 << "\nwrong_epoch=" << rejected << '\n';
		check(input.good() && packets.good() && terminal.good(), "write witnesses");
		return 0;
	} catch (const std::exception &error) {
		std::fprintf(stderr, "%s\n", error.what());
		return 1;
	}
}
