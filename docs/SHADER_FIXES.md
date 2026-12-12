# Shader fixes in wiz3D

wiz3D authors stereo correctness per game via two complementary layers:

1. **CB-math features** (DX10/11, declarative XML in `BaseProfile.xml`) — the engine edits constant-buffer bytes before each eye's draws so the game's untouched shaders naturally produce per-eye output. One profile tunes a whole engine family (UE3/UE4, CryEngine, RAGE, Dunia, etc.). This is the primary system; most games get full stereo this way with no shader-level work.
2. **Shader-level fixes** (DX9 today, DX11 next release) — surgical per-shader bytecode replacement keyed by CRC32. For the ~15-30% of effects that can't be expressed as a CB edit: shaders that bypass CBs for stereo-relevant math (HUDs, crosshairs), write custom depth into output registers, or construct their own transforms from loose scalars.

This doc covers the shader-level fix layer. For CB-math features, see the inline comments in `S3DWrapper10/Feature*.cpp` (37 features, each with its XML tag documented in the file header) and the Profile entries in `S3DDriverSetup/Content/BaseProfile.xml`.

---

## DX9 — iZ3D-native profile XML

Fix authoring uses the iZ3D-era declarative profile vocabulary in `BaseProfile.xml`: `<Mono>` for shader-level stereo-off, `<Multiplier>` / `<ConvergenceShift>` for per-CRC stereo-param overrides, and `<Matrices>` for projection-matrix identification. Hunter captures the CRC — authors paste it into the right tag.

```xml
<Profile Name="Example Game">
    <File Name="game.exe"/>
    <Mono>
        <VertexShader CRC="0xA3B5F218"/>
    </Mono>
</Profile>
```

### What a capture shows: the shader's draws and live constants

A capture (Numpad 3 in hunt mode) writes the disassembly and, under "Draws of this shader while it was selected", what the shader was actually given while it was on screen. Keep the shader selected for a second or two before capturing, and visit every place it draws (gameplay, a menu) in the same hunt: the list builds up while the shader stays selected.

- **Kinds of draw.** The shader's draws are grouped by depth test and write, blending, viewport size, whether wiz3D drew them stereo or mono, and the projection the vertex shader carries (x and y scale, near, far). A shader that turns up as two or three kinds is shared by different things, and one profile entry for the whole shader will be wrong for some of them. A kind drawn through "a projection alone" comes with the `<MonoProjection YScale="..."/>` line for its camera.
- **Constants.** Every float register the shader reads from the device, by constant-table name where the shader has one, with the values the game set for the kind's most recent draw (before any eye shift). Registers the shader defines itself are left out.
- **Matrices.** The report says which registers wiz3D takes as the shader's matrices and how it reads them, and warns when the values only fit a world-view-projection matrix read the other way round (the `IsTransposed` to use). Each further 4x4 matrix of a vertex shader gets a line saying what it reads as: a matrix that carries half of w in x and y is a texture-space lookup (`ShiftScale 0.5`), and one whose z row is a copy of its w row needs `DepthFromMatrix0`.
- **Draw granularity** (Numpad 5) narrows the list to the one selected draw.

### Screen-space effects: `<Matrices>` on a vertex or pixel shader

A deferred effect reads a screen-sized texture (scene depth, a refraction copy of the scene) at the pixel being drawn and often rebuilds a world position from it. In stereo it goes wrong in two places, and the profile has an entry for each. Mini Ninjas (blob shadows, water) is the worked example in `BaseProfile.xml`.

- **The lookup coordinate.** The vertex shader computes it with a second matrix (clip space scaled into 0..1 texture space) that the driver does not shift, so each eye reads the texture beside the pixel it draws. List both matrices on the vertex shader; the second takes half the position's shift:

  ```xml
  <Stereo>
      <VertexShader CRC="0x3CA4453E">
          <Matrices Count="2">
              <Matrix>   <!-- the position's matrix -->
                  <Register Value="0"/>
                  <IsTransposed Value="0"/>
              </Matrix>
              <Matrix>   <!-- the lookup's: x * 0.5 + 0.5 w -->
                  <Register Value="8"/>
                  <IsTransposed Value="1"/>
                  <ShiftScale Value="0.5"/>
                  <DepthFromMatrix0 Value="1"/>
              </Matrix>
          </Matrices>
      </VertexShader>
  </Stereo>
  ```

  - `IsTransposed` is 1 when the shader applies the matrix with `dp4` (one register per output component) and 0 when it uses `mul` / `mad` (one register per input component).
  - `ShiftScale` is the share of the eye shift the matrix takes: 0.5 for a matrix into 0..1 texture space, 1 (the default) for a clip-space one.
  - `DepthFromMatrix0` takes the depth for that shift from the first matrix's projection. Set it when the second matrix's z row is not the clip z: a shader that reads only x, y and w of the lookup coordinate is often given a matrix whose z row is a copy of w. Without it the lookup gets the far-distance shift at every depth, which shows as an effect placed about right whose shape differs between the eyes, worst near the screen plane.

- **The world position.** The pixel shader multiplies the pixel's clip position and the sampled depth by an inverse view-projection matrix. Mark that matrix as an inverse and the driver takes the eye shift back out of it per eye:

  ```xml
  <Stereo>
      <PixelShader CRC="0xE4128B2D">
          <Matrices Count="1">
              <Matrix>
                  <Register Value="0"/>
                  <IsTransposed Value="0"/>
                  <Inverse Value="1"/>
              </Matrix>
          </Matrices>
      </PixelShader>
  </Stereo>
  ```

### A sprite shader shared by the HUD and the world: `<MonoProjection>`

Some games draw the HUD, the menus and the world's particles with one vertex shader. Forcing the shader mono keeps the HUD flat and leaves the particles at screen depth; making it stereo throws the HUD off the screen. The cameras differ, though: the particles use the scene's projection, the HUD and the menus fixed ones of their own. `<MonoProjection>` keeps the shader mono only while its projection's y scale (the cotangent of half the vertical field of view) is one of the listed values. The y scale is the one the capture report prints for the shader's matrix: element 22 of a bare projection (vertices already in view space), and the same value read through a whole world-view-projection matrix whichever way the camera faces (Fable III's particle shader, whose main-menu camera is y scale 11.2048):

```xml
<Stereo>
    <VertexShader CRC="0x133DD393">
        <MonoProjection YScale="4.29194"/>   <!-- menus -->
        <MonoProjection YScale="2.66567"/>   <!-- in-game HUD -->
    </VertexShader>
</Stereo>
```

Up to four values, matched within 0.2%. The y scale does not change with the aspect ratio in a game whose vertical field of view is fixed. The capture report lists the shader's cameras with the value for each: capture once with the HUD, the menu and a particle effect all seen during the hunt.

When a menu camera has the same y scale as the game's, add its far plane (`Far`, matched within 1%, as the report prints it). On a `ShiftByW` shader (below), which wiz3D modifies instead of analysing, `<Matrices>` names the register the camera is read from. Tomb Raider: Underworld draws its rain and its main menu's background movie with one screen-space shader; only the far planes differ:

```xml
<Stereo>
    <VertexShader CRC="0x068A6499" ShiftByW="1">
        <Matrices Count="1">
            <Matrix>
                <Register Value="16"/>
                <IsTransposed Value="0"/>
            </Matrix>
        </Matrices>
        <MonoProjection YScale="-1" Far="12000"/>   <!-- the main menu -->
    </VertexShader>
</Stereo>
```

### A label placed at a depth by its w: `ShiftByW`

A 3D Vision aware game can draw labels and prompts in screen space and give them a depth through clip w alone: the vertices are already after the divide, multiplied by the depth of the thing they belong to (Fable III's `g_WOfPosition`), with no projection matrix. NVIDIA's driver shifted every vertex by `separation * (w - convergence)`, so the label sat at that depth; wiz3D finds no matrix in such a shader and draws it flat. `ShiftByW` modifies the shader to apply that shift on its own w, with the separation and convergence of the scene's own shift:

```xml
<Stereo>
    <VertexShader CRC="0x9E6373F0" ShiftByW="1" MaxW="1000"/>
</Stereo>
```

`MaxW` (optional) leaves draws whose w is at least that on the screen plane: a title screen's label placed at the depth of a menu camera far away, while the menu itself is kept flat.

The same applies to a shader whose matrix places screen positions and which then multiplies them by their depth itself (`mul oPos.xy, r0.w, r0` after the matrix, with the matrix's w row taking the view z): wiz3D's matrix shift is added before that multiply, so it grows with the depth and particles land far behind where they belong. `ShiftByW` shifts the final position instead.

The game's own 3D Vision stereo parameter texture (NVIDIA's `nvstereo.h`: a small texture the game fills through an `"NV3D"`-signed `StretchRect` or `UpdateSurface` and its shaders read as `(separation, convergence)` to undo the shift of positions they rebuild from depth) needs no profile entry: the DX9 wrapper gives it a right eye and writes both eyes' texels from its own shift.

The DX9 HelixMod-compatible user-HLSL side-door (external `ShaderOverride/<CRC>.txt` loader + `texldl` detection + stereo-params texture) was removed in 0.4.2. See the Hunter report's authoring suggestion for the inline iZ3D-native alternative.

## DX10 / DX11 — shipped and shipping

**0.4.0 (shipped):**
- **CB-math features** (Akshay's PR #31). 37 declarative tags in `BaseProfile.xml` cover most engine families (UE3, UE4, CryEngine, RAGE, Dunia).

**0.4.1 (shipped):**
- **ShaderHunter** — `Ctrl+Numpad 0` enters hunt mode, Numpad 1 / Numpad 2 cycle through CRCs drawn this frame (symmetric left/right skip to keep replay in sync), Numpad 3 captures a mini-report with disasm + CB layout + suggested `<ShaderPatch>` skeleton to `wiz3D_Shaders/<Game>/Hunter/<CRC>_<stage>_<ts>.txt`. OSD strip bottom-centre while active. No config knob — the hotkey is itself the entry point. Numpad bindings follow 3Dmigoto / HelixMod convention so shaderhackers coming from those tools don't learn a new layout.
- **`<ShaderPatch>` shorthand** (CRC-keyed, declarative). First primitive: `<SkipStereo/>` — forces a draw mono-both-eyes by short-circuiting `Context11Proxy::EditRightCBs` for the right eye when the bound VS or PS matches. Covers HUD leaks, specific crosshairs, screen-space shaders that shouldn't shift.

**Example:**
```xml
<Profile Name="Example Game">
    <File Name="game.exe"/>
    <!-- Broad engine coverage -->
    <DetectInverseMatrix Value="1"/>
    <RightCamera Buffer="ViewParams" View="r8" .../>
    <!-- Per-shader fix: this HUD vertex shader leaks into stereo depth -->
    <ShaderPatch CRC="0xA3B5F218" Stage="VS">
        <SkipStereo/>
    </ShaderPatch>
</Profile>
```

The hunter's capture report pre-fills a `<ShaderPatch>` skeleton with sensible defaults for the shader it captured, so authoring is often one copy-paste from the Hunter/ output into BaseProfile.xml.

**0.4.3 / 0.5.0 (current branch — new primitives):**

Eight new `<ShaderPatch>` primitives + a sub-filter. All are declarative XML inside an existing `<ShaderPatch CRC=...>` block — no HLSL required. All are DX11-only unless noted; the DX9 wrapper ships `<SkipStereo/>` + `<When TextureCRC>` with the 0.4.3 line.

- **`<SkipStereo/>`** (DX9 + DX11, cross-wrapper) — force a draw mono-both-eyes. On DX9 this also pins `m_Multiplier=0` so the iZ3D shader-asm path can't re-apply stereo divergence under a different code path.

- **`<SpriteDepth/>`** (DX11) — analyser replaces a shader's constant depth output with the sampled scene depth so 2D sprites sit at the geometry they occlude. XML override fields:
  ```xml
  <ShaderPatch CRC="0x..." Stage="PS">
      <SpriteDepth TexSlot="3" DepthReg="o0" DepthComponent="z"/>
  </ShaderPatch>
  ```

- **`<FixedDepth>`** (DX11) — pin a shader's output to a specific scalar depth (either a fixed value or the current Screen Plane). Twin-shader emits `out.x += cb[0].x` before every `ret`.
  ```xml
  <ShaderPatch CRC="0x..." Stage="VS"><FixedDepth Value="0.5"/></ShaderPatch>
  ```

- **`<DepthFromCB>`** (DX11) — read the depth from a specific CB slot + byte offset. Builds on the FixedDepth twin plan.
  ```xml
  <ShaderPatch CRC="0x..." Stage="VS"><DepthFromCB Slot="1" OffsetBytes="48"/></ShaderPatch>
  ```

- **`<AnimateDepth>`** (DX11) — animate depth over a CB-driven progress value (0..1 lerp from Start to End).
  ```xml
  <ShaderPatch CRC="0x..." Stage="VS">
      <AnimateDepth ProgressCB="2" OffsetBytes="16" Start="0.0" End="1.0"/>
  </ShaderPatch>
  ```

- **`<ShiftUV>`** (DX11) — apply a per-eye UV offset on an output register. Twin-shader emits `out.<component> += cb[0].x` where cb[0].x carries the per-eye sign * amount.
  ```xml
  <ShaderPatch CRC="0x..." Stage="PS">
      <ShiftUV OutputReg="o1" Component="x" Amount="0.004"/>
  </ShaderPatch>
  ```

- **`<ParallaxLayer>`** (DX11) — convenience shorthand around `<ShiftUV>` for 2D parallax layering (Castlevania / DuckTales / sprite-games). Preset amount + component, no asm required.

- **`<PerEyeTexture>`** (DX11) — swap the SRV bound at a slot to a different pre-rendered texture on the right eye. Lazy scan of currently-bound SRVs keyed by FNV-1a 32-bit hash over the `ID3D11Resource*` pointer — no persistent cache.
  ```xml
  <ShaderPatch CRC="0x..." Stage="PS">
      <PerEyeTexture Slot="0" LeftCRC="0x..." RightCRC="0x..."/>
  </ShaderPatch>
  ```

- **`<OverrideCBValue>`** (DX11) — write a specific float into the right-eye CB. Uses `GetRealRight()` preferring the right-eye sibling buffer.
  ```xml
  <ShaderPatch CRC="0x..." Stage="VS">
      <OverrideCBValue Slot="2" OffsetBytes="64" Value="0.25"/>
  </ShaderPatch>
  ```

- **`<When TextureCRC="...">`** sub-filter (DX9 + DX11) — scope any of the above to fire only when a specific texture is bound. Lets one profile handle "mono this HUD shader *except* when it's drawing the mini-map" or "shift this UV only for the sprite sheet". FNV-1a 32-bit hash over `ID3D11Resource*` (DX11) or `IDirect3DBaseTexture9*` (DX9) pointer, captured via Hunter's Numpad 5 draw-level fingerprint.
  ```xml
  <ShaderPatch CRC="0x..." Stage="PS">
      <When TextureCRC="0x8F3A21BC"><SkipStereo/></When>
  </ShaderPatch>
  ```

**New Hunter features (0.4.3 / 0.5.0):**
- **`Numpad 4`** (DX11 + DX9) — in hunt mode, mono-force the selected CRC and persist to `UserProfile.xml`. Press again on the same CRC to un-mono (toggle semantics via `IsMonoShaderCRCInUserProfile` + `RemoveMonoShaderCRCFromUserProfile`).
- **`Numpad 5`** (DX11) — toggle hunt granularity between CRC-level (default) and Draw-level. In Draw mode, Numpad 1/2 cycle individual draws of the selected CRC; the Hunter capture report records per-draw fingerprints (bound textures + bound CB slot values) so you can key a `<When TextureCRC>` filter to the exact draw.
- **Cycle-flash** (DX11 + DX9) — the selected shader/draw flashes on/off at 2 Hz (15/30 frames hidden per period) so you can see at a glance which element is currently suppressed. Atomic `s_hidden` / `s_flashFrame` state, restarts on cycle/toggle.
- **Draw-level hunt** (DX11 + DX9 Hunter parity, 0.5.0) — sub-draw selection within a single CRC's draws. Required for games that reuse one shader CRC across multiple logical elements (UI atlases, decal passes).

**Explicitly out of scope:** inline user-HLSL (CDATA override blocks, stereo-params SRV, HelixMod-style replacement shaders). The CRC-keyed declarative path is the only user-facing fix authoring surface — fix fragmentation and licensing complexity from HLSL side-doors (see Geo-11) are what we're avoiding.

**Deferred / planned:**
- `<InjectMath>` — bounded DSL for anchored bytecode insertions beyond the Fixed/Shift/CB primitives.
- `<ReplaceShader>` + an LGPL-licensed template library.
- DX9 parity for `<DepthFromCB>`, `<AnimateDepth>`, `<PerEyeTexture>`, `<SpriteDepth>` (dynamic world-pos). XML parses on DX9 today; runtime deferred until a concrete DX9 game surfaces that needs them. Author workaround: use the DX11 wrapper if the game has a DX11 renderer available.

See `S3DWrapper10/ShaderModifier11.cpp` (automatic VS eye-shift token rewrite) and `S3DWrapper10/ShaderPatch11.cpp` (automatic right-eye shader twinning) for the existing engine-internal shader-modification paths. Both run without user authoring.

### Hash function and tooling compatibility

wiz3D uses **IEEE 802.3 CRC32** (polynomial `0xEDB88320`) for shader identification on both DX9 and DX11. The DX11 implementation (`S3DWrapper10/ShaderAnalyzer11.cpp::ComputeCRC32`, originally from Akshay's PR #31) matches the DX9 wrapper's hash and matches the HelixMod DX9 convention, so a CRC captured by Hunter can be cross-referenced against HelixMod `.txt` filenames and community DX9 fix lists without re-hashing.

**Not compatible with geo-11 / 3Dmigoto.** Chiri's tools (3Dmigoto, geo-11) use an FNV-1a 64-bit hash for DX11 shader identification (16-digit hex), not CRC32 (8-digit hex). The two hashes produce different values for the same shader bytecode, so an author building a wiz3D corpus **cannot cross-reference** by shader ID to a geo-11/3Dmigoto corpus. If a tooling bridge is wanted later, a hash-translation utility (compute both hashes from the bytecode, emit a lookup table) is the right place to add it — wiz3D's internal hash stays CRC32 for DX9/DX11 symmetry and HelixMod compatibility.

## DX8 — not applicable

DX8 shaders are SM1.0/1.1 assembly only, and the fix authoring surface is the same iZ3D-native profile XML the DX9 wrapper uses — Hunter + `<Mono>` / `<Multiplier>` / `<Matrices>`.

## DX7 — not applicable

Fixed-function pipeline, no programmable shaders. Stereo correctness is handled by projection-matrix manipulation in the fixed-function state — no shader-level fix layer is needed or possible.

## Authoring switches (`wiz3D_Config.xml`)

Under `<GlobalSettings>`:

- `CollectDebugInformation="1"` — DX10/11 only. Reports CB layouts and matrix candidates to `wiz3D_proxy.log`. Primary authoring aid for CB-math profiles.
- `DumpVS="1"` / `DumpPS="1"` — dump every shader created by the game. Lands in:
  - DX10/11: `wiz3D_Shaders/<GameName>/Dump/{VS,PS,GS,HS,DS,CS}.txt`
  - DX9: `wiz3D_Shaders/<GameName>/Dump/{vs,ps}.{client,converted,modified}.txt`

  Note: the folder name mirrors `wiz3D_Logs/` and sits next to the driver DLL — the historical `%ALLUSERSPROFILE%\DX9ShaderDataCache\<Profile>.vsc`/`.psc` from iZ3D is a separate thing (binary runtime cache for repeat-launch startup; keyed by profile not game) and stays where it is.

  Developer shortcut: set the `WIZ3D_FORCE_DUMP=1` environment variable to force-enable `DumpVS` and `DumpPS` regardless of what the shipped `wiz3D_Config.xml` says. One env var, works for every game, never ships. Useful when you're actively authoring fixes and want dumps on by default without having to flip the Config.xml knob for each install.
- `VerboseFrameTrace="N"` with `FrameTraceStartFrame="M"` — DX10/11 only. Per-frame draw-by-draw timeline into `wiz3D_proxy.log` for `N` frames starting at Present #`M`.

Expensive flags — enable only during authoring, revert to `0` for play.

## Licensing

All in-repo profiles and shader fixes contributed via PR fall under the project's LGPL-2.1 by default (new code). Original iZ3D files retain their MIT headers.

**Do not submit shader fixes that are ports or derivatives of GPL-licensed HelixMod / Geo-11 / 3DMigoto fixes.** Clean-room reimplementations only, with pattern attribution as a courtesy. The repo's shader-fix pipeline is a *consumer* of the standard fix format, not a redistributor of upstream fix corpora.

If a specific community fix would materially help a shipped profile, ask the original author to grant us a fresh version under LGPL-2.1 (or MIT, which composes cleanly). Many will say yes.
