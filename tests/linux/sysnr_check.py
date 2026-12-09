#!/usr/bin/env python3
"""tests/linux/sysnr_check.py [cache folder]: every system call number in tools/elf2mac.py's tables checked against the
kernel's own headers, as Debian ships them (no number from memory). From the pinned snapshot (DEBIAN_SNAPSHOT):
  - amd64's linux-libc-dev (through the pinned amd64 index): x86_64-linux-gnu/asm/unistd_64.h (SYSCALLS, x86-64),
    unistd_32.h (I386_SYSCALLS), and asm-generic/unistd.h (SYSCALLS' arm64 column);
  - armhf's linux-libc-dev, its index checked against the SHA-256 the release file (InRelease) lists for it:
    asm/unistd-eabi.h (ARM_SYSCALLS), mips's unistd_o32.h and unistd_n64.h (MIPS_O32_SYSCALLS, MIPS64_NR) and
    powerpc64le's unistd_64.h (PPC64_NR): the package carries every architecture's numbers.
Prints each table's count and any number that differs or name the header lacks; exit 0 only when none does."""
import sys; sys.dont_write_bytecode = True
import glob, hashlib, io, lzma, os, re, urllib.request
H = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))); sys.path.insert(0, os.path.join(H, 'tools'))
import elf2mac as E  # noqa: E402

W = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser('~/Library/Caches/DAISY/linux-kit/sysnr-headers')


def get(u):
    with urllib.request.urlopen(urllib.request.Request(u, headers={'User-Agent': 'DAISY'}), timeout=300) as r:
        return r.read()


def armhf_headers(out):
    """linux-libc-dev for armhf from the snapshot: InRelease -> Packages.xz (SHA-256 checked) -> the .deb (checked)"""
    if os.path.exists(os.path.join(out, '.done')): return
    base = f'https://snapshot.debian.org/archive/debian/{E.DEBIAN_SNAPSHOT}/dists/trixie'
    rel = get(f'{base}/InRelease').decode('utf-8', 'replace')
    m = re.search(r'^ ([0-9a-f]{64})\s+\d+ main/binary-armhf/Packages.xz$', rel, re.M)
    px = get(f'{base}/main/binary-armhf/Packages.xz')
    if not m or hashlib.sha256(px).hexdigest() != m.group(1): raise SystemExit('sysnr_check: the armhf index is not the one InRelease lists')
    st = next(s for s in lzma.decompress(px).decode().split('\n\n') if s.startswith('Package: linux-libc-dev\n'))
    d = dict(ln.split(': ', 1) for ln in st.split('\n') if ': ' in ln and not ln.startswith(' '))
    for _ in range(3):   # the snapshot sometimes cuts a large file short: checked, so retried
        b = get(f'https://snapshot.debian.org/archive/debian/{E.DEBIAN_SNAPSHOT}/{d["Filename"]}')
        if hashlib.sha256(b).hexdigest() == d['SHA256']: break
    else: raise SystemExit('sysnr_check: linux-libc-dev (armhf) is not the file its index names')
    E._deb_data(io.BytesIO(b), E._Root(out))
    open(os.path.join(out, '.done'), 'w').write(d['Version'])


def table(path, pat):
    return {m.group(1): int(m.group(2)) for m in re.finditer(pat, open(path).read())}


def main():
    a64 = os.path.join(W, 'amd64'); arm = os.path.join(W, 'armhf')
    if not os.path.exists(os.path.join(a64, '.done')):
        E.deb_fetch_named('amd64', a64, ['linux-libc-dev']); open(os.path.join(a64, '.done'), 'w').write('1')
    E.deb_fetch_named('arm64', os.path.join(W, 'arm64'), ['linux-libc-dev']) if not os.path.exists(os.path.join(W, 'arm64', '.done')) else None
    open(os.path.join(W, 'arm64', '.done'), 'w').write('1')
    armhf_headers(arm)
    one = lambda root, rel: (glob.glob(os.path.join(root, 'usr', 'include', '**', rel), recursive=True) or [None])[0]
    x64 = table(one(a64, 'x86_64-linux-gnu/asm/unistd_64.h'), r'#define __NR_(\w+) (\d+)')
    x32 = table(one(a64, 'x86_64-linux-gnu/asm/unistd_32.h'), r'#define __NR_(\w+) (\d+)')
    gh = one(os.path.join(W, 'arm64'), 'asm-generic/unistd.h')
    n3264 = table(gh, r'#define __NR3264_(\w+) (\d+)')
    gen = {**table(gh, r'#define __NR_(\w+) (\d+)'), **n3264,
           **{m.group(1): n3264[m.group(2)] for m in re.finditer(r'#define __NR_(\w+) __NR3264_(\w+)', open(gh).read()) if m.group(2) in n3264}}
    eabi = table(one(arm, 'asm/unistd-eabi.h'), r'#define __NR_(\w+)\s+\(__NR_SYSCALL_BASE \+ (\d+)\)')
    o32 = table(one(arm, 'mips-linux-gnu/asm/unistd_o32.h'), r'#define __NR_(\w+)\s+\(__NR_Linux \+ (\d+)\)')
    n64 = table(one(arm, 'mips-linux-gnu/asm/unistd_n64.h'), r'#define __NR_(\w+)\s+\(__NR_Linux \+ (\d+)\)')
    ppc = table(one(arm, 'powerpc64le-linux-gnu/asm/unistd_64.h'), r'#define __NR_(\w+)\s+(\d+)')
    bad = 0
    checks = [('SYSCALLS x86-64', [(e[0], e[1]) for e in E.SYSCALLS], x64),
              ('SYSCALLS arm64 (generic)', [(e[0], e[2]) for e in E.SYSCALLS if e[2] is not None], gen),
              ('I386_SYSCALLS', [(e[0], e[1]) for e in E.I386_SYSCALLS], x32),
              ('ARM_SYSCALLS', [(e[0], e[1]) for e in E.ARM_SYSCALLS], eabi),
              ('MIPS_O32_SYSCALLS', [(e[0], e[1]) for e in E.MIPS_O32_SYSCALLS], o32),
              ('MIPS64_NR (n64, less 5000)', sorted(E.MIPS64_NR.items()), n64),
              ('PPC64_NR', sorted(E.PPC64_NR.items()), ppc)]
    for name, rows, hdr in checks:
        differ = [(n, v, hdr[n]) for n, v in rows if n in hdr and hdr[n] != v]
        absent = [n for n, v in rows if n not in hdr]
        bad += len(differ) + len(absent)
        print(f'{"ok  " if not differ and not absent else "FAIL"} {name}: {len(rows) - len(absent)} numbers checked'
              + (f'; differ {differ}' if differ else '') + (f'; not in the header {absent}' if absent else ''))
    print(f'sysnr_check: {"PASS" if not bad else "FAIL"}')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
