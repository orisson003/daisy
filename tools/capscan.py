#!/usr/bin/env python3
"""capscan.py <file>... | --stdin0 | --selftest: exit 0 when one of the files records sound, 1 when none does (convert.sh's uses_mic, which
decides the sandbox's audio-input entitlement; the microphone usage text goes into every app either way).

A file records when it CALLS a capture function, not when it merely names one:
  - Windows (PE): it imports waveInOpen, DirectSoundCaptureCreate(8), alcCaptureOpenDevice or BASS_RecordInit, or
    names one it does not export (a GetProcAddress lookup), or carries IID_IAudioCaptureClient (WASAPI capture is
    reached by IID).
  - A sound library is a provider, not a recorder: a DLL that exports a capture entry point (every OpenAL32.dll
    exports alcCaptureOpenDevice; SDL2.dll, PortAudio and BASS likewise) carries waveIn, DirectSound capture and the
    WASAPI IID for its own backends, and none of that counts. Its callers count by the import rule above.
  - Unity's engine (UnityPlayer.dll) holds every capture backend for its Microphone class whether or not the game
    uses it; a Unity game records when one of its own assemblies (not UnityEngine.*) names Microphone.
  - Linux (ELF): the function is an undefined dynamic symbol (imported), not one the library defines.
SDL_OpenAudioDevice, ALSA's snd_pcm_open and PulseAudio's pa_simple_new open playback and capture alike (the
direction is an argument at run time), so they decide nothing: every SDL, ALSA or Pulse game would get the
microphone entitlement for playing sound.
--selftest: synthetic PE and ELF files, both directions."""
import mmap
import os
import struct
import sys

CAPTURE = ('waveInOpen', 'DirectSoundCaptureCreate', 'DirectSoundCaptureCreate8', 'alcCaptureOpenDevice', 'BASS_RecordInit')
# entry points that make a DLL a sound library (capture among what it offers)
PROVIDES = {'alcCaptureOpenDevice', 'SDL_OpenAudioDevice', 'SDL_OpenAudio', 'Pa_OpenStream', 'BASS_RecordInit', 'FMOD_System_RecordStart'}
IID_CAPTURE = bytes.fromhex('64bdadc81ee7a048a4de185c395cd317')   # C8ADBD64-E71E-48A0-A4DE-185C395CD317


def pe_exports(d):
    """the names a PE exports (empty when it has no export table or cannot be read)"""
    try:
        pe = struct.unpack_from('<I', d, 0x3c)[0]
        if d[pe:pe + 4] != b'PE\0\0': return set()
        n = struct.unpack_from('<H', d, pe + 6)[0]; osz = struct.unpack_from('<H', d, pe + 20)[0]; opt = pe + 24
        dd = opt + (112 if struct.unpack_from('<H', d, opt)[0] == 0x20b else 96)
        secs = [struct.unpack_from('<IIII', d, opt + osz + 40 * i + 8) for i in range(n)]   # vsize, va, rsize, raw
        def off(rva):
            for vs, va, rs, raw in secs:
                if va <= rva < va + max(vs, rs): return rva - va + raw
            return None
        rva = struct.unpack_from('<I', d, dd)[0]; o = off(rva) if rva else None
        if o is None: return set()
        nn, names = struct.unpack_from('<II', d, o + 24), off(struct.unpack_from('<I', d, o + 32)[0])
        out = set()
        for i in range(min(nn[0], 100000)):
            p = off(struct.unpack_from('<I', d, names + 4 * i)[0])
            if p is not None: out.add(d[p:d.index(b'\0', p)].decode('latin-1'))
        return out
    except (struct.error, ValueError, TypeError):
        return set()


def elf_imports(d):
    """(undefined, defined) dynamic symbol names of an ELF file; None when it is not one or cannot be read"""
    try:
        if d[:4] != b'\x7fELF': return None
        b64 = d[4] == 2; e = '<' if d[5] == 1 else '>'
        if b64: shoff, = struct.unpack_from(e + 'Q', d, 0x28); shentsize, shnum = struct.unpack_from(e + 'HH', d, 0x3a)
        else: shoff, = struct.unpack_from(e + 'I', d, 0x20); shentsize, shnum = struct.unpack_from(e + 'HH', d, 0x2e)
        sh = []
        for i in range(shnum):
            o = shoff + i * shentsize
            if b64: _, t, _, _, so, ss, link, _, _, es = struct.unpack_from(e + 'IIQQQQIIQQ', d, o)
            else: _, t, _, _, so, ss, link, _, _, es = struct.unpack_from(e + 'IIIIIIIIII', d, o)
            sh.append((t, so, ss, link, es))
        und, dfn = set(), set()
        for t, so, ss, link, es in sh:
            if t != 11 or not es: continue   # SHT_DYNSYM
            stro = sh[link][1]
            for k in range(1, ss // es):
                o = so + k * es
                if b64: nm, _, _, shndx = struct.unpack_from(e + 'IBBH', d, o)
                else: nm, = struct.unpack_from(e + 'I', d, o); shndx, = struct.unpack_from(e + 'H', d, o + 14)
                name = d[stro + nm:d.index(b'\0', stro + nm)].decode('latin-1')
                (und if shndx == 0 else dfn).add(name)
        return und, dfn
    except (struct.error, ValueError, IndexError):
        return None


def records(d, name=''):
    """True when this file itself records; Unity's engine is answered by main() from the game's assemblies"""
    if name.lower() == 'unityplayer.dll': return False
    if d[:2] == b'MZ':
        ex = pe_exports(d)
        if ex & PROVIDES: return False   # a sound library: its callers decide
        return d.find(IID_CAPTURE) >= 0 or any(d.find(n.encode()) >= 0 and n not in ex for n in CAPTURE)
    el = elf_imports(d)
    if el is not None: return any(n in el[0] for n in CAPTURE)
    return False


def main(paths):
    unity, mic = False, False
    for p in paths:
        try:   # mapped, not read: a scan over a game folder must not hold a 400 MB file in memory
            with open(p, 'rb') as f: d = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) if os.fstat(f.fileno()).st_size else b''
        except (OSError, ValueError):
            continue
        b = os.path.basename(p)
        if b.lower() == 'unityplayer.dll': unity = True
        # a game assembly naming UnityEngine.Microphone (a type reference in its metadata strings)
        elif b.lower().endswith('.dll') and not b.startswith('UnityEngine') and d.find(b'\0Microphone\0') >= 0: mic = True
        if records(d, b): print(p); return 0
    if unity and mic: print('Unity Microphone'); return 0
    return 1


def selftest():
    ok = [0, 0]
    def arm(name, cond):
        ok[0 if cond else 1] += 1; print(('ok    ' if cond else 'FAIL  ') + name)
    def pe(exports, extra=b''):
        """a PE32+ with one section holding an export directory for the names, then extra bytes"""
        d = bytearray(0x400); d[:2] = b'MZ'; struct.pack_into('<I', d, 0x3c, 0x80); d[0x80:0x84] = b'PE\0\0'
        struct.pack_into('<HH', d, 0x84, 0x8664, 1); struct.pack_into('<H', d, 0x94, 0xf0); struct.pack_into('<H', d, 0x98, 0x20b)
        sec = 0x98 + 0xf0; body = bytearray(0x200); va, raw = 0x1000, 0x400
        names = b''; offs = []
        for n in exports: offs.append(0x100 + len(names)); names += n.encode() + b'\0'
        body[0x100:0x100 + len(names)] = names
        for i, o in enumerate(offs): struct.pack_into('<I', body, 0x80 + 4 * i, va + o)
        struct.pack_into('<I', body, 24, len(exports)); struct.pack_into('<I', body, 32, va + 0x80)
        struct.pack_into('<IIII', d, sec + 8, len(body), va, len(body), raw)
        struct.pack_into('<II', d, 0x98 + 112, va, 40)
        return bytes(d) + bytes(body) + extra
    def elf(undef, defined):
        """an ELF64 with a .dynsym (undefined and defined names) and its string table"""
        strtab = b'\0'; idx = {}
        for n in undef + defined: idx[n] = len(strtab); strtab += n.encode() + b'\0'
        syms = b'\0' * 24 + b''.join(struct.pack('<IBBHQQ', idx[n], 0x12, 0, 0 if n in undef else 7, 0, 0) for n in undef + defined)
        shoff = 0x40 + len(syms) + len(strtab); shoff += -shoff % 8
        h = bytearray(0x40); h[:4] = b'\x7fELF'; h[4] = 2; h[5] = 1
        struct.pack_into('<Q', h, 0x28, shoff); struct.pack_into('<HH', h, 0x3a, 64, 3)
        body = bytes(h) + syms + strtab; body += b'\0' * (shoff - len(body))
        sh = b'\0' * 64
        sh += struct.pack('<IIQQQQIIQQ', 0, 11, 0, 0, 0x40, len(syms), 2, 0, 8, 24)
        sh += struct.pack('<IIQQQQIIQQ', 0, 3, 0, 0, 0x40 + len(syms), len(strtab), 0, 0, 1, 0)
        return body + sh
    arm('an OpenAL32.dll that exports alcCaptureOpenDevice does not record by itself', not records(pe(['alcOpenDevice', 'alcCaptureOpenDevice'])))
    arm('a program that names alcCaptureOpenDevice without exporting it (import or lookup) records', records(pe(['main'], b'alcCaptureOpenDevice\0')))
    arm('a program that names waveInOpen records', records(pe([], b'waveInOpen\0')))
    arm('a program carrying IID_IAudioCaptureClient records (WASAPI capture)', records(pe([], IID_CAPTURE)))
    arm('a program with only SDL_OpenAudioDevice does not record (playback and capture alike)', not records(pe([], b'SDL_OpenAudioDevice\0')))
    arm('an ELF that imports alcCaptureOpenDevice records', records(elf(['alcCaptureOpenDevice'], ['main'])))
    arm('libopenal.so, which defines alcCaptureOpenDevice, does not record', not records(elf([], ['alcCaptureOpenDevice'])))
    arm('an OpenAL32.dll carrying the WASAPI IID and DirectSound capture for its backends does not record by itself',
        not records(pe(['alcCaptureOpenDevice'], IID_CAPTURE + b'DirectSoundCaptureCreate\0')))
    arm("Unity's engine does not record by itself, whatever backends it holds", not records(pe([], IID_CAPTURE + b'waveInOpen\0'), 'UnityPlayer.dll'))
    import tempfile
    with tempfile.TemporaryDirectory() as t:
        up, cs, ue = (os.path.join(t, n) for n in ('UnityPlayer.dll', 'Assembly-CSharp.dll', 'UnityEngine.AudioModule.dll'))
        open(up, 'wb').write(pe([], IID_CAPTURE)); open(ue, 'wb').write(b'MZ\0Microphone\0'); open(cs, 'wb').write(b'MZ\0Player\0')
        arm('a Unity game whose own code never names Microphone does not record (the engine module that defines it does not count)', main([up, cs, ue]) == 1)
        open(cs, 'wb').write(b'MZ\0Microphone\0')
        arm('a Unity game whose own assembly names Microphone records', main([up, cs, ue]) == 0)
    print(f'capscan.py selftest: {ok[0]} ok, {ok[1]} failed')
    return ok[1] == 0


if __name__ == '__main__':
    if sys.argv[1:2] == ['--selftest']: sys.exit(0 if selftest() else 1)
    # --stdin0: the paths NUL-separated on standard input, all in one run (the Unity rule looks across files)
    if sys.argv[1:2] == ['--stdin0']: sys.exit(main([x for x in sys.stdin.buffer.read().decode('utf-8', 'surrogateescape').split('\0') if x]))
    sys.exit(main(sys.argv[1:]))
