/* Private bridge between the graph, its clock and connected encoders. */
#pragma once

#include "media-io/audio-io.h"

bool audio_callback(void *, uint64_t, uint64_t, uint64_t *, uint32_t, struct audio_output_data *);
bool vg_audio_tick(audio_t *, uint64_t origin, uint64_t start, uint64_t end);
bool vg_audio_emit(audio_t *, uint64_t end, uint64_t start, uint32_t frames);
bool vg_audio_eof(audio_t *);
bool vg_encoder_eof(audio_output_callback_t, void *);
void vg_interleave_eof(long epoch);
void vg_audio_only_eof(long epoch, uint64_t cut, bool failed);
