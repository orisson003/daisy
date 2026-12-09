# WPF on the Mac

A WPF program is compiled like any other managed program (tools/daisynet.py: netfix, NativeAOT, DAISY's Windows layer).
Its IL builds; what it lacks is the native half of WPF. On Windows that half is six DLLs and the graphics stack under
them. This file is the census of what WPF calls, the route for each piece, and the order that gets a first window on
screen.

## 1. Census

`tools/wpf_census.py <kit>` reads the ImplMap table of every WPF assembly in the .NET 8 Windows desktop runtime
package (`microsoft.windowsdesktop.app.runtime.win-x64/<v>/runtimes/win-x64/lib/net8.0`), the export tables of the
native DLLs shipped beside it (`runtimes/win-x64/native`), and the PE import table of every mixed-mode assembly
(DirectWriteForwarder). Each import is tagged with the path a simple window (Window + Grid + Button + TextBlock +
Image) takes through it: `window`, `text`, `image`, `focus`, `stylus` or `-`. `--json` writes the full table.

The kit is not on the development Mac, so the numbers below come from two sources until the tool has run on the
kit: the Greenshot build's own report (the binary truth for that program) and the dotnet/wpf release/8.0 sources
(declarations, which over-count: a declaration the linker trims never reaches ImplMap).

| native module | Greenshot report | declared in source | simple window reaches |
|---|---|---|---|
| wpfgfx_cor3 (milcore) | 107 | 106 | ~40: connection, channel, resources, HwndTarget, IUnknown, locks; 4 glyph-cache; 3 image |
| windowscodecs (WIC) | 108 | 94 (+2 in windowscodecsext) | ~40 for a PNG/JPEG Image |
| presentationnative_cor3 | 134 | 120 + 16 `*Wrapper` | OS version (19), classification tables (1), line services (~12), text analysis (4) |
| uiautomationcore | 78 | 65 | `UiaClientsAreListening` on every layout; the rest only when a client listens |
| penimc_cor3 | 9 | 15 | the pen thread of every window, unless stylus support is switched off |
| msctf | 4 | 4 | only when an editable control takes focus |
| DirectWriteForwarder | C++/CLI | MIT source in dotnet/wpf | every font and every glyph |

The source census is reproducible: the 74 files of dotnet/wpf that contain `DllImport` were read; the per-module
entry lists are in the tool's `PATH` table and in the census output.

### Facts the census turned up

- **PresentationNative is not open source.** dotnet/wpf builds every other native part, but
  `redist/PresentationNative` only repackages a binary from an internal repository. Line Services (`Lo*`), PTS
  (`Fs*`, FlowDocument layout), the classification tables, NL hyphenation and the text-analysis helpers have to be
  written, against the managed side's declarations (LineServices.cs, LineServicesCallbacks.cs, PtsHost, Classification.cs),
  which define every structure and callback they exchange.
- **WpfGfx is open source, but its software rasterizer is a JIT.** `WpfGfx/core/fxjit` (131 files) generates x86 machine
  code at run time for the pixel pipeline, and `core/hw` drives Direct3D 9Ex. 1,057 C++ files in the MSVC dialect,
  LLP64 `long`, D3D9Ex. Compiling it for the Mac means replacing the JIT and the device layer, which is most of it.
- **The DUCE protocol is small and generated.** `WpfGfx/include/Generated/wgx_command_types.h` (117 commands),
  `wgx_resource_types.h` (100 resource types), `wgx_commands.h` (the packet structs) and `wgx_renderdata_commands.h`
  (the drawing instructions inside render data) are the whole contract between PresentationCore and milcore. They are
  MIT and can be included as they are.
- **WIC is reached only through flat `*_Proxy` exports**, each of which calls one vtable slot. Every one of them can be
  provided generically; only the objects behind them carry behaviour.
- **The file handle WPF passes to WIC is a POSIX descriptor here.** BitmapDecoder hands `FileStream.SafeFileHandle` to
  `CreateDecoderFromFileHandle`; the program runs on the Mac's own CoreLib, so that handle is an fd.
- **Underscored DLL names do not bind yet.** daisynet maps `_w_<dll>_<name>` back to (dll, name) by splitting at the
  first underscore, so `w_wpfgfx_cor3_MILRelease` reads as dll `wpfgfx`, name `cor3_MILRelease`. See section 4.

## 2. Routes

### wpfgfx (milcore): our own composition engine, CoreGraphics first, Metal later

Decision: write milcore in w64 against the generated DUCE headers rather than compile WpfGfx.

PresentationCore never touches pixels. It writes command packets into a channel (`MilChannel_BeginCommand`,
`AppendCommandData`, `EndCommand`), commits batches (`MilChannel_CommitChannel`, `MilComposition_SyncFlush`), creates
and releases resources by handle (`MilResource_CreateOrAddRefOnChannel`, `ReleaseOnChannel`, `SendCommand`), attaches a
visual tree to a window (`MilVisualTarget_AttachToHwnd`), and polls notifications (`MilComposition_PeekNextMessage`).
Everything it shows is the composition engine's interpretation of that stream. So the engine here is:

1. **Transport** (`wpfgfx.c`): connection, channels, batches, handle table per channel, the notification queue, the
   composition-engine and media-system locks. A recorder writes every committed batch to a file with the command names
   from `wgx_command_types.h`, so a real program's stream can be captured once and replayed offline.
2. **Resources** (`wpfgfx_res.c`): one struct per resource type the stream creates (visual, transforms, brushes, pens,
   geometries, render data, glyph run, bitmap source, hwnd target), updated by its `MilCmd*Update` packets.
3. **Render** (`wpfgfx_draw.m`): a composition thread walks the visual tree of each target and draws it with
   CoreGraphics into the window's surface: transform, clip, opacity, solid and gradient brushes, pens, geometry,
   render-data instructions, glyph runs (CoreText glyph drawing), bitmaps (the WIC objects of slice 1, pulled through
   `CopyPixels`). Present goes through the same surface GDI painting uses (`gdi.h`), then a CAMetalLayer when the
   Metal path comes.
4. **Utilities**: the `MilUtility_*` geometry exports (bounds, hit test, flatten, widen, combine, area, arc to Bezier)
   are pure math, called from managed Geometry code. `core/geometry` is portable C++ and is the reference; CGPath covers
   bounds, stroking and (macOS 14) boolean combination.

Why not WpfGfx itself: its software path is an x86 code generator (fxjit) that cannot run on Apple silicon and would
have to be rewritten anyway; its hardware path is D3D9Ex, which DAISY's d9 layer implements only for games' needs. The
DUCE stream is a much smaller and stable contract, and a recorded stream makes every renderer change testable offline.

### PresentationNative: written, in pieces

- `IsWindows*OrGreater` (19): true up to Windows 10 RS5, `IsWindowsServer` false (DAISY presents Windows 10).
- `*Wrapper` (16, from the UIAutomation client side): forward to DAISY's user32.
- `MILGetClassificationTables`: Unicode script/break/mirroring tables in the layout Classification.cs reads, generated
  from the Unicode Character Database by a small Python generator into a C table.
- Line Services (`LoCreateContext`, `LoSetDoc`, `LoSetTabs`, `LoCreateLine`, `LoDisplayLine`, `LoEnumLine`, break records,
  hit testing): a small line formatter driving the managed callbacks (FetchRun, GetRunTextMetrics, GetGlyphs,
  GetGlyphPositions, DrawGlyphs): one line, then greedy breaking at UAX #14 opportunities, tabs, then bidi.
  TextBlock, Label and every control's content need it; FlowDocument does not need it first.
- PTS (`Fs*`, ~70): FlowDocument, RichTextBox and DocumentViewer layout. After the first window.
- `CreateTextAnalysisSource/Sink`, `GetScriptAnalysisList`, `GetNumberSubstitutionList`: script itemization for
  DirectWriteForwarder's TextAnalyzer, over the same classification tables.
- `NlLoad`/hyphenation: report unavailable (WPF then breaks without hyphenation).

### DirectWriteForwarder: DWrite over CoreText

DirectWriteForwarder (MIT, C++/CLI) wraps DWrite: `DWriteCreateFactory`, the system font collection, families, fonts,
font faces (glyph indices, design metrics, font tables), font files and loaders, and the text analyzer (script
analysis, glyph shaping, placements). The w64 side provides those COM interfaces over CoreText: `CTFontCopyTable` gives
the raw OpenType tables, so metrics (`hhea`, `OS/2`, `hmtx`, `head`) come from the font itself exactly as DWrite reads
them; shaping uses CoreText's own (`CTRun` glyphs and advances). netfix removes DirectWriteForwarder's CRT start-up
and gives its native method bodies throwing IL bodies (section 9). If one of them turns out to be on a program's path,
it can be recompiled from the dotnet/wpf C++ source with clang into a native object that daisynet links (the C++/CLI
managed-to-native calls become direct calls), or the C++/CLI wrapper rewritten as C# over a flat DWrite.
The first keeps WPF's own font logic and is the recommendation.

### WIC: ImageIO

`w64/wic.c`: factory, decoders (PNG, JPEG, GIF, BMP, TIFF, ICO/CUR, WebP, HEIF via ImageIO), frames, memory bitmaps
with locks, format converter, scaler, clipper, flip/rotator, palettes, pixel-format and codec information, IWICStream,
and all 94 `*_Proxy` exports WPF declares. `w64/wpfgfx.c`: `MILAddRef`, `MILRelease`, `MILQueryInterface`,
`MILCreateStreamFromStreamDescriptor`. Not yet: encoders (`CreateEncoder` answers COMPONENTNOTFOUND), metadata
readers, colour contexts, `CreateBitmapFromHBITMAP/HICON` (needs w64's GDI objects), indexed targets in the converter,
halftone palettes, 16-bit PNG at full depth, GIF sub-frames.

### UIAutomationCore, penimc, msctf: stubs that say no

- uiautomationcore: `UiaClientsAreListening` returns FALSE, so WPF builds no automation peers; `UiaReturnRawElementProvider`
  returns 0; the rest E_NOTIMPL. VoiceOver through NSAccessibility is a later item.
- penimc: switched off at the source with the AppContext switch
  `Switch.System.Windows.Input.Stylus.DisableStylusAndTouchSupport=true` (section 4); the exports fail as a guard.
- msctf: `TF_CreateThreadMgr` fails, which WPF's TextServicesLoader reads as "no text services"; IME through
  NSTextInputClient later.
- mscms (colour profiles) and milctrl (media): fail by name until a program needs them.

## 3. Order to a first window

1. **Done:** census tool; WIC over ImageIO; milcore IUnknown and the managed-stream bridge.
2. **Done:** daisynet binds underscored DLL names and sets the stylus switch; `w64/wpfstubs.c` answers the OS-version
   checks, the 16 `*Wrapper` exports (forwarded to user32 through the layer's table), uiautomationcore (all 65 WPF
   declares, with gap.c/gap2.c), msctf and penimc.
3. **Done offline, waiting for a recorded run:** milcore transport and recorder (`w64/wpfgfx_chan.c`, section 6). The
   program runs, its window opens empty, and `DAISY_MIL_RECORD` captures the real DUCE stream of Window + Grid +
   Button + TextBlock + Image. From here the renderer is offline work against recordings.
4. **Done offline:** renderer v1 on CoreGraphics (`w64/wpfgfx_draw.c`, section 7): visuals, transforms, clips,
   opacity, solid/linear/radial brushes, pens, rectangle/ellipse/line/path/group/combined geometry, render data, bitmaps,
   presented into the window through its DC; `tools/milrender.c` draws a recording into PNGs.
5. **Done offline, in part:** text (sections 8 and 9): classification tables, DirectWrite over CoreText with shaping,
   itemization exports, a paragraph layout engine, glyph runs drawn by the engine. Open: the `Lo*` binding of that engine
   to WPF's line-services callbacks.
6. **Images:** `MilResource_CreateCWICWrapperBitmap` and bitmap-source commands draw slice 1's pixels.
7. Later, in order of what programs hit: effects, layered windows, Metal present, PTS/FlowDocument, encoders,
   UIA to NSAccessibility, IME, media.

Each step has an offline proof before a program run: steps 3-6 replay recorded streams into a bitmap and compare
pixels with a capture of the same program on Windows.

## 4. Changes outside the new files

`winlayer()` binds `_w_<module>_<name>` by the import's own module key, so
`wpfgfx_cor3`, `presentationnative_cor3` and `penimc_cor3` resolve; `FEATURES` carries
`Switch.System.Windows.Input.Stylus.DisableStylusAndTouchSupport=true`.

## 5. Proofs

- `python3 tools/wpf_census.py --selftest`: PE export/import readers on a hand-built DLL, a folder without the
  runtime refused rather than read as empty, path table spot checks.
- `tests/wpf/wic_test.c` (build line in its header): 31 named arms through the same `*_Proxy` exports WPF binds, on
  images ImageIO writes with known pixels, including the refusals (short buffer, rectangle outside, unknown bytes,
  second writer, indexed target, unknown component) and a source the layer did not create.
- `tests/wpf/stubs_test.c`: 10 arms: version answers, wrappers forwarding their arguments (and failing soft when user32
  has no such function), TSF, UI Automation and pen refusals.
- `tests/wpf/milchan_test.c`: 22 arms: the transport driven as DUCE drives it, every UCE refusal, separate batches,
  handle reuse only after commit, the engine's table and bitmap ownership, notifications at WPF's offsets, event
  proxies, and the recording read back byte for byte. `python3 tools/milreplay.py --selftest`: 10 arms.
- `tests/wpf/text_test.c`: 19 arms: classification read the way Classification.cs reads it, DirectWrite against
  CoreText's own numbers, "Hello, World" laid out as the simple text path lays it out and drawn as a glyph run, live and
  replayed.
- `tests/wpf/para_test.c`: 11 arms: ligatures, Arabic joining forms, itemization through the PresentationNative
  exports, a wrapped paragraph with Hebrew and Arabic runs checked glyph by glyph against CoreText's typesetter (same
  breaks, same glyphs, same visual positions within 0.01 px), drawn and replayed, and the bold simulation.
- `tests/wpf/render_test.c`: 18 arms on a Window + Grid + Button scene sent as DUCE sends it: exact colours, edges on
  pixel boundaries, opacity blends within 1, gradients, clip, transforms, a path, a bitmap, an anti-aliased rim, the
  present into the window's DC, and the recording replayed offline into a PNG identical to the live picture.

## 6. milcore transport and recorder

`w64/wpfgfx_chan.c` is the client side of a milcore channel, written from dotnet/wpf's `core/uce/clientchannel.cpp`,
`htmaster.cpp` and `apifunc.cpp` so PresentationCore gets the same answers:

- connection (`WgxConnection_Create`), channels (`MilConnection_CreateChannel`/`DestroyChannel`), commands
  (`MilResource_SendCommand`, `MilChannel_BeginCommand`/`AppendCommandData`/`EndCommand`), batches
  (`MilChannel_CloseBatch`/`CommitChannel`), `MilComposition_SyncFlush`;
- the per-channel handle table: `CreateOrAddRefOnChannel` sends `MilCmdChannelCreateResource` for a new handle,
  `ReleaseOnChannel` sends `MilCmdChannelDeleteResource` at zero, `DuplicateHandle` sends `MilCmdChannelDuplicateHandle`;
  a deleted handle is reused only after the batch that deletes it is committed;
- `MilResource_SendCommandBitmapSource` hands the engine a reference to the IWICBitmapSource;
  `MilResource_CreateCWICWrapperBitmap` returns the source itself with one more reference;
- notifications: a queue per channel read by `MilComposition_PeekNextMessage` (WPF's 56-byte `MilMessage.Message`
  layout) and `WaitForNextMessage`, with `PostMessageW` to the notification window;
- `MILCreateEventProxy`, the recursive composition-engine and media-system locks, the version check (any version), and
  the small start-up exports (render options, perf ids, reverse P/Invoke wrappers).

The channel reports `ChannelMarshalTypeSameThread`. MediaContext enters interlocked presentation, waiting for a
`Presented` notification after every frame, only on a cross-thread channel, so until the engine presents frames
nothing waits on a notification it does not send. `MilCmdChannelRequestTier` gets no Caps reply yet: WPF keeps its
default tier.

The engine's side (`wpfgfx_engine_batch`, now in `wpfgfx_draw.c`) runs inside Commit: section 7.

**Recording.** `DAISY_MIL_RECORD=<file>` writes every committed batch plus the connection, channel, sync-flush, attach
and present events, timestamped, in the format described at the top of `wpfgfx_chan.c`; `DAISY_MIL_RECORD_MAX` bounds
it (256 MB by default, then it stops and says so). `python3 tools/milreplay.py <file>` prints one line per command
(MILCMD name, size, handle, resource type); `--summary` prints the totals and the handles still alive per channel;
`--hex N` dumps command bytes. Names follow dotnet/wpf release/8.0; an unknown number prints as a number.

Not in yet: glyph-cache and glyph-run exports (step 5), geometry utilities (`MilUtility_*`), render targets for
`RenderTargetBitmap`, D3DImage/InteropBitmap, media (`MILMedia*`, `MilResource_SendCommandMedia`), colour contexts.

## 7. The renderer

`w64/wpfgfx_draw.c` keeps the server-side resources per channel and draws each window target with CoreGraphics:

- **Resources.** Create/delete/duplicate make, drop and copy handle slots. Visual and target packets update their
  fields. Every other packet addressed to a live handle (brushes, pens, transforms, geometries, render data) is kept
  whole as the resource's current value and read when drawn, at the managed side's byte offsets
  (`Common/Graphics/Generated/wgx_commands.cs`, `Pack=1`).
- **Visual tree.** Per visual: offset after transform, clip in the visual's own space, alpha as a transparency layer,
  content (render data), then children in order. The target is cleared to its clear colour first.
- **Render data.** `{int Size; MILCMD Id}` records as RenderData.cs writes them: DrawLine, DrawRectangle,
  DrawRoundedRectangle, DrawEllipse, DrawGeometry, DrawImage (and their Animate forms at base values), PushClip,
  PushOpacity, PushTransform, guideline pushes, Pop.
- **Colour.** Brush colours arrive as scRGB floats and are turned back into sRGB bytes with WPF's own `ScRgbTosRgb`, then
  drawn in sRGB: a `#DDDDDD` brush paints exactly 0xDD. Gradients interpolate in linear sRGB or sRGB per their
  ColorInterpolationMode.
- **Geometry.** Rectangle (rounded radii clamped as WPF clamps them), ellipse, line, path (figures and line, Bezier,
  quadratic, arc and poly segments), group, combined (CoreGraphics' boolean path operations, macOS 14 and later).
  Pens: thickness, caps, joins, miter limit (WPF's limit is over half the thickness), any brush.
- **Present.** After each commit, every hwnd target on the channel is drawn and put into its window through
  `GetDC` + `w64_argb`, the path GDI painting takes into the window surface.
- **Offline.** `wpfgfx_replay` (and `tools/milrender.c`) runs a recording through the engine and writes every window
  target as `<prefix>-<channel>-<handle>.png`. Bitmaps are left out offline: their pixels lived in the recorded run.

Build and run the offline tool:

    clang -O1 -DDAISY_MANAGED -I w64 tools/milrender.c w64/wpfgfx_draw.c w64/wpfgfx_chan.c w64/wpfgfx.c w64/wic.c \
      -framework CoreFoundation -framework CoreGraphics -framework ImageIO -o build/milrender
    build/milrender <recording> <prefix>

Not drawn yet (skipped, never approximated as something else): Drawing content (DrawingGroup and
friends); image, visual and drawing brushes; dash styles; brush RelativeTransform; Reflect/Repeat spread (drawn as
Pad); opacity masks; effects; animations (base values are drawn); segment gap flags (gaps are stroked); 3D; DPI scale
beyond 1:1 (one device pixel is one surface pixel); a Caps reply for the rendering tier.

## 8. Text

**The path a TextBlock takes.** TextFormatterImp tries SimpleTextLine (managed) first; it falls back to FullTextLine,
which needs PresentationNative's line services, only when a run is not "simple". Simple means: every character's
classification flags allow the fast path (Typeface.CheckFastPathNominalGlyphs: no CharacterComplex, FastText or Ideo),
and the font's FontFaceLayoutInfo (computed in managed code from the GSUB/GPOS tables it reads with TryGetFontTable)
reports no default typographic features on those characters. The simple path needs exactly three native things:
the classification tables, glyph indices and design glyph metrics from DirectWrite, and glyph runs in the
compositor. Those are what this step provides. Whether the Mac's system font passes the GSUB check is the first thing
the recorded run on an Intel Mac answers; if it does not, line services come first in the next step.

**Classification** (`w64/wpfclass.c`, `MILGetClassificationTables`). PresentationNative's tables are not public, but
the managed side reads only Script, ItemClass, Flags and BiDi per class (LineBreak and BreakType are for line
services), so the classes are made from the Unicode data: one class per distinct attribute tuple, 412 of the 472
`UnicodeClass.Max` allows, built from the Mac's own ICU (`libicucore`, opened at run time) into the plane/page table
shape Classification.cs walks. About 90 ms at -O1 on first use (1.3 s in the sanitizer build). Fast text is limited to
the BMP; supplementary characters, surrogates, marks, RTL and every script that needs shaping are complex.

**DirectWrite** (`w64/dwrite.c`, `DWriteCreateFactory`). Factory, system collection (the Mac's families, plus "Segoe
UI", "Segoe UI Variable*" and "Global User Interface" as the system UI font when the Mac has no such face), custom
collections through the caller's collection/file loaders (WPF's font cache path), local font files and loader,
families, font lists, fonts (weight/stretch/style from OS/2, localized names from the name table), font faces
(metrics, design glyph metrics, glyph indices, font tables, files), and a text analyzer with nominal glyphs.
- Metrics: ascent/descent/line gap by DWrite's rule (OS/2 typo metrics under USE_TYPO_METRICS, else usWinAscent/Descent
  with the gap that keeps hhea's line spacing); underline from post, strikeout from OS/2; cap and x height from
  CoreText, which applies a variable font's metric variations.
- Optical size: the Mac's system font changes shape and width with point size when CoreText picks the optical size.
  DWrite's design units are one set for all sizes and WPF lays out with them, so a font with an `opsz` axis is pinned to
  the 12-point optical size for metrics and drawing alike (measured: the H's advance is 0.742 em at 12 pt and 0.699 em
  at 2048 pt unpinned; pinned, layout and drawing agree to 0.0000 px).

**DirectWriteForwarder's own code.** Decision: keep its IL. C++/CLI compiles the calls DirectWriteForwarder makes on
DWrite's COM interfaces as IL `calli` with an unmanaged calling convention, which NativeAOT compiles; those calls land on
`dwrite.c`'s vtables, and `DWriteCreateFactory` is reached through LoadLibrary/GetProcAddress, which the layer
answers from its own table. What NativeAOT cannot compile are methods whose bodies are machine code (C++/CLI's native
functions: the TrueType subsetter used for XPS font embedding, CRT helpers). `tools/wpf_census.py` lists them
("methods with machine-code bodies"). netfix gives each one a throwing IL body; one that turns out to be on the window
path would instead be built from DirectWriteForwarder's MIT C++ source with clang into a native object daisynet links.

**Glyph runs.** `MilCmdGlyphRunCreate` (76-byte packet, then glyph indices, advances and optional offsets) is kept like
any resource; `DrawGlyphRun` draws it with CoreText from the IDWriteFont it carries (the engine releases the reference
the managed side gave it), grayscale anti-aliased, with solid or gradient brushes. A recording keeps only the font
pointer, so the live engine writes one font record per font (record kind 11: pointer, traits, system-UI flag,
PostScript name) and a replay rebuilds the same font, pin included.

Not yet, in order: the `Lo*` binding (section 9);
`GetGlyphRunOutline` / `MilGlyphRun_GetGlyphOutline` (text as geometry); the `MilGlyphCache_*` exports (they fail by
name if a program reaches them); PTS.

Line services plan (`LineServices.cs`, `LineServicesCallbacks.cs`): `LoCreateContext` keeps the managed callback table
and context info; `LoCreateLine` fetches runs through `FetchRunRedefined` up to the paragraph end or the width, asks
`GetGlyphsRedefined` / `GetGlyphPositions` for each, breaks at the last UAX #14 opportunity (the LineBreak class the
classification tables already carry), and records the line; `LoQueryLineCpPpoint` / `LoQueryLinePointPcp` map between
character positions and points; `LoDisplayLine` hands each run back through `DrawGlyphs`; break records hold the
resume position. One line, left-to-right first; bidi and justification after.

## 9. Shaping, itemization and paragraph layout

**Shaping** (`dwrite.c`, `GetGlyphs` / `GetGlyphPlacements`). Each run (one script, one direction) is shaped by CoreText
on that face alone, so ligatures, kerning, contextual forms and mark positioning come from the font's own tables.
Glyphs return in logical order with DWrite's cluster map and glyph/text properties (cluster start 0x10, diacritic 0x20,
shaped alone 1); a mark joins its base's cluster. Characters the face has no glyph for get glyph 0: CoreText's own
fallback fonts are not this face, and WPF chooses fonts per character (its composite fonts) before it shapes, so
"font fallback" here means correct `HasCharacter` answers and real families for WPF's composite font entries.
Offsets follow GlyphRun.cs: left-to-right x = pen + offset; right-to-left x = pen - (nominal advance + offset).

**Simulations.** A bold request (600+) met by a face of 500 or lighter carries DWRITE_FONT_SIMULATIONS_BOLD; an italic
request met by an upright face carries OBLIQUE. Bold strokes the outline em/32 wide and adds em/32 to each advance;
oblique shears by 1/3. These amounts are this layer's: DWrite does not publish its own, and a capture on Windows would
settle them.

**Itemization** (`wpfitem.c`). `CreateTextAnalysisSource` (over the caller's text, with a number substitution from the
factory when a number culture is given), `CreateTextAnalysisSink`, and `GetScriptAnalysisList` /
`GetNumberSubstitutionList` returning the `DWriteTextAnalysisNode<T>` lists TextItemizer.h walks. `AnalyzeScript`
reports runs of one ICU script (common and inherited characters take their neighbours' script; controls are
NO_VISUAL); `AnalyzeNumberSubstitution` forwards the source's substitution. Digits are not yet substituted into a
locale's native digits.

**Paragraph layout** (`wpfpara.c`), the engine line services will sit on: UBA levels (ICU ubidi, per line for rule
L1), items from `AnalyzeScript` split by face and level, shaping per piece, greedy UAX #14 breaking (ICU's line
iterator; trailing white space does not count; an over-long word breaks at the last cluster that fits), each line's
pieces shaped again on their own, ordered visually (rule L2) and placed. Proved against CoreText's typesetter on a
paragraph with ligatures, Hebrew and Arabic: same line breaks, same glyphs, same visual positions (worst 0.0000 px).

**The `Lo*` binding is not written.** WPF's FullTextLine drives line services through about forty callbacks
(`LsContextInfo`, `LscbkRedefined`: FetchRunRedefined, FetchPap, FetchLineProps, GetRunTextMetrics, GetGlyphsRedefined,
GetGlyphPositions, DrawGlyphs, EnumText, the break-record and penalty-module calls, the installed object handlers for
inline objects and reversed runs) and reads back `LsLInfo`, `LsLineWidths`, `LsQSubInfo` and `LsTextCell`. The engine
above does the layout; the binding maps those callbacks onto it. It is written against LineServices.cs and
LineServicesCallbacks.cs and checked against a FullTextLine trace from a real run (an Intel Mac), because the callbacks'
order and units can only be confirmed there.

**DirectWriteForwarder's machine-code bodies.** NativeAOT cannot compile a C++/CLI method whose body is machine code.
`net/fix/Program.cs` gives every such method (code type Native or Unmanaged, other than a P/Invoke) an IL body that
throws PlatformNotSupportedException naming it, so a program that reaches one fails by name instead of the build
failing. `tools/wpf_census.py` lists them.

