"""build_m32.py <32-bit Mac executable> <out dir> [--lib <32-bit dylib or framework binary>]...: rewrite an old 32-bit
Mac program (and the libraries it ships) and link them with the m32 runtime into one 64-bit executable
(<out dir>/program). Each original image is placed in the new binary at its own addresses."""
import sys; sys.dont_write_bytecode = True
import os, re, subprocess
H = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); sys.path.insert(0, H)
from pe2mac.macho32 import MachO
args = sys.argv[1:]; libs = []
plugin = '--plugin' in args                     # a plug-in bundle: no main; the runtime's plug-in host drives it
if plugin: args.remove('--plugin')
arch = 'x86_64'                                  # x86_64 (rewritten x86-64 code) or arm64 (lifted to C for Apple silicon)
if '--arch' in args:
    k = args.index('--arch'); arch = args[k + 1]; del args[k:k + 2]
if arch not in ('x86_64', 'arm64'): sys.exit(f'--arch {arch}: x86_64 or arm64')
while '--lib' in args:
    k = args.index('--lib'); libs.append(os.path.abspath(args[k + 1])); del args[k:k + 2]
src, out = os.path.abspath(args[0]), os.path.abspath(args[1]); os.makedirs(out, exist_ok=True)
images, flags, used, main_at, kind = [src] + libs, [], [], None, None
next_base = 0x10000000 if arch == 'arm64' else 0x30000000
def build_arm64():
    """Apple silicon: each image is lifted to C (pe2mac/lift_a64.py; code found by macho32's MRewriter, as for the
    x86-64 rewrite), compiled for arm64 and linked with the m32 runtime over runtime/arm64/glue.c. The images' bytes
    ride in the binary and core.c copies them into the 4 GB window at their addresses; import stubs keep their
    original addresses and the dispatcher binds them (core.c pe2_fix_target)."""
    sys.path.insert(0, H + '/pe2mac')
    import lift_a64
    from pe2mac.macho32 import MRewriter
    from concurrent.futures import ThreadPoolExecutor
    global next_base
    main_at, kind, gen, regs, objs, used, jobs = None, None, ['#include "m32.h"', '#include "pe2.h"'], [], [], [], []
    q = lambda t: '"' + t.replace('\\', '\\\\').replace('"', '\\"') + '"'
    for k, path in enumerate(images):
        slide = 0
        segs0 = MachO(path).segments
        if min(va for _, va, _, _, _ in segs0) < 0x1000:
            span = max(va + vs for _, va, vs, _, _ in segs0)
            slide, next_base = next_base, next_base + max(0x1000000, (span + 0xffffff) & ~0xffffff)
            if next_base > 0x1f000000: sys.exit('the images do not fit below the stub area (0x1f000000)')
        r = subprocess.run([sys.executable, '-I', '-B', H + '/pe2mac/macho32.py', path, f'm{k}', f'{out}/m{k}.s'] + (['--slide', hex(slide)] if slide else []), capture_output=True, text=True)
        print(r.stdout.strip() or r.stderr.strip())
        if r.returncode: sys.exit(1)
        if k == 0 and plugin: main_at, kind = '0', 2
        elif k == 0:
            m = re.search(r'main: (0x[0-9a-f]+) \((\w+)\)', r.stdout)
            if not m or m.group(2) not in ('SDL_main', 'main'): sys.exit('the program\'s main function was not found: not supported yet')
            main_at, kind = m.group(1), 0 if m.group(2) == 'SDL_main' else 1
        img = MachO(path, slide); data = path
        if slide: data = f'{out}/m{k}.img'; open(data, 'wb').write(img.b)
        for seg, va, vs, fo, fs in img.segments:
            if not vs: continue
            if any(va < b and a < va + vs for a, b in used): sys.exit(f'{os.path.basename(path)}: its segment {seg} overlaps another image')
            if va < 0xa0000000 and va + vs > 0x1f000000: sys.exit(f'{os.path.basename(path)}: its segment {seg} is in the window\'s stubs or heap ({va:#x}): not supported yet')
            used.append((va, va + vs))
        rw = MRewriter(img, f'm{k}'); rw.discover()
        lf = lift_a64.Lifter(rw, 32); d = f'{out}/lift{k}'; os.makedirs(d, exist_ok=True)
        files = lf.emit(f'm{k}', d)
        unl = sum(len(v) for v in lf.unimpl.values())
        print(f'm{k}: lifted {rw.stats.get("instructions", 0)} instructions, {unl} not lifted')
        jobs += [(os.path.join(d, f), d) for f in sorted(os.listdir(d)) if f.endswith('.c')]
        # the tables core.c binds by (the x86-64 emitter's, with the stubs' own addresses)
        stubs = [(n, a) for a, n in sorted(img.stubs.items()) if n]
        slots = [(n, a) for a, (n, _) in sorted(img.slots.items())] + [('+' + n, a) for a, n in sorted(img.xrelocs.items())]
        exps = [(n, img.exports[n]) for n in sorted(img.exports) if img.exports[n] in rw.insns]
        segs = [(va, vs, fo, fs) for _, va, vs, fo, fs in img.segments if vs]
        gen.append(f'static const m32_stub m{k}_stubs[] = {{' + ', '.join(f'{{{q(n)}, {{.addr = {a:#x}}}}}' for n, a in stubs) + ('' if stubs else '{0}') + '};')
        gen.append(f'static const m32_slot m{k}_slots[] = {{' + ', '.join(f'{{{q(n)}, {a:#x}}}' for n, a in slots) + ('' if slots else '{0}') + '};')
        gen.append(f'static const m32_export m{k}_exports[] = {{' + ', '.join(f'{{{q(n)}, {a:#x}}}' for n, a in exps) + ('' if exps else '{0}') + '};')
        gen.append(f'static const m32_seg m{k}_segs[] = {{' + ', '.join(f'{{{va:#x}, {vs:#x}, {fo:#x}, {fs:#x}}}' for va, vs, fo, fs in segs) + '};')
        gen.append(f'extern const uint8_t m{k}_bytes[]; extern const pe2_moddesc m{k}_mod;')
        gen.append(f'const m32_mod m{k}_m32 = {{0, 0, 0, 0, 0, m{k}_stubs, {len(stubs)}, m{k}_slots, {len(slots)}, m{k}_exports, {len(exps)}, {img.text_vmaddr:#x}, m{k}_bytes, m{k}_segs, {len(segs)}}};')
        with open(f'{out}/bytes{k}.s', 'w') as f:
            f.write(f'.section __DATA,__const\n.p2align 14\n.globl _m{k}_bytes\n_m{k}_bytes:\n.incbin "{data}"\n')
        objs.append(f'{out}/bytes{k}.s'); regs.append(f'{{"m{k}", &m{k}_mod, 0, 0}}')
    gen.append('const m32_mod *const m32_modules[] = {' + ', '.join(f'&m{k}_m32' for k in range(len(images))) + ', 0};')
    gen.append(f'const uint32_t m32_main = {main_at};\nconst uint32_t m32_main_kind = {kind};')
    gen.append('const pe2_modreg pe2_modules[] = {' + ', '.join(regs) + ', {0}};')
    open(out + '/gen.c', 'w').write('\n'.join(gen) + '\n')
    cc = ['clang', '-target', 'arm64-apple-macos13', '-O2', '-w', '-fno-strict-aliasing', '-I', H + '/runtime/arm64', '-I', H + '/runtime']
    def comp(j):
        c, d = j; o = c[:-2] + '.o'
        r = subprocess.run(cc + ['-I', d, '-c', c, '-o', o], capture_output=True, text=True)
        return o, r.returncode, r.stderr[-600:]
    with ThreadPoolExecutor(max(1, (os.cpu_count() or 2) - 1)) as ex:
        for o, rc, err in ex.map(comp, jobs):
            if rc: sys.exit(f'{o}: {err}')
            objs.append(o)
    rt = [f'{H}/m32/{x}' for x in sorted(os.listdir(H + '/m32')) if x.endswith(('.c', '.m'))] + [H + '/runtime/arm64/glue.c', H + '/runtime/lowheap.c']
    cmd = ['clang', '-target', 'arm64-apple-macos13', '-O1', '-g', '-w', '-I', H + '/m32', '-I', H + '/runtime', '-I', H + '/runtime/arm64',
           f'-ffile-prefix-map={H}=.', f'-ffile-prefix-map={out}=.', '-o', out + '/program', out + '/gen.c'] + objs + rt + \
          ['-framework', 'Cocoa', '-framework', 'AudioToolbox', '-framework', 'AVFoundation', '-framework', 'QuartzCore', '-framework', 'ImageIO',
           '-framework', 'CoreGraphics', '-framework', 'Carbon', '-framework', 'Quartz', '-lffi']
    r = subprocess.run(cmd, capture_output=True, text=True)
    print('\n'.join(l for l in r.stderr.splitlines() if 'error' in l or 'ndefined' in l or '"_' in l or 'referenced from' in l)[:3000] if r.returncode else 'linked ' + out + '/program')
    return r.returncode


if arch == 'arm64': sys.exit(build_arm64())

for k, path in enumerate(images):
    slide = 0
    if min(va for _, va, _, _, _ in MachO(path).segments) < 0x1000:
        slide, next_base = next_base, next_base + 0x1000000
    r = subprocess.run([sys.executable, '-I', '-B', H + '/pe2mac/macho32.py', path, f'm{k}', f'{out}/m{k}.s'] + (['--slide', hex(slide)] if slide else []), capture_output=True, text=True)
    print(r.stdout.strip() or r.stderr.strip())
    if r.returncode: sys.exit(1)
    if k == 0 and plugin:
        main_at, kind = '0', 2
    elif k == 0:
        m = re.search(r'main: (0x[0-9a-f]+) \((\w+)\)', r.stdout)
        if not m or m.group(2) not in ('SDL_main', 'main'): sys.exit('the program\'s main function was not found: not supported yet')
        if os.environ.get('M32_REQUIRE_SDL') and m.group(2) != 'SDL_main': sys.exit('not an SDL program (skipped on the first pass)')
        main_at, kind = m.group(1), 0 if m.group(2) == 'SDL_main' else 1
    img = MachO(path, slide)
    if slide:                                   # the moved image's bytes, with its pointers adjusted
        open(f'{out}/m{k}.img', 'wb').write(img.b); path = f'{out}/m{k}.img'
    with open(f'{out}/image{k}.s', 'w') as f:        # each original segment, at its original address, writable
        for i, (seg, vmaddr, vmsize, fileoff, filesize) in enumerate(img.segments):
            if any(vmaddr < b and a < vmaddr + vmsize for a, b in used):
                sys.exit(f'{os.path.basename(path)}: its segment {seg} overlaps another image (libraries that must be moved are not supported yet)')
            used.append((vmaddr, vmaddr + vmsize))
            n = f'__m{k}s{i}'; f.write(f'.section {n},__d\n')
            if filesize: f.write(f'.incbin "{path}", {fileoff}, {min(filesize, vmsize)}\n')
            if vmsize > filesize: f.write(f'.space {vmsize - filesize}\n')
            flags += [f'-Wl,-segaddr,{n},{vmaddr:#x}', f'-Wl,-segprot,{n},rw,rw']
mods = ''.join(f'extern const m32_mod m{k}_mod;\n' for k in range(len(images)))
open(out + '/gen.c', 'w').write(f'#include "m32.h"\n{mods}const m32_mod *const m32_modules[] = {{{", ".join(f"&m{k}_mod" for k in range(len(images)))}, 0}};\n'
                                f'const uint32_t m32_main = {main_at};\nconst uint32_t m32_main_kind = {kind};\n')
rt = [f'{H}/m32/{x}' for x in sorted(os.listdir(H + '/m32')) if x.endswith(('.c', '.m', '.s'))] + [H + '/runtime/glue.s', H + '/runtime/lowheap.c']
cmd = ['clang', '-target', 'x86_64-apple-macos13', '-O1', '-g', '-w', '-I', H + '/m32', '-I', H + '/runtime', f'-ffile-prefix-map={H}=.', f'-ffile-prefix-map={out}=.',
       '-o', out + '/program'] + [f'{out}/{x}{k}.s' for k in range(len(images)) for x in ('m', 'image')] + [out + '/gen.c'] + rt + flags + \
      ['-Wl,-pagezero_size,0x1000', '-Wl,-image_base,0xa0000000', '-Wl,-no_pie', '-Wl,-no_fixup_chains', '-Wl,-w',
       '-framework', 'Cocoa', '-framework', 'AudioToolbox', '-framework', 'AVFoundation', '-framework', 'QuartzCore', '-framework', 'ImageIO', '-framework', 'CoreGraphics', '-framework', 'Carbon', '-framework', 'Quartz', '-lffi']
r = subprocess.run(cmd, capture_output=True, text=True)
print('\n'.join(l for l in r.stderr.splitlines() if 'error' in l or 'ndefined' in l or '"_' in l or 'referenced from' in l)[:3000] if r.returncode else 'linked ' + out + '/program')
sys.exit(r.returncode)
