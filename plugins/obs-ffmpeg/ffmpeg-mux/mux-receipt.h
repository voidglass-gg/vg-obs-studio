#pragma once

#include <stdio.h>
#include <libavformat/avformat.h>
#include "mux-proof.h"
#ifdef VG_NATIVE_TEMPORAL
#include "mux-geometry.h"
#endif

struct vg_mux_receipt {
	FILE *file;
	wchar_t *pending_path;
	wchar_t *final_path;
	uint64_t *last_ordinal;
	uint64_t accepted;
	uint64_t written;
	size_t pending_bytes;
	bool pcm_provenance;
	bool temporal_only;
	bool failed;
#ifdef VG_NATIVE_TEMPORAL
	struct vg_mux_geometry geometry;
#endif
};

bool vg_mux_receipt_open(struct vg_mux_receipt *receipt, AVFormatContext *output, const char *path);
bool vg_mux_receipt_attach(struct vg_mux_receipt *receipt, AVPacket *packet, const struct vg_mux_proof *identity);
bool vg_mux_receipt_attach_pcm(struct vg_mux_receipt *receipt, AVPacket *packet, const struct vg_mux_proof *identity,
			       const uint8_t *pcm, size_t pcm_size);
bool vg_mux_receipt_finish(struct vg_mux_receipt *receipt, bool media_closed);
