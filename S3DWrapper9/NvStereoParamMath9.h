// -----------------------------------------------------------------------------
// wiz3D: the texel of a DX9 game's 3D Vision stereo parameter texture (NvStereoParam9.h), as pure math with no
// dependencies, so TestsPack\Dx9StereoPathTest includes it as is.
// -----------------------------------------------------------------------------
#pragma once

namespace wiz3d { namespace dx9 {

// NVIDIA's (separation, convergence) for the shift a vertex shader got: x += m31 * z + m41 * w on clip z = Q * w - Qn
// is (m31 * Q + m41) * (w - m31 * Qn / (m31 * Q + m41)). False for no shift.
inline bool NvStereoParamValues(float m31, float m41, float Q, float Qn, float& sep, float& conv)
{
	sep = m31 * Q + m41;
	if (!(sep == sep) || sep == 0.0f)
	{
		sep = conv = 0.0f;
		return false;
	}
	conv = m31 * Qn / sep;
	return conv == conv;
}

} } // namespace wiz3d::dx9
