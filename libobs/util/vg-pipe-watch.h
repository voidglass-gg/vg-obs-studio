/* Internal Windows binding between the exclusive video muxer and libobs. */
#pragma once
#include "pipe.h"

struct obs_output;
#ifdef VG_PIPE_INTERNAL
EXPORT
#endif
bool vg_watch_video_pipe(os_process_pipe_t *pipe, const struct obs_output *output);

#ifdef VG_PIPE_INTERNAL
bool vg_watch_attach(os_process_pipe_t *pipe, long epoch);
void vg_watch_cut(long epoch, uint64_t cut);
#endif
