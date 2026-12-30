// Smoke host for the plugin only. Run a fresh process for every observation.
#include <windows.h>
#include <obs.h>
#include <cstdio>

int main()
{
	if (!obs_startup("en-US", "data/cache/obs", nullptr))
		return 1;
	obs_module_t *module = nullptr;
	const bool loaded = obs_open_module(&module, "obs-nvenc.dll", "data/obs-nvenc") == MODULE_SUCCESS &&
			    obs_init_module(module);
	char status[32]{}, path[32]{}, codecs[32]{};
	GetEnvironmentVariableA("VG_NVENC_PROBE_STATUS", status, sizeof(status));
	GetEnvironmentVariableA("VG_NVENC_PROBE_PATH", path, sizeof(path));
	GetEnvironmentVariableA("VG_NVENC_PROBE_CODECS", codecs, sizeof(codecs));
	printf("probe status=%s path=%s codecs=%s\n", status, path, codecs);
	const bool available = loaded && obs_get_encoder_codec("obs_nvenc_h264_soft");
	obs_shutdown();
	return available ? 0 : 2;
}
