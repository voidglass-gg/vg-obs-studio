/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/
#include "ffmpeg-mux/ffmpeg-mux.h"
#include "ffmpeg-mux/mux-pcm.h"
#include "ffmpeg-mux/mux-temporal-control.h"
#include "obs-ffmpeg-mux.h"
#include "obs-ffmpeg-formats.h"

#ifdef _WIN32
#include <windows.h>
#include "util/windows/win-version.h"
#include "../../libobs/util/vg-pipe-watch.h"
#endif

#include <libavformat/avformat.h>

#define VGDX_STREAM L"mux"
#define VGDX_CAPACITY 32768
#include "../../libobs/obs-vg-trace.h"

#define do_log(level, format, ...) \
	blog(level, "[ffmpeg muxer: '%s'] " format, obs_output_get_name(stream->output), ##__VA_ARGS__)

#define warn(format, ...) do_log(LOG_WARNING, format, ##__VA_ARGS__)
#define info(format, ...) do_log(LOG_INFO, format, ##__VA_ARGS__)

static const char *ffmpeg_mux_getname(void *type)
{
	UNUSED_PARAMETER(type);
	return obs_module_text("FFmpegMuxer");
}

#ifndef NEW_MPEGTS_OUTPUT
static const char *ffmpeg_mpegts_mux_getname(void *type)
{
	UNUSED_PARAMETER(type);
	return obs_module_text("FFmpegMpegtsMuxer");
}
#endif

static inline void replay_buffer_clear(struct ffmpeg_muxer *stream)
{
	while (stream->packets.size > 0) {
		struct encoder_packet pkt;
		deque_pop_front(&stream->packets, &pkt, sizeof(pkt));
		obs_encoder_packet_release(&pkt);
	}

	deque_free(&stream->packets);
	stream->cur_size = 0;
	stream->cur_time = 0;
	stream->max_size = 0;
	stream->max_time = 0;
	stream->save_ts = 0;
	stream->keyframes = 0;
}

#ifdef _WIN32
static void voidglass_log(struct ffmpeg_muxer *stream, const char *event, const char *message, int exit_code)
{
	struct dstr json = {0};
	dstr_printf(&json, "{%s}", stream->voidglass_log_context.array ? stream->voidglass_log_context.array : "");
	obs_data_t *fields = obs_data_create_from_json(json.array);
	dstr_free(&json);
	if (!fields)
		fields = obs_data_create();

	obs_data_set_string(fields, "event", event);
	if (message)
		obs_data_set_string(fields, "message", message);
	if (strcmp(event, "output.stderr") != 0 && strcmp(event, "output.stderr.drained") != 0) {
		char code[24];
		snprintf(code, sizeof(code), "%d", exit_code);
		obs_data_set_string(fields, "exitCode", code);
	}
	if (strcmp(event, "output.finalization.failed") == 0) {
		obs_data_set_string(fields, "phase", "finalization");
		obs_data_set_string(fields, "operation", "helper_close");
		obs_data_set_string(fields, "nativeCode", "-8");
	} else if (strcmp(event, "output.native.error") == 0) {
		obs_data_set_string(fields, "phase", "preparation");
		obs_data_set_string(fields, "operation", "helper_open");
		obs_data_set_string(fields, "nativeCode", "-8");
	}
	blog(LOG_INFO, "[VoidGlass-event] %s", obs_data_get_json(fields));
	obs_data_release(fields);
}

static void terminal_scope(const struct ffmpeg_muxer *stream, uint8_t scope[40])
{
	memcpy(scope, stream->proof_session, 16);
	memcpy(scope + 16, stream->proof_epoch, 16);
	vg_terminal_write(scope + 32, 4, stream->proof_output);
	vg_terminal_write(scope + 36, 4, stream->proof_generation);
}

static bool terminal_line(struct ffmpeg_muxer *stream, const char *line, bool complete)
{
	if (!stream->terminal_ack) return false;
	char fence[75];
	snprintf(fence, sizeof(fence), "VGCE1 %s", stream->file_opened_event_name);
	const size_t n = strlen(line), f = strlen(fence);
	/* A fence stuck to the data line means its mandatory LF was missing. */
	if (n >= f && !strcmp(line + n - f, fence)) {
		if (n != f || !complete || stream->terminal_fenced) stream->terminal_fault = true;
		stream->terminal_fenced = true;
		/* The helper can cancel the grant under this same mutex while the
		 * receipt is still in the pipe. A cancelled receipt stays invalid. */
		DWORD lock;
		do {
			lock = WaitForSingleObject(stream->terminal_commit, 100);
		} while (lock == WAIT_TIMEOUT && InterlockedCompareExchange(&stream->receipt_gate, 0, 0) != -1);
		const bool owned = lock == WAIT_OBJECT_0 || lock == WAIT_ABANDONED;
		struct vg_terminal t;
		uint8_t scope[40];
		terminal_scope(stream, scope);
		bool valid = lock == WAIT_OBJECT_0 && WaitForSingleObject(stream->terminal_ack, 0) == WAIT_TIMEOUT &&
			     !stream->terminal_fault && stream->terminal_seen &&
			     vg_terminal_decode(stream->terminal_text, &t) && !memcmp(t.scope, scope, 40);
		if (valid && t.media_state == VG_MEDIA_FINALIZED)
			valid = os_atomic_load_bool(&stream->terminal_for_stop) &&
				t.packets == stream->association_packets && dstr_is_empty(&stream->helper_error) &&
				WaitForSingleObject(stream->file_opened_event, 0) == WAIT_OBJECT_0;
		/* Once selected for termination, never grant a buffered receipt.
		 * Conversely, preserve the helper's byte guards through a live
		 * registry transaction, including its acknowledgement. */
		const bool granted = InterlockedCompareExchange(&stream->receipt_gate, 1, 0) == 0;
		valid = valid && granted;
		stream->terminal_media_ok = valid && t.media_state == VG_MEDIA_FINALIZED;
		if (stream->terminal_observer)
			stream->terminal_observer(stream->packet_observer_data, valid ? stream->terminal_text : NULL);
		SetEvent(stream->terminal_ack);
		if (granted) InterlockedExchange(&stream->receipt_gate, 0);
		if (owned) ReleaseMutex(stream->terminal_commit);
		return true;
	}
	if (!strncmp(line, "VGCT", 4)) {
		struct vg_terminal t;
		if (!complete || stream->terminal_seen || !vg_terminal_decode(line, &t))
			stream->terminal_fault = true;
		else
			memcpy(stream->terminal_text, line, VG_TERMINAL_TEXT + 1);
		stream->terminal_seen = true;
		return true;
	}
	return false;
}

static void voidglass_stderr_line(struct ffmpeg_muxer *stream, const char *line, bool complete)
{
	if (terminal_line(stream, line, complete)) return;
	static const char prefix[] = "voidglass mux error: ";
	if (strcmp(line, "exclusive file closed") == 0)
		stream->helper_closed_file = true;
	if (dstr_is_empty(&stream->helper_error) && strncmp(line, prefix, sizeof(prefix) - 1) == 0)
		dstr_copy(&stream->helper_error, line + sizeof(prefix) - 1);
	voidglass_log(stream, "output.stderr", line, 0);
}

static void *voidglass_drain_stderr(void *data)
{
	struct ffmpeg_muxer *stream = data;
	uint8_t buffer[1024];
	char line[2048];
	size_t size, used = 0;
	bool malformed = false;

	while ((size = os_process_pipe_read_err(stream->pipe, buffer, sizeof(buffer))) != 0) {
		for (size_t i = 0; i < size; i++) {
			if (buffer[i] == '\n') {
				if (used && line[used - 1] == '\r') --used;
				if (used) {
					line[used] = 0;
					voidglass_stderr_line(stream, line, !malformed);
				}
				used = 0;
				malformed = false;
			} else if (!buffer[i] || used == sizeof(line) - 1) {
				malformed = true;
			} else {
				line[used++] = (char)buffer[i];
			}
		}
	}
	if (used) {
		line[used] = 0;
		voidglass_stderr_line(stream, line, false);
	}
	/* No further receipt can be consumed once this sole reader exits. */
	if (stream->terminal_ack && !stream->terminal_fenced)
		SetEvent(stream->terminal_ack);
	voidglass_log(stream, "output.stderr.drained", NULL, 0);
	return NULL;
}

static int voidglass_finish_helper(struct ffmpeg_muxer *stream)
{
	if (!stream->pipe)
		return FFM_ERROR;

	/* Close stdin first so the helper can finish writing and close stderr. */
	VGDX("closeIn", stream->output, stream->audio_only, 0, 0, 0, 0, 0, 0, 0);
	const bool input_closed = os_process_pipe_close_input(stream->pipe);
	VGDX("stdinClosed", stream->output, input_closed, 0, 0, 0, 0, 0, 0, 0);
	if (stream->stderr_thread_started) {
		pthread_join(stream->stderr_thread, NULL);
		stream->stderr_thread_started = false;
	}
	int code = os_process_pipe_destroy(stream->pipe);
	VGDX("helperExit", stream->output, code, 0, 0, 0, 0, 0, 0, 0);
	stream->pipe = NULL;
	if (!input_closed && dstr_is_empty(&stream->helper_error))
		dstr_copy(&stream->helper_error, "could not close mux helper stdin");
	voidglass_log(stream, "output.helper.exit", NULL, code);
	return code;
}

static void voidglass_preflight_command(void *data, calldata_t *cd);

static void voidglass_file_opened_handle(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;
	HANDLE process = GetCurrentProcess(), handle = NULL;
	if (!DuplicateHandle(process, stream->file_opened_event, process, &handle, SYNCHRONIZE, FALSE, 0))
		handle = NULL;
	calldata_set_ptr(cd, "handle", handle);
}

static void voidglass_set_packet_observer(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;

	/* The callback is immutable while the interleaver can call it. */
	pthread_mutex_lock(&stream->observer_mutex);
	if (!stream->exclusive_started) {
		stream->packet_observer =
			(void (*)(void *, const struct encoder_packet *))calldata_ptr(cd, "callback");
		stream->packet_observer_data = calldata_ptr(cd, "param");
		stream->terminal_observer = (void (*)(void *, const char *))calldata_ptr(cd, "terminal");
	}
	pthread_mutex_unlock(&stream->observer_mutex);
}
#endif

static void ffmpeg_mux_destroy(void *data)
{
	struct ffmpeg_muxer *stream = data;

	replay_buffer_clear(stream);
	if (stream->mux_thread_joinable)
		pthread_join(stream->mux_thread, NULL);
	for (size_t i = 0; i < stream->mux_packets.num; i++)
		obs_encoder_packet_release(&stream->mux_packets.array[i]);
	da_free(stream->mux_packets);
	deque_free(&stream->packets);

#ifdef _WIN32
	for (size_t i = 0; i < 1 + MAX_AUDIO_MIXES; i++) {
		obs_encoder_t *encoder = stream->temporal_tracks[i].encoder;
		if (encoder) {
			obs_encoder_unsubscribe_temporal(encoder);
			obs_encoder_release(encoder);
		}
	}
	if (stream->file_opened_event) {
		if (stream->pipe)
			voidglass_finish_helper(stream);
		os_process_args_destroy(stream->prepared_args);
		if (stream->terminal_commit) CloseHandle(stream->terminal_commit);
		if (stream->terminal_ack) CloseHandle(stream->terminal_ack);
		CloseHandle(stream->file_opened_event);
		pthread_mutex_destroy(&stream->observer_mutex);
		bfree(stream->file_opened_event_name);
		dstr_free(&stream->voidglass_log_context);
		dstr_free(&stream->helper_error);
	}
#endif
	os_process_pipe_destroy(stream->pipe);
	dstr_free(&stream->path);
	dstr_free(&stream->printable_path);
	dstr_free(&stream->stream_key);
	dstr_free(&stream->muxer_settings);
	bfree(stream);
}

static void split_file_proc(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;

	calldata_set_bool(cd, "split_file_enabled", stream->split_file);
	if (!stream->split_file)
		return;

	os_atomic_set_bool(&stream->manual_split, true);
}

#ifdef _WIN32
static bool proof_uuid(const char *text, uint8_t bytes[16])
{
	if (strlen(text) != 36)
		return false;
	bool nonzero = false;
	size_t index = 0;
	for (size_t i = 0; i < 36; ++i) {
		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (text[i] != '-')
				return false;
			continue;
		}
		const char c = text[i];
		unsigned value;
		if (c >= '0' && c <= '9')
			value = c - '0';
		else if (c >= 'a' && c <= 'f')
			value = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			value = c - 'A' + 10;
		else
			return false;
		if ((index & 1) == 0)
			bytes[index / 2] = (uint8_t)(value << 4);
		else
			bytes[index / 2] |= (uint8_t)value;
		nonzero |= value != 0;
		++index;
	}
	return nonzero;
}
#endif

#ifdef _WIN32
static bool vg_file_profile(struct ffmpeg_muxer *stream, const char *path)
{
	const char *ext = strrchr(path, '.');
	if (!stream->file_opened_event || stream->audio_only || stream->split_file || !ext || astrcmpi(ext, ".mkv") ||
	    !obs_output_get_video_encoder(stream->output) || obs_output_get_video_encoder2(stream->output, 1))
		return false;
	bool audio = false;
	for (size_t i = 0; i < MAX_AUDIO_MIXES; ++i) {
		obs_encoder_t *enc = obs_output_get_audio_encoder(stream->output, i);
		if (!enc)
			continue;
		if (strcmp(obs_encoder_get_id(enc), "ffmpeg_aac") || obs_encoder_get_sample_rate(enc) != 48000 ||
		    obs_encoder_get_frame_size(enc) != 1024)
			return false;
		audio = true;
	}
	return audio;
}

/* Publish an immutable ns threshold via stopping, separate from the
 * graph-only PCM cut. A force request never turns into a clean EOF. */
static void vg_file_cut(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;
	int64_t cut = 0;
	if (stopping(stream) && stream->vg_file_cut_ns)
		cut = os_atomic_load_bool(&stream->vg_drain_aborted) ? -1 : (int64_t)stream->vg_file_cut_ns;
	calldata_set_int(cd, "cut", cut);
}
#endif

static void vg_bind_cut(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;
	stream->vg_pcm_cut_us = calldata_int(cd, "cut") / 1000;
	os_atomic_set_bool(&stream->vg_drain_aborted, false);
}

static bool vg_bounded_aac(const struct ffmpeg_muxer *stream, const struct encoder_packet *packet)
{
	if (packet->type == OBS_ENCODER_AUDIO && stream->vg_file_cut_ns && packet->audio_sample_timestamp)
		return packet->audio_sample_timestamp < stream->vg_file_cut_ns;
	/* System DTS includes priming. The graph already clipped the PCM
	 * before sending these units. Only video or the companion EOF may
	 * close this mux, including for a short final AAC frame. */
	return packet->type == OBS_ENCODER_AUDIO && stream->vg_pcm_cut_us &&
	       stream->vg_pcm_cut_us == stream->stop_ts;
}

static void vg_mka_eof(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;
	if (stream->audio_only && active(stream) && stopping(stream) &&
	    stream->stop_ts == calldata_int(cd, "cut") / 1000) {
		VGDX("mkaEof", stream->output, stream->stop_ts, 0, 0, 0, 0, 0, 0, 0);
		const bool failed = calldata_bool(cd, "failed") || os_atomic_load_bool(&stream->vg_drain_aborted);
		deactivate(stream, failed ? OBS_OUTPUT_ENCODE_ERROR : 0);
	}
}

static void *ffmpeg_mux_create(obs_data_t *settings, obs_output_t *output)
{
	struct ffmpeg_muxer *stream = bzalloc(sizeof(*stream));
	stream->output = output;
	stream->audio_only = !(obs_output_get_flags(output) & OBS_OUTPUT_VIDEO);

	if (obs_output_get_flags(output) & OBS_OUTPUT_SERVICE)
		stream->is_network = true;

#ifdef _WIN32
	if (obs_data_has_user_value(settings, "voidglass_proof_session")) {
		const bool only = obs_data_get_bool(settings, "voidglass_temporal_only") &&
				  obs_data_get_bool(settings, "voidglass_temporal_index") &&
				  !obs_data_get_bool(settings, "voidglass_proof_diagnostics");
		const long long id = obs_data_get_int(settings, "voidglass_proof_output");
		const long long gen = obs_data_get_int(settings, "voidglass_proof_generation");
		const char *session = obs_data_get_string(settings, "voidglass_proof_session");
		const char *epoch = obs_data_get_string(settings, "voidglass_proof_epoch");
		if (stream->is_network || (!stream->audio_only && !obs_data_get_bool(settings, "voidglass_exclusive")) ||
		    id <= 0 || id > UINT32_MAX || gen <= 0 || gen > UINT32_MAX ||
		    !proof_uuid(session, stream->proof_session) || !proof_uuid(epoch, stream->proof_epoch)) {
			if (only) {
				warn("native temporal index unavailable: no admitted mux scope");
				goto observation_configured;
			}
			obs_output_set_last_error(output, "mux identity requires local exclusive output, UUID session/epoch and positive 32-bit output/generation IDs");
			bfree(stream);
			return NULL;
		}
		stream->mux_identity_enabled = true;
		stream->association_receipt = obs_data_get_bool(settings, "voidglass_mux_association");
		long long frequency = obs_data_get_int(settings, "voidglass_temporal_frequency");
		if (stream->association_receipt && frequency > 0 && obs_data_get_bool(settings, "voidglass_temporal_index"))
			stream->temporal_frequency = (uint64_t)frequency;
		stream->temporal_only = only;
		if (only && !stream->temporal_frequency) {
			stream->mux_identity_enabled = stream->association_receipt = false;
			warn("native temporal index unavailable: no admitted QPC frequency");
		}
		char measure[2] = {0};
		stream->measure_temporal = stream->temporal_frequency &&
			GetEnvironmentVariableA("VOIDGLASS_TEMPORAL_MEASURE", measure, sizeof(measure)) == 1 && measure[0] == '1';
		stream->proof_diagnostics = !stream->association_receipt ||
					    obs_data_get_bool(settings, "voidglass_proof_diagnostics");
		stream->proof_output = (uint32_t)id;
		stream->proof_generation = (uint32_t)gen;
	}
observation_configured:;
#endif

	signal_handler_t *sh = obs_output_get_signal_handler(output);
	signal_handler_add(sh, "void file_changed(string next_file)");

	proc_handler_t *ph = obs_output_get_proc_handler(output);
	proc_handler_add(ph, "void split_file(out bool split_file_enabled)", split_file_proc, stream);

#ifdef _WIN32
	char lab[2];
	if (GetEnvironmentVariableA("VOIDGLASS_LAB_RESERVE", lab, sizeof lab) == 1 && lab[0] == '1') {
		proc_handler_add(ph, "void vg_lab_mux_cut(int cut)", vg_bind_cut, stream);
		if (stream->audio_only)
			proc_handler_add(ph, "void vg_lab_mka_eof(int cut, bool failed)", vg_mka_eof, stream);
	}
	if (!stream->is_network && (stream->audio_only || obs_data_get_bool(settings, "voidglass_exclusive"))) {
		char *name = os_generate_uuid();
		HANDLE event = CreateEventA(NULL, TRUE, FALSE, name);
		const DWORD event_error = GetLastError();
		if (!event || event_error == ERROR_ALREADY_EXISTS || pthread_mutex_init(&stream->observer_mutex, NULL) != 0) {
			if (event)
				CloseHandle(event);
			bfree(name);
			bfree(stream);
			return NULL;
		}

		stream->file_opened_event = event;
		if (!stream->audio_only)
			proc_handler_add(ph, "void vg_file_cut(out int cut)", vg_file_cut, stream);
		stream->file_opened_event_name = name;
		if (stream->temporal_frequency && obs_data_get_bool(settings, "voidglass_temporal_seal")) {
			char ack_name[75];
			snprintf(ack_name, sizeof(ack_name), "%s.vgct1", name);
			stream->terminal_ack = CreateEventA(NULL, TRUE, FALSE, ack_name);
			if (stream->terminal_ack && GetLastError() == ERROR_ALREADY_EXISTS) {
				CloseHandle(stream->terminal_ack);
				stream->terminal_ack = NULL;
			}
			if (stream->terminal_ack) {
				snprintf(ack_name, sizeof(ack_name), "%s.vgct1.commit", name);
				stream->terminal_commit = CreateMutexA(NULL, FALSE, ack_name);
				if (!stream->terminal_commit || GetLastError() == ERROR_ALREADY_EXISTS) {
					if (stream->terminal_commit) CloseHandle(stream->terminal_commit);
					stream->terminal_commit = NULL;
					CloseHandle(stream->terminal_ack);
					stream->terminal_ack = NULL;
				}
			}
		}
		dstr_copy(&stream->voidglass_log_context, obs_data_get_string(settings, "voidglass_log_context"));
		proc_handler_add(ph, "void voidglass_preflight_command(out bool fits, out int units)",
				 voidglass_preflight_command, stream);
		proc_handler_add(ph, "void voidglass_file_opened_handle(out ptr handle)", voidglass_file_opened_handle,
				 stream);
		proc_handler_add(ph, "void voidglass_set_packet_observer(ptr callback, ptr param)",
				 voidglass_set_packet_observer, stream);
	}
#else
	UNUSED_PARAMETER(settings);
#endif
	return stream;
}

#ifdef _WIN32
#define FFMPEG_MUX "obs-ffmpeg-mux.exe"
#else
#define FFMPEG_MUX "obs-ffmpeg-mux"
#endif

static inline bool capturing(struct ffmpeg_muxer *stream)
{
	return os_atomic_load_bool(&stream->capturing);
}

bool stopping(struct ffmpeg_muxer *stream)
{
	return os_atomic_load_bool(&stream->stopping);
}

bool active(struct ffmpeg_muxer *stream)
{
	return os_atomic_load_bool(&stream->active);
}

static void add_video_encoder_params(struct ffmpeg_muxer *stream, os_process_args_t *args, obs_encoder_t *vencoder)
{
	obs_data_t *settings = obs_encoder_get_settings(vencoder);
	int bitrate = (int)obs_data_get_int(settings, "bitrate");
	video_t *video = obs_encoder_video(vencoder);
	const struct video_output_info *info = video_output_get_info(video);

	int codec_tag = (int)obs_data_get_int(settings, "codec_type");
#if __BYTE_ORDER == __LITTLE_ENDIAN
	codec_tag = ((codec_tag >> 24) & 0x000000FF) | ((codec_tag << 8) & 0x00FF0000) |
		    ((codec_tag >> 8) & 0x0000FF00) | ((codec_tag << 24) & 0xFF000000);
#endif

	obs_data_release(settings);

	enum AVColorPrimaries pri = AVCOL_PRI_UNSPECIFIED;
	enum AVColorTransferCharacteristic trc = AVCOL_TRC_UNSPECIFIED;
	enum AVColorSpace spc = AVCOL_SPC_UNSPECIFIED;
	switch (info->colorspace) {
	case VIDEO_CS_601:
		pri = AVCOL_PRI_SMPTE170M;
		trc = AVCOL_TRC_SMPTE170M;
		spc = AVCOL_SPC_SMPTE170M;
		break;
	case VIDEO_CS_DEFAULT:
	case VIDEO_CS_709:
		pri = AVCOL_PRI_BT709;
		trc = AVCOL_TRC_BT709;
		spc = AVCOL_SPC_BT709;
		break;
	case VIDEO_CS_SRGB:
		pri = AVCOL_PRI_BT709;
		trc = AVCOL_TRC_IEC61966_2_1;
		spc = AVCOL_SPC_BT709;
		break;
	case VIDEO_CS_2100_PQ:
		pri = AVCOL_PRI_BT2020;
		trc = AVCOL_TRC_SMPTE2084;
		spc = AVCOL_SPC_BT2020_NCL;
		break;
	case VIDEO_CS_2100_HLG:
		pri = AVCOL_PRI_BT2020;
		trc = AVCOL_TRC_ARIB_STD_B67;
		spc = AVCOL_SPC_BT2020_NCL;
	}

	const enum AVColorRange range = (info->range == VIDEO_RANGE_FULL) ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
	const enum AVChromaLocation chroma_location =
		determine_chroma_location(obs_to_ffmpeg_video_format(info->format), spc);

	const int max_luminance = (trc == AVCOL_TRC_SMPTE2084) ? (int)obs_get_video_hdr_nominal_peak_level()
							       : ((trc == AVCOL_TRC_ARIB_STD_B67) ? 1000 : 0);

	os_process_args_add_arg(args, obs_encoder_get_codec(vencoder));
	os_process_args_add_argf(args, "%d", bitrate);
	os_process_args_add_argf(args, "%d", obs_output_get_width(stream->output));
	os_process_args_add_argf(args, "%d", obs_output_get_height(stream->output));
	os_process_args_add_argf(args, "%d", (int)pri);
	os_process_args_add_argf(args, "%d", (int)trc);
	os_process_args_add_argf(args, "%d", (int)spc);
	os_process_args_add_argf(args, "%d", (int)range);
	os_process_args_add_argf(args, "%d", (int)chroma_location);
	os_process_args_add_argf(args, "%d", max_luminance);
	os_process_args_add_argf(args, "%d", (int)info->fps_num);
	os_process_args_add_argf(args, "%d", (int)info->fps_den);
	os_process_args_add_argf(args, "%d", codec_tag);
}

static void add_audio_encoder_params(os_process_args_t *args, obs_encoder_t *aencoder, bool bounded_label)
{
	obs_data_t *settings = obs_encoder_get_settings(aencoder);
	int bitrate = (int)obs_data_get_int(settings, "bitrate");
	audio_t *audio = obs_get_audio();

	obs_data_release(settings);

	const char *name = obs_encoder_get_name(aencoder);
	char label[256];
	if (bounded_label && strlen(name) >= sizeof(label)) {
		size_t end = sizeof(label) - 1;
		while (end && ((unsigned char)name[end] & 0xC0) == 0x80)
			--end;
		memcpy(label, name, end);
		label[end] = 0;
		name = label;
	}
	os_process_args_add_arg(args, name);
	os_process_args_add_argf(args, "%d", bitrate);
	os_process_args_add_argf(args, "%d", (int)obs_encoder_get_sample_rate(aencoder));
	os_process_args_add_argf(args, "%d", (int)obs_encoder_get_frame_size(aencoder));
	os_process_args_add_argf(args, "%d", (int)obs_encoder_get_priming_samples(aencoder));
	os_process_args_add_argf(args, "%d", (int)audio_output_get_channels(audio));
}

static void log_muxer_params(struct ffmpeg_muxer *stream, const char *settings)
{
	int ret;

	AVDictionary *dict = NULL;
	if ((ret = av_dict_parse_string(&dict, settings, "=", " ", 0))) {
		warn("Failed to parse muxer settings: %s\n%s", av_err2str(ret), settings);

		av_dict_free(&dict);
		return;
	}

	if (av_dict_count(dict) > 0) {
		struct dstr str = {0};

		AVDictionaryEntry *entry = NULL;
		while ((entry = av_dict_get(dict, "", entry, AV_DICT_IGNORE_SUFFIX)))
			dstr_catf(&str, "\n\t%s=%s", entry->key, entry->value);

		info("Using muxer settings:%s", str.array);
		dstr_free(&str);
	}

	av_dict_free(&dict);
}

static void add_stream_key(os_process_args_t *args, struct ffmpeg_muxer *stream)
{
	os_process_args_add_arg(args, dstr_is_empty(&stream->stream_key) ? "" : stream->stream_key.array);
}

static void add_muxer_params(os_process_args_t *args, struct ffmpeg_muxer *stream)
{
	struct dstr mux = {0};

	if (dstr_is_empty(&stream->muxer_settings)) {
		obs_data_t *settings = obs_output_get_settings(stream->output);
		dstr_copy(&mux, obs_data_get_string(settings, "muxer_settings"));
		obs_data_release(settings);
	} else {
		dstr_copy(&mux, stream->muxer_settings.array);
	}

	log_muxer_params(stream, mux.array);
	os_process_args_add_arg(args, mux.array ? mux.array : "");

	dstr_free(&mux);
}

static void build_command_line(struct ffmpeg_muxer *stream, os_process_args_t **args, const char *path)
{
	obs_encoder_t *vencoder = obs_output_get_video_encoder(stream->output);
	obs_encoder_t *aencoders[MAX_AUDIO_MIXES];
	int num_tracks = 0;

	for (;;) {
		obs_encoder_t *aencoder = obs_output_get_audio_encoder(stream->output, num_tracks);
		if (!aencoder)
			break;

		aencoders[num_tracks] = aencoder;
		num_tracks++;
	}

	/* Keep the reduced Matroska writer private to the qualified local helper.
	 * Preflight and launch must use the same path for the Windows command budget. */
	char *exe = NULL;
#ifdef _WIN32
	if (stream->temporal_only && stream->temporal_frequency) {
		exe = os_get_executable_path_ptr("vg-time/bin/" FFMPEG_MUX);
		if (!os_file_exists(exe)) {
			bfree(exe);
			exe = NULL;
		}
	}
#endif
	if (!exe)
		exe = os_get_executable_path_ptr(FFMPEG_MUX);
	*args = os_process_args_create(exe);
	bfree(exe);

	os_process_args_add_arg(*args, path);
	os_process_args_add_argf(*args, "%d", vencoder ? 1 : 0);
	os_process_args_add_argf(*args, "%d", num_tracks);

	if (vencoder)
		add_video_encoder_params(stream, *args, vencoder);

	if (num_tracks) {
		os_process_args_add_arg(*args, obs_encoder_get_codec(aencoders[0]));

#ifdef _WIN32
		const bool bounded_label = stream->file_opened_event != NULL;
#else
		const bool bounded_label = false;
#endif
		for (int i = 0; i < num_tracks; i++) {
			add_audio_encoder_params(*args, aencoders[i], bounded_label);
		}
	}

	add_stream_key(*args, stream);
	add_muxer_params(*args, stream);
#ifdef _WIN32
	if (stream->association_receipt) {
		os_process_args_add_arg(*args, "--vg-association-v2");
		if (stream->proof_diagnostics)
			os_process_args_add_arg(*args, "--vg-proof-diagnostics");
		if (stream->temporal_frequency) {
			os_process_args_add_arg(*args, stream->temporal_only && !stream->proof_diagnostics ?
						      "--vg-temporal-only" : "--vg-temporal");
			os_process_args_add_argf(*args, "%" PRIu64, stream->temporal_frequency);
			if (stream->terminal_ack) {
				uint8_t scope[40]; char hex[81];
				terminal_scope(stream, scope);
				vg_terminal_hex(hex, scope, 40);
				os_process_args_add_arg(*args, "--vg-seal-v1");
				os_process_args_add_arg(*args, hex);
				os_process_args_add_argf(*args, "%lu", GetCurrentProcessId());
			}
		}
	} else if (stream->mux_identity_enabled) {
		os_process_args_add_arg(*args, "--vg-proof");
	}
	if (stream->file_opened_event)
		os_process_args_add_arg(*args, stream->file_opened_event_name);
#endif
}

#ifdef _WIN32
/* Keep the ordinary exclusive media arguments when an optional index does
 * not cover this route. Explicit J5 receipt and proof requests stay strict. */
static void disable_temporal_only(struct ffmpeg_muxer *stream, const char *why)
{
	warn("native temporal index unavailable: %s", why);
	stream->mux_identity_enabled = stream->association_receipt = stream->temporal_only = false;
	stream->temporal_frequency = 0;
	os_process_args_destroy(stream->prepared_args);
	stream->prepared_args = NULL;
}

static void check_temporal_profile(struct ffmpeg_muxer *stream, obs_data_t *settings)
{
	if (!stream->temporal_only || !stream->temporal_frequency)
		return;
	const char *ext = strrchr(obs_data_get_string(settings, "path"), '.');
	bool supported = ext && (!astrcmpi(ext, ".mkv") || !astrcmpi(ext, ".mka")) &&
			 !obs_data_get_bool(settings, "split_file");
	obs_encoder_t *video = obs_output_get_video_encoder(stream->output);
	const char *codec = video ? obs_encoder_get_codec(video) : NULL;
	supported = supported && (!video || (codec && !strcmp(codec, "h264")));
	for (size_t i = 0; supported && i < MAX_AUDIO_MIXES; ++i) {
		obs_encoder_t *audio = obs_output_get_audio_encoder(stream->output, i);
		codec = audio ? obs_encoder_get_codec(audio) : NULL;
		supported = !audio || (codec && !strcmp(codec, "aac"));
	}
	if (!supported)
		disable_temporal_only(stream, "output profile");
}

static void voidglass_preflight_command(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;
	pthread_mutex_lock(&stream->observer_mutex);
	if (!stream->exclusive_started) {
		obs_data_t *settings = obs_output_get_settings(stream->output);
		check_temporal_profile(stream, settings);
		os_process_args_t *args = NULL;
		build_command_line(stream, &args, obs_data_get_string(settings, "path"));
		size_t units = os_process_args_windows_command_line_size(args);
		if (stream->temporal_only && (!units || units > OS_WINDOWS_COMMAND_LINE_LIMIT)) {
			disable_temporal_only(stream, "helper command budget");
			os_process_args_destroy(args);
			build_command_line(stream, &args, obs_data_get_string(settings, "path"));
			units = os_process_args_windows_command_line_size(args);
		}
		obs_data_release(settings);
		const bool fits = units && units <= OS_WINDOWS_COMMAND_LINE_LIMIT;
		calldata_set_int(cd, "units", (long long)units);
		calldata_set_bool(cd, "fits", fits);
		os_process_args_destroy(stream->prepared_args);
		stream->prepared_args = fits ? args : NULL;
		if (!fits)
			os_process_args_destroy(args);
	}
	pthread_mutex_unlock(&stream->observer_mutex);
}
#endif

void start_pipe(struct ffmpeg_muxer *stream, const char *path)
{
	os_process_args_t *args = NULL;
#ifdef _WIN32
	/* Exclusive start sealed these arguments before the Recorder committed the group. */
	if (stream->file_opened_event) {
		args = stream->prepared_args;
		stream->prepared_args = NULL;
	}
#endif
	if (!args)
		build_command_line(stream, &args, path);
	dstr_copy(&stream->path, path);
	stream->pipe = os_process_pipe_create2(args, "w");
#ifdef _WIN32
	if (stream->pipe && stream->file_opened_event &&
	    !vg_watch_mux_pipe(stream->pipe, stream->output, &stream->receipt_gate)) {
		os_process_pipe_close_input(stream->pipe);
		os_process_pipe_destroy(stream->pipe);
		stream->pipe = NULL;
	}
#endif
	os_process_args_destroy(args);
}

static void set_file_not_readable_error(struct ffmpeg_muxer *stream, const char *path)
{
	struct dstr error_message;
	dstr_init_copy(&error_message, obs_module_text("UnableToWritePath"));
#ifdef _WIN32
	/* special warning for Windows 10 users about Defender */
	struct win_version_info ver;
	get_win_ver(&ver);
	if (ver.major >= 10) {
		dstr_cat(&error_message, "\n\n");
		dstr_cat(&error_message, obs_module_text("WarnWindowsDefender"));
	}
#endif
	dstr_replace(&error_message, "%1", path);
	obs_output_set_last_error(stream->output, error_message.array);
	dstr_free(&error_message);
}

inline static void ts_offset_clear(struct ffmpeg_muxer *stream)
{
	stream->found_video = false;
	stream->video_pts_offset = 0;

	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		stream->found_audio[i] = false;
		stream->audio_dts_offsets[i] = 0;
	}
}

static inline int64_t packet_pts_usec(struct encoder_packet *packet)
{
	return packet->pts * 1000000 / packet->timebase_den;
}

inline static void ts_offset_update(struct ffmpeg_muxer *stream, struct encoder_packet *packet)
{
	if (packet->type == OBS_ENCODER_VIDEO) {
		if (!stream->found_video) {
			stream->video_pts_offset = packet->pts;
			stream->found_video = true;
		}
		return;
	}

	if (stream->found_audio[packet->track_idx])
		return;

	stream->audio_dts_offsets[packet->track_idx] = packet->dts;
	stream->found_audio[packet->track_idx] = true;
}

static inline void update_encoder_settings(struct ffmpeg_muxer *stream, const char *path)
{
	obs_encoder_t *vencoder = obs_output_get_video_encoder(stream->output);
	const char *ext = strrchr(path, '.');

	/* if using m3u8, repeat headers */
	if (ext && strcmp(ext, ".m3u8") == 0) {
		obs_data_t *settings = obs_encoder_get_settings(vencoder);
		obs_data_set_bool(settings, "repeat_headers", true);
		obs_encoder_update(vencoder, settings);
		obs_data_release(settings);
	}
}

#ifdef _WIN32
static void subscribe_temporal(struct temporal_cursor *track, obs_encoder_t *encoder)
{
	if (!encoder)
		return;
	track->declared = true;
	obs_encoder_t *ref = obs_encoder_get_ref(encoder);
	if (ref && obs_encoder_subscribe_temporal(ref, &track->cursor))
		track->encoder = ref;
	else
		obs_encoder_release(ref);
}

struct temporal_pipe_record {
	struct ffm_packet_info header;
	struct vg_temporal_control control;
};
_Static_assert(sizeof(struct vg_temporal_control) == 40, "temporal pipe ABI");
_Static_assert(sizeof(struct temporal_pipe_record) == sizeof(struct ffm_packet_info) + 40, "temporal framing");

static size_t temporal_records(struct ffmpeg_muxer *stream, unsigned number, bool final,
			       struct temporal_pipe_record *records)
{
	if (!number || number > 1 + MAX_AUDIO_MIXES)
		return 0;
	struct temporal_cursor *route = &stream->temporal_tracks[number - 1];
	if (!route->declared)
		return 0;
	struct vg_temporal_control rows[OBS_TEMPORAL_CAPACITY + 4];
	size_t count = 0;
	if (route->encoder) {
		bool read = obs_encoder_read_temporal(route->encoder, &route->cursor, rows, OBS_TEMPORAL_CAPACITY + 1,
						      &count);
		stream->temporal_busy += !read;
		if (!read && final)
			rows[count++] = (struct vg_temporal_control){.kind = VG_CONTROL_LOST};
	} else if (!route->unavailable) {
		rows[count++] = (struct vg_temporal_control){.kind = VG_CONTROL_LOST};
		route->unavailable = true;
	}
	if (final) {
		if (!route->begun && !count)
			rows[count++] = (struct vg_temporal_control){.kind = VG_CONTROL_UNAVAILABLE};
		/* Normalized QPC when this output closed delivery. It is not the
		 * source timestamp of the last retained frame or sample. */
		rows[count++] = (struct vg_temporal_control){.kind = VG_CONTROL_END, .native_ns = os_gettime_ns()};
	}
	if (!count)
		return 0;
	size_t used = 0;
	for (size_t i = 0; i < count; ++i) {
		struct vg_temporal_control row = rows[i];
		if (row.kind == VG_CONTROL_BEGIN) {
			if (route->begun)
				continue; /* A second output subscribed to this encoder. */
			route->begun = true;
		}
		row.track = number;
		row.seq = ++route->emitted;
		records[used++] = (struct temporal_pipe_record){
			.header = {.size = sizeof(row), .index = number, .type = FFM_PACKET_TEMPORAL_CONTROL}, .control = row};
	}
	return used;
}

/* Prefix an existing packet header with any native changes. On the live path
 * this uses exactly the same number of media pipe writes as association v2.
 * The helper never waits for the auxiliary builder before reading that pipe. */
static bool send_temporal(struct ffmpeg_muxer *stream, unsigned number, const struct ffm_packet_info *following)
{
	struct temporal_pipe_record records[OBS_TEMPORAL_CAPACITY + 5];
	LARGE_INTEGER before, after;
	if (stream->measure_temporal)
		QueryPerformanceCounter(&before);
	size_t count = temporal_records(stream, number, !following, records);
	size_t bytes = count * sizeof(*records);
	stream->temporal_bytes += bytes;
	stream->temporal_reads++;
	const uint8_t *wire = (const uint8_t *)records;
	if (following) {
		if (count)
			memcpy(records + count, following, sizeof(*following));
		else
			wire = (const uint8_t *)following;
		bytes += sizeof(*following);
	}
	if (stream->measure_temporal) {
		QueryPerformanceCounter(&after);
		stream->temporal_copy_ticks += after.QuadPart - before.QuadPart;
		before = after;
	}
	bool ok = !bytes || os_process_pipe_write(stream->pipe, wire, bytes) == bytes;
	if (stream->measure_temporal && count) {
		QueryPerformanceCounter(&after);
		uint64_t ticks = after.QuadPart - before.QuadPart;
		stream->temporal_pipe_calls++;
		stream->temporal_pipe_ticks += ticks;
		if (ticks > stream->temporal_pipe_max)
			stream->temporal_pipe_max = ticks;
	}
	return ok;
}
#endif

static inline bool ffmpeg_mux_start_internal(struct ffmpeg_muxer *stream, obs_data_t *settings)
{
	const char *path = obs_data_get_string(settings, "path");

	update_encoder_settings(stream, path);

#ifdef _WIN32
	check_temporal_profile(stream, settings);
	if (stream->mux_identity_enabled) {
		const char *ext = strrchr(path, '.');
		if (!ext || (astrcmpi(ext, ".mkv") && astrcmpi(ext, ".mka"))) {
			obs_output_set_last_error(stream->output, "mux identity requires a Matroska destination");
			return false;
		}
		if (obs_data_get_bool(settings, "split_file")) {
			obs_output_set_last_error(stream->output, "mux identity requires a separate helper for each generation");
			return false;
		}
		obs_encoder_t *encoder = obs_output_get_video_encoder(stream->output);
		bool bound = !encoder || obs_encoder_bind_mux_identity(encoder, stream->proof_session, stream->proof_epoch,
								      stream->proof_diagnostics);
		for (size_t i = 0; bound && i < MAX_AUDIO_MIXES; ++i) {
			encoder = obs_output_get_audio_encoder(stream->output, i);
			if (encoder) {
				bound = obs_encoder_bind_mux_identity(encoder, stream->proof_session, stream->proof_epoch,
								      stream->proof_diagnostics);
				if (bound && stream->association_receipt && !obs_encoder_enable_pcm_provenance(encoder)) {
					if (stream->temporal_only) {
						stream->temporal_tracks[i + !stream->audio_only].pcm_pool_missing = true;
						continue;
					}
					obs_output_set_last_error(stream->output, "cannot enable encoder PCM provenance");
					return false;
				}
			}
		}
		if (!bound && stream->temporal_only) {
			disable_temporal_only(stream, "shared encoder belongs to another clock scope");
		} else if (!bound) {
			obs_output_set_last_error(stream->output, "mux identity conflicts with the encoder session or clock epoch");
			return false;
		}
	}
#endif

	if (!obs_output_can_begin_data_capture(stream->output, 0))
		return false;
	if (!obs_output_initialize_encoders(stream->output, 0))
		return false;

	if (stream->is_network) {
		obs_service_t *service;
		service = obs_output_get_service(stream->output);
		if (!service)
			return false;
		path = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_SERVER_URL);
		stream->split_file = false;
	} else {

		stream->max_time = obs_data_get_int(settings, "max_time_sec") * 1000000LL;
		stream->max_size = obs_data_get_int(settings, "max_size_mb") * (1024 * 1024);
		stream->split_file = obs_data_get_bool(settings, "split_file");
		stream->allow_overwrite = obs_data_get_bool(settings, "allow_overwrite");
		stream->cur_size = 0;
		stream->sent_headers = false;
	}

	ts_offset_clear(stream);

#ifdef _WIN32
	const bool exclusive = stream->file_opened_event != NULL;
	if (exclusive) {
		pthread_mutex_lock(&stream->observer_mutex);
		const bool can_start = !stream->exclusive_started && !stream->split_file && stream->packet_observer;
		stream->exclusive_started = true;
		pthread_mutex_unlock(&stream->observer_mutex);
		if (!can_start) {
			obs_output_set_last_error(stream->output, "exclusive muxing requires a new output, one file and a packet observer");
			return false;
		}
	}
#else
	const bool exclusive = false;
#endif
	if (!stream->is_network && !exclusive) {
		/* ensure output path is writable to avoid generic error
		 * message.
		 *
		 * TODO: remove once ffmpeg-mux is refactored to pass
		 * errors back */
		FILE *test_file = os_fopen(path, "wb");
		if (!test_file) {
			set_file_not_readable_error(stream, path);
			return false;
		}

		fclose(test_file);
		os_unlink(path);
	}

	start_pipe(stream, path);

	if (!stream->pipe) {
		obs_output_set_last_error(stream->output, obs_module_text("HelperProcessFailed"));
		warn("Failed to create process pipe");
		return false;
	}

#ifdef _WIN32
	if (exclusive) {
		if (pthread_create(&stream->stderr_thread, NULL, voidglass_drain_stderr, stream) != 0) {
			os_process_pipe_destroy(stream->pipe);
			stream->pipe = NULL;
			obs_output_set_last_error(stream->output, "could not drain mux helper stderr");
			return false;
		}
		stream->stderr_thread_started = true;
	}
#endif

#ifdef _WIN32
	stream->vg_file_profile = vg_file_profile(stream, path);
	stream->vg_file_cut_ns = 0;
	os_atomic_set_bool(&stream->vg_drain_aborted, false);
#endif

	/* write headers and start capture */
	os_atomic_set_bool(&stream->active, true);
	os_atomic_set_bool(&stream->capturing, true);
	os_atomic_set_bool(&stream->stopping, false);
	stream->total_bytes = 0;
#ifdef _WIN32
	stream->association_packets = 0;
	if (stream->temporal_frequency) {
		if (!stream->audio_only)
			subscribe_temporal(&stream->temporal_tracks[0], obs_output_get_video_encoder(stream->output));
		for (size_t i = 0; i < MAX_AUDIO_MIXES; ++i)
			subscribe_temporal(&stream->temporal_tracks[i + !stream->audio_only],
					   obs_output_get_audio_encoder(stream->output, i));
	}
#endif
	obs_output_begin_data_capture(stream->output, 0);

	info("Writing file '%s'...", stream->path.array);
	return true;
}

static bool ffmpeg_mux_start(void *data)
{
	struct ffmpeg_muxer *stream = data;

	obs_data_t *settings = obs_output_get_settings(stream->output);
	bool success = ffmpeg_mux_start_internal(stream, settings);
	obs_data_release(settings);

	return success;
}

#ifdef _WIN32
static bool ffmpeg_mka_start(void *data)
{
	struct ffmpeg_muxer *stream = data;
	obs_data_t *settings = obs_output_get_settings(stream->output);
	const char *ext = strrchr(obs_data_get_string(settings, "path"), '.');
	const char *error = NULL;

	if (!ext || astrcmpi(ext, ".mka") != 0) {
		error = "audio-only muxing requires an MKA destination";
	} else {
		size_t tracks = 0;
		for (size_t slot = 0; slot < MAX_AUDIO_MIXES; slot++) {
			obs_encoder_t *encoder = obs_output_get_audio_encoder(stream->output, slot);
			if (!encoder)
				continue;
			const char *codec = obs_encoder_get_codec(encoder);
			if (slot != tracks || !codec || strcmp(codec, "aac") != 0) {
				error = "MKA output requires contiguous AAC slots starting at zero";
				break;
			}
			tracks++;
		}
		if (!error && !tracks)
			error = "MKA output requires at least one AAC encoder";
	}

	bool success = false;
	if (error)
		obs_output_set_last_error(stream->output, error);
	else
		success = ffmpeg_mux_start_internal(stream, settings);
	obs_data_release(settings);
	return success;
}
#endif

int deactivate(struct ffmpeg_muxer *stream, int code)
{
	int ret = -1;

	if (stream->is_hls) {
		if (stream->mux_thread_joinable) {
			os_event_signal(stream->stop_event);
			os_sem_post(stream->write_sem);
			pthread_join(stream->mux_thread, NULL);
			stream->mux_thread_joinable = false;
		}
	}

	if (active(stream)) {
#ifdef _WIN32
		if (stream->file_opened_event) {
			if (stream->association_receipt && !code && stream->sent_headers) {
				if (stream->temporal_frequency) {
					for (unsigned track = 1; track <= 1 + MAX_AUDIO_MIXES; ++track) {
						if (!send_temporal(stream, track, NULL)) {
							code = OBS_OUTPUT_ENCODE_ERROR;
							break;
						}
					}
					if (stream->measure_temporal)
						info("[VGCTRL.transport] output=%u generation=%u hz=%" PRIu64 " reads=%" PRIu64
						     " busy=%" PRIu64 " bytes=%" PRIu64 " copy_ticks=%" PRIu64
						     " control_writes=%" PRIu64 " pipe_ticks=%" PRIu64 " pipe_max_ticks=%" PRIu64,
						     stream->proof_output, stream->proof_generation, stream->temporal_frequency,
						     stream->temporal_reads, stream->temporal_busy, stream->temporal_bytes,
						     stream->temporal_copy_ticks, stream->temporal_pipe_calls, stream->temporal_pipe_ticks,
						     stream->temporal_pipe_max);
				}
				const struct ffm_packet_info end = {
					.pts = (int64_t)stream->association_packets,
					.type = FFM_PACKET_ASSOCIATION_END,
				};
				os_atomic_set_bool(&stream->terminal_for_stop, true);
				if (os_process_pipe_write(stream->pipe, (const uint8_t *)&end, sizeof(end)) != sizeof(end))
					code = OBS_OUTPUT_ENCODE_ERROR;
			}
			ret = voidglass_finish_helper(stream);
			const bool opened = WaitForSingleObject(stream->file_opened_event, 0) == WAIT_OBJECT_0;
			if (code || ret != FFM_SUCCESS || !dstr_is_empty(&stream->helper_error) ||
			    !opened || !stream->helper_closed_file ||
			    (stream->terminal_ack && stream->temporal_frequency && !stream->terminal_media_ok)) {
				if (dstr_is_empty(&stream->helper_error)) {
					if (code && os_atomic_load_bool(&stream->vg_drain_aborted))
						dstr_copy(&stream->helper_error, "forced stop interrupted the experimental A/V drain");
					else if (stream->audio_only && !stream->sent_headers && !opened && !code && ret == FFM_ERROR)
						dstr_copy(&stream->helper_error, "MKA stopped before its first media packet");
					else if (stream->terminal_ack && stream->temporal_frequency && !stream->terminal_media_ok)
						dstr_copy(&stream->helper_error, "missing or invalid scoped media finalization receipt");
					else
						dstr_printf(&stream->helper_error, "mux helper did not finalize the file (exit code %d)",
							    ret);
				}
				obs_output_set_last_error(stream->output, stream->helper_error.array);
				voidglass_log(stream, opened ? "output.finalization.failed" : "output.native.error",
					      stream->helper_error.array, ret);
				code = OBS_OUTPUT_ENCODE_ERROR;
			}
		} else
#endif
		{
			ret = os_process_pipe_destroy(stream->pipe);
			stream->pipe = NULL;
		}

		os_atomic_set_bool(&stream->active, false);
		os_atomic_set_bool(&stream->sent_headers, false);

		info("Output of file '%s' stopped",
		     dstr_is_empty(&stream->printable_path) ? stream->path.array : stream->printable_path.array);
	}

	if (code) {
		obs_output_signal_stop(stream->output, code);
	} else if (stopping(stream)) {
		obs_output_end_data_capture(stream->output);
	}

	if (stream->is_hls) {
		pthread_mutex_lock(&stream->write_mutex);

		while (stream->packets.size) {
			struct encoder_packet packet;
			deque_pop_front(&stream->packets, &packet, sizeof(packet));
			obs_encoder_packet_release(&packet);
		}

		pthread_mutex_unlock(&stream->write_mutex);
	}

	os_atomic_set_bool(&stream->stopping, false);
	return ret;
}

void ffmpeg_mux_stop(void *data, uint64_t ts)
{
	struct ffmpeg_muxer *stream = data;

	/* Keep the dated stop immutable when a force races deferred delivery.
	 * A companion MKA may have only its queued graph EOF left to close the
	 * helper. Replacing stop_ts with zero would reject that last callback. */
	if (!ts && stopping(stream) && (stream->vg_pcm_cut_us || stream->vg_file_cut_ns)) {
		os_atomic_set_bool(&stream->vg_drain_aborted, true);
		VGDX("muxAbort", stream->output, stream->vg_pcm_cut_us, 0, 0, 0, 0, 0, 0, 0);
		return;
	}

	if (capturing(stream) || ts == 0) {
		if (ts && stream->vg_file_profile && !stream->vg_pcm_cut_us)
			stream->vg_file_cut_ns = ts;
		stream->stop_ts = (int64_t)ts / 1000LL;
		VGDX("muxStop", stream->output, ts, stream->audio_only, 0, 0, 0, 0, 0, 0);
		os_atomic_set_bool(&stream->stopping, true);
		os_atomic_set_bool(&stream->capturing, false);
	}
}

static void signal_failure(struct ffmpeg_muxer *stream)
{
#ifdef _WIN32
	if (stream->file_opened_event) {
		os_atomic_set_bool(&stream->capturing, false);
		deactivate(stream, OBS_OUTPUT_ENCODE_ERROR);
		return;
	}
#endif
	char error[1024];
	int ret;
	int code;

	size_t len;

	len = os_process_pipe_read_err(stream->pipe, (uint8_t *)error, sizeof(error) - 1);

	if (len > 0) {
		error[len] = 0;
		warn("ffmpeg-mux: %s", error);
		obs_output_set_last_error(stream->output, error);
	}

	ret = deactivate(stream, 0);

	switch (ret) {
	case FFM_UNSUPPORTED:
		code = OBS_OUTPUT_UNSUPPORTED;
		break;
	default:
		if (stream->is_network) {
			code = OBS_OUTPUT_DISCONNECTED;
		} else {
			code = OBS_OUTPUT_ENCODE_ERROR;
		}
	}

	obs_output_signal_stop(stream->output, code);
	os_atomic_set_bool(&stream->capturing, false);
}

static void find_best_filename(struct dstr *path, bool space)
{
	int num = 2;

	if (!os_file_exists(path->array))
		return;

	const char *ext = strrchr(path->array, '.');
	if (!ext)
		return;

	size_t extstart = ext - path->array;
	struct dstr testpath;
	dstr_init_copy_dstr(&testpath, path);
	for (;;) {
		dstr_resize(&testpath, extstart);
		dstr_catf(&testpath, space ? " (%d)" : "_%d", num++);
		dstr_cat(&testpath, ext);

		if (!os_file_exists(testpath.array)) {
			dstr_free(path);
			dstr_init_move(path, &testpath);
			break;
		}
	}
}

static void generate_filename(struct ffmpeg_muxer *stream, struct dstr *dst, bool overwrite)
{
	obs_data_t *settings = obs_output_get_settings(stream->output);
	const char *dir = obs_data_get_string(settings, "directory");
	const char *fmt = obs_data_get_string(settings, "format");
	const char *ext = obs_data_get_string(settings, "extension");
	bool space = obs_data_get_bool(settings, "allow_spaces");

	char *filename = os_generate_formatted_filename(ext, space, fmt);

	dstr_copy(dst, dir);
	dstr_replace(dst, "\\", "/");
	if (dstr_end(dst) != '/')
		dstr_cat_ch(dst, '/');
	dstr_cat(dst, filename);

	char *slash = strrchr(dst->array, '/');
	if (slash) {
		*slash = 0;
		os_mkdirs(dst->array);
		*slash = '/';
	}

	if (!overwrite)
		find_best_filename(dst, space);

	bfree(filename);
	obs_data_release(settings);
}

#ifdef _WIN32
static size_t pack_pcm(uint8_t *pcm, const struct encoder_packet *packet, const struct vg_mux_proof *proof)
{
	const struct obs_pcm_provenance *source = packet->pcm_provenance;
	const uint32_t samples = source ? source->samples : packet->pcm_provenance_samples;
	const uint32_t rate = source ? source->rate : packet->pcm_provenance_rate;
	const uint32_t storage_status = packet->pcm_provenance_status;
	if (!source && storage_status != OBS_PCM_STORAGE_LIMIT)
		return 0;
	const uint32_t count = source ? source->count : 1;
	if (!count || count > OBS_PCM_MAX_FRAGMENTS || (source && (!source->fragments || storage_status)))
		return 0;

	AV_WB64(pcm, (uint64_t)(source ? source->first : packet->audio_encoder_pts));
	AV_WB32(pcm + 8, samples);
	AV_WB32(pcm + 12, rate);
	AV_WB32(pcm + 16, (uint32_t)(source ? source->timebase_num : packet->timebase_num));
	AV_WB32(pcm + 20, (uint32_t)(source ? source->timebase_den : packet->timebase_den));
	AV_WB32(pcm + 24, count);
	AV_WB32(pcm + 28, storage_status);
	const struct obs_pcm_fragment missing = {.count = samples, .status = storage_status};
	for (uint32_t i = 0; i < count; ++i) {
		const struct obs_pcm_fragment *f = source ? &source->fragments[i] : &missing;
		uint8_t *out = pcm + VG_PCM_HEADER_SIZE + i * VG_PCM_FRAGMENT_SIZE;
		AV_WB32(out, f->offset);
		AV_WB32(out + 4, f->count);
		AV_WB32(out + 8, f->raw_offset);
		AV_WB32(out + 12, f->raw_frames);
		AV_WB32(out + 16, f->retained_offset);
		AV_WB32(out + 20, f->retained_frames);
		AV_WB32(out + 24, f->status);
		AV_WB64(out + 28, f->block);
		AV_WB64(out + 36, f->raw_ns);
		AV_WB64(out + 44, f->native_ns);
		AV_WB64(out + 52, f->pause_ns);
		AV_WB64(out + 60, f->resume_ns);
	}
	const size_t size = VG_PCM_HEADER_SIZE + count * VG_PCM_FRAGMENT_SIZE;
	return vg_valid_pcm(pcm, size, proof, rate, samples) ? size : 0;
}
#endif

static bool write_packet_internal(struct ffmpeg_muxer *stream, struct encoder_packet *packet, bool codec_header)
{
	bool is_video = packet->type == OBS_ENCODER_VIDEO;
	size_t ret;

#ifdef _WIN32
	/* Check every Recorder record before narrowing size_t or writing the wire header. */
	if (stream->file_opened_event && !ffm_size_valid(packet->size, codec_header)) {
		warn("packet or codec header exceeds muxer size limit");
		signal_failure(stream);
		return false;
	}
#else
	UNUSED_PARAMETER(codec_header);
#endif

	struct ffm_packet_info info = {.pts = packet->pts,
				       .dts = packet->dts,
				       .size = (uint32_t)packet->size,
				       .index = (int)packet->track_idx,
				       .type = is_video ? FFM_PACKET_VIDEO : FFM_PACKET_AUDIO,
				       .keyframe = packet->keyframe};

#ifdef _WIN32
	struct vg_mux_proof proof;
	uint8_t pcm[4 + VG_PCM_MAX_SIZE];
	size_t pcm_size = 0;
	const bool observed_media = stream->mux_identity_enabled && !codec_header;
	bool tagged = observed_media && !stream->temporal_unbound;
	if (tagged) {
		const uint32_t track = is_video ? 1 : (uint32_t)packet->track_idx + (stream->audio_only ? 1 : 2);
		uint8_t *p = proof.bytes;
		memcpy(p, "VGQ1", 4);
		memcpy(p + 4, packet->proof_session, 16);
		AV_WB32(p + 20, stream->proof_output);
		AV_WB32(p + 24, stream->proof_generation);
		AV_WB32(p + 28, track);
		AV_WB64(p + 32, packet->proof_ordinal);
		AV_WB64(p + 40, packet->proof_native_ns);
		p[48] = is_video ? 1 : 2;
		p[49] = 1; /* OBS Windows QPC expressed in nanoseconds */
		p[50] = packet->proof_status;
		p[51] = 0;
		memcpy(p + 52, packet->proof_clock_epoch, 16);
		if (!vg_valid_proof(&proof, track, is_video) ||
		    memcmp(packet->proof_session, stream->proof_session, 16) ||
		    memcmp(packet->proof_clock_epoch, stream->proof_epoch, 16)) {
			tagged = false;
		}
		info.type = is_video ? FFM_PACKET_VIDEO_PROOF : FFM_PACKET_AUDIO_PROOF;
		if (tagged && stream->association_receipt && !is_video) {
			if (track <= 1 + MAX_AUDIO_MIXES && stream->temporal_tracks[track - 1].pcm_pool_missing &&
			    !packet->pcm_provenance) {
				/* The native AAC encoder still owns the original PTS and
				 * frame size. Preserve the association and unknown cells. */
				struct encoder_packet missing = *packet;
				missing.pcm_provenance_status = OBS_PCM_STORAGE_LIMIT;
				missing.pcm_provenance_samples = (uint32_t)obs_encoder_get_frame_size(packet->encoder);
				missing.pcm_provenance_rate = obs_encoder_get_sample_rate(packet->encoder);
				pcm_size = pack_pcm(pcm + 4, &missing, &proof);
			} else {
				pcm_size = pack_pcm(pcm + 4, packet, &proof);
			}
			tagged = pcm_size != 0;
			AV_WB32(pcm, (uint32_t)pcm_size);
			info.type = FFM_PACKET_AUDIO_PCM_PROOF;
		}
		if (!tagged) {
			warn("invalid native packet identity or PCM attachment");
			if (!stream->temporal_only) {
				signal_failure(stream);
				return false;
			}
			/* The ordinary record is unambiguous in temporal-only mode.
			 * The helper invalidates the index and still writes the bytes. */
			stream->temporal_unbound = true;
			info.type = is_video ? FFM_PACKET_VIDEO : FFM_PACKET_AUDIO;
		} else if (stream->proof_diagnostics) {
			char hex[VG_PROOF_SIZE * 2 + 1];
			obs_mux_proof_hex(proof.bytes, sizeof(proof.bytes), hex);
			blog(LOG_INFO, "[VGQ1.send] encoder=%p token=%s pts=%" PRId64 " dts=%" PRId64,
			     (void *)packet->encoder, hex, info.pts, info.dts);
		}
	}
#endif

	if (stream->split_file) {
		if (is_video) {
			info.dts -= stream->video_pts_offset;
			info.pts -= stream->video_pts_offset;
		} else {
			info.dts -= stream->audio_dts_offsets[info.index];
			info.pts -= stream->audio_dts_offsets[info.index];
		}
	}

#ifdef _WIN32
	if (tagged && stream->temporal_frequency)
		ret = send_temporal(stream, AV_RB32(proof.bytes + 28), &info) ? sizeof(info) : 0;
	else
#endif
		ret = os_process_pipe_write(stream->pipe, (const uint8_t *)&info, sizeof(info));
	if (ret != sizeof(info)) {
		warn("os_process_pipe_write for info structure failed");
		signal_failure(stream);
		return false;
	}

#ifdef _WIN32
	if (tagged && os_process_pipe_write(stream->pipe, proof.bytes, sizeof(proof.bytes)) != sizeof(proof.bytes)) {
		warn("incomplete mux proof pipe write");
		signal_failure(stream);
		return false;
	}
	if (pcm_size && os_process_pipe_write(stream->pipe, pcm, pcm_size + 4) != pcm_size + 4) {
		warn("incomplete PCM provenance pipe write");
		signal_failure(stream);
		return false;
	}
#endif

	ret = os_process_pipe_write(stream->pipe, packet->data, packet->size);
	if (ret != packet->size) {
		warn("os_process_pipe_write for packet data failed");
		signal_failure(stream);
		return false;
	}

	stream->total_bytes += packet->size;
#ifdef _WIN32
	if (observed_media && stream->association_receipt)
		++stream->association_packets;
#endif

	if (stream->split_file)
		stream->cur_size += packet->size;

	return true;
}

bool write_packet(struct ffmpeg_muxer *stream, struct encoder_packet *packet)
{
	return write_packet_internal(stream, packet, false);
}

static bool send_audio_headers(struct ffmpeg_muxer *stream, obs_encoder_t *aencoder, size_t idx)
{
	struct encoder_packet packet = {.type = OBS_ENCODER_AUDIO, .timebase_den = 1, .track_idx = idx};

	if (!obs_encoder_get_extra_data(aencoder, &packet.data, &packet.size))
		return false;
	return write_packet_internal(stream, &packet, true);
}

static bool send_video_headers(struct ffmpeg_muxer *stream)
{
	obs_encoder_t *vencoder = obs_output_get_video_encoder(stream->output);

	struct encoder_packet packet = {.type = OBS_ENCODER_VIDEO, .timebase_den = 1};

	if (!obs_encoder_get_extra_data(vencoder, &packet.data, &packet.size))
		return false;
	return write_packet_internal(stream, &packet, true);
}

bool send_headers(struct ffmpeg_muxer *stream)
{
	obs_encoder_t *aencoder;
	size_t idx = 0;

	if (!stream->audio_only && !send_video_headers(stream))
		return false;

	do {
		aencoder = obs_output_get_audio_encoder(stream->output, idx);
		if (aencoder) {
			if (!send_audio_headers(stream, aencoder, idx)) {
				return false;
			}
			idx++;
		}
	} while (aencoder);

	return true;
}

static inline bool should_split(struct ffmpeg_muxer *stream, struct encoder_packet *packet)
{
	/* split at video frame */
	if (packet->type != OBS_ENCODER_VIDEO)
		return false;

	/* don't split group of pictures */
	if (!packet->keyframe)
		return false;

	if (os_atomic_load_bool(&stream->manual_split))
		return true;

	/* reached maximum file size */
	if (stream->max_size > 0 && stream->cur_size + (int64_t)packet->size >= stream->max_size)
		return true;

	/* reached maximum duration */
	if (stream->max_time > 0 && packet->dts_usec - stream->cur_time >= stream->max_time)
		return true;

	return false;
}

static bool send_new_filename(struct ffmpeg_muxer *stream, const char *filename)
{
	size_t ret;
	uint32_t size = (uint32_t)strlen(filename);
	struct ffm_packet_info info = {.type = FFM_PACKET_CHANGE_FILE, .size = size};

	ret = os_process_pipe_write(stream->pipe, (const uint8_t *)&info, sizeof(info));
	if (ret != sizeof(info)) {
		warn("os_process_pipe_write for info structure failed");
		signal_failure(stream);
		return false;
	}

	ret = os_process_pipe_write(stream->pipe, (const uint8_t *)filename, size);
	if (ret != size) {
		warn("os_process_pipe_write for packet data failed");
		signal_failure(stream);
		return false;
	}

	return true;
}

static bool prepare_split_file(struct ffmpeg_muxer *stream, struct encoder_packet *packet)
{
	generate_filename(stream, &stream->path, stream->allow_overwrite);
	info("Changing output file to '%s'", stream->path.array);

	if (!send_new_filename(stream, stream->path.array)) {
		warn("Failed to send new file name");
		return false;
	}

	calldata_t cd = {0};
	signal_handler_t *sh = obs_output_get_signal_handler(stream->output);
	calldata_set_string(&cd, "next_file", stream->path.array);
	signal_handler_signal(sh, "file_changed", &cd);
	calldata_free(&cd);

	if (!send_headers(stream))
		return false;

	stream->cur_size = 0;
	stream->cur_time = packet->dts_usec;
	ts_offset_clear(stream);

	return true;
}

static inline bool has_audio(struct ffmpeg_muxer *stream)
{
	return !!obs_output_get_audio_encoder(stream->output, 0);
}

static void push_back_packet(mux_packets_t *packets, struct encoder_packet *packet)
{
	struct encoder_packet pkt;
	obs_encoder_packet_ref(&pkt, packet);
	da_push_back(*packets, &pkt);
}

static void ffmpeg_mux_data(void *data, struct encoder_packet *packet)
{
	struct ffmpeg_muxer *stream = data;

	if (!active(stream))
		return;

	/* encoder failure */
	if (!packet) {
		deactivate(stream, OBS_OUTPUT_ENCODE_ERROR);
		return;
	}

	/* Close the waiting helper without creating a header-only MKA when
	 * the stop cutoff precedes the first AAC packet. */
	if (stream->audio_only && !stream->sent_headers && stopping(stream) && !vg_bounded_aac(stream, packet) &&
	    packet->sys_dts_usec >= stream->stop_ts) {
		deactivate(stream, 0);
		return;
	}

	if (stream->split_file && stream->mux_packets.num) {
		int64_t pts_usec = packet_pts_usec(packet);
		struct encoder_packet *first_pkt = stream->mux_packets.array;
		int64_t first_pts_usec = packet_pts_usec(first_pkt);

		if (pts_usec >= first_pts_usec) {
			if (packet->type != OBS_ENCODER_AUDIO) {
				push_back_packet(&stream->mux_packets, packet);
				return;
			}

			if (!prepare_split_file(stream, first_pkt))
				return;
			stream->split_file_ready = true;
		}
	} else if (stream->split_file && should_split(stream, packet)) {
		if (has_audio(stream)) {
			push_back_packet(&stream->mux_packets, packet);
			return;
		} else {
			if (!prepare_split_file(stream, packet))
				return;
			stream->split_file_ready = true;
		}
	}

	if (!stream->sent_headers) {
		if (!send_headers(stream)) {
			if (stream->audio_only && active(stream))
				signal_failure(stream);
			return;
		}

		stream->sent_headers = true;

		if (stream->split_file)
			stream->cur_time = packet->dts_usec;
	}

	if (stopping(stream)) {
		if (os_atomic_load_bool(&stream->vg_drain_aborted)) {
			deactivate(stream, OBS_OUTPUT_ENCODE_ERROR);
			return;
		}
		if (packet->sys_dts_usec >= stream->stop_ts && !vg_bounded_aac(stream, packet)) {
			VGDX("threshold", stream->output, packet->encoder, packet->type, packet->pts,
			     packet->sys_dts_usec, stream->stop_ts, packet->track_idx, 0, 0);
			deactivate(stream, 0);
			return;
		}
	}

	if (stream->split_file && stream->split_file_ready) {
		for (size_t i = 0; i < stream->mux_packets.num; i++) {
			struct encoder_packet *pkt = &stream->mux_packets.array[i];
			ts_offset_update(stream, pkt);
			write_packet(stream, pkt);
			obs_encoder_packet_release(pkt);
		}
		da_free(stream->mux_packets);
		stream->split_file_ready = false;
		os_atomic_set_bool(&stream->manual_split, false);
	}

	if (stream->split_file)
		ts_offset_update(stream, packet);

	if (write_packet(stream, packet)) {
		VGDX("write", stream->output, packet->encoder, packet->type, packet->pts,
		     packet->sys_dts_usec, packet->dts_usec, packet->size, stream->audio_only, packet->track_idx);
#ifdef _WIN32
		/* The encoder or interleaver owns this packet during the notification.
		 * A successful pipe write is not proof of file finalization. */
		if (stream->packet_observer)
			stream->packet_observer(stream->packet_observer_data, packet);
#endif
	}
}

static obs_properties_t *ffmpeg_mux_properties(void *unused)
{
	UNUSED_PARAMETER(unused);

	obs_properties_t *props = obs_properties_create();

	obs_properties_add_text(props, "path", obs_module_text("FilePath"), OBS_TEXT_DEFAULT);
	return props;
}

uint64_t ffmpeg_mux_total_bytes(void *data)
{
	struct ffmpeg_muxer *stream = data;
	return stream->total_bytes;
}

struct obs_output_info ffmpeg_muxer = {
	.id = "ffmpeg_muxer",
	.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK | OBS_OUTPUT_CAN_PAUSE,
	.get_name = ffmpeg_mux_getname,
	.create = ffmpeg_mux_create,
	.destroy = ffmpeg_mux_destroy,
	.start = ffmpeg_mux_start,
	.stop = ffmpeg_mux_stop,
	.encoded_packet = ffmpeg_mux_data,
	.get_total_bytes = ffmpeg_mux_total_bytes,
	.get_properties = ffmpeg_mux_properties,
};

#ifdef _WIN32
static const char *ffmpeg_mka_getname(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "VoidGlass MKA (audio only)";
}

struct obs_output_info voidglass_mka_muxer = {
	.id = "voidglass_mka_muxer",
	.flags = OBS_OUTPUT_AUDIO | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK_AUDIO,
	.get_name = ffmpeg_mka_getname,
	.create = ffmpeg_mux_create,
	.destroy = ffmpeg_mux_destroy,
	.start = ffmpeg_mka_start,
	.stop = ffmpeg_mux_stop,
	.encoded_packet = ffmpeg_mux_data,
	.get_total_bytes = ffmpeg_mux_total_bytes,
	.get_properties = ffmpeg_mux_properties,
};
#endif

static int connect_time(struct ffmpeg_muxer *stream)
{
	UNUSED_PARAMETER(stream);
	/* TODO */
	return 0;
}

#ifndef NEW_MPEGTS_OUTPUT
static int ffmpeg_mpegts_mux_connect_time(void *data)
{
	struct ffmpeg_muxer *stream = data;
	/* TODO */
	return connect_time(stream);
}

struct obs_output_info ffmpeg_mpegts_muxer = {
	.id = "ffmpeg_mpegts_muxer",
	.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK | OBS_OUTPUT_SERVICE,
	.protocols = "SRT;RIST",
	.encoded_video_codecs = "h264",
	.encoded_audio_codecs = "aac;opus",
	.get_name = ffmpeg_mpegts_mux_getname,
	.create = ffmpeg_mux_create,
	.destroy = ffmpeg_mux_destroy,
	.start = ffmpeg_mux_start,
	.stop = ffmpeg_mux_stop,
	.encoded_packet = ffmpeg_mux_data,
	.get_total_bytes = ffmpeg_mux_total_bytes,
	.get_properties = ffmpeg_mux_properties,
	.get_connect_time_ms = ffmpeg_mpegts_mux_connect_time,
};
#endif
/* ------------------------------------------------------------------------ */

static const char *replay_buffer_getname(void *type)
{
	UNUSED_PARAMETER(type);
	return obs_module_text("ReplayBuffer");
}

static void replay_buffer_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);

	if (!pressed)
		return;

	struct ffmpeg_muxer *stream = data;

	if (os_atomic_load_bool(&stream->active)) {
		obs_encoder_t *vencoder = obs_output_get_video_encoder(stream->output);
		if (obs_encoder_paused(vencoder)) {
			info("Could not save buffer because encoders paused");
			return;
		}

		stream->save_ts = os_gettime_ns() / 1000LL;
	}
}

static void save_replay_proc(void *data, calldata_t *cd)
{
	replay_buffer_hotkey(data, 0, NULL, true);
	UNUSED_PARAMETER(cd);
}

static void get_last_replay(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;
	if (!os_atomic_load_bool(&stream->muxing))
		calldata_set_string(cd, "path", stream->path.array);
}

static void *replay_buffer_create(obs_data_t *settings, obs_output_t *output)
{
	UNUSED_PARAMETER(settings);
	struct ffmpeg_muxer *stream = bzalloc(sizeof(*stream));
	stream->output = output;

	stream->hotkey = obs_hotkey_register_output(output, "ReplayBuffer.Save", obs_module_text("ReplayBuffer.Save"),
						    replay_buffer_hotkey, stream);

	proc_handler_t *ph = obs_output_get_proc_handler(output);
	proc_handler_add(ph, "void save()", save_replay_proc, stream);
	proc_handler_add(ph, "void get_last_replay(out string path)", get_last_replay, stream);

	signal_handler_t *sh = obs_output_get_signal_handler(output);
	signal_handler_add(sh, "void saved()");

	return stream;
}

static void replay_buffer_destroy(void *data)
{
	struct ffmpeg_muxer *stream = data;
	if (stream->hotkey)
		obs_hotkey_unregister(stream->hotkey);
	ffmpeg_mux_destroy(data);
}

static bool replay_buffer_start(void *data)
{
	struct ffmpeg_muxer *stream = data;

	if (!obs_output_can_begin_data_capture(stream->output, 0))
		return false;
	if (!obs_output_initialize_encoders(stream->output, 0))
		return false;

	obs_data_t *s = obs_output_get_settings(stream->output);
	stream->max_time = obs_data_get_int(s, "max_time_sec") * 1000000LL;
	stream->max_size = obs_data_get_int(s, "max_size_mb") * (1024 * 1024);
	obs_data_release(s);

	os_atomic_set_bool(&stream->active, true);
	os_atomic_set_bool(&stream->capturing, true);
	stream->total_bytes = 0;
	obs_output_begin_data_capture(stream->output, 0);

	return true;
}

static bool purge_front(struct ffmpeg_muxer *stream)
{
	struct encoder_packet pkt;
	bool keyframe;

	if (!stream->packets.size)
		return false;

	deque_pop_front(&stream->packets, &pkt, sizeof(pkt));

	keyframe = pkt.type == OBS_ENCODER_VIDEO && pkt.keyframe;

	if (keyframe)
		stream->keyframes--;

	if (!stream->packets.size) {
		stream->cur_size = 0;
		stream->cur_time = 0;
	} else {
		struct encoder_packet first;
		deque_peek_front(&stream->packets, &first, sizeof(first));
		stream->cur_time = first.dts_usec;
		stream->cur_size -= (int64_t)pkt.size;
	}

	obs_encoder_packet_release(&pkt);
	return keyframe;
}

static inline void purge(struct ffmpeg_muxer *stream)
{
	if (purge_front(stream)) {
		struct encoder_packet pkt;

		for (;;) {
			if (!stream->packets.size)
				return;
			deque_peek_front(&stream->packets, &pkt, sizeof(pkt));
			if (pkt.type == OBS_ENCODER_VIDEO && pkt.keyframe)
				return;

			purge_front(stream);
		}
	}
}

static inline void replay_buffer_purge(struct ffmpeg_muxer *stream, struct encoder_packet *pkt)
{
	if (stream->max_size) {
		if (!stream->packets.size || stream->keyframes <= 2)
			return;

		while ((stream->cur_size + (int64_t)pkt->size) > stream->max_size)
			purge(stream);
	}

	if (!stream->packets.size || stream->keyframes <= 2)
		return;

	while ((pkt->dts_usec - stream->cur_time) > stream->max_time)
		purge(stream);
}

static void insert_packet(mux_packets_t *packets, struct encoder_packet *packet, int64_t video_offset,
			  int64_t *audio_offsets, int64_t video_pts_offset, int64_t *audio_dts_offsets)
{
	struct encoder_packet pkt;
	size_t idx;

	obs_encoder_packet_ref(&pkt, packet);

	if (pkt.type == OBS_ENCODER_VIDEO) {
		pkt.dts_usec -= video_offset;
		pkt.dts -= video_pts_offset;
		pkt.pts -= video_pts_offset;
	} else {
		pkt.dts_usec -= audio_offsets[pkt.track_idx];
		pkt.dts -= audio_dts_offsets[pkt.track_idx];
		pkt.pts -= audio_dts_offsets[pkt.track_idx];
	}

	for (idx = packets->num; idx > 0; idx--) {
		struct encoder_packet *p = packets->array + (idx - 1);
		if (p->dts_usec < pkt.dts_usec)
			break;
	}

	da_insert(*packets, idx, &pkt);
}

static void *replay_buffer_mux_thread(void *data)
{
	struct ffmpeg_muxer *stream = data;
	bool error = false;

	start_pipe(stream, stream->path.array);

	if (!stream->pipe) {
		warn("Failed to create process pipe");
		error = true;
		goto error;
	}

	if (!send_headers(stream)) {
		warn("Could not write headers for file '%s'", stream->path.array);
		error = true;
		goto error;
	}

	for (size_t i = 0; i < stream->mux_packets.num; i++) {
		struct encoder_packet *pkt = &stream->mux_packets.array[i];
		if (!write_packet(stream, pkt)) {
			warn("Could not write packet for file '%s'", stream->path.array);
			error = true;
			goto error;
		}
		obs_encoder_packet_release(pkt);
	}

	info("Wrote replay buffer to '%s'", stream->path.array);

error:
	os_process_pipe_destroy(stream->pipe);
	stream->pipe = NULL;
	if (error) {
		for (size_t i = 0; i < stream->mux_packets.num; i++)
			obs_encoder_packet_release(&stream->mux_packets.array[i]);
	}
	da_free(stream->mux_packets);
	os_atomic_set_bool(&stream->muxing, false);

	if (!error) {
		calldata_t cd = {0};
		signal_handler_t *sh = obs_output_get_signal_handler(stream->output);
		signal_handler_signal(sh, "saved", &cd);
	}

	return NULL;
}

static void replay_buffer_save(struct ffmpeg_muxer *stream)
{
	const size_t size = sizeof(struct encoder_packet);
	size_t num_packets = stream->packets.size / size;

	da_reserve(stream->mux_packets, num_packets);

	/* ---------------------------- */
	/* reorder packets */

	bool found_video = false;
	bool found_audio[MAX_AUDIO_MIXES] = {0};
	int64_t video_offset = 0;
	int64_t video_pts_offset = 0;
	int64_t audio_offsets[MAX_AUDIO_MIXES] = {0};
	int64_t audio_dts_offsets[MAX_AUDIO_MIXES] = {0};

	for (size_t i = 0; i < num_packets; i++) {
		struct encoder_packet *pkt;
		pkt = deque_data(&stream->packets, i * size);

		if (pkt->type == OBS_ENCODER_VIDEO) {
			if (!found_video) {
				video_pts_offset = pkt->pts;
				video_offset = video_pts_offset * 1000000 / pkt->timebase_den;
				found_video = true;
			}
		} else {
			if (!found_audio[pkt->track_idx]) {
				found_audio[pkt->track_idx] = true;
				audio_offsets[pkt->track_idx] = pkt->dts_usec;
				audio_dts_offsets[pkt->track_idx] = pkt->dts;
			}
		}

		insert_packet(&stream->mux_packets, pkt, video_offset, audio_offsets, video_pts_offset,
			      audio_dts_offsets);
	}

	generate_filename(stream, &stream->path, true);

	os_atomic_set_bool(&stream->muxing, true);
	stream->mux_thread_joinable = pthread_create(&stream->mux_thread, NULL, replay_buffer_mux_thread, stream) == 0;
	if (!stream->mux_thread_joinable) {
		warn("Failed to create muxer thread");
		os_atomic_set_bool(&stream->muxing, false);
	}
}

static void deactivate_replay_buffer(struct ffmpeg_muxer *stream, int code)
{
	if (code) {
		obs_output_signal_stop(stream->output, code);
	} else if (stopping(stream)) {
		obs_output_end_data_capture(stream->output);
	}

	os_atomic_set_bool(&stream->active, false);
	os_atomic_set_bool(&stream->sent_headers, false);
	os_atomic_set_bool(&stream->stopping, false);
	replay_buffer_clear(stream);
}

static void replay_buffer_data(void *data, struct encoder_packet *packet)
{
	struct ffmpeg_muxer *stream = data;
	struct encoder_packet pkt;

	if (!active(stream))
		return;

	/* encoder failure */
	if (!packet) {
		deactivate_replay_buffer(stream, OBS_OUTPUT_ENCODE_ERROR);
		return;
	}

	if (stopping(stream)) {
		if (packet->sys_dts_usec >= stream->stop_ts) {
			deactivate_replay_buffer(stream, 0);
			return;
		}
	}

	obs_encoder_packet_ref(&pkt, packet);
	replay_buffer_purge(stream, &pkt);

	if (!stream->packets.size)
		stream->cur_time = pkt.dts_usec;
	stream->cur_size += pkt.size;

	deque_push_back(&stream->packets, packet, sizeof(*packet));

	if (packet->type == OBS_ENCODER_VIDEO && packet->keyframe)
		stream->keyframes++;

	if (stream->save_ts && packet->sys_dts_usec >= stream->save_ts) {
		if (os_atomic_load_bool(&stream->muxing))
			return;

		if (stream->mux_thread_joinable) {
			pthread_join(stream->mux_thread, NULL);
			stream->mux_thread_joinable = false;
		}

		stream->save_ts = 0;
		replay_buffer_save(stream);
	}
}

static void replay_buffer_defaults(obs_data_t *s)
{
	obs_data_set_default_int(s, "max_time_sec", 15);
	obs_data_set_default_int(s, "max_size_mb", 500);
	obs_data_set_default_string(s, "format", "%CCYY-%MM-%DD %hh-%mm-%ss");
	obs_data_set_default_string(s, "extension", "mp4");
	obs_data_set_default_bool(s, "allow_spaces", true);
}

struct obs_output_info replay_buffer = {
	.id = "replay_buffer",
	.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK | OBS_OUTPUT_CAN_PAUSE,
	.get_name = replay_buffer_getname,
	.create = replay_buffer_create,
	.destroy = replay_buffer_destroy,
	.start = replay_buffer_start,
	.stop = ffmpeg_mux_stop,
	.encoded_packet = replay_buffer_data,
	.get_total_bytes = ffmpeg_mux_total_bytes,
	.get_defaults = replay_buffer_defaults,
};
