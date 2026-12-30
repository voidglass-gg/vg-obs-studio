#pragma once

#include <obs-module.h>
#include <obs-hotkey.h>
#include <util/deque.h>
#include <util/darray.h>
#include <util/dstr.h>
#include <util/pipe.h>
#include <util/platform.h>
#include <util/threading.h>

typedef DARRAY(struct encoder_packet) mux_packets_t;

#ifdef _WIN32
#include "ffmpeg-mux/mux-terminal.h"
struct temporal_cursor {
	obs_encoder_t *encoder;
	uint64_t cursor, emitted;
	bool declared, begun, unavailable, pcm_pool_missing;
};
#endif

struct ffmpeg_muxer {
	obs_output_t *output;
	os_process_pipe_t *pipe;
	int64_t stop_ts;
	int64_t vg_pcm_cut_us;
	uint64_t vg_file_cut_ns;
	bool vg_file_profile;
	uint64_t total_bytes;
	bool sent_headers;
	volatile bool active;
	volatile bool capturing;
	volatile bool stopping;
	struct dstr path;
	struct dstr printable_path;
	struct dstr muxer_settings;
	struct dstr stream_key;

	/* replay buffer and split file */
	int64_t cur_size;
	int64_t cur_time;
	int64_t max_size;
	int64_t max_time;

	/* replay buffer */
	int64_t save_ts;
	int keyframes;
	obs_hotkey_id hotkey;
	volatile bool muxing;
	mux_packets_t mux_packets;

	/* split file */
	bool found_video;
	bool found_audio[MAX_AUDIO_MIXES];
	int64_t video_pts_offset;
	int64_t audio_dts_offsets[MAX_AUDIO_MIXES];
	bool split_file_ready;
	volatile bool manual_split;
	volatile bool vg_drain_aborted;

	/* these are accessed both by replay buffer and by HLS */
	pthread_t mux_thread;
	bool mux_thread_joinable;
	struct deque packets;

	/* HLS only */
	int keyint_sec;
	pthread_mutex_t write_mutex;
	os_sem_t *write_sem;
	os_event_t *stop_event;
	bool is_hls;
	int dropped_frames;
	int min_priority;
	int64_t last_dts_usec;

	bool is_network;
	bool audio_only;
	bool split_file;
	bool allow_overwrite;
#ifdef _WIN32
	os_process_args_t *prepared_args;
	void *file_opened_event;
	char *file_opened_event_name;
	struct dstr voidglass_log_context;
	struct dstr helper_error;
	pthread_t stderr_thread;
	bool stderr_thread_started;
	bool helper_closed_file;
	pthread_mutex_t observer_mutex;
	bool exclusive_started;
	bool mux_identity_enabled;
	bool association_receipt;
	bool proof_diagnostics;
	uint64_t association_packets;
	uint64_t temporal_frequency;
	bool temporal_only;
	bool temporal_unbound;
	bool measure_temporal;
	void *terminal_ack, *terminal_commit;
	volatile long receipt_gate;
	bool terminal_seen, terminal_fault, terminal_fenced, terminal_media_ok, terminal_for_stop;
	char terminal_text[VG_TERMINAL_TEXT + 1];
	void (*terminal_observer)(void *, const char *);
	uint64_t temporal_reads, temporal_busy, temporal_bytes, temporal_copy_ticks;
	uint64_t temporal_pipe_calls, temporal_pipe_ticks, temporal_pipe_max;
	struct temporal_cursor temporal_tracks[1 + MAX_AUDIO_MIXES];
	uint8_t proof_session[16];
	uint8_t proof_epoch[16];
	uint32_t proof_output;
	uint32_t proof_generation;
	void (*packet_observer)(void *, const struct encoder_packet *);
	void *packet_observer_data;
#endif
};

bool stopping(struct ffmpeg_muxer *stream);
bool active(struct ffmpeg_muxer *stream);
void start_pipe(struct ffmpeg_muxer *stream, const char *path);
bool write_packet(struct ffmpeg_muxer *stream, struct encoder_packet *packet);
bool send_headers(struct ffmpeg_muxer *stream);
int deactivate(struct ffmpeg_muxer *stream, int code);
void ffmpeg_mux_stop(void *data, uint64_t ts);
uint64_t ffmpeg_mux_total_bytes(void *data);
