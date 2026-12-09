"""Windows VST 2 plug-ins (DLLs) for the converter (app/convert.sh).

  winplug.py scan <path>...         one line per plug-in DLL found (in a folder, up to 3 levels down): "<bits> <path>"
  winplug.py stage <dll> <folder>   the plug-in and what it needs beside it, copied into <folder>

A VST 2 plug-in is a DLL that exports VSTPluginMain (or main, from before VST 2.4). The files beside it (skins,
presets, a library of its own) go with it; other plug-ins in the same folder do not."""
import os, shutil, struct, sys


def pe_info(path):
    """(bits, export names) of a Windows DLL, or None for anything else"""
    try:
        with open(path, 'rb') as f: b = f.read()
    except OSError: return None
    if b[:2] != b'MZ' or len(b) < 0x40: return None
    o = struct.unpack_from('<I', b, 0x3c)[0]
    if b[o:o + 4] != b'PE\0\0': return None
    machine, nsec = struct.unpack_from('<HH', b, o + 4)
    chars = struct.unpack_from('<H', b, o + 22)[0]
    if not chars & 0x2000: return None                      # IMAGE_FILE_DLL
    opt = o + 24; magic = struct.unpack_from('<H', b, opt)[0]
    bits = 32 if magic == 0x10b else 64 if magic == 0x20b else 0
    if not bits or machine not in (0x14c, 0x8664): return None
    dd = opt + (96 if bits == 32 else 112)
    erva, esz = struct.unpack_from('<II', b, dd)
    secs = [struct.unpack_from('<IIII', b, opt + struct.unpack_from('<H', b, o + 20)[0] + 40 * i + 8) for i in range(nsec)]
    def off(rva):
        for vs, va, rs, ro in secs:
            if va <= rva < va + max(vs, rs): return rva - va + ro
        return None
    names = set()
    eo = off(erva) if erva else None
    if eo is not None:
        n, at = struct.unpack_from('<II', b, eo + 24)[0], off(struct.unpack_from('<I', b, eo + 32)[0])
        for i in range(min(n, 100000) if at is not None else 0):
            no = off(struct.unpack_from('<I', b, at + 4 * i)[0])
            if no is not None: names.add(b[no:b.index(b'\0', no)].decode('latin1'))
    return bits, names


def is_plugin(path):
    """(bits, exports) of a VST 2 DLL (VSTPluginMain, or main before 2.4) or a VST 3 module (GetPluginFactory), else None"""
    i = pe_info(path)
    return i if i and ('VSTPluginMain' in i[1] or 'main' in i[1] or 'GetPluginFactory' in i[1]) else None


def bundle_module(d):
    """the Windows module inside a VST 3 bundle (X.vst3/Contents/x86_64-win/X.vst3, or x86-win for 32-bit)"""
    for arch in ('x86_64-win', 'x86-win'):
        a = os.path.join(d, 'Contents', arch)
        if os.path.isdir(a):
            for f in sorted(os.listdir(a)):
                if f.lower().endswith(('.vst3', '.dll')) and os.path.isfile(os.path.join(a, f)) and is_plugin(os.path.join(a, f)): return os.path.join(a, f)
    return None


def scan(paths):
    out = []
    for p in paths:
        if os.path.isfile(p):
            if p.lower().endswith(('.dll', '.vst3')) and (i := is_plugin(p)): out.append((i[0], p))
            continue
        if p.rstrip('/').lower().endswith('.vst3') and (m := bundle_module(p)):   # a VST 3 bundle given itself
            out.append((is_plugin(m)[0], m)); continue
        base = p.rstrip('/').count('/')
        for root, dirs, files in os.walk(p):
            if root.count('/') - base >= 3: dirs[:] = []
            # a VST 3 bundle is taken whole (its module inside), never walked into
            for d in [d for d in dirs if d.lower().endswith('.vst3')]:
                if (m := bundle_module(os.path.join(root, d))): out.append((is_plugin(m)[0], m))
            dirs[:] = [d for d in dirs if not d.startswith('.') and not d.endswith(('.app', '.vst', '.component')) and not d.lower().endswith('.vst3')]
            for f in sorted(files):
                if f.lower().endswith(('.dll', '.vst3')) and (i := is_plugin(os.path.join(root, f))): out.append((i[0], os.path.join(root, f)))
    return out


def stage(dll, dest):
    src = os.path.dirname(os.path.abspath(dll)); os.makedirs(dest, exist_ok=True)
    # a module inside a VST 3 bundle: the module and its bundle's Resources (moduleinfo.json, pictures)
    up = os.path.dirname(os.path.dirname(src))
    if os.path.basename(os.path.dirname(src)) == 'Contents' and up.lower().endswith('.vst3'):
        shutil.copy2(dll, os.path.join(dest, os.path.basename(dll)))
        res = os.path.join(up, 'Contents', 'Resources')
        if os.path.isdir(res): shutil.copytree(res, os.path.join(dest, 'Resources'), symlinks=True, dirs_exist_ok=True)
        return
    for f in os.listdir(src):
        s = os.path.join(src, f)
        if f.startswith('.'): continue
        if os.path.isdir(s):
            if not scan([s]): shutil.copytree(s, os.path.join(dest, f), symlinks=True, dirs_exist_ok=True)
        elif os.path.samefile(s, dll) or not (f.lower().endswith('.dll') and is_plugin(s)):
            shutil.copy2(s, os.path.join(dest, f))


if __name__ == '__main__':
    if len(sys.argv) >= 3 and sys.argv[1] == 'scan':
        for bits, p in scan(sys.argv[2:]): print(bits, p)
    elif len(sys.argv) == 4 and sys.argv[1] == 'stage':
        stage(sys.argv[2], sys.argv[3])
    else:
        sys.exit(__doc__)
