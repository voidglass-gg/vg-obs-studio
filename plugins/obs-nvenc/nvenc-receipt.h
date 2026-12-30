#pragma once

#include <obs.h>
#include <util/config-file.h>

#ifdef __cplusplus
extern "C" {
#endif

// Called only by the serialized module loader. The host owns the handoff files.
bool vg_nvenc_inventory(void);
config_t *vg_nvenc_lookup(const char *helper);
bool vg_nvenc_observed(config_t *config);
bool vg_nvenc_opened(obs_data_t *settings, const char *codec, const LUID *luid);

#ifdef __cplusplus
}
#endif
