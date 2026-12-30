// Link only these dispatcher doubles. No driver, libobs or D3D11 device.
#include "../vpl-session.hpp"
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace {
enum class Failure { none, load, config, filter, create, missing, warning, close };
Failure failure{};
std::string calls;
int token;

void check(bool valid, const char *reason)
{
	if (!valid)
		throw std::runtime_error(reason);
}
} // namespace

mfxLoader MFX_CDECL MFXLoad()
{
	calls += 'L';
	return failure == Failure::load ? nullptr : reinterpret_cast<mfxLoader>(&token);
}

mfxConfig MFX_CDECL MFXCreateConfig(mfxLoader loader)
{
	calls += loader ? 'C' : '?';
	return failure == Failure::config ? nullptr : reinterpret_cast<mfxConfig>(&token);
}

mfxStatus MFX_CDECL MFXSetConfigFilterProperty(mfxConfig config, const mfxU8 *key, mfxVariant value)
{
	if (!config || !key || value.Type != MFX_VARIANT_TYPE_U32 || value.Version.Version != MFX_VARIANT_VERSION)
		return MFX_ERR_INVALID_VIDEO_PARAM;
	const auto name = reinterpret_cast<const char *>(key);
	if (!strcmp(name, "mfxImplDescription.Impl") && value.Data.U32 == MFX_IMPL_TYPE_HARDWARE)
		calls += 'H';
	else if (!strcmp(name, "mfxImplDescription.VendorID") && value.Data.U32 == INTEL_VENDOR_ID)
		calls += 'I';
	else if (!strcmp(name, "mfxImplDescription.AccelerationMode") && value.Data.U32 == MFX_ACCEL_MODE_VIA_D3D11)
		calls += 'D';
	else
		return MFX_ERR_INVALID_VIDEO_PARAM;
	return failure == Failure::filter ? MFX_ERR_UNSUPPORTED : MFX_ERR_NONE;
}

mfxStatus MFX_CDECL MFXCreateSession(mfxLoader loader, mfxU32 index, mfxSession *out)
{
	if (!loader || index || !out)
		return MFX_ERR_INVALID_HANDLE;
	calls += 'S';
	if (failure == Failure::create)
		return MFX_ERR_NOT_FOUND;
	if (failure != Failure::missing)
		*out = reinterpret_cast<mfxSession>(&token);
	return failure == Failure::warning ? MFX_WRN_PARTIAL_ACCELERATION : MFX_ERR_NONE;
}

mfxStatus MFX_CDECL MFXClose(mfxSession session)
{
	calls += session == reinterpret_cast<mfxSession>(&token) ? 'X' : '?';
	return failure == Failure::close ? MFX_ERR_DEVICE_FAILED : MFX_ERR_NONE;
}

void MFX_CDECL MFXUnload(mfxLoader loader)
{
	calls += loader == reinterpret_cast<mfxLoader>(&token) ? 'U' : '?';
}

static void run(Failure mode, mfxStatus expected, const char *order)
{
	failure = mode;
	calls.clear();
	{
		VplSession owner;
		check(owner.open() == expected, "wrong open status");
		if (expected == MFX_ERR_NONE) {
			check(owner.get() && owner.loader(), "incomplete owner");
			check(owner.open() != MFX_ERR_NONE, "replaced a live session");
			const auto closed = owner.close();
			check(closed == (mode == Failure::close ? MFX_ERR_DEVICE_FAILED : MFX_ERR_NONE), "wrong close status");
			check(!owner.get() && !owner.loader() && owner.close() == MFX_ERR_NONE, "non-idempotent close");
		}
	}
	check(calls == order, "incorrect cleanup order or count");
	printf("PASS mode %d sequence %s\n", int(mode), order);
}

int main()
try {
	run(Failure::none, MFX_ERR_NONE, "LCHIDSXU");
	run(Failure::load, MFX_ERR_NOT_INITIALIZED, "L");
	run(Failure::config, MFX_ERR_MEMORY_ALLOC, "LCU");
	run(Failure::filter, MFX_ERR_UNSUPPORTED, "LCHU");
	run(Failure::create, MFX_ERR_NOT_FOUND, "LCHIDSU");
	run(Failure::missing, MFX_ERR_NOT_INITIALIZED, "LCHIDSU");
	run(Failure::warning, MFX_WRN_PARTIAL_ACCELERATION, "LCHIDSXU");
	run(Failure::close, MFX_ERR_NONE, "LCHIDSXU");
	return 0;
} catch (const std::exception &error) {
	fprintf(stderr, "FAIL %s (%s)\n", error.what(), calls.c_str());
	return 1;
}
