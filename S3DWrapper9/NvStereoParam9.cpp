// -----------------------------------------------------------------------------
// wiz3D: the 3D Vision stereo parameter texture of a DX9 game. See the header.
// -----------------------------------------------------------------------------
#include "StdAfx.h"
#include "NvStereoParam9.h"
#include "ProxyDevice9.h"
#include "Globals.h"

#include <d3dx9.h>
#include <atlbase.h>
#include <string.h>
#include <vector>

namespace wiz3d { namespace dx9 {

namespace {

// {6B1E2F4A-93C1-4D7E-8A52-1F3C770D5EA1}
const GUID NvStereoParam_GUID = { 0x6b1e2f4a, 0x93c1, 0x4d7e, { 0x8a, 0x52, 0x1f, 0x3c, 0x77, 0x0d, 0x5e, 0xa1 } };

// nvstereo.h's header, in the row after the image.
struct NvStereoImageHeader
{
	DWORD dwSignature;
	DWORD dwWidth;
	DWORD dwHeight;
	DWORD dwBPP;
	DWORD dwFlags;
};
const DWORD kNvStereoSignature = 0x4433564E; // "NV3D"

UINT BytesPerPixel(D3DFORMAT f)
{
	switch (f)
	{
	case D3DFMT_A32B32G32R32F:	return 16;
	case D3DFMT_G32R32F:
	case D3DFMT_A16B16G16R16F:	return 8;
	case D3DFMT_R32F:
	case D3DFMT_G16R16F:
	case D3DFMT_A8R8G8B8:
	case D3DFMT_X8R8G8B8:
	case D3DFMT_A8B8G8R8:
	case D3DFMT_X8B8G8R8:		return 4;
	case D3DFMT_R16F:			return 2;
	default:					return 0;
	}
}

const char* FormatName(D3DFORMAT f)
{
	switch (f)
	{
	case D3DFMT_A32B32G32R32F:	return "A32B32G32R32F";
	case D3DFMT_G32R32F:		return "G32R32F";
	case D3DFMT_A16B16G16R16F:	return "A16B16G16R16F";
	case D3DFMT_R32F:			return "R32F";
	case D3DFMT_G16R16F:		return "G16R16F";
	case D3DFMT_R16F:			return "R16F";
	case D3DFMT_A8R8G8B8:		return "A8R8G8B8";
	case D3DFMT_X8R8G8B8:		return "X8R8G8B8";
	case D3DFMT_A8B8G8R8:		return "A8B8G8R8";
	case D3DFMT_X8B8G8R8:		return "X8B8G8R8";
	default:					return "?";
	}
}

// Writes (sep, conv) into an eye's pixels in the texture's own format: one texel's x and y for a two- or four-channel
// float format, the first two texels for a one-channel one (nvstereo.h's R32F layout). False for a format that cannot
// hold them.
bool PutValues(D3DFORMAT f, UINT width, BYTE* pixels, float sep, float conv)
{
	switch (f)
	{
	case D3DFMT_A32B32G32R32F:
	case D3DFMT_G32R32F:
		((float*)pixels)[0] = sep;
		((float*)pixels)[1] = conv;
		return true;
	case D3DFMT_A16B16G16R16F:
	case D3DFMT_G16R16F:
		{
			const float v[2] = { sep, conv };
			D3DXFloat32To16Array((D3DXFLOAT16*)pixels, v, 2);
			return true;
		}
	case D3DFMT_R32F:
		if (width < 2) return false;
		((float*)pixels)[0] = sep;
		((float*)pixels)[1] = conv;
		return true;
	case D3DFMT_R16F:
		{
			if (width < 2) return false;
			const float v[2] = { sep, conv };
			D3DXFloat32To16Array((D3DXFLOAT16*)pixels, v, 2);
			return true;
		}
	default:
		return false;
	}
}

// The first two float values of an eye's pixels, for the log.
void GetValues(D3DFORMAT f, const BYTE* pixels, float& a, float& b)
{
	a = b = 0.0f;
	switch (f)
	{
	case D3DFMT_A32B32G32R32F:
	case D3DFMT_G32R32F:
	case D3DFMT_R32F:
		a = ((const float*)pixels)[0];
		b = ((const float*)pixels)[1];
		break;
	case D3DFMT_A16B16G16R16F:
	case D3DFMT_G16R16F:
	case D3DFMT_R16F:
		{
			float v[2];
			D3DXFloat16To32Array(v, (const D3DXFLOAT16*)pixels, 2);
			a = v[0];
			b = v[1];
		}
		break;
	default:
		break;
	}
}

// The parameter textures alive in the process: none in a game that does not use the protocol, which then pays nothing
// for the lookups on every texture bind (FindNvStereoParam).
volatile LONG g_liveParamTextures = 0;

} // namespace

// Lives as the texture's private data (D3DSPD_IUNKNOWN), so it and its D3DPOOL_DEFAULT objects go with the texture:
// nothing of it outlives a device Reset the game prepares for.
class NvStereoParamTexture : public IUnknown
{
public:
	NvStereoParamTexture(IDirect3DTexture9* pLeft, UINT w, UINT h, D3DFORMAT f, UINT bpp)
		: m_refs(1), m_pLeft(pLeft), m_width(w), m_height(h), m_format(f), m_bpp(bpp),
		  m_dirty(true), m_lastHave(false), m_writes(0)
	{
		m_eye[0].resize(w * h * bpp);
		m_eye[1].resize(w * h * bpp);
		m_lastSep[0] = m_lastSep[1] = m_lastConv[0] = m_lastConv[1] = 0.0f;
		InterlockedIncrement(&g_liveParamTextures);
	}
	~NvStereoParamTexture() { InterlockedDecrement(&g_liveParamTextures); }

	STDMETHODIMP QueryInterface(REFIID riid, void** ppv)
	{
		if (riid == IID_IUnknown) { *ppv = this; AddRef(); return S_OK; }
		*ppv = NULL;
		return E_NOINTERFACE;
	}
	STDMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&m_refs); }
	STDMETHODIMP_(ULONG) Release()
	{
		const ULONG r = InterlockedDecrement(&m_refs);
		if (r == 0) delete this;
		return r;
	}

	LONG							m_refs;
	IDirect3DTexture9*				m_pLeft;		// the game's texture: the left eye's (it owns this object)
	CComPtr<IDirect3DTexture9>		m_pRight;
	CComPtr<IDirect3DSurface9>		m_pUpload;		// both eyes' pixels side by side, for StretchRect
	UINT							m_width, m_height, m_bpp;
	D3DFORMAT						m_format;
	std::vector<BYTE>				m_eye[2];		// the game's own pixels of each eye, rows packed
	bool							m_dirty;		// the game uploaded since the last write
	bool							m_lastHave;
	float							m_lastSep[2], m_lastConv[2];
	unsigned						m_writes;
};

bool AnyNvStereoParam()
{
	return g_liveParamTextures != 0;
}

NvStereoParamTexture* FindNvStereoParam(IDirect3DBaseTexture9* pTexture)
{
	if (!pTexture || !g_liveParamTextures)
		return NULL;
	IUnknown* p = NULL;
	DWORD size = sizeof(p);
	if (FAILED(pTexture->GetPrivateData(NvStereoParam_GUID, &p, &size)) || !p)
		return NULL;
	p->Release(); // GetPrivateData AddRefs an IUnknown; the texture keeps it alive
	return static_cast<NvStereoParamTexture*>(p);
}

IDirect3DTexture9* NvStereoParamRight(NvStereoParamTexture* p)
{
	return p ? p->m_pRight.p : NULL;
}

bool NvStereoParamUpload(ProxyDevice9& dev, IDirect3DSurface9* pSource, IDirect3DSurface9* pDest,
						 HRESULT& hr, IDirect3DTexture9** ppTexture)
{
	*ppTexture = NULL;
	if (!pSource || !pDest || pSource == pDest)
		return false;
	D3DSURFACE_DESC sd, dd;
	if (FAILED(pSource->GetDesc(&sd)) || FAILED(pDest->GetDesc(&dd)))
		return false;
	// The protocol's shape: a small texture, a source twice its width and one row taller.
	if (dd.Width == 0 || dd.Height == 0 || dd.Width > 64 || dd.Height > 16 ||
		sd.Width != 2 * dd.Width || sd.Height != dd.Height + 1 || sd.Format != dd.Format)
		return false;
	const UINT bpp = BytesPerPixel(dd.Format);
	if (!bpp || bpp * sd.Width < sizeof(NvStereoImageHeader))
		return false;
	CComPtr<IDirect3DTexture9> pTex;
	if (FAILED(pDest->GetContainer(IID_IDirect3DTexture9, (void**)&pTex)) || !pTex)
		return false;

	D3DLOCKED_RECT lr;
	if (FAILED(pSource->LockRect(&lr, NULL, D3DLOCK_READONLY)))
		return false;
	const BYTE* bits = (const BYTE*)lr.pBits;
	NvStereoImageHeader header;
	memcpy(&header, bits + lr.Pitch * dd.Height, sizeof(header));
	if (header.dwSignature != kNvStereoSignature)
	{
		pSource->UnlockRect();
		return false;
	}

	NvStereoParamTexture* p = FindNvStereoParam(pTex);
	const bool bNew = p == NULL;
	if (bNew)
	{
		p = new NvStereoParamTexture(pTex, dd.Width, dd.Height, dd.Format, bpp);
		// The right eye's copy like the game's own; written, as both eyes are, by UpdateSurface from system memory,
		// which takes any default-pool texture where StretchRect needs a render target.
		HRESULT hrRight = dev.CreateTexture(dd.Width, dd.Height, 1, dd.Usage, dd.Format, D3DPOOL_DEFAULT,
			&p->m_pRight, NULL);
		HRESULT hrUpload = dev.CreateOffscreenPlainSurface(sd.Width, dd.Height, dd.Format, D3DPOOL_SYSTEMMEM,
			&p->m_pUpload, NULL);
		if (FAILED(hrRight) || FAILED(hrUpload) ||
			FAILED(pTex->SetPrivateData(NvStereoParam_GUID, p, sizeof(IUnknown*), D3DSPD_IUNKNOWN)))
		{
			D9Log("[wiz3D] 3D Vision stereo texture: could not give %ux%u %s a right eye (hr 0x%08lX, 0x%08lX)\n",
				dd.Width, dd.Height, FormatName(dd.Format), (unsigned long)hrRight, (unsigned long)hrUpload);
			p->Release();
			pSource->UnlockRect();
			return false;
		}
		p->Release(); // the texture holds it now
	}

	const UINT rowBytes = dd.Width * bpp;
	for (UINT y = 0; y < dd.Height; ++y)
	{
		memcpy(&p->m_eye[0][y * rowBytes], bits + y * lr.Pitch, rowBytes);
		memcpy(&p->m_eye[1][y * rowBytes], bits + y * lr.Pitch + rowBytes, rowBytes);
	}
	pSource->UnlockRect();
	p->m_dirty = true;

	if (bNew)
	{
		float l0, l1, r0, r1;
		GetValues(dd.Format, &p->m_eye[0][0], l0, l1);
		GetValues(dd.Format, &p->m_eye[1][0], r0, r1);
		D9Log("[wiz3D] 3D Vision stereo texture: %ux%u %s (header %lux%lu, %lu bpp); the game's texel 0: left (%g, %g), "
			"right (%g, %g). wiz3D writes each eye's from its own shift.\n",
			dd.Width, dd.Height, FormatName(dd.Format), header.dwWidth, header.dwHeight, header.dwBPP, l0, l1, r0, r1);
	}

	hr = S_OK;
	*ppTexture = pTex.Detach();
	return true;
}

void NvStereoParamWrite(ProxyDevice9& dev, NvStereoParamTexture* p, bool have, const float sep[2], const float conv[2])
{
	if (!p || !p->m_pRight || !p->m_pUpload)
		return;
	if (!p->m_dirty && have == p->m_lastHave &&
		(!have || (sep[0] == p->m_lastSep[0] && sep[1] == p->m_lastSep[1] &&
				   conv[0] == p->m_lastConv[0] && conv[1] == p->m_lastConv[1])))
		return;

	const UINT rowBytes = p->m_width * p->m_bpp;
	std::vector<BYTE> eye[2] = { p->m_eye[0], p->m_eye[1] };
	bool patched = have;
	if (have)
		for (int e = 0; e < 2; ++e)
			patched = PutValues(p->m_format, p->m_width, &eye[e][0], sep[e], conv[e]) && patched;

	D3DLOCKED_RECT lr;
	if (FAILED(p->m_pUpload->LockRect(&lr, NULL, 0)))
		return;
	BYTE* bits = (BYTE*)lr.pBits;
	for (UINT y = 0; y < p->m_height; ++y)
	{
		memcpy(bits + y * lr.Pitch, &eye[0][y * rowBytes], rowBytes);
		memcpy(bits + y * lr.Pitch + rowBytes, &eye[1][y * rowBytes], rowBytes);
	}
	p->m_pUpload->UnlockRect();

	CComPtr<IDirect3DSurface9> pLeftSurf, pRightSurf;
	p->m_pLeft->GetSurfaceLevel(0, &pLeftSurf);
	p->m_pRight->GetSurfaceLevel(0, &pRightSurf);
	const RECT leftHalf  = { 0, 0, (LONG)p->m_width, (LONG)p->m_height };
	const RECT rightHalf = { (LONG)p->m_width, 0, (LONG)(2 * p->m_width), (LONG)p->m_height };
	const POINT origin = { 0, 0 };
	HRESULT hrLeft = E_FAIL, hrRight = E_FAIL;
	if (pLeftSurf)  hrLeft  = dev.UpdateSurface(p->m_pUpload, &leftHalf,  pLeftSurf,  &origin);
	if (pRightSurf) hrRight = dev.UpdateSurface(p->m_pUpload, &rightHalf, pRightSurf, &origin);
	if ((FAILED(hrLeft) || FAILED(hrRight)) && p->m_writes < 8)
		D9Log("[wiz3D] 3D Vision stereo texture: UpdateSurface failed (left 0x%08lX, right 0x%08lX)\n",
			(unsigned long)hrLeft, (unsigned long)hrRight);

	if (p->m_writes < 8 || (have && !p->m_lastHave))
	{
		if (patched)
			D9Log("[wiz3D] 3D Vision stereo texture: wrote left (%g, %g), right (%g, %g)\n",
				sep[0], conv[0], sep[1], conv[1]);
		else
			D9Log("[wiz3D] 3D Vision stereo texture: split the game's own values per eye (%s)\n",
				have ? "its format cannot take wiz3D's" : "no scene projection seen yet");
	}
	++p->m_writes;
	p->m_dirty = false;
	p->m_lastHave = have;
	for (int e = 0; e < 2; ++e)
	{
		p->m_lastSep[e] = have ? sep[e] : 0.0f;
		p->m_lastConv[e] = have ? conv[e] : 0.0f;
	}
}

} } // namespace wiz3d::dx9
