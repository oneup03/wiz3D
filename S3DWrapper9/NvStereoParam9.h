// -----------------------------------------------------------------------------
// wiz3D: the 3D Vision stereo parameter texture of a DX9 game (nvstereo.h).
//
// A 3D Vision aware DX9 game (Fable III; any title built on NVIDIA's nvstereo.h)
// asks NvAPI for the eye separation and convergence, writes them into a lockable
// surface twice the width of a small texture (left eye's half, right eye's half)
// with an "NV3D" NvStereoImageHeader in one extra row, and StretchRects that
// surface into the texture. The NVIDIA driver splits the halves into the
// texture's per-eye copies; the game's shaders then read texel 0 as
// (separation, convergence) to undo the eye shift of positions they rebuild from
// depth: x_mono = x - sep * (1 - conv / W) in NDC. Deferred lights and shadows
// are where it shows.
//
// wiz3D did not know the protocol: the upload landed in one mono texture, the
// right eye read the left eye's values and de-shifted the wrong way. This module
// recognises the upload, gives the texture a right-eye copy that the pipeline
// binds for the right eye, and writes each eye's texel from the shift wiz3D
// actually applies (NvStereoParamValues), not the game's NvAPI numbers: on DX9's
// shader-only path the convergence wiz3D shifts with counts the game's near
// plane, not clip w, so the game's own values would be off by that factor.
// -----------------------------------------------------------------------------
#pragma once

#include <d3d9.h>
#include "NvStereoParamMath9.h"	// NvStereoParamValues: each eye's texel from the shift wiz3D applies

class ProxyDevice9;

namespace wiz3d { namespace dx9 {

class NvStereoParamTexture;

// The game's NV3D-signed StretchRect into a stereo parameter texture: handled (the
// caller returns hr) and *ppTexture set to that texture (AddRef'd) when it was one.
bool NvStereoParamUpload(ProxyDevice9& dev, IDirect3DSurface9* pSource, IDirect3DSurface9* pDest,
						 HRESULT& hr, IDirect3DTexture9** ppTexture);

// The texture's parameter data, or NULL for any other texture. Not AddRef'd: it lives
// as long as the texture. Free (no lookup) while no parameter texture exists.
NvStereoParamTexture* FindNvStereoParam(IDirect3DBaseTexture9* pTexture);

// A parameter texture exists in the process (the game uses the protocol).
bool AnyNvStereoParam();

// The right eye's copy (not AddRef'd).
IDirect3DTexture9* NvStereoParamRight(NvStereoParamTexture* p);

// Writes texel 0 of each eye as (sep[eye], conv[eye]) when they differ from the last
// write (have = false: the game's own values, unchanged).
void NvStereoParamWrite(ProxyDevice9& dev, NvStereoParamTexture* p, bool have, const float sep[2], const float conv[2]);

} } // namespace wiz3d::dx9
