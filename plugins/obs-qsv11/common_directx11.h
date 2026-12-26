#pragma once

#include "common_utils.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <atlbase.h>

#define DEVICE_MGR_TYPE MFX_HANDLE_D3D11_DEVICE

// =================================================================
// DirectX functionality required to manage D3D surfaces
//

// Reject a missing, replaced or ambiguous Intel device, including on reuse.
mfxStatus CreateHWDevice(uint64_t expected_luid, mfxHDL *deviceHandle);
bool MatchesIntelDevice(mfxSession session, mfxHDL handle, uint64_t expected_luid);
void CleanupHWDevice();
