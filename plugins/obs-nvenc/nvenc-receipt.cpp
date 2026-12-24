// Private handoff for VoidGlass. OBS normally probes *all* CUDA devices and
// merges their maxima. Only the single-device case is safe to cache as a
// per-adapter observation. Never serialize the helper's runtime telemetry.
#include <windows.h>
#include <bcrypt.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <jansson.h>
#include <ffnvcodec/nvEncodeAPI.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "nvenc-receipt.h"

namespace {
using Microsoft::WRL::ComPtr;
using std::string;
using std::to_string;
using std::filesystem::path;
using Json = std::unique_ptr<json_t, decltype(&json_decref)>;
using Config = std::unique_ptr<config_t, decltype(&config_close)>;

struct Adapter {
	string pci, driver, luid;
};

// Written once at module load, read-only while encoders are alive.
std::vector<Adapter> adapters;
string environment;

void require(bool ok, const char *reason)
{
	if (!ok)
		throw std::runtime_error(reason);
}

string luid_string(const LUID &id)
{
	return to_string(id.HighPart) + "." + to_string(id.LowPart);
}

std::vector<Adapter> inventory()
{
	std::vector<Adapter> result;
	ComPtr<IDXGIFactory1> factory;
	require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "dxgi");
	for (UINT i = 0;; ++i) {
		ComPtr<IDXGIAdapter1> gpu;
		const HRESULT hr = factory->EnumAdapters1(i, &gpu);
		if (hr == DXGI_ERROR_NOT_FOUND)
			break;
		DXGI_ADAPTER_DESC1 d{};
		require(SUCCEEDED(hr) && SUCCEEDED(gpu->GetDesc1(&d)), "enumeration");
		if (d.VendorId != 0x10de || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
			continue;
		LARGE_INTEGER driver{};
		require(SUCCEEDED(gpu->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver)) && driver.QuadPart,
			"driver");
		char pci[64];
		snprintf(pci, sizeof(pci), "%04x:%04x:%08x:%02x", d.VendorId, d.DeviceId, d.SubSysId, d.Revision);
		result.push_back({pci, to_string(driver.QuadPart), luid_string(d.AdapterLuid)});
	}
	return result;
}

string sha256(const string &bytes)
{
	unsigned char digest[32];
	require(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, (PUCHAR)bytes.data(), (ULONG)bytes.size(), digest,
			   sizeof(digest)) == 0,
		"sha256");
	string value;
	for (auto b : digest) {
		constexpr char hex[] = "0123456789abcdef";
		value += hex[b >> 4];
		value += hex[b & 15];
	}
	return value;
}

path handoff(const wchar_t *name)
{
	wchar_t value[32768];
	DWORD n = GetEnvironmentVariableW(name, value, _countof(value));
	require(n < _countof(value), "handoff-path");
	return n ? path(value) : path();
}

string read_bytes(const path &file, std::streamoff limit)
{
	std::ifstream stream(file, std::ios::binary | std::ios::ate);
	const std::streamoff size = stream.tellg();
	require(size > 0 && size <= limit, "file-size");
	string bytes(size_t(size), '\0');
	require(stream.seekg(0).read(bytes.data(), size).good(), "file-read");
	return bytes;
}

path library(const wchar_t *name)
{
	wchar_t file[32768];
	auto dll = GetModuleHandleW(name);
	DWORD n = dll ? GetModuleFileNameW(dll, file, _countof(file))
		      : SearchPathW(nullptr, name, nullptr, _countof(file), file, nullptr);
	require(n && n < _countof(file), "library");
	return path(file);
}

string fingerprint(const char *helper)
{
	OSVERSIONINFOW os{sizeof(os)};
	auto version = (LONG(WINAPI *)(OSVERSIONINFOW *))GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
	DWORD ubr = 0, size = sizeof(ubr);
	require(version && !version(&os) &&
			RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR",
				     RRF_RT_REG_DWORD, nullptr, &ubr, &size) == ERROR_SUCCESS,
		"windows");
	const auto &gpu = adapters.at(0);
	string key = "1\nobs-nvenc-test\n" + gpu.pci + "\n" + gpu.driver + "\n" + to_string(os.dwMajorVersion) + "." +
		     to_string(os.dwMinorVersion) + "." + to_string(os.dwBuildNumber) + "." + to_string(ubr);
	// The receipt covers the NVIDIA producer, not unrelated graphics modules.
	require(helper && *helper, "helper-path");
	for (auto &file : {library(L"obs-nvenc.dll"), std::filesystem::u8path(helper), library(L"obs.dll"),
			   library(L"nvcuda.dll"), library(L"nvEncodeAPI64.dll"), library(L"nvml.dll")})
		key += "\n" + sha256(read_bytes(file, 64 << 20));
	return sha256(key);
}

string field(config_t *config, const char *section, const char *name)
{
	const char *value = config_get_string(config, section, name);
	require(value && *value, name);
	return value;
}

int number(const string &s, int max_value)
{
	int n = 0;
	auto end = s.data() + s.size();
	auto parsed = std::from_chars(s.data(), end, n);
	require(parsed.ec == std::errc{} && parsed.ptr == end && n >= 0 && n <= max_value && to_string(n) == s,
		"invalid-number");
	return n;
}

struct Evidence {
	string caps;
	bool codecs[3]{};

	// Reconstruct from the exact list of fields consumed by this version.
	// Missing fields cannot silently become a zero or an unsupported codec.
	explicit Evidence(config_t *config)
	{
		caps = "[general]\nnvenc_supported=true\nnvenc_devices=1\ncuda_devices=1\n";
		for (auto name : {"driver_ver", "cuda_ver", "nvenc_ver"}) {
			string s = field(config, "general", name);
			auto dot = s.find('.');
			require(dot != string::npos && number(s.substr(0, dot), 99999) > 0, "version");
			// NVML preserves leading zeroes in driver versions such as 576.02.
			const auto minor = s.substr(dot + 1);
			require(!minor.empty() && minor.size() <= 5 && minor.find_first_not_of("0123456789") == string::npos,
				"version");
			caps += string(name) + "=" + s + "\n";
		}
		int index = 0;
		for (auto section : {"h264", "hevc", "av1"}) {
			caps += string("[") + section + "]\n";
			auto take = [&](const char *name, int max_value = 1) {
				string s = field(config, section, name);
				caps += string(name) + "=" + s + "\n";
				return number(s, max_value);
			};
			const bool supported = take("codec_supported") != 0;
			codecs[index++] = supported;
			if (!supported)
				continue;
			take("bframes", 64);
			take("bref", 255);
			require(take("engines", 255) && take("max_width", 65536) && take("max_height", 65536),
				"limits");
			for (auto name : {"dynamic_bitrate", "lookahead", "lossless", "temporal_aq", "10bit", "yuv_444"})
				take(name);
#if NVENCAPI_MAJOR_VERSION > 12 || NVENCAPI_MINOR_VERSION >= 2
			take("temporal_filter", 255);
			take("lookahead_level", 255);
			take("uhq");
#endif
#if NVENCAPI_MAJOR_VERSION >= 13
			take("yuv_422");
#endif
		}
		require(codecs[0] || codecs[1] || codecs[2], "empty-codec-list");
	}

	string digest(int64_t at) const
	{
		const auto &gpu = adapters.at(0);
		string raw = "1\nobs-nvenc-test\nverified\n" + gpu.pci + "\n" + gpu.driver + "\n" + environment + "\n" +
			     to_string(at) + "\n";
		for (bool flag : codecs)
			raw += flag ? "true\n" : "false\n";
		return sha256(raw + caps);
	}

	Json receipt(int64_t at) const
	{
		const auto &gpu = adapters.at(0);
		return Json(json_pack("{s:i,s:s,s:s,s:s,s:s,s:s,s:I,s:b,s:b,s:b,s:s,s:s}", "schema", 1, "producer",
				      "obs-nvenc-test", "status", "verified", "adapter", gpu.pci.c_str(), "driver",
				      gpu.driver.c_str(), "environment", environment.c_str(), "observedAt", (json_int_t)at,
				      "h264", codecs[0], "hevc", codecs[1], "av1", codecs[2], "caps", caps.c_str(),
				      "digest", digest(at).c_str()),
			    json_decref);
	}
};

int64_t now_ms()
{
	using namespace std::chrono;
	return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// Private process output only. Worker owns durable publication and generations.
void emit(json_t *receipt)
{
	const path file = handoff(L"VG_NVENC_RECEIPT_OUT");
	if (file.empty())
		return;
	require(receipt != nullptr, "json-pack");
	size_t n = json_dumpb(receipt, nullptr, 0, JSON_COMPACT);
	require(n && n <= 16384, "json-size");
	string bytes(n, '\0');
	require(json_dumpb(receipt, bytes.data(), bytes.size(), JSON_COMPACT) == n, "json-write");
	HANDLE dst = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	require(dst != INVALID_HANDLE_VALUE, "output-path");
	DWORD written = 0;
	BOOL ok = WriteFile(dst, bytes.data(), (DWORD)n, &written, nullptr);
	CloseHandle(dst);
	require(ok && written == n, "output-write");
}

string value(json_t *receipt, const char *name)
{
	const char *s = json_string_value(json_object_get(receipt, name));
	require(s != nullptr, name);
	return s;
}
} // namespace

bool vg_nvenc_inventory(void)
{
	SetEnvironmentVariableW(L"VG_NVENC_PROBE_STATUS", L"unavailable");
	environment.clear();
	try {
		adapters = inventory();
		if (adapters.empty()) {
			SetEnvironmentVariableW(L"VG_NVENC_PROBE_STATUS", L"absent");
			blog(LOG_INFO, "[VGStartup] nvenc_absent reason=no-nvidia-adapter");
			return false;
		}
		return true;
	} catch (const std::exception &e) {
		blog(LOG_WARNING, "[VGStartup] nvenc_unavailable reason=%s", e.what());
		return false;
	}
}

config_t *vg_nvenc_lookup(const char *helper)
{
	try {
		const path file = handoff(L"VG_NVENC_RECEIPT_IN");
		require(!file.empty() || !handoff(L"VG_NVENC_RECEIPT_OUT").empty(), "legacy");
		require(adapters.size() == 1, "ambiguous");
		environment = fingerprint(helper);
		require(!file.empty(), "absent");
		const string raw = read_bytes(file, 16384);
		Json receipt(json_loadb(raw.data(), raw.size(), JSON_REJECT_DUPLICATES, nullptr), json_decref);
		auto *j = receipt.get();
		require(json_is_object(j) && json_integer_value(json_object_get(j, "schema")) == 1 &&
				value(j, "producer") == "obs-nvenc-test" && value(j, "status") == "verified",
			"schema");
		const auto &gpu = adapters.at(0);
		require(value(j, "adapter") == gpu.pci, "adapter");
		require(value(j, "driver") == gpu.driver, "driver");
		require(value(j, "environment") == environment, "environment");
		const auto at = json_integer_value(json_object_get(j, "observedAt"));
		const auto now = now_ms();
		require(at <= now && at >= now - 7LL * 86400000, "expired");
		config_t *config = nullptr;
		require(config_open_string(&config, value(j, "caps").c_str()) == 0, "config");
		Config owner(config, config_close);
		Evidence facts(config);
		require(json_equal(j, facts.receipt(at).get()), "inconsistent");
		emit(j);
		blog(LOG_INFO, "[VGStartup] nvenc_hit adapter=%s luid=%s digest=%s", gpu.pci.c_str(), gpu.luid.c_str(),
		     facts.digest(at).c_str());
		return owner.release();
	} catch (const std::exception &e) {
		blog(LOG_INFO, "[VGStartup] nvenc_rejected reason=%s", e.what());
		return nullptr;
	}
}

bool vg_nvenc_observed(config_t *config)
{
	try {
		const int devices = number(field(config, "general", "cuda_devices"), 128);
		require(devices == (int)adapters.size() &&
				number(field(config, "general", "nvenc_devices"), 128) == devices,
			"partial-inventory");
		auto remaining = inventory();
		require(remaining.size() == adapters.size(), "changed-inventory");
		for (int i = 0; i < devices; ++i) {
			auto luid = field(config, ("device." + to_string(i)).c_str(), "luid");
			auto found = std::find_if(remaining.begin(), remaining.end(),
						  [&](const Adapter &a) { return a.luid == luid; });
			require(found != remaining.end() &&
					std::any_of(adapters.begin(), adapters.end(), [&](const Adapter &a) {
						return a.luid == luid && a.pci == found->pci && a.driver == found->driver;
					}),
				"changed-device");
			remaining.erase(found);
		}
		Evidence facts(config);
		if (!environment.empty() && devices == 1) {
			const auto at = now_ms();
			emit(facts.receipt(at).get());
			blog(LOG_INFO, "[VGStartup] nvenc_observed adapter=%s digest=%s", adapters.front().pci.c_str(),
			     facts.digest(at).c_str());
		}
		return true;
	} catch (const std::exception &e) {
		blog(LOG_WARNING, "[VGStartup] nvenc_unavailable reason=%s", e.what());
		return false;
	}
}

bool vg_nvenc_opened(obs_data_t *settings, const char *codec, const LUID *luid)
{
	try {
		auto id = luid_string(*luid);
		for (const auto &gpu : inventory()) {
			if (gpu.luid != id)
				continue;
			require(std::any_of(adapters.begin(), adapters.end(),
					    [&](const Adapter &a) {
						    return a.luid == id && a.pci == gpu.pci && a.driver == gpu.driver;
					    }),
				"changed-device");
			obs_data_set_string(settings, "vg_device_luid", id.c_str());
			obs_data_set_string(settings, "vg_adapter", gpu.pci.c_str());
			obs_data_set_string(settings, "vg_codec", codec);
			blog(LOG_INFO, "[VGStartup] nvenc_opened adapter=%s luid=%s codec=%s", gpu.pci.c_str(), id.c_str(),
			     codec);
			return true;
		}
	} catch (const std::exception &e) {
		blog(LOG_WARNING, "[VGStartup] nvenc_rejected reason=%s", e.what());
	}
	return false;
}
