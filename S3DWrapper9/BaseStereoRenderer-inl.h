#pragma once

#include "CommandDumper.h"

#ifndef OUTPUT_LIBRARY

template <VIEWINDEX view>
void CBaseStereoRenderer::SetStereoTextures()
{
	INSIDE;
	HRESULT hResult = S_OK;
	DWORD PSStereoTexturesMask = m_PSPipelineData.m_StereoTexturesMask & m_PSPipelineData.m_CurrentShaderData.textures;
	if (PSStereoTexturesMask)
	{
		m_bUsedStereoTextures = true;
		DWORD CurrentMask = 1;
		for (DWORD stage = 0; stage < m_PSPipelineData.m_MaxTextures; stage++) 
		{
			if (PSStereoTexturesMask & CurrentMask)
			{
				// A 3D Vision stereo parameter texture: its texels follow this frame's separation and convergence. The
				// right eye draws first, so both views check (the write is skipped when nothing changed).
				if (wiz3d::dx9::NvStereoParamTexture* p = wiz3d::dx9::FindNvStereoParam(m_PSPipelineData.m_Texture[stage].m_pLeft))
					RefreshNvStereoParam(p);
				NSCALL(m_Direct3DDevice.SetTexture(stage, m_PSPipelineData.m_Texture[stage].GetViewTex<view>()));
			}
			CurrentMask <<= 1;
		}
	}
	DWORD VSStereoTexturesMask = m_VSPipelineData.m_StereoTexturesMask & m_VSPipelineData.m_CurrentShaderData.textures;
	if (VSStereoTexturesMask)
	{
		m_bUsedStereoTextures = true;
		DWORD CurrentMask = 1;
		for (DWORD stage = 0; stage < m_VSPipelineData.m_MaxTextures; stage++) 
		{
			if (VSStereoTexturesMask & CurrentMask)
			{
				NSCALL(m_Direct3DDevice.SetTexture(D3DDMAPSAMPLER + stage, m_VSPipelineData.m_Texture[stage].GetViewTex<view>()));
			}
			CurrentMask <<= 1;
		}
	}
}

template <VIEWINDEX view>
HRESULT CBaseStereoRenderer::ModifyVSMatricesWVP()
{
	HRESULT hResult = S_OK;
	const MONO_CAMERA& camera = m_StereoCamera.GetCamera(view);
	const float dC = GetShaderConvergenceDelta();
	const float positionM31 = m_CurrentMeshMultiplier * (camera.TransformBeforeViewport._31 + dC * camera.TransformBeforeViewport_dC31);
	const float positionM41 = m_CurrentMeshMultiplier * (camera.TransformBeforeViewport._41 + dC * camera.TransformBeforeViewport_dC41);
	if (view == VIEWINDEX_RIGHT && IsRightViewUnmodified())
		return hResult; // skip constant modification

	auto& data = m_VSPipelineData.m_CurrentShaderData.matricesData;
	// The first matrix's projection, for the matrices that take their depth from it (<DepthFromMatrix0>): clip z as
	// Q * w - Qn, from its z and w as functions of the vertex.
	float Q = 1.0f, Qn = 0.0f;
	if (data.matrixSize > 1)
	{
		const D3DXMATRIX& m0 = (D3DXMATRIX&)*GetVSMatrix(0);
		float zf[4], wf[4];
		if (data.matrix[0].matrixIsTransposed)
		{
			zf[0] = m0._31; zf[1] = m0._32; zf[2] = m0._33; zf[3] = m0._34;
			wf[0] = m0._41; wf[1] = m0._42; wf[2] = m0._43; wf[3] = m0._44;
		}
		else
		{
			zf[0] = m0._13; zf[1] = m0._23; zf[2] = m0._33; zf[3] = m0._43;
			wf[0] = m0._14; wf[1] = m0._24; wf[2] = m0._34; wf[3] = m0._44;
		}
		const float ww = wf[0] * wf[0] + wf[1] * wf[1] + wf[2] * wf[2];
		if (ww > 0.0f)
		{
			Q = (zf[0] * wf[0] + zf[1] * wf[1] + zf[2] * wf[2]) / ww;
			Qn = Q * wf[3] - zf[3];
		}
	}
	for (DWORD i = 0; i < data.matrixSize; i++)
	{
		D3DXMATRIX &curShaderMatrix = (D3DXMATRIX&)*GetVSMatrix(i);
		// The profile's <ShiftScale>: a matrix into texture space takes half the position's shift.
		// A scale that is not positive is one a path left unset: the position's whole shift.
		const float scale = data.matrix[i].shiftScale > 0.0f ? data.matrix[i].shiftScale : 1.0f;
		const float m31 = positionM31 * scale;
		const float m41 = positionM41 * scale;
		if (i > 0 && data.matrix[i].depthFromMatrix0)
		{
			// x += m31 * z + m41 * w with z = Q * w - Qn: (m31 * Q + m41) times w, less m31 * Qn on the constant term.
			const float kw = m31 * Q + m41, k1 = m31 * Qn;
			if (data.matrix[i].matrixIsTransposed)
			{
				float stereoMatrix[4];
				stereoMatrix[0] = curShaderMatrix._11 + kw * curShaderMatrix._41;
				stereoMatrix[1] = curShaderMatrix._12 + kw * curShaderMatrix._42;
				stereoMatrix[2] = curShaderMatrix._13 + kw * curShaderMatrix._43;
				stereoMatrix[3] = curShaderMatrix._14 + kw * curShaderMatrix._44 - k1;
				hResult = m_Direct3DDevice.SetVertexShaderConstantF(data.matrix[i].matrixRegister, stereoMatrix, 1);
			}
			else
			{
				D3DXMATRIX stereoMatrix = curShaderMatrix;
				stereoMatrix._11 += kw * stereoMatrix._14;
				stereoMatrix._21 += kw * stereoMatrix._24;
				stereoMatrix._31 += kw * stereoMatrix._34;
				stereoMatrix._41 += kw * stereoMatrix._44 - k1;
				hResult = m_Direct3DDevice.SetVertexShaderConstantF(data.matrix[i].matrixRegister, stereoMatrix, 4);
			}
			continue;
		}
		if(data.matrix[i].matrixIsTransposed)
		{
			float stereoMatrix[4];
			stereoMatrix[0] = curShaderMatrix._11 + m31*curShaderMatrix._31 + m41*curShaderMatrix._41;
			stereoMatrix[1] = curShaderMatrix._12 + m31*curShaderMatrix._32 + m41*curShaderMatrix._42;
			stereoMatrix[2] = curShaderMatrix._13 + m31*curShaderMatrix._33 + m41*curShaderMatrix._43;
			stereoMatrix[3] = curShaderMatrix._14 + m31*curShaderMatrix._34 + m41*curShaderMatrix._44;
			hResult = m_Direct3DDevice.SetVertexShaderConstantF(data.matrix[i].matrixRegister, stereoMatrix, 1);

			DEBUG_TRACE3(_T("%s VS Modified matrix (transposed):\n"), GetViewString(view));
			DEBUG_TRACE3(
				_T("%12.7f %12.7f %12.7f %12.7f\n")
				_T("%12.7f %12.7f %12.7f %12.7f\n")
				_T("%12.7f %12.7f %12.7f %12.7f\n")
				_T("%12.7f %12.7f %12.7f %12.7f\n"),
				stereoMatrix[0], curShaderMatrix._21, curShaderMatrix._31, curShaderMatrix._41,
				stereoMatrix[1], curShaderMatrix._22, curShaderMatrix._32, curShaderMatrix._42,
				stereoMatrix[2], curShaderMatrix._23, curShaderMatrix._33, curShaderMatrix._43,
				stereoMatrix[3], curShaderMatrix._24, curShaderMatrix._34, curShaderMatrix._44 );
		}
		else
		{
			D3DXMATRIX stereoMatrix = curShaderMatrix;
			if (gInfo.GameSpecific == 1 && abs(curShaderMatrix._23) < 0.00001f ) 
			{
				DEBUG_TRACE3(_T("Mirror's Edge magic\n"));
				stereoMatrix._13 = stereoMatrix._14;
				stereoMatrix._23 = stereoMatrix._24;
				stereoMatrix._33 = stereoMatrix._34;
				stereoMatrix._43 = stereoMatrix._44 - 10.0f;
			}
			stereoMatrix._11 += m31*stereoMatrix._13 + m41*stereoMatrix._14;
			stereoMatrix._21 += m31*stereoMatrix._23 + m41*stereoMatrix._24;
			stereoMatrix._31 += m31*stereoMatrix._33 + m41*stereoMatrix._34;
			stereoMatrix._41 += m31*stereoMatrix._43 + m41*stereoMatrix._44;
			hResult = m_Direct3DDevice.SetVertexShaderConstantF(data.matrix[i].matrixRegister, stereoMatrix, 4);

			DEBUG_TRACE3(_T("%s VS Modified matrix (non transposed):\n"), GetViewString(view));
			TraceMatrix(&stereoMatrix);
		}
	}
	return hResult;
}

template <VIEWINDEX view>
HRESULT CBaseStereoRenderer::ModifyVSMatricesP()
{
	HRESULT hResult = S_OK;
	if (view == VIEWINDEX_RIGHT && IsRightViewUnmodified())
		return hResult; // skip constant modification

	// The shader's matrix is a projection: its own terms (Dx9AB from its own x scale and w sign), as for the fixed
	// pipeline, give x += e * (w - C) in its clip space.
	const float e = m_CurrentMeshMultiplier * m_StereoCamera.GetCamera(view).Separation;
	const float C = m_StereoConvergence + GetShaderConvergenceDelta();
	auto& data = m_VSPipelineData.m_CurrentShaderData.matricesData;
	for (DWORD i = 0; i < data.matrixSize; i++)
	{
		D3DXMATRIX &curShaderMatrix = (D3DXMATRIX&)*GetVSMatrix(i);
		const bool bTransposed = data.matrix[i].matrixIsTransposed != 0;
		float m31 = 0.0f, m41 = 0.0f;
		if (curShaderMatrix._11 != 0.0f)
			wiz3d::stereo::Dx9AB(e, C, curShaderMatrix._11, bTransposed ? curShaderMatrix._43 : curShaderMatrix._34, m31, m41);
		if(bTransposed)
		{
			D3DXMATRIX stereoMatrix = curShaderMatrix;
			stereoMatrix._13 += m31 * stereoMatrix._11;
			stereoMatrix._23 += m31 * stereoMatrix._21;
			stereoMatrix._33 += m31 * stereoMatrix._31;
			stereoMatrix._43 += m31 * stereoMatrix._41;
			stereoMatrix._14 += m41 * stereoMatrix._11;
			stereoMatrix._24 += m41 * stereoMatrix._21;
			stereoMatrix._34 += m41 * stereoMatrix._31;
			stereoMatrix._44 += m41 * stereoMatrix._41;
			hResult = m_Direct3DDevice.SetVertexShaderConstantF(data.matrix[i].matrixRegister, stereoMatrix, 4);

			DEBUG_TRACE3(_T("%s VS Modified matrix (transposed):\n"), GetViewString(view));
			TraceMatrix(&stereoMatrix, true);
		}
		else
		{
			D3DXMATRIX stereoMatrix = curShaderMatrix;
			stereoMatrix._31 += m31 * stereoMatrix._11;
			stereoMatrix._32 += m31 * stereoMatrix._12;
			stereoMatrix._33 += m31 * stereoMatrix._13;
			stereoMatrix._34 += m31 * stereoMatrix._14;
			stereoMatrix._41 += m41 * stereoMatrix._11;
			stereoMatrix._42 += m41 * stereoMatrix._12;
			stereoMatrix._43 += m41 * stereoMatrix._13;
			stereoMatrix._44 += m41 * stereoMatrix._14;
			hResult = m_Direct3DDevice.SetVertexShaderConstantF(data.matrix[i].matrixRegister, stereoMatrix, 4);

			DEBUG_TRACE3(_T("%s VS Modified matrix (non transposed):\n"), GetViewString(view));
			TraceMatrix(&stereoMatrix);
		}
	}
	return hResult;
}

template <VIEWINDEX view>
HRESULT CBaseStereoRenderer::SetModifiedShaderConstants()
{
	HRESULT hResult = S_OK;
	const MONO_CAMERA& camera = m_StereoCamera.GetCamera(view);
	const float dC = GetShaderConvergenceDelta();
	if (m_VSPipelineData.m_CurrentShaderData.shiftByW)
	{
		// The profile's ShiftByW: x += c.x * (w - c.y) on the shader's own w, with the separation and convergence of
		// the scene's shift in NVIDIA's terms (a 3D Vision aware game's screen-space labels sit at their w's depth).
		m_bNvStyleShiftUsed = true;
		float sep = 0.0f, conv = 0.0f;
		if (!NvStyleShift(view, sep, conv))
		{
			sep = camera.Separation;
			conv = m_StereoConvergence;
		}
		// .z: the profile's MaxW, beyond which the draw is not shifted (none: a w no draw reaches).
		const ShaderProfileData* pProfile = m_VSPipelineData.m_pProfile;
		const float maxW = pProfile && pProfile->m_ShiftByWMax > 0.0f ? pProfile->m_ShiftByWMax : 3.0e38f;
		FLOAT vector[4] = { sep * m_CurrentMeshMultiplier, conv, maxW, m_StereoZNear };
		hResult = m_Direct3DDevice.SetVertexShaderConstantF(m_VSPipelineData.m_CurrentShaderData.dp4VectorRegister, vector, 1);
	}
	else if (gInfo.VertexShaderModificationMethod < 2)
	{
		float m31 = m_CurrentMeshMultiplier * (camera.TransformBeforeViewport._31 + dC * camera.TransformBeforeViewport_dC31);
		float m41 = m_CurrentMeshMultiplier * (camera.TransformBeforeViewport._41 + dC * camera.TransformBeforeViewport_dC41);
		FLOAT shiftVector[4] = {1, 0, m31, m41};
		hResult = m_Direct3DDevice.SetVertexShaderConstantF(m_VSPipelineData.m_CurrentShaderData.dp4VectorRegister, shiftVector, 1);
		if (m_VSPipelineData.m_CurrentShaderData.ZNearRegister != 65535)
		{
			FLOAT ZNearVector[4] = {0.0f, 0.0f, 0.0f, m_StereoZNear};
			hResult = m_Direct3DDevice.SetVertexShaderConstantF(m_VSPipelineData.m_CurrentShaderData.ZNearRegister, ZNearVector , 1);
		}
	}
	else
	{
		// The injected code is x += c.x * (w - c.y): e and C as they are.
		FLOAT vector[4] = {camera.Separation * m_CurrentMeshMultiplier, m_StereoConvergence + dC, 0.0f, m_StereoZNear};
		hResult = m_Direct3DDevice.SetVertexShaderConstantF(m_VSPipelineData.m_CurrentShaderData.dp4VectorRegister, vector, 1);
	}
	return hResult;
}

template <VIEWINDEX view>
void CBaseStereoRenderer::SetViewStages()
{
	HRESULT hResult = S_OK;

	m_CurrentView = view;

	if (!DEBUG_SKIP_SET_STEREO_RENDERTARGET)
		SetStereoRenderTarget<view>();

	if (GINFO_CLEARBEFOREEVERYDRAW)
	{
		HRESULT hResult = S_OK;
		//if (m_DepthStencil.pLeftSurf)
		//{
		//	hResult = m_pDirect3DDevice.Clear(0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0x00000000, 1.0f, 0);
		//	if (FAILED(hResult))
		//		hResult = m_pDirect3DDevice.Clear(0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0x00000000, 1.0f, 0);
		//} else
		hResult = m_Direct3DDevice.Clear(0, NULL, D3DCLEAR_TARGET, 0x00000000, 1.0f, 0);	
	}

	// The scene projection a 3D Vision stereo parameter texture's texels are written with (NvStereoParam9.h): a stereo
	// draw over the whole of the game's back buffer (the viewport compared here: m_bFullSizeViewport is cleared by any
	// SetViewport). The right eye draws first. Only in a game that uses the texture or a ShiftByW shader.
	if (view == VIEWINDEX_RIGHT && m_bRenderInStereo && m_Pipeline == Shader &&
		(m_bNvStyleShiftUsed || wiz3d::dx9::AnyNvStereoParam()) &&
		m_ViewPort.X == 0 && m_ViewPort.Y == 0 &&
		(LONG)m_ViewPort.Width == GetBaseSC()->m_BackBufferSizeBeforeScaling.cx &&
		(LONG)m_ViewPort.Height == GetBaseSC()->m_BackBufferSizeBeforeScaling.cy &&
		m_VSPipelineData.m_CurrentShaderData.matricesData.matrixSize > 0)
		NoteNvParamProjection((const D3DXMATRIX&)*GetVSMatrix(0),
			m_VSPipelineData.m_CurrentShaderData.matricesData.matrix[0].matrixIsTransposed != 0);

	if (!DEBUG_SKIP_SET_STEREO_TEXTURES)
		SetStereoTextures<view>();

	if (m_bRenderInStereo)
	{
		if (m_Pipeline == Shader)
		{
			if (m_VSPipelineData.m_CurrentShaderData.stereoShader == NULL)
			{
				if (gInfo.CheckOnlyProjectionMatrix && m_bOnlyProjectionMatrix)
					hResult = ModifyVSMatricesP<view>();
				else
					hResult = ModifyVSMatricesWVP<view>();
			}
			else
				hResult = SetModifiedShaderConstants<view>();
		}
		else if (m_Pipeline == Fixed && !(view == VIEWINDEX_RIGHT && gInfo.SeparationMode == 2))
		{
			//--- multiply non-transposed matrix ---
			const MONO_CAMERA& camera = m_StereoCamera.GetCamera(view);
			const float dC = GetShaderConvergenceDelta();
			if (m_CurrentMeshMultiplier == 1.0f && dC == 0.0f)
			{
				hResult = m_Direct3DDevice.SetTransform( D3DTS_PROJECTION, &camera.ProjectionMatrix );
			}
			else
			{
				// Replace the camera's FPA and FPB with this draw's: the multiplier on e, its own convergence.
				D3DXMATRIX stereoMatrix = camera.ProjectionMatrix;
				AddStereoTerms(stereoMatrix, (m_CurrentMeshMultiplier - 1.0f) * camera.FPA,
					m_CurrentMeshMultiplier * (camera.FPB + dC * camera.FPdBdC) - camera.FPB);
				hResult = m_Direct3DDevice.SetTransform( D3DTS_PROJECTION, &stereoMatrix );
			}
		}
		else if (m_Pipeline == RHWEmul) 
		{		
			const float* pMatrix = &m_StereoCamera.GetCamera(view).TransformAfterViewportVS._11;
			hResult = m_Direct3DDevice.SetVertexShaderConstantF(250, pMatrix, 1);
			const float* pMonoMatrix = &m_TransformAfterViewportVSMono._11;
			//hResult = m_pDirect3DDevice->SetVertexShaderConstantF(251, pMonoMatrix, 4);
			hResult = m_Direct3DDevice.SetVertexShaderConstantF(251, pMonoMatrix, 3);
		}
	}

	if(m_bRenderInStereoPS)
	{
		float m31 = m_CurrentPSMultiplier * m_StereoCamera.GetCamera(view).TransformBeforeViewport._31;
		float m41 = m_CurrentPSMultiplier * m_StereoCamera.GetCamera(view).TransformBeforeViewport._41;
		auto& data = m_PSPipelineData.m_CurrentShaderData.matricesData;
		for (DWORD i = 0; i < 1 /*data.matrixSize*/; i++)
		{
			D3DXMATRIX stereoMatrix = m_PSMatrix;
			if(data.matrix[i].matrixIsTransposed)
			{
				stereoMatrix._13 -= m31*m_PSMatrix._11;
				stereoMatrix._23 -= m31*m_PSMatrix._21;
				stereoMatrix._33 -= m31*m_PSMatrix._31;
				stereoMatrix._43 -= m31*m_PSMatrix._41;
				stereoMatrix._14 -= m41*m_PSMatrix._11;
				stereoMatrix._24 -= m41*m_PSMatrix._21;
				stereoMatrix._34 -= m41*m_PSMatrix._31;
				stereoMatrix._44 -= m41*m_PSMatrix._41;
				DEBUG_TRACE3(_T("%s PS modified matrix (transposed):\n"), GetViewString(view));
				TraceMatrix(&stereoMatrix, true);
			}
			else
			{
				stereoMatrix._31 -= m31*m_PSMatrix._11;
				stereoMatrix._32 -= m31*m_PSMatrix._12;
				stereoMatrix._33 -= m31*m_PSMatrix._13;
				stereoMatrix._34 -= m31*m_PSMatrix._14;
				stereoMatrix._41 -= m41*m_PSMatrix._11;
				stereoMatrix._42 -= m41*m_PSMatrix._12;
				stereoMatrix._43 -= m41*m_PSMatrix._13;
				stereoMatrix._44 -= m41*m_PSMatrix._14;
				DEBUG_TRACE3(_T("%s PS modified matrix (non transposed):\n"), GetViewString(view));
				TraceMatrix(&stereoMatrix, false);
			}
			hResult = m_Direct3DDevice.SetPixelShaderConstantF(data.matrix[i].matrixRegister, stereoMatrix, 4);
		}
	}
}

template <typename T, typename Q>
void CBaseStereoRenderer::DumpPipelineTextures( ShaderPipelineData<T, Q>& pipelineData, BOOL bRenderTo2RT, const TCHAR* prefix  )
{
	for(UINT Stage = 0; Stage < pipelineData.m_MaxTextures; Stage++)
	{
		TexData& texData = pipelineData.m_Texture[Stage];
		if(texData.m_pLeft && pipelineData.IsTextureUsed(Stage))
		{
			DWORD samplerIndex = pipelineData.TexToSamplerIndex(Stage);
			const ResourceCRCMultiplier* pCRCMultiplier = pipelineData.m_TextureCRCMultiplier[Stage];
			DumpPipelineTexture(texData, bRenderTo2RT, prefix, samplerIndex, pCRCMultiplier);
		}
	}
}

template <typename T, typename Q>
HRESULT CBaseStereoRenderer::CRCTextureCheck( ShaderPipelineData<T, Q>& pipelineData, DWORD Sampler, IDirect3DBaseTexture9 * pBaseTexture )
{
	HRESULT hResult = S_OK;
	bool bCalculateForAll = 
#ifdef ZLOG_ALLOW_TRACING
		(zlog::GetSeverity() == zlog::SV_FLOOD);
#else
		false;
#endif
	if(pBaseTexture && !DEBUG_SKIP_CRC_CHECK && (!g_ProfileData.TextureCRCMultiplier.empty() || bCalculateForAll))
	{
		const ResourceCRCMultiplier *pCRCMultiplier = GetCRCMultiplier(pBaseTexture);
		if (bCalculateForAll && pCRCMultiplier != NULL && pCRCMultiplier->first == 0) 
			pCRCMultiplier = NULL;
		if (pCRCMultiplier != NULL)
			pipelineData.m_TextureCRCMultiplier[Sampler] = pCRCMultiplier;
		else
		{
			CComQIPtr<IDirect3DTexture9> pTexture(pBaseTexture);
			CComPtr<IDirect3DSurface9> pSurface;
			if (pTexture)
			{
				pTexture->GetSurfaceLevel(0, &pSurface);
				if (pSurface)
					pipelineData.m_TextureCRCMultiplier[Sampler] = CRCTextureFromSurfaceCheck(pSurface, NULL, pTexture);
			} else
			{
				CComQIPtr<IDirect3DCubeTexture9> pCubeTexture(pBaseTexture);
				if (pCubeTexture)
				{
					pCubeTexture->GetCubeMapSurface(D3DCUBEMAP_FACE_POSITIVE_X, 0, &pSurface);
					if (pSurface)
						pipelineData.m_TextureCRCMultiplier[Sampler] = CRCTextureFromSurfaceCheck(pSurface, NULL, pCubeTexture);
				}
			}
			if (!pSurface)
			{
				ResourceCRCMultiplier pair;
				pair.first = 0;
				pipelineData.m_TextureCRCMultiplier[Sampler] = SetCRCMultiplier(pBaseTexture, &pair);
			}
		}
	}
	else
		pipelineData.m_TextureCRCMultiplier[Sampler] = NULL;
	return hResult;
}

inline UINT	CBaseStereoRenderer::GetCorrectSwapChainIndex(UINT iSwapChain)
{
	if (m_bTwoWindows)
		return (iSwapChain <=0 ? 0 : iSwapChain + 1);
	else
		return iSwapChain;
}

MIDL_INTERFACE("CEACF920-7530-4481-90B3-D4BB1F35BB1F")
IInfo: public IUnknown
{
	ResourceCRCMultiplier m_CRCMultiplier;
public:
	inline void Set(const ResourceCRCMultiplier *info) { m_CRCMultiplier = *info; };
	inline const ResourceCRCMultiplier* Get() { return &m_CRCMultiplier; };
};

class CInfo: 
	public IInfo,
	public CComObjectRoot,
	public CComCoClass<CInfo>
{
public:
	BEGIN_COM_MAP(CInfo)
		COM_INTERFACE_ENTRY(IInfo)
	END_COM_MAP()
};

inline const ResourceCRCMultiplier* CBaseStereoRenderer::SetCRCMultiplier(IDirect3DResource9 *pInterface, const ResourceCRCMultiplier *pCRCMultiplier)
{
	if (pInterface) 
	{
		CComPtr<IInfo> pInfo;
		CInfo::CreateInstance(&pInfo);
		pInfo->Set(pCRCMultiplier);
		pInterface->SetPrivateData(__uuidof(IInfo), pInfo, sizeof(IUnknown *), D3DSPD_IUNKNOWN);
		return pInfo->Get();
	}
	return NULL;
}

inline const ResourceCRCMultiplier * CBaseStereoRenderer::GetCRCMultiplier(IDirect3DResource9 *pInterface)
{
	if (pInterface) 
	{
		CComPtr<IInfo> pInfo;
		DWORD size = sizeof(IUnknown *);
		pInterface->GetPrivateData(__uuidof(IInfo), (void *)&pInfo, &size); 
		if (pInfo)
			return pInfo->Get();
	}
	return NULL;
}

inline  bool CBaseStereoRenderer::IsStereoRender()
{
	DEBUG_TRACE3(_T("\tUsed stereo textures: %d\n"), m_bUsedStereoTextures);
	DEBUG_TRACE3(_T("\tUsed stereo DS: %d\n"), m_DepthStencil.GetType() == Stereo);
	if (m_bRenderInStereo)
		return true;
	else if (m_bUsedStereoTextures)
		return true;
	else 
		return m_DepthStencil.GetType() == Stereo;
}

inline  bool CBaseStereoRenderer::ShadowFormat( D3DFORMAT Format ) { 
	if (Format == D3DFMT_R32F/* || Format == D3DFMT_R16F*/)
	{
		m_nRenderTargetR32FTextureCounter++;
		return gInfo.CreateOneComponentRTInMono != 0; 
	}
	else
		return false;
}

inline  bool CBaseStereoRenderer::RenderToRight() 
{ 
	if (m_Input.StereoActive)
		return true;
	else
	{
		switch(gInfo.RenderToRightInMono)
		{
		case 0:
			return false;
		case 1:
			return RenderToTextures();
		default:
			return true;
		}
	}
}

inline bool CBaseStereoRenderer::NeedDumpMeshes( UINT PrimitiveCount, D3DPRIMITIVETYPE PrimitiveType )
{
#ifndef FINAL_RELEASE
	if (DO_RTDUMP && gInfo.DumpMeshes && m_bRenderInStereo) {
		return (PrimitiveType == D3DPT_TRIANGLEFAN || PrimitiveType == D3DPT_TRIANGLESTRIP || PrimitiveType == D3DPT_TRIANGLELIST)
			&& PrimitiveCount <= 300 // skip big meshes
			;
	} else
#endif
	return false;
}

inline bool CBaseStereoRenderer::IsSquareSize( UINT Width, UINT Height, BOOL CreateBigInStereo )
{
	if (Width == Height)
	{
		// if square backbuffer and equal to size
		if (GetBaseSC()->m_BackBufferSizeBeforeScaling.cx == GetBaseSC()->m_BackBufferSizeBeforeScaling.cy && Width == (UINT)GetBaseSC()->m_BackBufferSizeBeforeScaling.cx)
			return false;
		if (CreateBigInStereo && (Width >= (UINT)GetBaseSC()->m_BackBufferSizeBeforeScaling.cx && Height >= (UINT)GetBaseSC()->m_BackBufferSizeBeforeScaling.cy))
			return false;
		return true;
	}
	return false;
}

inline bool CBaseStereoRenderer::IsLessThanBB( UINT Width, UINT Height )
{
	if ((Width != Height) && ((Width + 5) < (UINT)GetBaseSC()->m_BackBufferSizeBeforeScaling.cx && (Height + 5) < (UINT)GetBaseSC()->m_BackBufferSizeBeforeScaling.cy))
	{
		float aRT = (1.0f * Width / Height);
		float aBB = (1.0f * GetBaseSC()->m_BackBufferSizeBeforeScaling.cx / GetBaseSC()->m_BackBufferSizeBeforeScaling.cy);
		float f = abs(aRT - aBB);
		if (f >= 0.01f)
		{
			DEBUG_TRACE1(_T("\tAspect RT=%f (aspect BB=%f, diff = %f)\n"), aRT, aBB, f);
			return true;
		}
	}
	return false;
}

inline CONST TCHAR* CBaseStereoRenderer::GetModeString()
{
	return m_bRenderInStereo ? _T("Stereo") : _T("Mono");
}

inline CONST TCHAR* CBaseStereoRenderer::GetViewString( VIEWINDEX view )
{
	return view != VIEWINDEX_RIGHT ? _T("Left") : _T("Right");
}

#endif
