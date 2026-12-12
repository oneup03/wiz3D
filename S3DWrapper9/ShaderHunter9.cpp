// -----------------------------------------------------------------------------
// wiz3D ShaderHunter DX9 implementation. See header for the contract.
// -----------------------------------------------------------------------------
#include "StdAfx.h"
#include "ShaderHunter9.h"

#include <d3d9.h>
#include <d3dx9.h>
#include <atlbase.h>
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdio>
#include <ctime>
#include <shlwapi.h>
#include <tchar.h>

#include "../S3DAPI/GlobalData.h"
#include <Shlwapi.h>     // PathRemoveFileSpec for the Numpad 4 save-path toast
#pragma comment(lib, "Shlwapi.lib")
#include "../S3DAPI/ReadData.h"
#include "../S3DAPI/ShaderProfileData.h"
#include "../CommonUtils/System.h"

#pragma comment(lib, "shlwapi.lib")

namespace wiz3d
{
namespace dx9
{

uint32_t HunterComputeCRC32(const void* bytecode, uint32_t sizeBytes)
{
    if (!bytecode || sizeBytes == 0) return 0;
    return (uint32_t)CalculateCRC32(bytecode, sizeBytes);
}

namespace
{

std::atomic<bool>   g_active{ false };
std::mutex          s_lock;

struct HuntMeta
{
    HuntStage                             stage = HuntStage::VS;
    std::shared_ptr<std::vector<BYTE>>    bytecode;
};
using CrcStageKey = uint64_t;
inline CrcStageKey MakeKey(uint32_t crc, HuntStage s) { return (uint64_t(crc) << 1) | (uint64_t)s; }

std::unordered_map<CrcStageKey, HuntMeta>   s_known;
std::unordered_set<CrcStageKey>             s_drewThisFrame;
std::unordered_map<CrcStageKey, uint32_t>   s_drawCountForFrame;
// 0.4.5 issue #52: per-shader set of bound-texture fingerprints seen over the
// hunt session. Lives until hunt exit / capture, so the Numpad 3 report shows
// every texture CRC an author might want to filter on with `<When TextureCRC=>`.
std::unordered_map<CrcStageKey, std::unordered_set<uint32_t>> s_texCRCsForShader;
std::vector<CrcStageKey>                    s_cycle;
size_t                                      s_cycleIdx = 0;

// The Numpad 1 / 2 list holds every shader drawn in the last kCycleKeepFrames frames, not only the last frame's: a
// hidden shader can stop the game drawing others for a while (an occlusion query that fails, a pass culled), and a
// list of one frame lost those, and with them the place of the shader selected.
std::unordered_map<CrcStageKey, uint32_t>   s_lastSeenFrame;
uint32_t                                    s_huntFrame = 0;
constexpr uint32_t                          kCycleKeepFrames = 60;

// 0.5.0 port from DX11: s_hidden promoted to atomic so hot-path
// HunterShouldSkipDraw reads lock-free. Hotkey writers still take s_lock to
// update the atomic together with cycle state.
std::atomic<uint64_t>                       s_hidden{ 0 };

// 0.5.0 cycle-flash: HunterShouldSkipDraw returns true for 15 of every 30
// frames so the hunted shader visibly flashes on/off at ~2 Hz. FrameEnd
// increments; OnToggle / OnCycle* reset to start in the hidden half so the
// first visual response is "it disappeared".
std::atomic<uint32_t>                       s_flashFrame{ 0 };
constexpr uint32_t                          kFlashPeriod = 30;
constexpr uint32_t                          kFlashHidden = 15;

// 0.5.0 Numpad 5 draw-level granularity. In Draw mode, ShouldSkipDraw
// flashes only the specific draw-of-CRC at index s_drawCycleIdx. NoteDraw
// bumps s_currentDrawIdx for each matching draw per frame; FrameEnd
// snapshots the count into s_drawCycleSize.
enum class HuntGranularity : uint8_t { CRC = 0, Draw = 1 };
std::atomic<uint8_t>                        s_granularity{ (uint8_t)HuntGranularity::CRC };
std::atomic<uint32_t>                       s_currentDrawIdx{ 0 };
size_t                                      s_drawCycleIdx = 1;
size_t                                      s_drawCycleSize = 0;

// 0.4.1 save-toast. See S3DWrapper10/ShaderHunter.cpp for the design.
uint64_t                                    s_flashDeadline  = 0;
char                                        s_flashLeaf[128] = {};

// The selected shader's draws by kind, for the capture report (HunterNoteDrawState). A kind is the draw's state and
// the projection its vertex shader carries; each keeps the constants of its most recent sampled draw.
struct Projection
{
    uint8_t kind = 0;           // 0: no matrix known; 1: perspective; 2: no perspective (w is constant); 3: w is zero
    float   xScale = 0, yScale = 0;
    float   q = 0, nearZ = 0, farZ = 0;
    bool    bare = false;       // a projection alone: the vertices arrive in view space
    float   m22 = 0;
    bool    fits = false;       // the rows fit a world-view-projection matrix (x, y and the view axis at right angles)
    bool    halfW = false;      // x and y carry half of w: the position in texture space (a screen lookup's coordinate)
    bool    zIsW = false;       // the z row is a copy of the w row
    float   wLen = 0;           // length of the w row's xyz: 1 for a projection alone
};

struct DrawKind
{
    HunterDrawInfo        info = {};        // of the most recent sampled draw
    Projection            proj;
    uint32_t              drawsFrame = 0;   // in the frame being drawn
    uint32_t              drawsLast = 0;    // in the last frame that drew the selected shader
    uint64_t              drawsTotal = 0;
    bool                  sampled = false;  // constants taken in the frame being drawn
    std::vector<float>    consts;           // kHuntConstRegs * 4
    std::vector<uint32_t> partners;         // CRCs of the other stage's shaders seen with it
};
constexpr size_t            kMaxDrawKinds = 12;
constexpr size_t            kMaxPartners  = 8;
std::vector<DrawKind>       s_kinds;
uint64_t                    s_kindsFor = 0;         // the selection s_kinds describes
uint32_t                    s_kindsForDraw = 0;     // and, in Draw granularity, the draw
uint32_t                    s_kindsOverflow = 0;    // draws of further kinds, not kept
uint32_t                    s_kindFrames = 0;       // frames that drew the selected shader
bool                        s_kindDrewThisFrame = false;

inline float Len3(const float* v) { return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
inline float Dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// What a position matrix shows of its projection. `m` is four registers; functional k gives clip component k from
// (x, y, z, 1): a register each when the shader reads the matrix with dp4, a column each when it uses mul / mad.
// With a rigid (or uniformly scaled) world and view in front of a D3D projection: w = view z, x = xScale * view x
// (+ a share of w when the projection is off centre or the matrix goes on into texture space), z = Q * w - Q * near.
Projection DecodeProjection(const float* m, bool transposed)
{
    Projection p;
    float f[4][4];
    for (int k = 0; k < 4; ++k)
        for (int j = 0; j < 4; ++j)
            f[k][j] = transposed ? m[k * 4 + j] : m[j * 4 + k];
    const float wl = Len3(f[3]);
    if (!(wl > 1e-12f) && !(fabsf(f[3][3]) > 1e-12f))
    {
        p.kind = 3;
        return p;
    }
    const float tol = 2e-3f;
    if (!(wl > 1e-5f * fabsf(f[3][3])))
    {
        p.kind   = 2;
        p.xScale = Len3(f[0]);
        p.yScale = Len3(f[1]);
        p.fits   = p.xScale > 0 && p.yScale > 0 && fabsf(Dot3(f[0], f[1])) <= tol * p.xScale * p.yScale;
        return p;
    }
    p.kind = 1;
    p.wLen = wl;
    // x and y without their share of the view axis
    const float ax = Dot3(f[0], f[3]) / (wl * wl), ay = Dot3(f[1], f[3]) / (wl * wl);
    float xp[3], yp[3];
    for (int j = 0; j < 3; ++j)
    {
        xp[j] = f[0][j] - ax * f[3][j];
        yp[j] = f[1][j] - ay * f[3][j];
    }
    const float xl = Len3(xp), yl = Len3(yp);
    p.xScale = xl / wl;
    p.yScale = yl / wl;
    p.q      = Dot3(f[2], f[3]) / (wl * wl);
    const float qn = p.q * f[3][3] - f[2][3];
    p.nearZ  = fabsf(p.q) > 1e-6f ? qn / p.q : 0.0f;
    p.farZ   = fabsf(p.q - 1.0f) > 1e-7f ? qn / (p.q - 1.0f) : 0.0f;
    const float eps = 1e-5f;
    p.bare   = fabsf(f[3][0]) <= eps * wl && fabsf(f[3][1]) <= eps * wl && fabsf(f[3][3]) <= eps * wl
            && fabsf(f[0][1]) <= eps * xl && fabsf(f[0][3]) <= eps * xl
            && fabsf(f[1][0]) <= eps * yl && fabsf(f[1][3]) <= eps * yl;
    p.m22    = f[1][1];
    // z along the view axis, x and y at right angles to each other
    float zp[3];
    for (int j = 0; j < 3; ++j)
        zp[j] = f[2][j] - p.q * f[3][j];
    p.fits   = xl > 0 && yl > 0 && fabsf(Dot3(xp, yp)) <= tol * xl * yl && Len3(zp) <= tol * (Len3(f[2]) + wl);
    p.halfW  = fabsf(fabsf(ax) - 0.5f) <= 0.01f && fabsf(fabsf(ay) - 0.5f) <= 0.01f;
    p.zIsW   = fabsf(f[2][0] - f[3][0]) + fabsf(f[2][1] - f[3][1]) + fabsf(f[2][2] - f[3][2]) + fabsf(f[2][3] - f[3][3])
               <= 1e-4f * (wl + fabsf(f[3][3]));
    return p;
}

void PrintProjection(FILE* fp, const Projection& p)
{
    if (p.kind == 1)
    {
        fprintf(fp, "perspective: x scale %.6g, y scale %.6g", p.xScale, p.yScale);
        if (!p.zIsW)
            fprintf(fp, ", near %.6g, far %.6g (Q %.8g)", p.nearZ, p.farZ, p.q);
    }
    else if (p.kind == 2)
        fprintf(fp, "no perspective (w does not depend on the position): x scale %.6g, y scale %.6g", p.xScale, p.yScale);
    else
        fprintf(fp, "not a position matrix in this draw (its w row is zero)");
}

inline bool Near(float a, float b) { return fabsf(a - b) <= 0.002f * (fabsf(a) > fabsf(b) ? fabsf(a) : fabsf(b)); }

bool SameKind(const DrawKind& k, const HunterDrawInfo& i, const Projection& p)
{
    const HunterDrawInfo& a = k.info;
    if (a.drawn != i.drawn || a.zEnable != i.zEnable || a.zWrite != i.zWrite || a.alphaBlend != i.alphaBlend
        || a.colorWrite != i.colorWrite || a.viewW != i.viewW || a.viewH != i.viewH || a.fromMemory != i.fromMemory)
        return false;
    if (i.zEnable && a.zFunc != i.zFunc)
        return false;
    if (k.proj.kind != p.kind)
        return false;
    if (p.kind == 1 || p.kind == 2)
        return Near(k.proj.xScale, p.xScale) && Near(k.proj.yScale, p.yScale);
    return true;
}

const char* CmpName(uint32_t f)
{
    static const char* n[] = { "?", "NEVER", "LESS", "EQUAL", "LESSEQUAL", "GREATER", "NOTEQUAL", "GREATEREQUAL", "ALWAYS" };
    return f < _countof(n) ? n[f] : "?";
}

const char* BlendName(uint32_t b)
{
    static const char* n[] = { "?", "ZERO", "ONE", "SRCCOLOR", "INVSRCCOLOR", "SRCALPHA", "INVSRCALPHA", "DESTALPHA",
                               "INVDESTALPHA", "DESTCOLOR", "INVDESTCOLOR", "SRCALPHASAT", "BOTHSRCALPHA",
                               "BOTHINVSRCALPHA", "BLENDFACTOR", "INVBLENDFACTOR" };
    return b < _countof(n) ? n[b] : "?";
}

// The float registers a shader reads from the device: its constant table's entries, then any register the code names
// that the table does not. A register the shader defines itself (def) keeps that value whatever the game sets.
struct ConstRun
{
    uint32_t    first = 0, count = 0;
    std::string name;               // empty: not in the constant table
    std::string type;
    bool        indexed = false;    // read through a0 / aL: further registers follow
};

std::vector<ConstRun> LiveConstants(const std::vector<BYTE>& bytecode, const char* disasm)
{
    std::vector<ConstRun> runs;
    std::vector<uint8_t>  covered(kHuntConstRegs, 0);   // 1: in the table, 2: defined in the shader

    CComPtr<ID3DXConstantTable> pTable;
    if (SUCCEEDED(D3DXGetShaderConstantTable((const DWORD*)bytecode.data(), &pTable)) && pTable)
    {
        D3DXCONSTANTTABLE_DESC td = {};
        if (SUCCEEDED(pTable->GetDesc(&td)))
        {
            for (UINT i = 0; i < td.Constants; ++i)
            {
                D3DXCONSTANT_DESC cd = {};
                UINT n = 1;
                D3DXHANDLE h = pTable->GetConstant(NULL, i);
                if (!h || FAILED(pTable->GetConstantDesc(h, &cd, &n)) || cd.RegisterSet != D3DXRS_FLOAT4)
                    continue;
                ConstRun r;
                r.first = cd.RegisterIndex;
                r.count = cd.RegisterCount;
                r.name  = cd.Name ? cd.Name : "";
                char type[64];
                if (cd.Class == D3DXPC_MATRIX_ROWS || cd.Class == D3DXPC_MATRIX_COLUMNS)
                    _snprintf_s(type, _TRUNCATE, "%ux%u matrix, %s", cd.Rows, cd.Columns,
                                cd.Class == D3DXPC_MATRIX_ROWS ? "row-major" : "column-major");
                else if (cd.Class == D3DXPC_VECTOR)
                    _snprintf_s(type, _TRUNCATE, "float%u", cd.Columns);
                else if (cd.Class == D3DXPC_SCALAR)
                    _snprintf_s(type, _TRUNCATE, "float");
                else
                    type[0] = 0;
                r.type = type;
                if (cd.Elements > 1)
                    r.type += " [" + std::to_string(cd.Elements) + "]";
                runs.push_back(r);
                for (uint32_t k = r.first; k < r.first + r.count && k < kHuntConstRegs; ++k)
                    covered[k] = 1;
            }
        }
    }
    std::sort(runs.begin(), runs.end(), [](const ConstRun& a, const ConstRun& b) { return a.first < b.first; });

    // The code's own register references, line by line (comment lines carry the constant table's listing).
    std::vector<uint8_t> used(kHuntConstRegs, 0);       // 1: read, 2: read through an index register
    for (const char* line = disasm; line && *line; )
    {
        const char* end = strchr(line, '\n');
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        std::string l(line, len);
        line = end ? end + 1 : nullptr;
        const size_t start = l.find_first_not_of(" \t\r");
        if (start == std::string::npos || l.compare(start, 2, "//") == 0)
            continue;
        const bool isDef = l.compare(start, 4, "def ") == 0;
        const bool indexed = l.find("a0") != std::string::npos || l.find("aL") != std::string::npos;
        for (size_t i = start; i + 1 < l.size(); ++i)
        {
            if (l[i] != 'c' || !isdigit((unsigned char)l[i + 1]))
                continue;
            if (i > 0 && (isalnum((unsigned char)l[i - 1]) || l[i - 1] == '_'))
                continue;
            const unsigned reg = (unsigned)strtoul(l.c_str() + i + 1, nullptr, 10);
            if (reg >= kHuntConstRegs)
                continue;
            if (isDef)
            {
                covered[reg] = 2;
                break;
            }
            const size_t after = l.find_first_not_of("0123456789", i + 1);
            const bool viaIndex = indexed && after != std::string::npos && l[after] == '[';
            if (used[reg] < 2)
                used[reg] = viaIndex ? 2 : 1;
        }
    }
    // "c[a0.x + 12]": the other spelling of an indexed read.
    for (const char* q = disasm; q && (q = strstr(q, "+ ")) != nullptr; q += 2)
    {
        if (!isdigit((unsigned char)q[2]))
            continue;
        const char* close = q + 2;
        while (isdigit((unsigned char)*close)) ++close;
        const unsigned reg = (unsigned)strtoul(q + 2, nullptr, 10);
        if (*close == ']' && reg < kHuntConstRegs)
            used[reg] = 2;
    }
    for (uint32_t r = 0; r < kHuntConstRegs; )
    {
        if (!used[r] || covered[r])
        {
            ++r;
            continue;
        }
        ConstRun run;
        run.first   = r;
        run.indexed = used[r] == 2;
        while (r < kHuntConstRegs && used[r] && !covered[r])
        {
            run.indexed = run.indexed || used[r] == 2;
            ++r;
        }
        run.count = r - run.first;
        runs.push_back(run);
    }
    return runs;
}

void WriteDrawKinds(FILE* fp, HuntStage stage, const std::vector<DrawKind>& kinds, uint32_t frames, uint32_t overflow,
                    uint32_t oneDraw, const std::vector<ConstRun>& runs)
{
    fprintf(fp, "\n---- Draws of this shader while it was selected ----\n");
    if (kinds.empty())
    {
        fprintf(fp, "   (none sampled -- keep the shader selected for a second while it is on screen, then press\n"
                    "    Numpad 3; the draws are sampled in the frames where the shader is shown)\n");
        return;
    }
    if (oneDraw)
        fprintf(fp, "Draw granularity: draw %u of the shader's draws in a frame only.\n", oneDraw);
    fprintf(fp, "Sampled in %u frame(s). The draws are listed by kind: state, target size and the projection the\n"
                "vertex shader carries. The constants are the game's own values from the kind's most recent draw,\n"
                "before any eye shift.\n", frames);
    for (size_t g = 0; g < kinds.size(); ++g)
    {
        const DrawKind& k = kinds[g];
        const HunterDrawInfo& i = k.info;
        fprintf(fp, "\nKind %u of %u: %u draw(s) in the last sampled frame, %llu in all\n",
                (unsigned)(g + 1), (unsigned)kinds.size(), k.drawsLast, (unsigned long long)k.drawsTotal);
        fprintf(fp, "  Drawn:      %s\n",
                i.drawn == 2 ? "stereo (each eye shifted)" :
                i.drawn == 1 ? "mono (the same image in both eyes)" :
                               "into a single target (no second eye: a mono render target, or stereo is off)");
        if (i.fromMemory)
            fprintf(fp, "  Source:     vertices from system memory (DrawPrimitiveUP)%s\n",
                    i.drawn == 1 && gInfo.MonoDrawFromMemory ? "; the profile's MonoDrawFromMemory keeps these mono" : "");
        if (i.zEnable)
            fprintf(fp, "  Depth:      test %s, write %s\n", CmpName(i.zFunc), i.zWrite ? "on" : "off");
        else
            fprintf(fp, "  Depth:      test off\n");
        if (i.alphaBlend)
            fprintf(fp, "  Blend:      %s, %s\n", BlendName(i.srcBlend), BlendName(i.destBlend));
        else
            fprintf(fp, "  Blend:      off\n");
        if ((i.colorWrite & 0xF) != 0xF)
            fprintf(fp, "  Colour:     write mask 0x%X%s\n", i.colorWrite & 0xF, (i.colorWrite & 0xF) ? "" : " (depth only)");
        fprintf(fp, "  Viewport:   %u x %u\n", i.viewW, i.viewH);
        if (!k.partners.empty())
        {
            fprintf(fp, "  %s:", stage == HuntStage::VS ? "Pixel shaders " : "Vertex shaders");
            for (uint32_t c : k.partners) fprintf(fp, " 0x%08X", c);
            fprintf(fp, "%s\n", k.partners.size() >= kMaxPartners ? " ..." : "");
        }
        if (i.hasVsMatrix)
        {
            fprintf(fp, "  Projection: vertex shader 0x%08X, matrix at c%u read with %s\n", i.vsCrc, i.vsMatrixReg,
                    i.vsMatrixTransposed ? "dp4 (IsTransposed 1)" : "mul / mad (IsTransposed 0)");
            const Projection& p = k.proj;
            fprintf(fp, "              ");
            PrintProjection(fp, p);
            fprintf(fp, "\n");
            if (p.kind == 1 && p.bare)
                fprintf(fp, "              a projection alone (the vertices arrive in view space); this camera is\n"
                            "              <MonoProjection YScale=\"%.6g\"/>, or <MonoProjection YScale=\"%.6g\" Far=\"%.6g\"/>\n"
                            "              to also require its far plane\n", p.m22, p.m22, p.farZ);
            if (p.kind == 1 && p.bare && fabsf(p.wLen - 1.0f) > 1e-3f)
            {
                // A projection alone reads as one both ways round; the right way its w is the view z itself.
                const Projection o = DecodeProjection(i.vsMatrix, !i.vsMatrixTransposed);
                if (o.kind == 1 && o.bare && fabsf(o.wLen - 1.0f) <= 1e-3f)
                {
                    fprintf(fp, "              NOTE: read this way w is not the view z. Read the other way (IsTransposed %d)\n"
                                "              it is: ", i.vsMatrixTransposed ? 0 : 1);
                    PrintProjection(fp, o);
                    fprintf(fp, "\n");
                }
            }
            if ((p.kind == 1 || p.kind == 2) && !p.fits)
            {
                // The registers do not read as a world-view-projection matrix this way: the other way round?
                const Projection o = DecodeProjection(i.vsMatrix, !i.vsMatrixTransposed);
                if (o.fits)
                {
                    fprintf(fp, "              NOTE: read this way the rows do not fit a world-view-projection matrix. Read\n"
                                "              the other way (IsTransposed %d) they do: ", i.vsMatrixTransposed ? 0 : 1);
                    PrintProjection(fp, o);
                    fprintf(fp, "\n");
                }
                else
                    fprintf(fp, "              NOTE: the rows do not fit a plain world-view-projection matrix either way\n"
                                "              round; the figures above may mean little.\n");
            }
        }
        else
            fprintf(fp, "  Projection: no matrix known for the vertex shader\n");
        if (i.matrixCount)
        {
            fprintf(fp, "  wiz3D takes as this shader's matrices:");
            for (uint32_t m = 0; m < i.matrixCount; ++m)
            {
                fprintf(fp, "%s c%u (IsTransposed %d", m ? "," : "", i.matrix[m].reg, i.matrix[m].transposed ? 1 : 0);
                if (i.matrix[m].inverse)            fprintf(fp, ", Inverse");
                if (i.matrix[m].shiftScale != 1.0f) fprintf(fp, ", ShiftScale %g", i.matrix[m].shiftScale);
                if (i.matrix[m].depthFromMatrix0)   fprintf(fp, ", DepthFromMatrix0");
                fprintf(fp, ")");
            }
            fprintf(fp, "\n");
        }
        if (k.consts.size() < kHuntConstRegs * 4)
            continue;
        fprintf(fp, "  Constants:\n");
        if (runs.empty())
            fprintf(fp, "    (the shader reads no float register from the device)\n");
        for (const ConstRun& r : runs)
        {
            if (!r.name.empty())
                fprintf(fp, "    %s%s%s%s\n", r.name.c_str(), r.type.empty() ? "" : "  (", r.type.c_str(), r.type.empty() ? "" : ")");
            else if (r.indexed)
                fprintf(fp, "    (not in the constant table; read through an index register, more registers follow)\n");
            const uint32_t shown = r.count < 16 ? r.count : 16;
            for (uint32_t c = r.first; c < r.first + shown && c < kHuntConstRegs; ++c)
            {
                const float* v = &k.consts[c * 4];
                fprintf(fp, "      c%-3u = % 14.7g % 14.7g % 14.7g % 14.7g\n", c, v[0], v[1], v[2], v[3]);
            }
            if (shown < r.count)
                fprintf(fp, "      ... %u more register(s)\n", r.count - shown);
            // A vertex shader's other 4-register matrices: what each shows when read as a position matrix.
            if (stage == HuntStage::VS && r.count == 4 && r.first + 4 <= kHuntConstRegs
                && !(i.hasVsMatrix && i.vsMatrixReg == r.first))
            {
                const Projection t = DecodeProjection(&k.consts[r.first * 4], true);
                const Projection n = DecodeProjection(&k.consts[r.first * 4], false);
                const Projection* best = (t.kind == 1 && t.fits) ? &t : (n.kind == 1 && n.fits) ? &n : nullptr;
                if (best && !(t.fits && n.fits && t.kind == 1 && n.kind == 1))
                {
                    fprintf(fp, "      -> reads as a position matrix with %s: ",
                            best == &t ? "dp4 (IsTransposed 1)" : "mul / mad (IsTransposed 0)");
                    PrintProjection(fp, *best);
                    fprintf(fp, "\n");
                    if (best->halfW)
                        fprintf(fp, "         x and y carry half of w: the position in texture space, a screen lookup's\n"
                                    "         coordinate (ShiftScale 0.5)\n");
                    if (best->zIsW)
                        fprintf(fp, "         its z row is a copy of its w row (DepthFromMatrix0 1)\n");
                }
            }
        }
    }
    if (overflow)
        fprintf(fp, "\n%u draw(s) of further kinds were not kept (%u kinds are).\n", overflow, (unsigned)kMaxDrawKinds);
}

bool PathIsOn() { return g_active.load(std::memory_order_relaxed); }

// Diagnostic log appender — writes to the game folder's wiz3D_proxy.log
// via the same path convention S3DWrapper10 uses, so the DX9 hunter's
// traces land in the same file an author would read.
void HLog(const char* fmt, ...)
{
    static FILE* fp = nullptr;
    if (!fp)
    {
        WCHAR dir[MAX_PATH];
        GetModuleFileNameW(NULL, dir, MAX_PATH);
        WCHAR* pSlash = wcsrchr(dir, L'\\');
        if (pSlash) *(pSlash + 1) = L'\0';
        lstrcatW(dir, L"wiz3D_Logs");
        CreateDirectoryW(dir, NULL);
        lstrcatW(dir, L"\\wiz3D_proxy.log");
        fp = _wfopen(dir, L"a");
    }
    if (!fp) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);
    fflush(fp);
}

bool BuildHunterPath(uint32_t crc, HuntStage stage, TCHAR out[MAX_PATH])
{
    // wiz3D_Shaders/<Game>/Hunter/<CRC>_<stage>_<ts>.txt
    _tcscpy(out, gInfo.DriverDirectory);
    PathAppend(out, _T("wiz3D_Shaders"));
    CreateDirectory(out, 0);
    {
        TCHAR game[MAX_PATH];
        _tcscpy(game, gInfo.ApplicationName);
        TCHAR* dot = _tcsrchr(game, _T('.'));
        if (dot) *dot = 0;
        PathAppend(out, game);
    }
    CreateDirectory(out, 0);
    PathAppend(out, _T("Hunter"));
    CreateDirectory(out, 0);

    SYSTEMTIME now;
    GetLocalTime(&now);
    TCHAR leaf[64];
    _sntprintf_s(leaf, _countof(leaf), _TRUNCATE,
                 _T("0x%08X_%s_%04u%02u%02u_%02u%02u%02u.txt"),
                 crc,
                 (stage == HuntStage::VS ? _T("VS") : _T("PS")),
                 now.wYear, now.wMonth, now.wDay,
                 now.wHour, now.wMinute, now.wSecond);
    PathAppend(out, leaf);
    return true;
}

}  // anon namespace

bool HunterIsActive() { return PathIsOn(); }

void HunterNoteCreated(uint32_t crc, HuntStage stage, const void* bytecode, uint32_t sizeBytes)
{
    if (!crc) return;
    std::lock_guard<std::mutex> g(s_lock);
    HuntMeta m;
    m.stage = stage;
    if (bytecode && sizeBytes)
    {
        m.bytecode = std::make_shared<std::vector<BYTE>>(
            (const BYTE*)bytecode, (const BYTE*)bytecode + sizeBytes);
    }
    s_known[MakeKey(crc, stage)] = m;
}

void HunterNoteDraw(uint32_t vsCrc, uint32_t psCrc)
{
    if (!PathIsOn()) return;
    // 0.5.0 Numpad 5: bump the per-draw counter if the bound VS or PS matches
    // the selected CRC. Atomic — ShouldSkipDraw reads this right after.
    const uint64_t hidden = s_hidden.load(std::memory_order_relaxed);
    if (hidden)
    {
        const uint32_t crc = (uint32_t)(hidden >> 1);
        const bool isVS = ((hidden & 1) == 0);
        const uint32_t boundCrc = isVS ? vsCrc : psCrc;
        if (boundCrc == crc)
            s_currentDrawIdx.fetch_add(1, std::memory_order_acq_rel);
    }

    std::lock_guard<std::mutex> g(s_lock);
    if (vsCrc)
    {
        auto k = MakeKey(vsCrc, HuntStage::VS);
        s_drewThisFrame.insert(k);
        s_drawCountForFrame[k]++;
    }
    if (psCrc)
    {
        auto k = MakeKey(psCrc, HuntStage::PS);
        s_drewThisFrame.insert(k);
        s_drawCountForFrame[k]++;
    }
}

void HunterNoteDrawTexture(uint32_t shaderCrc, HuntStage stage, uint32_t textureCrc)
{
    if (!shaderCrc || !textureCrc) return;
    if (!PathIsOn()) return;
    std::lock_guard<std::mutex> g(s_lock);
    s_texCRCsForShader[MakeKey(shaderCrc, stage)].insert(textureCrc);
}

bool HunterSelectedBound(uint32_t vsCrc, uint32_t psCrc, HuntStage* stage)
{
    const uint64_t hidden = s_hidden.load(std::memory_order_relaxed);
    if (!hidden) return false;
    const HuntStage st = (HuntStage)(hidden & 1);
    const uint32_t bound = (st == HuntStage::VS) ? vsCrc : psCrc;
    if (!bound || bound != (uint32_t)(hidden >> 1)) return false;
    if (stage) *stage = st;
    return true;
}

void HunterNoteDrawState(const HunterDrawInfo& info, HunterReadConsts read, void* ctx)
{
    HuntStage stage;
    if (!PathIsOn() || !HunterSelectedBound(info.vsCrc, info.psCrc, &stage)) return;
    const uint64_t hidden = s_hidden.load(std::memory_order_relaxed);

    std::lock_guard<std::mutex> g(s_lock);
    // Draw granularity: the one draw that is selected (HunterNoteDraw has counted this draw already).
    uint32_t oneDraw = 0;
    if ((HuntGranularity)s_granularity.load(std::memory_order_relaxed) == HuntGranularity::Draw)
    {
        oneDraw = (uint32_t)s_drawCycleIdx;
        if (!oneDraw || s_currentDrawIdx.load(std::memory_order_relaxed) != oneDraw) return;
    }
    if (s_kindsFor != hidden || s_kindsForDraw != oneDraw)
    {
        s_kinds.clear();
        s_kindsFor          = hidden;
        s_kindsForDraw      = oneDraw;
        s_kindsOverflow     = 0;
        s_kindFrames        = 0;
        s_kindDrewThisFrame = false;
    }

    Projection proj;
    if (info.hasVsMatrix)
        proj = DecodeProjection(info.vsMatrix, info.vsMatrixTransposed);

    DrawKind* kind = nullptr;
    for (DrawKind& k : s_kinds)
        if (SameKind(k, info, proj)) { kind = &k; break; }
    if (!kind)
    {
        if (s_kinds.size() >= kMaxDrawKinds)
        {
            ++s_kindsOverflow;
            return;
        }
        s_kinds.emplace_back();
        kind = &s_kinds.back();
    }
    // The kind shows one draw throughout: the first of each frame, the one its constants are taken from.
    if (!kind->sampled)
    {
        kind->info = info;
        kind->proj = proj;
    }
    kind->drawsFrame++;
    kind->drawsTotal++;
    s_kindDrewThisFrame = true;

    const uint32_t partner = (stage == HuntStage::VS) ? info.psCrc : info.vsCrc;
    if (partner && kind->partners.size() < kMaxPartners
        && std::find(kind->partners.begin(), kind->partners.end(), partner) == kind->partners.end())
        kind->partners.push_back(partner);

    if (!kind->sampled && read)
    {
        kind->consts.resize(kHuntConstRegs * 4);
        read(ctx, kind->consts.data());
        kind->sampled = true;
    }
}

bool HunterShouldSkipDraw(uint32_t vsCrc, uint32_t psCrc)
{
    // 0.5.0 cycle-flash (port from DX11): the hunted shader flashes on/off
    // at ~2 Hz (15/30 frames hidden). Not continuous-hide — keeps Unity /
    // Mono.dll runtimes from null-derefing on expected outputs. State is
    // cleared on hunt-exit in HunterOnToggle so the game recovers cleanly.
    // Numpad 4 remains the engine-safe way to persist a mono fix.
    const uint64_t hidden = s_hidden.load(std::memory_order_relaxed);
    if (!hidden) return false;
    const uint32_t crc = (uint32_t)(hidden >> 1);
    const bool isVS = ((hidden & 1) == 0);
    const uint32_t boundCrc = isVS ? vsCrc : psCrc;
    if (boundCrc != crc) return false;

    const auto gran = (HuntGranularity)s_granularity.load(std::memory_order_relaxed);
    if (gran == HuntGranularity::Draw)
    {
        const uint32_t curIdx = s_currentDrawIdx.load(std::memory_order_relaxed);
        if (s_drawCycleIdx == 0 || curIdx != (uint32_t)s_drawCycleIdx) return false;
    }

    const uint32_t f = s_flashFrame.load(std::memory_order_relaxed);
    return (f % kFlashPeriod) < kFlashHidden;
}

void HunterFrameEnd()
{
    if (!PathIsOn()) return;
    std::lock_guard<std::mutex> g(s_lock);
    // The list: the shaders drawn in the last kCycleKeepFrames frames and the one selected, by CRC. The selected one
    // always has its place, so Numpad 1 / 2 go on from it whatever drew this frame.
    ++s_huntFrame;
    for (CrcStageKey k : s_drewThisFrame)
        s_lastSeenFrame[k] = s_huntFrame;
    const CrcStageKey hiddenNow = s_hidden.load(std::memory_order_relaxed);
    s_cycle.clear();
    for (auto it = s_lastSeenFrame.begin(); it != s_lastSeenFrame.end(); )
    {
        if (s_huntFrame - it->second >= kCycleKeepFrames && it->first != hiddenNow)
            it = s_lastSeenFrame.erase(it);
        else
            s_cycle.push_back((it++)->first);
    }
    if (hiddenNow && !s_lastSeenFrame.count(hiddenNow))
        s_cycle.push_back(hiddenNow);
    std::sort(s_cycle.begin(), s_cycle.end());
    s_cycleIdx = 0;
    if (hiddenNow)
        s_cycleIdx = (size_t)(std::lower_bound(s_cycle.begin(), s_cycle.end(), hiddenNow) - s_cycle.begin());

    // 0.5.0: advance the flash counter + snapshot per-draw counter.
    s_flashFrame.fetch_add(1, std::memory_order_relaxed);
    s_drawCycleSize = (size_t)s_currentDrawIdx.exchange(0, std::memory_order_acq_rel);
    if (s_drawCycleSize && s_drawCycleIdx > s_drawCycleSize) s_drawCycleIdx = s_drawCycleSize;

    // The selected shader's draw kinds: the counts of a frame that drew it stand until the next one that does (the
    // frames in which the hunt hides the shader draw none).
    if (s_kindDrewThisFrame)
    {
        ++s_kindFrames;
        for (DrawKind& k : s_kinds)
        {
            k.drawsLast  = k.drawsFrame;
            k.drawsFrame = 0;
            k.sampled    = false;
        }
        s_kindDrewThisFrame = false;
    }

    s_drewThisFrame.clear();
    s_drawCountForFrame.clear();
}

void HunterOnToggle()
{
    std::lock_guard<std::mutex> g(s_lock);
    const bool next = !g_active.load(std::memory_order_relaxed);
    g_active.store(next, std::memory_order_release);
    if (!next)
    {
        // Leaving hunt — restore all draws (Unity-safe recovery).
        s_hidden.store(0, std::memory_order_release);
        // 0.4.5 issue #52: drop the texture-CRC sets so a fresh hunt gets a
        // clean capture report (texture pointers aren't stable across
        // Reset() / recreate, so stale entries would confuse authors).
        s_texCRCsForShader.clear();
        s_kinds.clear();
        s_kindsFor = 0;
    }
    else
    {
        s_flashFrame.store(0, std::memory_order_relaxed);
        // A fresh hunt lists what draws from now on.
        s_lastSeenFrame.clear();
        s_cycle.clear();
        s_cycleIdx = 0;
    }
    HLog("[hunt-dx9] %s\n", next ? "ENTER" : "EXIT");
}

void HunterOnCyclePrev()
{
    if (!PathIsOn()) { HLog("[hunt-dx9] prev: hunt mode is off (Numpad 0 to enter)\n"); return; }
    std::lock_guard<std::mutex> g(s_lock);
    const auto gran = (HuntGranularity)s_granularity.load(std::memory_order_relaxed);
    if (gran == HuntGranularity::Draw)
    {
        if (!s_drawCycleSize) { HLog("[hunt-dx9] prev: no draws of selected CRC this frame\n"); return; }
        if (s_drawCycleIdx <= 1) s_drawCycleIdx = s_drawCycleSize;
        else                     s_drawCycleIdx--;
        s_flashFrame.store(0, std::memory_order_relaxed);
        HLog("[hunt-dx9] prev -> draw %zu/%zu of CRC=0x%08X\n",
             s_drawCycleIdx, s_drawCycleSize,
             (uint32_t)(s_hidden.load(std::memory_order_relaxed) >> 1));
        return;
    }
    if (s_cycle.empty()) { HLog("[hunt-dx9] prev: cycle empty (no draws observed this frame yet)\n"); return; }
    if (s_cycleIdx == 0) s_cycleIdx = s_cycle.size() - 1;
    else                 s_cycleIdx--;
    const CrcStageKey k = s_cycle[s_cycleIdx];
    s_hidden.store(k, std::memory_order_release);
    s_flashFrame.store(0, std::memory_order_relaxed);
    s_drawCycleIdx = 1;
    HLog("[hunt-dx9] prev -> CRC=0x%08X stage=%s (%zu/%zu)\n",
         (uint32_t)(k >> 1),
         ((k & 1) ? "PS" : "VS"),
         s_cycleIdx + 1, s_cycle.size());
}

void HunterOnCycleNext()
{
    if (!PathIsOn()) { HLog("[hunt-dx9] next: hunt mode is off (Numpad 0 to enter)\n"); return; }
    std::lock_guard<std::mutex> g(s_lock);
    const auto gran = (HuntGranularity)s_granularity.load(std::memory_order_relaxed);
    if (gran == HuntGranularity::Draw)
    {
        if (!s_drawCycleSize) { HLog("[hunt-dx9] next: no draws of selected CRC this frame\n"); return; }
        if (s_drawCycleIdx == 0 || s_drawCycleIdx >= s_drawCycleSize) s_drawCycleIdx = 1;
        else                                                           s_drawCycleIdx++;
        s_flashFrame.store(0, std::memory_order_relaxed);
        HLog("[hunt-dx9] next -> draw %zu/%zu of CRC=0x%08X\n",
             s_drawCycleIdx, s_drawCycleSize,
             (uint32_t)(s_hidden.load(std::memory_order_relaxed) >> 1));
        return;
    }
    if (s_cycle.empty()) { HLog("[hunt-dx9] next: cycle empty (no draws observed this frame yet)\n"); return; }
    s_cycleIdx = (s_cycleIdx + 1) % s_cycle.size();
    const CrcStageKey k = s_cycle[s_cycleIdx];
    s_hidden.store(k, std::memory_order_release);
    s_flashFrame.store(0, std::memory_order_relaxed);
    s_drawCycleIdx = 1;
    HLog("[hunt-dx9] next -> CRC=0x%08X stage=%s (%zu/%zu)\n",
         (uint32_t)(k >> 1),
         ((k & 1) ? "PS" : "VS"),
         s_cycleIdx + 1, s_cycle.size());
}

void HunterOnToggleGranularity()
{
    if (!PathIsOn()) { HLog("[hunt-dx9] granularity: hunt mode is off (Ctrl+Numpad 0 to enter)\n"); return; }
    std::lock_guard<std::mutex> g(s_lock);
    const auto cur = (HuntGranularity)s_granularity.load(std::memory_order_relaxed);
    const auto next = (cur == HuntGranularity::CRC) ? HuntGranularity::Draw : HuntGranularity::CRC;
    s_granularity.store((uint8_t)next, std::memory_order_release);
    if (next == HuntGranularity::Draw && s_drawCycleIdx == 0 && s_drawCycleSize) s_drawCycleIdx = 1;
    s_flashFrame.store(0, std::memory_order_relaxed);
    HLog("[hunt-dx9] granularity -> %s (draws of selected CRC last frame: %zu)\n",
         next == HuntGranularity::CRC ? "CRC" : "Draw", s_drawCycleSize);
}

void HunterOnMonoCurrent()
{
    if (!PathIsOn()) { HLog("[hunt-dx9] mono: hunt mode is off (Ctrl+Numpad 0 to enter)\n"); return; }
    CrcStageKey hidden;
    {
        std::lock_guard<std::mutex> g(s_lock);
        CrcStageKey cur = s_hidden.load(std::memory_order_relaxed);
        if (!cur && !s_cycle.empty())
        {
            s_cycleIdx = 0;
            cur = s_cycle[0];
            s_hidden.store(cur, std::memory_order_release);
        }
        hidden = cur;
    }
    if (!hidden) { HLog("[hunt-dx9] mono: nothing hidden and no draws seen yet\n"); return; }

    const uint32_t crc = (uint32_t)(hidden >> 1);
    const HuntStage stage = (HuntStage)(hidden & 1);
    const int stageInt = (stage == HuntStage::VS) ? 0 : 1;

    // 0.5.0 toggle semantics (port from DX11): second press un-monos the
    // same CRC — clears live g_ProfileData and removes the UserProfile entry.
    bool removed = false;
    const bool wasMonoed = IsMonoShaderCRCInUserProfile((DWORD)crc, stageInt);
    if (wasMonoed)
        removed = RemoveMonoShaderCRCFromUserProfile((DWORD)crc, stageInt);
    const bool added = !wasMonoed && SaveMonoShaderCRCToUserProfile((DWORD)crc, stageInt) != 0;
    HLog("[hunt-dx9] mono CRC=0x%08X stage=%s %s\n",
         crc, (stage == HuntStage::VS ? "VS" : "PS"),
         wasMonoed ? (removed ? "removed" : "remove-failed")
                   : (added   ? "added"   : "add-skipped-already-present"));

    // 0.4.3: log the full save-path so users don't have to hunt for
    // UserProfile.xml. Toast shows a short hint; proxy log carries full path.
    TCHAR exeDirT[MAX_PATH] = {};
    _tcscpy_s<MAX_PATH>(exeDirT, gInfo.ApplicationFileName);
    PathRemoveFileSpec(exeDirT);
    char exeDirA[MAX_PATH];
#ifdef UNICODE
    WideCharToMultiByte(CP_UTF8, 0, exeDirT, -1, exeDirA, MAX_PATH, nullptr, nullptr);
#else
    strncpy_s(exeDirA, exeDirT, _TRUNCATE);
#endif
    HLog("[hunt-dx9] mono -> %s\\UserProfile.xml\n", exeDirA);

    char toast[192];
    _snprintf_s(toast, _TRUNCATE,
                "%s 0x%08X %s -> UserProfile.xml (next to game exe)",
                wasMonoed ? "Un-mono" : "Mono",
                crc, (stage == HuntStage::VS ? "VS" : "PS"));
    std::lock_guard<std::mutex> g(s_lock);
    s_flashDeadline = (uint64_t)GetTickCount64() + 2500;
    strncpy_s(s_flashLeaf, toast, _TRUNCATE);
}

void HunterOnCapture()
{
    if (!PathIsOn()) return;
    CrcStageKey hidden;
    HuntMeta    meta;
    uint32_t    drawsSeen;
    std::vector<uint32_t> texCrcs;
    std::vector<DrawKind> kinds;
    uint32_t    kindFrames = 0, kindsOverflow = 0, kindsOneDraw = 0;
    {
        std::lock_guard<std::mutex> g(s_lock);
        // 0.4.1: if the user presses Numpad 3 before cycling, auto-pick the first
        // shader in the current cycle so the capture still fires. Matches DX11.
        CrcStageKey cur = s_hidden.load(std::memory_order_relaxed);
        if (!cur && !s_cycle.empty())
        {
            s_cycleIdx = 0;
            cur = s_cycle[0];
            s_hidden.store(cur, std::memory_order_release);
        }
        hidden = cur;
        if (!hidden) { HLog("[hunt-dx9] capture: nothing hidden and no draws seen yet\n"); return; }
        auto it = s_known.find(hidden);
        if (it == s_known.end())
        {
            HLog("[hunt-dx9] capture: no metadata for CRC=0x%08X\n", (uint32_t)(hidden >> 1));
            return;
        }
        meta = it->second;
        auto dit = s_drawCountForFrame.find(hidden);
        drawsSeen = (dit == s_drawCountForFrame.end()) ? 0 : dit->second;
        // 0.4.5 issue #52: pull the texture-CRC set accumulated this hunt session.
        auto tit = s_texCRCsForShader.find(hidden);
        if (tit != s_texCRCsForShader.end())
        {
            texCrcs.assign(tit->second.begin(), tit->second.end());
            std::sort(texCrcs.begin(), texCrcs.end());
        }
        if (s_kindsFor == hidden)
        {
            kinds         = s_kinds;
            kindFrames    = s_kindFrames;
            kindsOverflow = s_kindsOverflow;
            kindsOneDraw  = s_kindsForDraw;
            // The frame being drawn counts when no earlier one is complete.
            for (DrawKind& k : kinds)
                if (!kindFrames) k.drawsLast = k.drawsFrame;
            if (!kindFrames && !kinds.empty()) kindFrames = 1;
        }
    }

    uint32_t  crc   = (uint32_t)(hidden >> 1);
    HuntStage stage = (HuntStage)(hidden & 1);

    TCHAR path[MAX_PATH];
    if (!BuildHunterPath(crc, stage, path))
    {
        HLog("[hunt-dx9] capture: could not build output path\n");
        return;
    }

    FILE* fp = _tfopen(path, _T("w"));
    if (!fp)
    {
        HLog("[hunt-dx9] capture: fopen failed\n");
        return;
    }

    fprintf(fp, "Shader CRC:   0x%08X\n", crc);
    fprintf(fp, "Stage:        %s\n", (stage == HuntStage::VS ? "VS" : "PS"));
    if (!kinds.empty())
    {
        uint32_t last = 0;
        for (const DrawKind& k : kinds) last += k.drawsLast;
        fprintf(fp, "Draws seen:   %u (last sampled frame)\n", last);
    }
    else
        fprintf(fp, "Draws seen:   %u (this frame)\n", drawsSeen);
    fprintf(fp, "API:          DirectX 9 (SM1-3)\n\n");

    std::vector<ConstRun> constRuns;
    if (meta.bytecode && !meta.bytecode->empty())
    {
        CComPtr<ID3DXBuffer> pDisasm;
        HRESULT hr = D3DXDisassembleShader(
            (const DWORD*)meta.bytecode->data(),
            FALSE,  // EnableColorCode
            NULL,
            &pDisasm);
        if (SUCCEEDED(hr) && pDisasm)
        {
            fprintf(fp, "---- D3DXDisassembleShader ----\n");
            fprintf(fp, "%s\n", (const char*)pDisasm->GetBufferPointer());
            constRuns = LiveConstants(*meta.bytecode, (const char*)pDisasm->GetBufferPointer());
        }
        else
        {
            fprintf(fp, "D3DXDisassembleShader failed hr=0x%08X\n", (unsigned)hr);
        }
    }
    else
    {
        fprintf(fp, "No bytecode retained for this shader.\n");
    }

    WriteDrawKinds(fp, stage, kinds, kindFrames, kindsOverflow, kindsOneDraw, constRuns);

    // 0.4.5 issue #52: texture-pointer fingerprints observed on this shader's draws,
    // so an author can pick which one to filter on in `<When TextureCRC="..."/>`.
    // See TextureMatchesWhenFilter in BaseStereoRenderer_Main.cpp for the hash.
    if (!texCrcs.empty())
    {
        fprintf(fp, "\n---- Bound textures seen (%u unique) ----\n", (unsigned)texCrcs.size());
        for (uint32_t t : texCrcs) fprintf(fp, "  TextureCRC=0x%08X\n", t);
        fprintf(fp, "\nAuthoring note: each CRC above fingerprints one game texture that\n"
                    "was bound while this shader drew. To target just the draws of this\n"
                    "shader that use a specific texture (e.g. a HUD reticle vs. a health\n"
                    "bar that share the same shader), wrap the primitive in\n"
                    "  <ShaderPatch CRC=\"0x%08X\" Stage=\"%s\">\n"
                    "    <When TextureCRC=\"0x%08X\"><SkipStereo/></When>\n"
                    "  </ShaderPatch>\n",
                crc, (stage == HuntStage::VS ? "VS" : "PS"), texCrcs[0]);
    }
    else
    {
        fprintf(fp, "\n---- Bound textures seen ----\n"
                    "   (none captured -- re-enter hunt, draw a frame or two, then press Numpad 3)\n");
    }

    // DX9's shader-fix path uses iZ3D-native profile XML. The capture report
    // points authors at the <Mono> block for shader-level stereo-off. More
    // targeted stereo correction (projection matrices etc) uses <Multiplier>
    // and <Matrices> entries — see docs/SHADER_FIXES.md.
    fprintf(fp, "\n---- Authoring: mono-force this shader ----\n"
                "   <Profile Name=\"%s\">\n"
                "       <Mono><%sShader CRC=\"0x%08X\"/></Mono>\n"
                "   </Profile>\n"
                "\n"
                "For projection-matrix fixes see <Matrices> / <Multiplier> in\n"
                "docs/SHADER_FIXES.md; the draws listed above show which matrices the\n"
                "shader was given and whether all its draws are of one kind.\n",
            "", (stage == HuntStage::VS ? "Vertex" : "Pixel"), crc);

    fclose(fp);
    HLog("[hunt-dx9] captured CRC=0x%08X stage=%s to %ls\n",
         crc, (stage == HuntStage::VS ? "VS" : "PS"), path);

    // Save-toast — mirror of DX11. 2 s matches the OSD status popup.
    {
        const TCHAR* leaf = _tcsrchr(path, _T('\\'));
        leaf = leaf ? leaf + 1 : path;
        char leafA[128] = {};
#ifdef _UNICODE
        WideCharToMultiByte(CP_ACP, 0, leaf, -1, leafA, (int)sizeof(leafA) - 1, nullptr, nullptr);
#else
        strncpy_s(leafA, leaf, _TRUNCATE);
#endif
        std::lock_guard<std::mutex> g(s_lock);
        s_flashDeadline = (uint64_t)GetTickCount64() + 2000;
        strncpy_s(s_flashLeaf, leafA, _TRUNCATE);
    }
}

HunterState HunterGetState()
{
    HunterState out = {};
    // Lock up-front so the save-toast fields are readable even if hunt
    // mode is off (mirrors DX11 behaviour — toast survives exiting hunt).
    std::lock_guard<std::mutex> g(s_lock);
    if (s_flashDeadline && (uint64_t)GetTickCount64() < s_flashDeadline)
    {
        out.flashDeadline = s_flashDeadline;
        strncpy_s(out.flashLeaf, s_flashLeaf, _TRUNCATE);
    }
    if (!PathIsOn()) return out;
    out.active = true;
    const CrcStageKey hidden = s_hidden.load(std::memory_order_relaxed);
    if (hidden)
    {
        out.hiddenCRC   = (uint32_t)(hidden >> 1);
        out.hiddenStage = (HuntStage)(hidden & 1);
        auto it = s_drawCountForFrame.find(hidden);
        out.drawsForHidden = (it == s_drawCountForFrame.end()) ? 0 : it->second;
        out.cycleIdx = s_cycleIdx + 1;
    }
    out.cycleSize = s_cycle.size();
    // 0.5.0 Numpad 5 granularity + draw-cycle state (mirrors DX11).
    out.drawGranularity = ((HuntGranularity)s_granularity.load(std::memory_order_relaxed)
                            == HuntGranularity::Draw);
    out.drawCycleIdx    = s_drawCycleIdx;
    out.drawCycleSize   = s_drawCycleSize;
    return out;
}

// 0.4.1 runtime profile reload. Mirrors the DX11 side in S3DWrapperD3D10.cpp.
// Ctrl+F5 queues; the actual re-parse happens at Present boundary when no
// draw is reading g_ProfileData.
namespace
{
std::atomic<bool> g_profileReloadPending{ false };
}

void RequestProfileReload()
{
    g_profileReloadPending.store(true, std::memory_order_release);
    HLog("[reload-dx9] Ctrl+F5 pressed — BaseProfile.xml + UserProfile.xml reload queued\n");
}

void MaybeReloadProfileBetweenFrames()
{
    if (!g_profileReloadPending.exchange(false, std::memory_order_acq_rel))
        return;
    HLog("[reload-dx9] re-parsing BaseProfile.xml + UserProfile.xml ...\n");
    g_ProfileData.VSCRCData.clear();
    g_ProfileData.PSCRCData.clear();
    g_ProfileData.GSCRCData.clear();
    FreeProfiles();
    // 0.4.3 fix: FreeProfiles nulls g_docConfig + g_docSystemProfiles +
    // g_docUserProfiles (and their cached nodes). Without the RouterType
    // reloads below, ReadCurrentProfile's downstream ReadConfig()
    // early-returns on g_docConfig==NULL and ReadProfilePart2Data(NULL)
    // no-ops, so Ctrl+F5 wiped the CRC maps but never re-read BaseProfile
    // or UserProfile from disk. ReadInputData never ran -> the
    // PresetAtLoad snapshot stayed at game-launch values -> ResetToLoadedValues
    // reverted the user's in-memory tuning -> the WriteInputData on game
    // exit then persisted those reverted values back to UserProfile.xml,
    // overwriting the user's saved separation / convergence / etc.
    ReadConfigRouterType();
    ReadProfilesRouterType();
    // DX9 doesn't park the VendorId globally the way DX10/11 does on
    // gData.VendorId. Pass 0 — the vendor-specific selectors in
    // ReadCurrentProfile fall back to generic. The initial device-create
    // call still used the real vendor; we're only invalidating the
    // ShaderPatch / ShaderOverride CRC maps.
    ReadCurrentProfile(0);
    HLog("[reload-dx9] reload done, VS=%u PS=%u GS=%u entries\n",
         (unsigned)g_ProfileData.VSCRCData.size(),
         (unsigned)g_ProfileData.PSCRCData.size(),
         (unsigned)g_ProfileData.GSCRCData.size());
}

}  // namespace dx9
}  // namespace wiz3d
