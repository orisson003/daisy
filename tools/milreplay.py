#!/usr/bin/env python3
"""Print a milcore recording: every command batch a WPF program sent its composition engine.

A recording is made by running the program with DAISY_MIL_RECORD=<file> (w64/wpfgfx_chan.c writes it; the format is
described at the top of that file). This prints one line per record and one per command in a batch, with the
command's MILCMD name, its size, the resource handle it addresses, and for resource creation and deletion the
resource type. The renderer is built and checked against these recordings offline.

    python3 tools/milreplay.py <recording> [--summary] [--hex N]

--summary prints only the totals: records, batches, commands by name, resources created by type, and the handles
still alive on each channel at the end. --hex N also dumps the first N bytes of every command.
Selftest: python3 tools/milreplay.py --selftest

Names follow dotnet/wpf release/8.0 (WpfGfx/include/Generated/wgx_command_types.h, wgx_resource_types.h), the release
the .NET 8 desktop runtime is built from. A number with no name prints as MilCmd#<hex>, never as another name."""
import collections, struct, sys

# MilCmd<name> by value (sparse: the enum skips values)
CMDS = dict((int(k, 16), v) for k, v in (x.split(':') for x in """
0:Invalid 1:TransportSyncFlush 2:TransportDestroyResourcesOnChannel 3:PartitionRegisterForNotifications
4:ChannelRequestTier 5:PartitionSetVBlankSyncMode 6:PartitionNotifyPresent 7:ChannelCreateResource
8:ChannelDeleteResource 9:ChannelDuplicateHandle a:D3DImage b:D3DImagePresent c:BitmapSource
d:BitmapInvalidate e:DoubleResource f:ColorResource 10:PointResource 11:RectResource 12:SizeResource
13:MatrixResource 14:Point3DResource 15:Vector3DResource 16:QuaternionResource 17:MediaPlayer 18:RenderData
19:EtwEventResource 1a:VisualCreate 1b:VisualSetOffset 1c:VisualSetTransform 1d:VisualSetEffect
1e:VisualSetCacheMode 1f:VisualSetClip 20:VisualSetAlpha 21:VisualSetRenderOptions 22:VisualSetContent
23:VisualSetAlphaMask 24:VisualRemoveAllChildren 25:VisualRemoveChild 26:VisualInsertChildAt
27:VisualSetGuidelineCollection 28:VisualSetScrollableAreaClip 29:Viewport3DVisualSetCamera
2a:Viewport3DVisualSetViewport 2b:Viewport3DVisualSet3DChild 2c:Visual3DSetContent 2d:Visual3DSetTransform
2e:Visual3DRemoveAllChildren 2f:Visual3DRemoveChild 30:Visual3DInsertChildAt 31:HwndTargetCreate
32:HwndTargetSuppressLayered 33:TargetUpdateWindowSettings 34:GenericTargetCreate 35:TargetSetRoot
36:TargetSetClearColor 37:TargetInvalidate 38:TargetSetFlags 39:HwndTargetDpiChanged 3a:GlyphRunCreate
3b:DoubleBufferedBitmap 3c:DoubleBufferedBitmapCopyForward 3d:PartitionNotifyPolicyChangeForNonInteractiveMode
57:AxisAngleRotation3D 58:QuaternionRotation3D 59:PerspectiveCamera 5a:OrthographicCamera 5b:MatrixCamera
5c:Model3DGroup 5d:AmbientLight 5e:DirectionalLight 5f:PointLight 60:SpotLight 61:GeometryModel3D
62:MeshGeometry3D 63:MaterialGroup 64:DiffuseMaterial 65:SpecularMaterial 66:EmissiveMaterial
67:Transform3DGroup 68:TranslateTransform3D 69:ScaleTransform3D 6a:RotateTransform3D 6b:MatrixTransform3D
6c:PixelShader 6d:ImplicitInputBrush 6e:BlurEffect 6f:DropShadowEffect 70:ShaderEffect 71:DrawingImage
72:TransformGroup 73:TranslateTransform 74:ScaleTransform 75:SkewTransform 76:RotateTransform
77:MatrixTransform 78:LineGeometry 79:RectangleGeometry 7a:EllipseGeometry 7b:GeometryGroup
7c:CombinedGeometry 7d:PathGeometry 7e:SolidColorBrush 7f:LinearGradientBrush 80:RadialGradientBrush
81:ImageBrush 82:DrawingBrush 83:VisualBrush 84:BitmapCacheBrush 85:DashStyle 86:Pen 87:GeometryDrawing
88:GlyphRunDrawing 89:ImageDrawing 8a:VideoDrawing 8b:DrawingGroup 8c:GuidelineSet 8d:BitmapCache
8e:ValidateStructureOrder
""".split()))
# TYPE_<name> by value
RES = dict((int(k), v) for k, v in (x.split(':') for x in """
0:NULL 1:MEDIAPLAYER 2:ROTATION3D 3:AXISANGLEROTATION3D 4:QUATERNIONROTATION3D 5:CAMERA 6:PROJECTIONCAMERA
7:PERSPECTIVECAMERA 8:ORTHOGRAPHICCAMERA 9:MATRIXCAMERA 10:MODEL3D 11:MODEL3DGROUP 12:LIGHT 13:AMBIENTLIGHT
14:DIRECTIONALLIGHT 15:POINTLIGHTBASE 16:POINTLIGHT 17:SPOTLIGHT 18:GEOMETRYMODEL3D 19:GEOMETRY3D
20:MESHGEOMETRY3D 21:MATERIAL 22:MATERIALGROUP 23:DIFFUSEMATERIAL 24:SPECULARMATERIAL 25:EMISSIVEMATERIAL
26:TRANSFORM3D 27:TRANSFORM3DGROUP 28:AFFINETRANSFORM3D 29:TRANSLATETRANSFORM3D 30:SCALETRANSFORM3D
31:ROTATETRANSFORM3D 32:MATRIXTRANSFORM3D 33:PIXELSHADER 34:IMPLICITINPUTBRUSH 35:EFFECT 36:BLUREFFECT
37:DROPSHADOWEFFECT 38:SHADEREFFECT 39:VISUAL 40:VIEWPORT3DVISUAL 41:VISUAL3D 42:GLYPHRUN 43:RENDERDATA
44:DRAWINGCONTEXT 45:RENDERTARGET 46:HWNDRENDERTARGET 47:GENERICRENDERTARGET 48:ETWEVENTRESOURCE
49:DOUBLERESOURCE 50:COLORRESOURCE 51:POINTRESOURCE 52:RECTRESOURCE 53:SIZERESOURCE 54:MATRIXRESOURCE
55:POINT3DRESOURCE 56:VECTOR3DRESOURCE 57:QUATERNIONRESOURCE 58:IMAGESOURCE 59:DRAWINGIMAGE 60:TRANSFORM
61:TRANSFORMGROUP 62:TRANSLATETRANSFORM 63:SCALETRANSFORM 64:SKEWTRANSFORM 65:ROTATETRANSFORM
66:MATRIXTRANSFORM 67:GEOMETRY 68:LINEGEOMETRY 69:RECTANGLEGEOMETRY 70:ELLIPSEGEOMETRY 71:GEOMETRYGROUP
72:COMBINEDGEOMETRY 73:PATHGEOMETRY 74:BRUSH 75:SOLIDCOLORBRUSH 76:GRADIENTBRUSH 77:LINEARGRADIENTBRUSH
78:RADIALGRADIENTBRUSH 79:TILEBRUSH 80:IMAGEBRUSH 81:DRAWINGBRUSH 82:VISUALBRUSH 83:BITMAPCACHEBRUSH
84:DASHSTYLE 85:PEN 86:DRAWING 87:GEOMETRYDRAWING 88:GLYPHRUNDRAWING 89:IMAGEDRAWING 90:VIDEODRAWING
91:DRAWINGGROUP 92:GUIDELINESET 93:CACHEMODE 94:BITMAPCACHE 95:BITMAPSOURCE 96:DOUBLEBUFFEREDBITMAP
97:D3DIMAGE 98:LAST
""".split()))
# render-data instructions (MilDraw*/MilPush*/MilPop, 0x3e-0x56), inside a RenderData command as {int Size; MILCMD Id} records
RDI = dict(enumerate('''DrawLine DrawLineAnimate DrawRectangle DrawRectangleAnimate DrawRoundedRectangle DrawRoundedRectangleAnimate DrawEllipse DrawEllipseAnimate DrawGeometry DrawImage DrawImageAnimate DrawGlyphRun DrawDrawing DrawVideo DrawVideoAnimate PushClip PushOpacityMask PushOpacity PushOpacityAnimate PushTransform PushGuidelineSet PushGuidelineY1 PushGuidelineY2 PushEffect Pop'''.split(), 0x3e))
KINDS = {1: 'version', 2: 'connect', 3: 'channel', 4: 'destroy', 5: 'batch', 6: 'syncflush', 7: 'attach', 8: 'detach',
         9: 'notifywindow', 10: 'present', 11: 'font'}
# commands whose second word is not a resource handle
NOHANDLE = {'TransportSyncFlush', 'TransportDestroyResourcesOnChannel', 'PartitionRegisterForNotifications',
            'ChannelRequestTier', 'PartitionSetVBlankSyncMode', 'PartitionNotifyPresent', 'GlyphBitmap', 'GlyphBitmapRemove'}


def cmdname(v): return CMDS.get(v, f'#{v:x}')


def records(data):
    """(kind, channel, payload, nanoseconds) for every record; raises ValueError on a damaged file"""
    if data[:8] != b'DAISYMIL': raise ValueError('not a milcore recording (no DAISYMIL header)')
    ver = struct.unpack_from('<I', data, 8)[0]
    if ver != 1: raise ValueError(f'recording version {ver}, this reader knows 1')
    o = 12
    while o < len(data):
        if o + 24 > len(data): raise ValueError(f'record header cut short at byte {o}')
        kind, ch, n, _, t = struct.unpack_from('<IIIIQ', data, o); o += 24
        if o + n > len(data): raise ValueError(f'record at byte {o - 24} claims {n} bytes, {len(data) - o} left')
        yield kind, ch, data[o:o + n], t
        o += n + (4 - n % 4) % 4


def commands(batch):
    """the packets of one batch, in order; raises ValueError on a malformed item"""
    o = 0
    while o < len(batch):
        if o + 4 > len(batch): raise ValueError(f'item size cut short at {o}')
        n = struct.unpack_from('<I', batch, o)[0]
        if n < 4 or o + 4 + n > len(batch): raise ValueError(f'item at {o} claims {n} bytes of {len(batch) - o - 4}')
        yield batch[o + 4:o + 4 + n]
        o += 4 + n + (4 - n % 4) % 4


def instructions(c):
    """the instruction names of a RenderData command (12-byte header, then records whose Size counts their 8-byte header)"""
    o, out = 12, []
    while o + 8 <= len(c):
        n, i = struct.unpack_from('<iI', c, o)
        if n < 8 or o + n > len(c): out.append(f'<record at {o} claims {n} bytes>'); break
        out.append(RDI.get(i, f'#{i:x}')); o += n
    return out


def describe(c):
    t = struct.unpack_from('<I', c)[0]; name = cmdname(t); w = struct.unpack_from(f'<{len(c) // 4}I', c[:len(c) // 4 * 4])
    s = f'{name} ({len(c)} B)'
    if name in ('ChannelCreateResource', 'ChannelDeleteResource') and len(w) >= 3:
        s += f' handle {w[1]} {RES.get(w[2], f"#{w[2]}")}'
    elif name == 'ChannelDuplicateHandle' and len(w) >= 4:
        s += f' handle {w[1]} -> channel {w[2]} handle {w[3]}'
    elif name not in NOHANDLE and len(w) >= 2:
        s += f' handle {w[1]}'
    return s


def replay(data, out, summary=False, hexn=0):
    counts, made, live, nrec, nbatch = collections.Counter(), collections.Counter(), collections.defaultdict(dict), 0, 0
    t0 = None
    for kind, ch, p, t in records(data):
        nrec += 1; t0 = t if t0 is None else t0; ms = (t - t0) / 1e6
        k = KINDS.get(kind, f'kind{kind}')
        if kind == 5:
            nbatch += 1; cs = list(commands(p))
            if not summary: out.write(f'{ms:10.3f} ms  channel {ch}  batch of {len(cs)}\n')
            for c in cs:
                w = struct.unpack_from(f'<{min(len(c) // 4, 4)}I', c)
                name = cmdname(w[0]); counts[name] += 1
                if name == 'ChannelCreateResource': made[RES.get(w[2], f'#{w[2]}')] += 1; live[ch][w[1]] = RES.get(w[2], f'#{w[2]}')
                elif name == 'ChannelDeleteResource': live[ch].pop(w[1], None)
                elif name == 'ChannelDuplicateHandle' and w[1] in live[ch]: live[w[2]][w[3]] = live[ch][w[1]]
                if not summary:
                    out.write(f'              {describe(c)}\n')
                    if hexn: out.write(f'                {c[:hexn].hex(" ")}\n')
                    if name == 'RenderData' and instructions(c): out.write(f'                {" ".join(instructions(c))}\n')
        elif not summary:
            extra = ''
            if kind == 1: extra = f' sdk 0x{struct.unpack_from("<I", p)[0]:08x}'
            elif kind == 2: extra = f' connection {ch} {"synchronous" if struct.unpack_from("<I", p)[0] else "asynchronous"}'
            elif kind == 3: c, r = struct.unpack_from('<II', p); extra = f' on connection {c}' + (f', reference channel {r}' if r else '')
            elif kind in (7, 8): w, h = struct.unpack_from('<QQ', p); extra = f' {"visual target" if w == 1 else "content"} hwnd 0x{h:x}'
            elif kind == 9: h, m = struct.unpack_from('<QQ', p); extra = f' hwnd 0x{h:x} message 0x{m:x}'
            elif kind == 11:
                ptr, tr, ui = struct.unpack_from('<QII', p); nm = "system UI font" if ui else p[16:].split(b"\0")[0].decode("utf-8", "replace")
                extra = f' 0x{ptr:x} = {nm}' + (f' traits 0x{tr:x}' if tr else '')
            out.write(f'{ms:10.3f} ms  {k}{"" if kind in (1, 2, 7, 8, 11) else f" {ch}" if kind == 3 else f" channel {ch}"}{extra}\n')
    out.write(f'{nrec} records, {nbatch} batches, {sum(counts.values())} commands\n')
    for n, c in counts.most_common(): out.write(f'  {c:7} {n}\n')
    if made: out.write('resources created: ' + ', '.join(f'{n} {c}' for n, c in made.most_common()) + '\n')
    for ch in sorted(live):
        if live[ch]: out.write(f'channel {ch}: {len(live[ch])} handles alive at the end\n')
    return counts, made, live


def _rec(kind, ch, payload):
    return struct.pack('<IIIIQ', kind, ch, len(payload), 0, 1000 * kind) + payload + b'\0' * ((4 - len(payload) % 4) % 4)


def _item(b): return struct.pack('<I', len(b)) + b + b'\0' * ((4 - len(b) % 4) % 4)


def selftest():
    import io
    ok = bad = 0
    def arm(name, cond, got):
        nonlocal ok, bad
        print(('ok   ' if cond else 'FAIL ') + f'{name} (got {got})'); ok += bool(cond); bad += not cond
    inv = {v: k for k, v in CMDS.items()}; rinv = {v: k for k, v in RES.items()}
    arm('the tables hold 118 commands and 99 resource types', len(CMDS) == 118 and len(RES) == 99, (len(CMDS), len(RES)))
    arm('MilCmdChannelCreateResource is 7 and TYPE_VISUAL is 39, as in wgx_command_types.h / wgx_resource_types.h',
        inv['ChannelCreateResource'] == 7 and rinv['VISUAL'] == 39, (inv['ChannelCreateResource'], rinv['VISUAL']))
    b = (_item(struct.pack('<III', 7, 1, rinv['VISUAL'])) + _item(struct.pack('<IIdd', inv['VisualSetOffset'], 1, 1.5, 2.5)) +
         _item(struct.pack('<III', inv['RenderData'], 2, 5) + b'abcde') + _item(struct.pack('<IIII', 9, 1, 2, 7)) +
         _item(struct.pack('<III', 8, 1, rinv['VISUAL'])))
    data = b'DAISYMIL' + struct.pack('<I', 1) + _rec(1, 0, struct.pack('<I', 0x200)) + _rec(3, 1, struct.pack('<II', 1, 0)) + _rec(5, 1, b)
    out = io.StringIO(); counts, made, live = replay(data, out)
    text = out.getvalue()
    arm('a batch reads back as its five commands in order', [l.split()[0] for l in text.splitlines() if l.startswith(' ' * 14) and l[14] != ' '] ==
        ['ChannelCreateResource', 'VisualSetOffset', 'RenderData', 'ChannelDuplicateHandle', 'ChannelDeleteResource'], text.count('\n'))
    arm('a 17-byte command (render data with 5 bytes) keeps its size and the next item stays aligned', 'RenderData (17 B) handle 2' in text, 'see text')
    arm('create, duplicate onto channel 2, delete: channel 1 has nothing alive, channel 2 keeps the duplicate',
        not live[1] and live[2] == {7: 'VISUAL'}, dict(live))
    rd = struct.pack('<III', inv['RenderData'], 2, 48) + struct.pack('<iI', 40, 0x40) + b'\0' * 32 + struct.pack('<iI', 8, 0x56)
    arm('render data reads as its instructions', instructions(rd) == ['DrawRectangle', 'Pop'], instructions(rd))
    arm('an unnamed command prints by number, not under another name', describe(struct.pack('<II', 0x7fff, 3)).startswith('#7fff'), describe(struct.pack('<II', 0x7fff, 3)))
    for name, bad_data in (('a file without the header', b'XXXXXXXX' + data[8:]), ('a record cut short', data[:-3]),
                           ('an item larger than its batch', data[:-4 * 4] + struct.pack('<I', 999) + data[-12:])):
        try: list(replay(bad_data, io.StringIO())); arm(f'{name} is refused', False, 'read')
        except ValueError as e: arm(f'{name} is refused', True, str(e)[:60])
    print(f'{ok} ok, {bad} failed'); return bad == 0


def main():
    a = sys.argv[1:]
    if a[:1] == ['--selftest']: sys.exit(0 if selftest() else 1)
    if not a: sys.exit(__doc__)
    data = open(a[0], 'rb').read()
    try: replay(data, sys.stdout, '--summary' in a, int(a[a.index('--hex') + 1]) if '--hex' in a else 0)
    except ValueError as e: sys.exit(f'milreplay: {a[0]}: {e}')


if __name__ == '__main__':
    main()
