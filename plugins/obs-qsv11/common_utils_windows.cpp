#include "common_utils.h"
#include "probe-inventory.hpp"
#include "vpl-session.hpp"
#include "common_directx11.h"

#include <memory>

#include <util/windows/device-enum.h>
#include <util/config-file.h>
#include <util/platform.h>
#include <util/pipe.h>
#include <util/dstr.h>

#include <intrin.h>
#include <inttypes.h>
#include <obs-module.h>

/* =======================================================
 * Windows implementation of OS-specific utility functions
 */

mfxStatus Initialize(mfxVersion ver, mfxSession *pSession, mfxFrameAllocator *pmfxAllocator, mfxHDL *deviceHandle,
		     bool bCreateSharedHandles, enum qsv_codec codec, void **data)
{
	UNUSED_PARAMETER(ver);
	UNUSED_PARAMETER(bCreateSharedHandles);
	if (!pSession || !pmfxAllocator || !deviceHandle || !data) {
		return MFX_ERR_NULL_PTR;
	}
	if (adapter_index >= adapter_count) {
		return MFX_ERR_NOT_FOUND;
	}

	const auto &card = adapters[adapter_index];
	if (!card.is_intel || !card.luid || (codec == QSV_CODEC_AV1 && !card.supports_av1) ||
	    (codec == QSV_CODEC_HEVC && !card.supports_hevc)) {
		return MFX_ERR_UNSUPPORTED;
	}

	auto owner = std::make_unique<VplSession>();
	auto sts = owner->open();
	if (sts != MFX_ERR_NONE) {
		return sts;
	}
	const auto session = owner->get();

	if (!*deviceHandle) {
		sts = CreateHWDevice(card.luid, deviceHandle);
		if (sts != MFX_ERR_NONE) {
			return sts;
		}
	}
	sts = MFXVideoCORE_SetHandle(session, DEVICE_MGR_TYPE, *deviceHandle);
	if (sts != MFX_ERR_NONE) {
		return sts;
	}
	if (!MatchesIntelDevice(session, *deviceHandle, card.luid)) {
		return MFX_ERR_DEVICE_FAILED;
	}

	pmfxAllocator->pthis = session;
	pmfxAllocator->Alloc = simple_alloc;
	pmfxAllocator->Free = simple_free;
	pmfxAllocator->Lock = simple_lock;
	pmfxAllocator->Unlock = simple_unlock;
	pmfxAllocator->GetHDL = simple_gethdl;
	sts = MFXVideoCORE_SetFrameAllocator(session, pmfxAllocator);
	if (sts != MFX_ERR_NONE) {
		return sts;
	}

	*pSession = session;
	*data = owner.release();
	return MFX_ERR_NONE;
}

void Release()
{
	CleanupHWDevice();
}

void ReleaseSessionData(void *data)
{
	std::unique_ptr<VplSession> owner(static_cast<VplSession *>(data));
	if (owner && owner->close() != MFX_ERR_NONE) {
		blog(LOG_WARNING, "QSV session close failed");
	}
}

void mfxGetTime(mfxTime *timestamp)
{
	QueryPerformanceCounter(timestamp);
}

double TimeDiffMsec(mfxTime tfinish, mfxTime tstart)
{
	static LARGE_INTEGER tFreq = {0};

	if (!tFreq.QuadPart) {
		QueryPerformanceFrequency(&tFreq);
	}

	double freq = (double)tFreq.QuadPart;
	return 1000.0 * ((double)tfinish.QuadPart - (double)tstart.QuadPart) / freq;
}

void util_cpuid(int cpuinfo[4], int flags)
{
	return __cpuid(cpuinfo, flags);
}

static bool enum_luids(void *param, uint32_t idx, uint64_t luid)
{
	auto &inventory = *static_cast<probe_inventory *>(param);
	if (idx != inventory.count || idx >= MAX_ADAPTERS || !luid) {
		inventory.valid = false;
		return false;
	}
	inventory.luids[inventory.count++] = luid;
	return true;
}

void check_adapters(struct adapter_info *adapters, size_t *adapter_count)
{
	const auto capacity = *adapter_count;
	*adapter_count = 0;
	probe_inventory inventory;
	enum_graphics_device_luids(enum_luids, &inventory);
	if (!inventory.valid || !inventory.count || inventory.count > capacity) {
		return;
	}

	char *test_exe = os_get_executable_path_ptr("obs-qsv-test.exe");
	struct dstr cmd = {0};
	struct dstr caps_str = {0};
	config_t *config = nullptr;
	const char *error = nullptr;
	size_t config_adapter_count;
	bool invalid = false;

	dstr_init_move_array(&cmd, test_exe);
	dstr_insert_ch(&cmd, 0, '\"');
	dstr_cat(&cmd, "\"");
	for (size_t i = 0; i < inventory.count; ++i) {
		dstr_catf(&cmd, " %" PRIx64, inventory.luids[i]);
	}

	auto *pp = os_process_pipe_create(cmd.array, "r");
	dstr_free(&cmd);
	if (!pp) {
		blog(LOG_WARNING, "Failed to launch the QSV test process");
		return;
	}

	for (;;) {
		char data[2048];
		size_t len = os_process_pipe_read(pp, (uint8_t *)data, sizeof(data));
		if (!len) {
			break;
		}

		// Keep draining even if the bounded INI is invalid.
		if (caps_str.len + len > 16384 || memchr(data, 0, len)) {
			invalid = true;
		}
		if (!invalid) {
			dstr_ncat(&caps_str, data, len);
		}
	}
	const int status = os_process_pipe_destroy(pp);

	if (invalid || dstr_is_empty(&caps_str) || config_open_string(&config, caps_str.array) != CONFIG_SUCCESS) {
		blog(LOG_WARNING, "Invalid QSV probe response (exit %d)", status);
		goto fail;
	}

	error = config_get_string(config, "error", "string");
	if (error || status != 0) {
		blog(LOG_WARNING, "Error querying QSV support (exit %d): %s", status, error ? error : "probe failed");
		goto fail;
	}

	config_adapter_count = config_num_sections(config);
	if (!read_adapters(config, inventory, adapters)) {
		blog(LOG_WARNING, "Incomplete or ambiguous QSV adapter list");
		goto fail;
	}
	*adapter_count = config_adapter_count;

fail:
	config_close(config);
	dstr_free(&caps_str);
}
