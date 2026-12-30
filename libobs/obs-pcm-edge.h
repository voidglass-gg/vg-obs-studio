/* Private qualification witness. Track exact stereo-zero tails on both
 * sides of the AAC input queue without registering another mixer consumer.
 * Never retain sample values, allocate or log in the audio callback. */
#pragma once

#define VG_PCM_MAX_EDGES 64

struct vg_pcm_edge {
	uint64_t last_ns;
	uint64_t block_ns;
	uint64_t ordinal;
	int64_t pts;
	uint32_t offset;
};

struct vg_pcm_path {
	struct vg_pcm_edge edges[VG_PCM_MAX_EDGES];
	struct vg_pcm_edge last;
	uint64_t frames;
	uint32_t count;
	bool active;
	bool invalid;
};

struct vg_pcm_probe {
	struct vg_pcm_path mix;
	struct vg_pcm_path aac;
	long long generation;
};

static inline void vg_pcm_open(struct obs_encoder *encoder, const struct audio_convert_info *info)
{
	long long generation = obs_data_get_int(encoder->context.settings, "voidglass_pcm_witness_generation");
	if (generation <= 0 || info->format != AUDIO_FORMAT_FLOAT_PLANAR || info->speakers != SPEAKERS_STEREO ||
	    info->samples_per_sec != 48000 || encoder->samplerate != 48000 || encoder->planes != 2 ||
	    encoder->blocksize != sizeof(float) || !encoder->info.codec || strcmp(encoder->info.codec, "aac") != 0)
		return;
	encoder->pcm_probe = calloc(1, sizeof(*encoder->pcm_probe));
	if (encoder->pcm_probe)
		encoder->pcm_probe->generation = generation;
}

static inline void vg_pcm_block(struct obs_encoder *encoder, struct vg_pcm_path *path, uint8_t **data, uint32_t frames,
				uint64_t timestamp, int64_t pts)
{
	if (!frames || !data[0] || !data[1] || (pts < 0 && !timestamp)) {
		path->invalid = true;
		return;
	}
	const float *l = (const float *)data[0];
	const float *r = (const float *)data[1];
	uint32_t used = frames;
	while (used && l[used - 1] == 0.0f && r[used - 1] == 0.0f)
		used--;
	if (used) {
		uint32_t offset = used - 1;
		path->last.block_ns = timestamp;
		path->last.ordinal = path->frames + offset;
		path->last.offset = offset;
		path->last.pts = pts;
		path->last.last_ns = timestamp ? obs_pcm_sample_time(timestamp, offset, encoder->samplerate)
					       : obs_pcm_lookup(&encoder->pcm_clock, pts + offset, encoder->samplerate);
		path->active = true;
	} else if (path->active) {
		if (path->count < VG_PCM_MAX_EDGES)
			path->edges[path->count] = path->last;
		path->count++;
		path->active = false;
	}
	path->frames += frames;
}

static inline void vg_pcm_report(const struct vg_pcm_path *path, const char *stage, long long generation, size_t mix)
{
	/* A terminal block with signal is a right-censored observation. */
	blog(LOG_INFO,
	     "[VGPCM.end] generation=%lld mix=%zu stage=%s frames=%" PRIu64 " edges=%u invalid=%d active=%d lastNs=%" PRIu64,
	     generation, mix, stage, path->frames, path->count, (int)path->invalid, (int)path->active, path->last.last_ns);
	for (uint32_t i = 0; i < path->count && i < VG_PCM_MAX_EDGES; i++) {
		const struct vg_pcm_edge *edge = &path->edges[i];
		blog(LOG_INFO,
		     "[VGPCM.edge] generation=%lld mix=%zu stage=%s edge=%u ordinal=%" PRIu64 " blockNs=%" PRIu64
		     " pts=%" PRId64 " offset=%u lastNs=%" PRIu64,
		     generation, mix, stage, i, edge->ordinal, edge->block_ns, edge->pts, edge->offset, edge->last_ns);
	}
}

static inline void vg_pcm_close(struct obs_encoder *encoder)
{
	struct vg_pcm_probe *probe = encoder->pcm_probe;
	if (!probe)
		return;
	encoder->pcm_probe = NULL;
	vg_pcm_report(&probe->mix, "mix", probe->generation, encoder->mixer_idx);
	vg_pcm_report(&probe->aac, "aac", probe->generation, encoder->mixer_idx);
	free(probe);
}
