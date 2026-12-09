#!/usr/bin/env python3
"""WPF census: every native function the WPF assemblies of the .NET Windows desktop runtime import, read from the
binaries themselves, and which of them a simple window (Window + Grid + Button + TextBlock + Image) reaches.

Why from the binaries: the dotnet/wpf sources name a constant (DllImport.MilCore) and the release they were cut from
is not always the one in the kit. The kit's own metadata is what NativeAOT binds, so its ImplMap table is the truth.

    python3 tools/wpf_census.py <kit or runtime dir> [--json out.json] [--all]

<kit> is a NuGet package folder (it finds microsoft.windowsdesktop.app.runtime.win-x64/<v>/runtimes/win-x64) or the
win-x64 folder itself. Prints one line per (module, entry point): the assemblies importing it, the signature, and
the path it is on ('window', 'text', 'image', 'focus', 'stylus' or '-'). The native DLLs the package ships next to the
IL (runtimes/win-x64/native) are read too: an import the shipped DLL does not export is marked '!export', which is
how a stale name in this table or a P/Invoke that can never bind shows up. DirectWriteForwarder is C++/CLI: its
native code imports through the PE import table, not ImplMap, so that table is listed for every mixed assembly.

Selftest: python3 tools/wpf_census.py --selftest (needs no kit)."""
import glob, json, os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import clrmeta  # noqa: E402

ASMS = ('PresentationCore', 'PresentationFramework', 'WindowsBase', 'System.Xaml', 'ReachFramework',
        'DirectWriteForwarder', 'UIAutomationTypes', 'UIAutomationProvider', 'UIAutomationClient',
        'PresentationFramework.Aero2', 'System.Windows.Controls.Ribbon')
# the native modules A7 has to provide; everything else (user32, gdi32, kernel32...) is the general Windows layer
WPF_NATIVE = ('wpfgfx_cor3', 'presentationnative_cor3', 'windowscodecs', 'windowscodecsext', 'd3d9', 'dwrite',
              'uiautomationcore', 'penimc_cor3', 'msctf', 'milctrl', 'mscms')

# The path of a simple window, from reading PresentationCore/PresentationFramework (dotnet/wpf release/8.0):
# MediaSystem.Startup, MediaContext, DUCE.Channel, HwndTarget, TextFormatter/LineServices, Classification,
# OSVersionHelper, BitmapDecoder/BitmapSource, StylusWisp. A name not listed is not reached by that window.
WINDOW = '''MilVersionCheck WgxConnection_Create WgxConnection_Disconnect WgxConnection_ShouldForceSoftwareForGraphicsStreamClient
 RenderOptions_EnableHardwareAccelerationInRdp RenderOptions_IsSoftwareRenderingForcedForProcess WpfGfx_SetDisableBoundsCheckProtection
 MilCompositionEngine_InitializePartitionManager MilCompositionEngine_DeinitializePartitionManager
 MilCompositionEngine_EnterCompositionEngineLock MilCompositionEngine_ExitCompositionEngineLock
 MilCompositionEngine_EnterMediaSystemLock MilCompositionEngine_ExitMediaSystemLock
 MilConnection_CreateChannel MilConnection_DestroyChannel MilChannel_SetNotificationWindow MilChannel_GetMarshalType
 MilChannel_BeginCommand MilChannel_AppendCommandData MilChannel_EndCommand MilChannel_CloseBatch MilChannel_CommitChannel
 MilComposition_SyncFlush MilComposition_PeekNextMessage MilComposition_WaitForNextMessage
 MilResource_CreateOrAddRefOnChannel MilResource_ReleaseOnChannel MilResource_SendCommand MilResource_DuplicateHandle
 MilResource_GetRefCountOnChannel MilContent_AttachToHwnd MilContent_DetachFromHwnd MilVisualTarget_AttachToHwnd
 MilVisualTarget_DetachFromHwnd MILCreateEventProxy MILUpdateSystemParametersInfo MILAddRef MILRelease MILQueryInterface
 MilCreateReversePInvokeWrapper MilReleasePInvokePtrBlocking GetNextPerfElementId
 IsWindowsXPOrGreater IsWindowsXPSP1OrGreater IsWindowsXPSP2OrGreater IsWindowsXPSP3OrGreater IsWindowsVistaOrGreater
 IsWindowsVistaSP1OrGreater IsWindowsVistaSP2OrGreater IsWindows7OrGreater IsWindows7SP1OrGreater IsWindows8OrGreater
 IsWindows8Point1OrGreater IsWindows10OrGreater IsWindows10TH1OrGreater IsWindows10TH2OrGreater IsWindows10RS1OrGreater
 IsWindows10RS2OrGreater IsWindows10RS3OrGreater IsWindows10RS4OrGreater IsWindows10RS5OrGreater IsWindowsServer
 UiaClientsAreListening UiaReturnRawElementProvider UiaHostProviderFromHwnd UiaRaiseAutomationEvent
 UiaRaiseAutomationPropertyChangedEvent UiaRaiseStructureChangedEvent UiaDisconnectProvider'''
TEXT = '''MILGetClassificationTables LoCreateContext LoDestroyContext LoSetDoc LoSetTabs LoCreateLine LoDisplayLine LoEnumLine
 LoAcquireBreakRecord LoDisposeBreakRecord LoCloneBreakRecord LoCreateBreaks LoQueryLineCpPpoint LoQueryLinePointPcp
 LocbkGetObjectHandlerInfo LoGetEscString CreateTextAnalysisSource CreateTextAnalysisSink GetScriptAnalysisList
 GetNumberSubstitutionList MilGlyphCache_BeginCommandAtRenderTime MilGlyphCache_AppendCommandDataAtRenderTime
 MilGlyphCache_EndCommandAtRenderTime MilGlyphRun_SetGeometryAtRenderTime DWriteCreateFactory'''
IMAGE = '''MILCreateStreamFromStreamDescriptor MilResource_CreateCWICWrapperBitmap MilResource_SendCommandBitmapSource
 WICCreateImagingFactory_Proxy IWICImagingFactory_CreateDecoderFromStream_Proxy IWICImagingFactory_CreateDecoderFromFileHandle_Proxy
 IWICImagingFactory_CreateComponentInfo_Proxy IWICImagingFactory_CreateFormatConverter_Proxy IWICImagingFactory_CreatePalette_Proxy
 IWICImagingFactory_CreateBitmapFromSource_Proxy IWICImagingFactory_CreateBitmapScaler_Proxy IWICImagingFactory_CreateStream_Proxy
 IWICStream_InitializeFromMemory_Proxy IWICStream_InitializeFromIStream_Proxy IWICBitmapDecoder_GetDecoderInfo_Proxy
 IWICBitmapCodecInfo_GetContainerFormat_Proxy IWICBitmapCodecInfo_DoesSupportMultiframe_Proxy
 IWICBitmapCodecInfo_DoesSupportAnimation_Proxy IWICBitmapCodecInfo_DoesSupportLossless_Proxy IWICComponentInfo_GetCLSID_Proxy
 IWICBitmapDecoder_GetFrameCount_Proxy IWICBitmapDecoder_GetFrame_Proxy IWICBitmapDecoder_CopyPalette_Proxy
 IWICBitmapDecoder_GetColorContexts_Proxy IWICBitmapDecoder_GetMetadataQueryReader_Proxy IWICBitmapDecoder_GetPreview_Proxy
 IWICBitmapDecoder_GetThumbnail_Proxy IWICBitmapFrameDecode_GetColorContexts_Proxy IWICBitmapFrameDecode_GetMetadataQueryReader_Proxy
 IWICBitmapFrameDecode_GetThumbnail_Proxy IWICBitmapSource_GetSize_Proxy IWICBitmapSource_GetPixelFormat_Proxy
 IWICBitmapSource_GetResolution_Proxy IWICBitmapSource_CopyPalette_Proxy IWICBitmapSource_CopyPixels_Proxy
 IWICFormatConverter_Initialize_Proxy IWICBitmapScaler_Initialize_Proxy IWICPalette_GetColorCount_Proxy IWICPalette_GetColors_Proxy
 IWICPalette_GetType_Proxy IWICPalette_HasAlpha_Proxy IWICPixelFormatInfo_GetBitsPerPixel_Proxy
 IWICPixelFormatInfo_GetChannelCount_Proxy IWICPixelFormatInfo_GetChannelMask_Proxy WICConvertBitmapSource'''
FOCUS = 'TF_CreateThreadMgr TF_CreateCategoryMgr TF_CreateDisplayAttributeMgr TF_CreateInputProcessorProfiles'
# StylusWisp starts a pen thread for every window unless the Stylus/Touch switch turns it off (see docs/WPF.md)
STYLUS = '''CreateResetEvent DestroyResetEvent RaiseResetEvent GetPenEvent GetPenEventMultiple GetLastSystemEventData
 LockWispObjectFromGit UnlockWispObjectFromGit RegisterDllForSxSCOM'''
PATH = {n: p for p, s in (('window', WINDOW), ('text', TEXT), ('image', IMAGE), ('focus', FOCUS), ('stylus', STYLUS))
        for n in s.split()}


def modkey(m):   # the same folding daisynet applies: case and extension do not name a different DLL
    m = m.lower()
    for e in ('.dll', '.drv', '.ocx'):
        if m.endswith(e): return m[:-len(e)]
    return m


def pe_dirs(d):
    """(sections, export dir rva/size, import dir rva/size) of a PE32/PE32+ image"""
    pe = struct.unpack_from('<I', d, 0x3c)[0]; o = pe + 24
    plus = struct.unpack_from('<H', d, o)[0] == 0x20b; dd = o + (112 if plus else 96)
    n = struct.unpack_from('<H', d, pe + 6)[0]; so = o + struct.unpack_from('<H', d, pe + 20)[0]
    secs = [struct.unpack_from('<IIII', d, so + 40 * i + 8) for i in range(n)]   # vsize, va, rawsize, rawptr
    return secs, struct.unpack_from('<II', d, dd), struct.unpack_from('<II', d, dd + 8), plus


def rva(secs, r):
    for vs, va, rs, rp in secs:
        if va <= r < va + max(vs, rs): return r - va + rp
    return None


def cstr(d, o): return d[o:d.index(b'\0', o)].decode('latin-1')


def pe_exports(path):
    d = open(path, 'rb').read(); secs, (er, _), _, _ = pe_dirs(d)
    if not er: return set()
    e = rva(secs, er); n = struct.unpack_from('<I', d, e + 24)[0]; names = rva(secs, struct.unpack_from('<I', d, e + 32)[0])
    return {cstr(d, rva(secs, struct.unpack_from('<I', d, names + 4 * i)[0])) for i in range(n)}


def pe_imports(path):
    """{dll: [names]} of the PE import table (ordinals as '#n')"""
    d = open(path, 'rb').read(); secs, _, (ir, _), plus = pe_dirs(d); out = {}
    if not ir: return out
    p = rva(secs, ir); w = 8 if plus else 4; hi = 1 << (63 if plus else 31)
    while True:
        oft, _, _, nm, ft = struct.unpack_from('<IIIII', d, p); p += 20
        if not nm: break
        t = rva(secs, oft or ft); names = out.setdefault(cstr(d, rva(secs, nm)), [])
        while True:
            v = struct.unpack_from('<Q' if plus else '<I', d, t)[0]; t += w
            if not v: break
            names.append(f'#{v & 0xffff}' if v & hi else cstr(d, rva(secs, v & 0x7fffffff) + 2))
    return out


def implmap(path):
    """every P/Invoke of an assembly: (module, entry point, declaring type, signature or the method name)"""
    m = clrmeta.Meta(path); nt = m.rows.get(0x02, 0); starts = [m.row(0x02, i)[5] for i in range(1, nt + 1)]; out = []
    for k in range(1, m.rows.get(0x1c, 0) + 1):
        flags, fwd, name, scope = m.row(0x1c, k)
        mod = m.s(m.row(0x1a, scope)[0])
        if fwd & 1 == 0: out.append((mod, m.s(name), '(field)', '')); continue
        mi = fwd >> 1; t = max((j for j in range(nt) if starts[j] <= mi), default=0) + 1
        sig = m.signature(mi) or m.s(m.row(0x06, mi)[3]) + '(...)'
        out.append((mod, m.s(name), m.typename(0, t), sig))
    return out


def native_methods(path):
    """methods of a mixed-mode (C++/CLI) assembly whose bodies are machine code, not IL: ImplFlags code type Native (1)
    or Unmanaged (4), and not a P/Invoke (Flags 0x2000). NativeAOT cannot compile these; each needs a native object or a
    replacement. (type, method)"""
    m = clrmeta.Meta(path); nt = m.rows.get(0x02, 0); starts = [m.row(0x02, i)[5] for i in range(1, nt + 1)]; out = []
    for mi in range(1, m.rows.get(0x06, 0) + 1):
        rva, impl, flags, name = m.row(0x06, mi)[:4]
        if (impl & 3 == 1 or impl & 4) and not flags & 0x2000:
            t = max((j for j in range(nt) if starts[j] <= mi), default=0) + 1
            out.append((m.typename(0, t), m.s(name)))
    return out


def find_runtime(root):
    if os.path.isdir(os.path.join(root, 'lib')) and os.path.isdir(os.path.join(root, 'native')): return root
    hits = sorted(glob.glob(os.path.join(root, '**', 'microsoft.windowsdesktop.app.runtime.win-x64', '*', 'runtimes', 'win-x64'),
                            recursive=True)) or sorted(glob.glob(os.path.join(root, '*', 'runtimes', 'win-x64')))
    if not hits: sys.exit(f'wpf_census: no microsoft.windowsdesktop.app.runtime.win-x64 under {root}')
    return hits[-1]   # the newest version folder sorts last for 8.0.x


def census(rt):
    lib = (glob.glob(os.path.join(rt, 'lib', 'net*')) or [rt])[0]; nat = os.path.join(rt, 'native')
    exports = {}
    for x in glob.glob(os.path.join(nat, '*.dll')):
        try: exports[modkey(os.path.basename(x))] = pe_exports(x)
        except (struct.error, ValueError, TypeError, IndexError) as e: print(f'wpf_census: {x}: exports not read ({e})')
    rows, mixed, natives_of = {}, {}, {}
    for a in ASMS:
        x = os.path.join(lib, a + '.dll')
        if not os.path.exists(x): print(f'wpf_census: {a}.dll not in {lib}'); continue
        try:
            for mod, ep, typ, sig in implmap(x):
                r = rows.setdefault((modkey(mod), ep), {'module': modkey(mod), 'entry': ep, 'sig': sig, 'types': set(), 'asms': set()})
                r['types'].add(typ); r['asms'].add(a)
        except (ValueError, struct.error, IndexError, KeyError) as e: print(f'wpf_census: {a}: metadata not read ({e})')
        try:
            pi = pe_imports(x)
            if pi: mixed[a] = pi   # IL-only assemblies import only mscoree!_CorDllMain
            if a == 'DirectWriteForwarder': natives_of[a] = native_methods(x)
        except (struct.error, TypeError) as e: print(f'wpf_census: {a}: import table not read ({e})')
    for r in rows.values():
        r['path'] = PATH.get(r['entry'], '-')
        ex = exports.get(r['module']); r['export'] = None if ex is None else r['entry'] in ex
    return rows, {a: v for a, v in mixed.items() if set(map(modkey, v)) - {'mscoree'}}, sorted(exports), natives_of


def report(rows, mixed, natives, everything, natives_of=None):
    by = {}
    for r in rows.values(): by.setdefault(r['module'], []).append(r)
    print('module                     imports  window  text  image  focus  stylus  !export')
    for k in sorted(by, key=lambda k: (k not in WPF_NATIVE, -len(by[k]))):
        v = by[k]; c = lambda p: sum(1 for r in v if r['path'] == p)
        print(f'{k:26} {len(v):7} {c("window"):7} {c("text"):5} {c("image"):6} {c("focus"):6} {c("stylus"):7} '
              f'{sum(1 for r in v if r["export"] is False):8}')
    print(f'native DLLs shipped with the kit: {", ".join(natives) or "(none found)"}')
    for k in sorted(by):
        if k not in WPF_NATIVE and not everything: continue
        print(f'\n## {k}')
        for r in sorted(by[k], key=lambda r: (r['path'] == '-', r['path'], r['entry'])):
            flag = ' !export' if r['export'] is False else ''
            print(f'  {r["path"]:6} {r["entry"]:56} {",".join(sorted(r["asms"]))}{flag}\n         {r["sig"]}')
    for a, v in (natives_of or {}).items():
        print(f'\n## {a}: {len(v)} methods with machine-code bodies (NativeAOT cannot compile them)')
        for t, n in v: print(f'  {t}::{n}')
    for a, v in mixed.items():
        print(f'\n## {a}: native code imports (C++/CLI, PE import table)')
        for dll, names in sorted(v.items()): print(f'  {dll}: {len(names)}: {" ".join(sorted(names))}')


def selftest():
    import tempfile
    ok = fails = 0
    def arm(name, cond, got):
        nonlocal ok, fails
        print(('ok   ' if cond else 'FAIL ') + name + f' (got {got})'); ok += bool(cond); fails += not cond
    # a minimal PE32+ with one export and one import, written by hand, to prove both readers on known bytes
    d = bytearray(0x600); struct.pack_into('<I', d, 0x3c, 0x40); d[0x40:0x44] = b'PE\0\0'
    struct.pack_into('<HH', d, 0x44, 0x8664, 1); struct.pack_into('<H', d, 0x54, 240); struct.pack_into('<H', d, 0x58, 0x20b)
    dd = 0x58 + 112; struct.pack_into('<II', d, dd, 0x1000, 40); struct.pack_into('<II', d, dd + 8, 0x1100, 40)
    so = 0x58 + 240; struct.pack_into('<IIII', d, so + 8, 0x300, 0x1000, 0x300, 0x200)
    o = lambda r: r - 0x1000 + 0x200   # raw data after the headers
    struct.pack_into('<I', d, o(0x1000) + 24, 1); struct.pack_into('<I', d, o(0x1000) + 32, 0x1040)
    struct.pack_into('<I', d, o(0x1040), 0x1050); d[o(0x1050):o(0x1050) + 15] = b'MILCreateFactor'; d[o(0x1050) + 15] = 0x79
    struct.pack_into('<IIIII', d, o(0x1100), 0x1140, 0, 0, 0x1160, 0x1140)
    struct.pack_into('<Q', d, o(0x1140), 0x1170); d[o(0x1160):o(0x1160) + 10] = b'dwrite.dll'
    d[o(0x1172):o(0x1172) + 19] = b'DWriteCreateFactory'
    with tempfile.TemporaryDirectory() as t:
        p = os.path.join(t, 'x.dll'); open(p, 'wb').write(d)
        arm('the export reader finds the one name a hand-built DLL exports', pe_exports(p) == {'MILCreateFactory'}, pe_exports(p))
        arm('the import reader finds dwrite!DWriteCreateFactory in a hand-built import table',
            pe_imports(p) == {'dwrite.dll': ['DWriteCreateFactory']}, pe_imports(p))
        arm('a folder with no desktop runtime is refused, not read as "no imports"',
            _exits(lambda: find_runtime(t)), 'SystemExit')
    arm('USER32.DLL and user32 fold to one module', modkey('USER32.DLL') == modkey('user32') == 'user32', modkey('USER32.DLL'))
    arm('the window path names the channel commit and the text path names line services',
        PATH.get('MilChannel_CommitChannel') == 'window' and PATH.get('LoCreateLine') == 'text', (PATH.get('MilChannel_CommitChannel'), PATH.get('LoCreateLine')))
    arm('an import no path names reads "-" (FlowDocument PTS is not on a simple window)', PATH.get('FsCreatePageFinite', '-') == '-', PATH.get('FsCreatePageFinite', '-'))
    print(f'{ok} ok, {fails} failed'); return fails == 0


def _exits(f):
    try: f()
    except SystemExit: return True
    return False


def main():
    a = sys.argv[1:]
    if a[:1] == ['--selftest']: sys.exit(0 if selftest() else 1)
    if not a: sys.exit(__doc__)
    rt = find_runtime(a[0]); print(f'wpf_census: {rt}')
    rows, mixed, natives, natives_of = census(rt)
    if not rows: sys.exit('wpf_census: no P/Invoke read from any WPF assembly: the census is UNKNOWN, not empty')
    report(rows, mixed, natives, '--all' in a, natives_of)
    if '--json' in a:
        out = a[a.index('--json') + 1]
        tmp = out + '.tmp'
        json.dump({'runtime': os.path.basename(os.path.dirname(os.path.dirname(rt))) or rt,
                   'imports': [dict(r, types=sorted(r['types']), asms=sorted(r['asms'])) for r in rows.values()],
                   'mixed': mixed, 'native_methods': natives_of}, open(tmp, 'w'), indent=1)
        os.replace(tmp, out); print(f'wpf_census: wrote {out}')


if __name__ == '__main__':
    main()
