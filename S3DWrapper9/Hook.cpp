/* IZ3D_FILE: $Id$ 
*
* Project : iZ3D Stereo Driver
* Copyright (C) iZ3D Inc. 2002 - 2010
*
* $Author$
* $Revision$
* $Date$
* $LastChangedBy$
* $URL$
*/
#include "stdafx.h"
#include <MadCHook.h>
#include "Hook.h"
#include "WDirect3DCreate9.h"
#include "BaseStereoRenderer.h"

RenderDLLInfo			g_RenderInfo;
AddressSetMap			g_UniqueHooks;
DirectWrapperClass		g_pDirectWrapperList;
SwapChainWrapperClass	g_pSwapChainWrapperList;
RendererListClass		g_pRendererList;
#ifdef _DEBUG
volatile long			ProxyGuard::callLevel = 0;
#endif

RenderDLLInfo::RenderDLLInfo()
{
	m_D3D9StartAddress = 0;
	m_Wrapper9StartAddress = 0;
	m_Wrapper9OutputStartAddress = 0;
	m_D3D9EndAddress = -1;
	m_Wrapper9EndAddress = -1; 
	m_Wrapper9OutputEndAddress = 0; // should be 0
}

void RenderDLLInfo::OneTimeInitialize()
{
	//--- determine dll address range for D3D9.dll and S3DWrapperD3D9.dll ---
	initializeAddress(GetD3D9HMODULE(), m_D3D9StartAddress, m_D3D9EndAddress); 
	initializeAddress(gData.hModule, m_Wrapper9StartAddress, m_Wrapper9EndAddress); 
}

void RenderDLLInfo::initializeAddress(HMODULE hDLL, LONG_PTR& start, LONG_PTR& end)
{
	MODULEINFO	mInfo;
	HANDLE hProcess = GetCurrentProcess();
	if(GetModuleInformation(hProcess, hDLL, &mInfo, sizeof(MODULEINFO)))
	{
		start = (LONG_PTR&)mInfo.lpBaseOfDll;
		end   = (LONG_PTR&)mInfo.lpBaseOfDll + mInfo.SizeOfImage;
	}
}

// 0.5.1: third-party runtimes driven by an output plugin count as the wrapper.
//
// The hooks on D3D9 objects decide by return address whether a call comes
// from the game (CalledFromApp) or from wiz3D (CalledFromWrapper). The LeiaSR
// weaver runs in-process in its own DLLs (SimulatedRealityDirectX32.dll and
// friends), so it used to be classified as the game. One consequence:
// GetDevice() on any D3D9 object handed it the stereo WRAPPER device instead
// of the real one. The weaver puts back the vertex format it found bound when
// it finishes, and at that point the bound format is wiz3D's own OSD state
// (pre-transformed XYZRHW vertices). Restored through the wrapper, that looks
// like the game calling SetFVF(XYZRHW): m_bRHWVertexDeclaration flips on and
// stays on until the game next sets a vertex format. A game that sets it once
// and relies on it (Tomb Raider Underworld's logos and menus) then has every
// draw sent down the RHW-emulation path with a layout that has no RHW
// position; the emulation shader fails to compile ("invalid subscript 'w'"),
// the draw runs with no vertex shader, and the screen is black from the first
// woven frame on. Side-by-side output never showed it, because it calls no
// third-party code.
//
// Callers are classified once per module and cached by address range, so the
// check stays a short range scan on the hot path.
namespace
{
	struct CallerModule
	{
		LONG_PTR	start, end;
		bool		bOutputRuntime;
	};
	const LONG		kMaxCallerModules = 32;
	CallerModule	s_callerModules[kMaxCallerModules];
	volatile LONG	s_callerModuleCount = 0;
	volatile LONG	s_callerModuleLock = 0;

	bool IsOutputRuntimeModuleName(const wchar_t* path)
	{
		const wchar_t* name = wcsrchr(path, L'\\');
		name = name ? name + 1 : path;
		static const wchar_t kSRPrefix[] = L"SimulatedReality";
		return _wcsnicmp(name, kSRPrefix, _countof(kSRPrefix) - 1) == 0;
	}
}

bool IsOutputRuntimeCaller(LONG_PTR address)
{
	const LONG count = s_callerModuleCount;
	for (LONG i = 0; i < count; i++)
	{
		if (address >= s_callerModules[i].start && address < s_callerModules[i].end)
			return s_callerModules[i].bOutputRuntime;
	}

	HMODULE hMod = NULL;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                        (LPCWSTR)address, &hMod) || !hMod)
		return false;
	MODULEINFO mInfo = {};
	if (!GetModuleInformation(GetCurrentProcess(), hMod, &mInfo, sizeof(mInfo)))
		return false;
	wchar_t path[MAX_PATH] = {};
	const bool bOutputRuntime = GetModuleFileNameW(hMod, path, MAX_PATH) != 0 && IsOutputRuntimeModuleName(path);

	// One writer at a time; an entry is complete before the count that publishes it.
	if (InterlockedCompareExchange(&s_callerModuleLock, 1, 0) == 0)
	{
		const LONG n = s_callerModuleCount;
		bool bKnown = false;
		for (LONG i = 0; i < n; i++)
		{
			if (s_callerModules[i].start == (LONG_PTR)mInfo.lpBaseOfDll)
				bKnown = true;
		}
		if (!bKnown && n < kMaxCallerModules)
		{
			s_callerModules[n].start = (LONG_PTR)mInfo.lpBaseOfDll;
			s_callerModules[n].end = (LONG_PTR)mInfo.lpBaseOfDll + mInfo.SizeOfImage;
			s_callerModules[n].bOutputRuntime = bOutputRuntime;
			InterlockedExchange(&s_callerModuleCount, n + 1);
			if (bOutputRuntime)
				D9Log("Output runtime module %ls: its Direct3D calls are treated as wiz3D's own (real device, no stereo wrapping)\n", path);
		}
		InterlockedExchange(&s_callerModuleLock, 0);
	}
	return bOutputRuntime;
}

DWORD __declspec(dllexport) WINAPI InitializeExchangeServer()
{
	// Run the heavy init that used to live in DllMain, now that the loader
	// lock has been released by our caller's LoadLibraryW returning.
	EnsureWrapperInitialized();

	switch(gInfo.RouterType)
	{
	case 0:
	case 1: //--- RouterType = 1 not supported now ---
		{
			//--- Injector will return object, created by WDirect3DCreate9 ---
			DEBUG_MESSAGE(_T("Creating IDirect3D9 wrapper interface.\n"));
			break;
		}
	default:
		DEBUG_MESSAGE(_T("Creating original D3D9 interface.\n"));
		break;
	}
	return gInfo.RouterType; 
}
