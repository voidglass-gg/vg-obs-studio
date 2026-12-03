#pragma once
#include <libavformat/avformat.h>
#include "native-index.h"

/* Synchronous physical AVIO owner. The recording process writes to the
 * isolated mux helper through its existing pipe. All methods run serially. */
struct vg_media_guard;
int vg_guard_open(struct vg_media_guard **owner, AVFormatContext *, const char *path);
void vg_guard_begin_trailer(struct vg_media_guard *);
int vg_guard_close_writer(struct vg_media_guard *, struct vg_seal_media *facts);
const char *vg_guard_index_failure(const struct vg_media_guard *);
void vg_guard_release(struct vg_media_guard *);
