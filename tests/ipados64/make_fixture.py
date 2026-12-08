#!/usr/bin/env python3
"""Generate the self-authored 64-bit PE32+ probe fixture (`data/probe64.exe`) and its arm64 lift."""
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
BASE = 0x140000000

try:
    import capstone  # noqa: F401
except ImportError:
    for cand in (
        "/Applications/DAISY.app/Contents/Resources/py/arm64/bin/python3",
        os.path.expanduser("~/Applications/DAISY.app/Contents/Resources/py/arm64/bin/python3"),
    ):
        if os.path.isfile(cand) and os.path.realpath(sys.executable) != os.path.realpath(cand):
            os.execv(cand, [cand] + sys.argv)
    raise SystemExit("Python package 'capstone' is required (or install DAISY.app).")

sys.path.insert(0, ROOT)
from pe2mac import lift_a64  # noqa: E402


def build_pe64(out_path):
    dos = bytearray(0x80)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3c, 0x80)

    pe = bytearray(0x180)
    pe[0:4] = b"PE\0\0"
    # COFF: Machine=AMD64 (0x8664), 3 sections (.text, .data, .pdata), SizeOfOptionalHeader=0xf0
    struct.pack_into("<HHIIIHH", pe, 4, 0x8664, 3, 0, 0, 0, 0xf0, 0x0022)

    opt = 24
    struct.pack_into("<H", pe, opt + 0, 0x20b)        # PE32+
    struct.pack_into("<I", pe, opt + 16, 0x1000)      # AddressOfEntryPoint
    struct.pack_into("<I", pe, opt + 20, 0x1000)      # BaseOfCode
    struct.pack_into("<Q", pe, opt + 24, BASE)        # ImageBase
    struct.pack_into("<I", pe, opt + 32, 0x1000)      # SectionAlignment
    struct.pack_into("<I", pe, opt + 36, 0x200)       # FileAlignment
    struct.pack_into("<HH", pe, opt + 48, 6, 0)       # SubsystemVersion 6.0
    struct.pack_into("<I", pe, opt + 56, 0x4000)      # SizeOfImage
    struct.pack_into("<I", pe, opt + 60, 0x200)       # SizeOfHeaders
    struct.pack_into("<H", pe, opt + 68, 3)           # WINDOWS_CUI
    struct.pack_into("<I", pe, opt + 108, 16)         # NumberOfRvaAndSizes
    # DataDirectory[1] = Import Table at RVA 0x2100, size 40
    struct.pack_into("<II", pe, opt + 112 + 8 * 1, 0x2100, 40)
    # DataDirectory[3] = Exception Table (.pdata) at RVA 0x3000, size 12
    struct.pack_into("<II", pe, opt + 112 + 8 * 3, 0x3000, 12)

    # Section headers start at opt + 0xf0 = 264 (0x108)
    sections = [
        (b".text\0\0\0",  0x100, 0x1000, 0x200, 0x200, 0x60000020),
        (b".data\0\0\0",  0x200, 0x2000, 0x200, 0x400, 0xC0000040),
        (b".pdata\0\0",   0x100, 0x3000, 0x200, 0x600, 0x40000040),
    ]
    sh = opt + 0xf0
    for idx, (nm, vsz, va, rsz, roff, ch) in enumerate(sections):
        off = sh + idx * 40
        pe[off:off + 8] = nm
        struct.pack_into("<IIIIIIHHI", pe, off + 8, vsz, va, rsz, roff, 0, 0, 0, 0, ch)

    # .text (RVA 0x1000):
    #   sub rsp, 0x28                   (48 83 ec 28)          @ 0x1000..0x1004
    #   call qword ptr [rip + 0x1176]   (ff 15 76 11 00 00)    @ 0x1004..0x100a -> IAT 0x2180
    #   add rax, qword ptr [rip+0x0fef] (48 03 05 ef 0f 00 00) @ 0x100a..0x1011 -> .data 0x2000
    #   add rsp, 0x28                   (48 83 c4 28)          @ 0x1011..0x1015
    #   ret                             (c3)                   @ 0x1015..0x1016
    text = bytearray(0x200)
    code = bytes([
        0x48, 0x83, 0xec, 0x28,
        0xff, 0x15, 0x76, 0x11, 0x00, 0x00,
        0x48, 0x03, 0x05, 0xef, 0x0f, 0x00, 0x00,
        0x48, 0x83, 0xc4, 0x28,
        0xc3,
    ])
    text[0:len(code)] = code

    # .data (RVA 0x2000):
    data = bytearray(0x200)
    struct.pack_into("<Q", data, 0x000, 0x0000000100000064)  # 64-bit constant at RVA 0x2000
    # Import descriptor at RVA 0x2100 (offset 0x100):
    # OriginalFirstThunk=0x2140, TimeDateStamp=0, ForwarderChain=0, Name=0x2160, FirstThunk=0x2180
    struct.pack_into("<IIIII", data, 0x100, 0x2140, 0, 0, 0x2160, 0x2180)
    # ILT at offset 0x140 -> Hint/Name at RVA 0x21a0
    struct.pack_into("<QQ", data, 0x140, 0x21a0, 0)
    # DLL name at offset 0x160
    dll_name = b"kernel32.dll\0"
    data[0x160:0x160 + len(dll_name)] = dll_name
    # IAT at offset 0x180 -> Hint/Name at RVA 0x21a0 (overwritten by w64_load)
    struct.pack_into("<QQ", data, 0x180, 0x21a0, 0)
    # Hint/Name at offset 0x1a0: Hint=0, Name="ProbeAdd64\0"
    struct.pack_into("<H", data, 0x1a0, 0)
    fn_name = b"ProbeAdd64\0"
    data[0x1a2:0x1a2 + len(fn_name)] = fn_name

    # .pdata (RVA 0x3000): one RUNTIME_FUNCTION + minimal UNWIND_INFO at RVA 0x3010
    pdata = bytearray(0x200)
    struct.pack_into("<III", pdata, 0x00, 0x1000, 0x1016, 0x3010)
    # UNWIND_INFO: ver=1|flags=0, prolog=4, count=1, frameReg=0, code[0]={off=4, op=UWOP_ALLOC_SMALL(2) | info=4 (40 bytes)}
    pdata[0x10:0x16] = bytes([0x01, 0x04, 0x01, 0x00, 0x04, 0x42])

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(dos + pe + text + data + pdata)
    print(f"Wrote {out_path} ({os.path.getsize(out_path)} bytes, ImageBase={BASE:#x})")


def main():
    exe_path = os.path.join(HERE, "data", "probe64.exe")
    guest_dir = os.path.join(HERE, "guest")
    os.makedirs(guest_dir, exist_ok=True)
    build_pe64(exe_path)

    pe, rw, lf, _ = lift_a64.lift(exe_path, "p64a", guest_dir, BASE)
    bad = sum(len(v) for v in lf.unimpl.values())
    print(f"Lifted probe64.exe: base={pe.base:#x}, size={pe.size:#x}, entry={pe.entry:#x}, "
          f"instructions={lf.stats['instructions']}, blocks={lf.stats['blocks']}, unlifted={bad}")
    if bad:
        raise SystemExit(f"Unexpected unlifted instructions: {lf.unimpl}")

    # Emit C byte array for the relocated image + w64_mod descriptor (portable across device & simulator).
    img_bytes = bytes(pe.img[:pe.size])
    with open(os.path.join(guest_dir, "probe64_img.c"), "w") as f:
        f.write('#include "w64.h"\n')
        f.write("extern const a64_mod64 p64a_mod;\n")
        f.write("const uint8_t p64_img[] = {\n")
        for i in range(0, len(img_bytes), 16):
            chunk = img_bytes[i:i + 16]
            f.write("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",\n")
        f.write("};\n")
        f.write("static uint64_t p64_slot;\n")
        f.write(
            f'const struct {{ uint64_t base, size, entry; uint64_t *slot; char name[16]; }} p64_mod_def = {{\n'
            f'    {pe.base:#x}ull, {pe.size:#x}ull, {pe.entry:#x}ull, &p64_slot, "probe64.exe"\n}};\n'
        )
        f.write("const w64_mod *const p64_mod = (const w64_mod *)&p64_mod_def;\n")
        f.write("typedef struct { const w64_mod *m; const a64_mod64 *code; const uint8_t *img; } a64_reg;\n")
        f.write("const a64_reg app_a64[] = {\n")
        f.write("    {(const w64_mod *)&p64_mod_def, &p64a_mod, p64_img},\n")
        f.write("    {0, 0, 0}\n};\n")
        f.write("const w64_mod *const app_mods[] = { (const w64_mod *)&p64_mod_def, 0 };\n")
    print(f"Wrote {os.path.join(guest_dir, 'probe64_img.c')}")

    # Generate arm64 thunks for ProbeNatives.c using tools/a64thunks.py
    natives = os.path.join(HERE, "ProbeNatives.c")
    thunks_out = os.path.join(guest_dir, "ProbeNatives_thk.c")
    if os.path.isfile(natives):
        r = subprocess.run(
            [sys.executable, "-I", "-B", os.path.join(ROOT, "tools", "a64thunks.py"),
             natives, thunks_out, "-I", os.path.join(ROOT, "w64"), "-I", os.path.join(ROOT, "runtime", "arm64")],
            capture_output=True, text=True,
        )
        if r.returncode:
            raise SystemExit("a64thunks failed:\n" + r.stderr)
        print(r.stdout.strip())


if __name__ == "__main__":
    main()
