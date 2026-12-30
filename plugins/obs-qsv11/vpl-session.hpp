#pragma once

#include "common_utils.h"

// Probe and encoder use the same dispatch filters. Configuration objects are
// owned by the loader, which must outlive the session and its descriptors.
class VplSession {
public:
	VplSession() = default;
	VplSession(const VplSession &) = delete;
	VplSession &operator=(const VplSession &) = delete;
	~VplSession() { close(); }

	mfxSession get() const { return session; }
	mfxLoader loader() const { return dispatcher; }

	mfxStatus open()
	{
		if (dispatcher)
			return MFX_ERR_UNDEFINED_BEHAVIOR;
		dispatcher = MFXLoad();
		if (!dispatcher)
			return MFX_ERR_NOT_INITIALIZED;
		const auto config = MFXCreateConfig(dispatcher);
		if (!config)
			return MFX_ERR_MEMORY_ALLOC;

		auto filter = [config](const char *name, mfxU32 value) {
			mfxVariant variant{};
			variant.Version.Version = MFX_VARIANT_VERSION;
			variant.Type = MFX_VARIANT_TYPE_U32;
			variant.Data.U32 = value;
			return MFXSetConfigFilterProperty(config, reinterpret_cast<const mfxU8 *>(name), variant);
		};
		if (filter("mfxImplDescription.Impl", MFX_IMPL_TYPE_HARDWARE) != MFX_ERR_NONE ||
		    filter("mfxImplDescription.VendorID", INTEL_VENDOR_ID) != MFX_ERR_NONE ||
		    filter("mfxImplDescription.AccelerationMode", MFX_ACCEL_MODE_VIA_D3D11) != MFX_ERR_NONE)
			return MFX_ERR_UNSUPPORTED;

		// The Windows plugin accepts a single physical Intel adapter.
		const auto status = MFXCreateSession(dispatcher, 0, &session);
		return status == MFX_ERR_NONE && !session ? MFX_ERR_NOT_INITIALIZED : status;
	}

	mfxStatus close()
	{
		const auto status = session ? MFXClose(session) : MFX_ERR_NONE;
		session = nullptr;
		if (dispatcher)
			MFXUnload(dispatcher);
		dispatcher = nullptr;
		return status;
	}

private:
	mfxLoader dispatcher = nullptr;
	mfxSession session = nullptr;
};
