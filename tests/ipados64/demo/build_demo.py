#!/usr/bin/env python3
"""Compile tests/ipados64/demo/counter64.c into a standalone 64-bit Windows PE32+ executable
(`data/counter64.exe`) using Apple's built-in clang and a minimal pure-Python COFF -> PE32+ linker.
No MinGW or lld-link installation is required.
"""
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
SRC = os.path.join(HERE, "counter64.c")
OUT_EXE = os.path.join(HERE, "data", "counter64.exe")

IMAGE_BASE = 0x140000000
SECT_ALIGN = 0x1000
FILE_ALIGN = 0x200

# DLL mapping for Win32 imports referenced via __declspec(dllimport) (__imp_<Name>)
IMPORT_DLLS = {
    "CreateFileA": "kernel32.dll",
    "ReadFile": "kernel32.dll",
    "WriteFile": "kernel32.dll",
    "CloseHandle": "kernel32.dll",
    "ExitProcess": "kernel32.dll",
    "RegisterClassExA": "user32.dll",
    "CreateWindowExA": "user32.dll",
    "ShowWindow": "user32.dll",
    "UpdateWindow": "user32.dll",
    "GetMessageA": "user32.dll",
    "TranslateMessage": "user32.dll",
    "DispatchMessageA": "user32.dll",
    "DefWindowProcA": "user32.dll",
    "BeginPaint": "user32.dll",
    "EndPaint": "user32.dll",
    "FillRect": "user32.dll",
    "InvalidateRect": "user32.dll",
    "GetClientRect": "user32.dll",
    "DrawTextA": "user32.dll",
    "PostQuitMessage": "user32.dll",
    "CreateSolidBrush": "gdi32.dll",
    "DeleteObject": "gdi32.dll",
    "SetBkMode": "gdi32.dll",
    "SetTextColor": "gdi32.dll",
    "CreateFontA": "gdi32.dll",
    "SelectObject": "gdi32.dll",
}

IMAGE_REL_AMD64_ADDR64 = 1
IMAGE_REL_AMD64_ADDR32NB = 3
IMAGE_REL_AMD64_REL32 = 4
IMAGE_REL_AMD64_REL32_1 = 5
IMAGE_REL_AMD64_REL32_2 = 6
IMAGE_REL_AMD64_REL32_3 = 7
IMAGE_REL_AMD64_REL32_4 = 8
IMAGE_REL_AMD64_REL32_5 = 9


def align(val, a):
    return (val + a - 1) & ~(a - 1)


def parse_coff(data):
    machine, nsect, _, sym_off, nsym, opt_sz, _ = struct.unpack_from("<HHIIIHH", data, 0)
    if machine != 0x8664:
        raise RuntimeError(f"Expected AMD64 COFF (0x8664), got {machine:#x}")
    str_off = sym_off + nsym * 18

    def read_name(raw8):
        if raw8[:4] == b"\x00\x00\x00\x00":
            off = struct.unpack_from("<I", raw8, 4)[0]
            end = data.index(b"\x00", str_off + off)
            return data[str_off + off:end].decode("utf-8", "replace")
        return raw8.split(b"\x00", 1)[0].decode("utf-8", "replace")

    sections = []
    pos = 20 + opt_sz
    for idx in range(nsect):
        raw_name = data[pos:pos + 8]
        vsize, vaddr, raw_sz, raw_ptr, rel_ptr, _, nrel, _, chars = struct.unpack_from("<IIIIIIHHI", data, pos + 8)
        pos += 40
        sname = read_name(raw_name)
        if sname.startswith("/") and sname[1:].isdigit():
            off = int(sname[1:])
            end = data.index(b"\x00", str_off + off)
            sname = data[str_off + off:end].decode("utf-8", "replace")
        raw = bytearray(data[raw_ptr:raw_ptr + raw_sz]) if raw_ptr and raw_sz else bytearray(raw_sz)
        rels = []
        rpos = rel_ptr
        for _ in range(nrel):
            r_va, r_sym, r_ty = struct.unpack_from("<IIH", data, rpos)
            rpos += 10
            rels.append((r_va, r_sym, r_ty))
        sections.append({
            "idx": idx + 1,
            "name": sname,
            "raw": raw,
            "raw_sz": raw_sz,
            "chars": chars,
            "rels": rels,
        })

    symbols = {}
    i = 0
    while i < nsym:
        off = sym_off + i * 18
        name = read_name(data[off:off + 8])
        val, sect_num, sym_ty, sclass, naux = struct.unpack_from("<IhHBB", data, off + 8)
        symbols[i] = {"name": name, "val": val, "sect": sect_num, "class": sclass}
        i += 1 + naux

    return sections, symbols


def build_idata(imp_names, idata_rva):
    by_dll = {}
    for sym in sorted(imp_names):
        fn = sym[len("__imp_"):]
        dll = IMPORT_DLLS.get(fn)
        if not dll:
            raise RuntimeError(f"Unknown import symbol {sym} (add it to IMPORT_DLLS)")
        by_dll.setdefault(dll, []).append(fn)

    dlls = sorted(by_dll.keys())
    # Layout inside .idata:
    # 1. Import Directory Table: (len(dlls) + 1) * 20 bytes
    # 2. ILT (OriginalFirstThunk) arrays: 8 bytes per entry + 8-byte null per DLL
    # 3. IAT (FirstThunk) arrays: 8 bytes per entry + 8-byte null per DLL
    # 4. DLL name strings + Hint/Name entries
    idt_size = (len(dlls) + 1) * 20
    cur = align(idt_size, 8)
    ilt_offs = {}
    for dll in dlls:
        ilt_offs[dll] = cur
        cur += (len(by_dll[dll]) + 1) * 8
    iat_start = cur
    iat_offs = {}
    iat_rvas = {}
    for dll in dlls:
        iat_offs[dll] = cur
        for idx, fn in enumerate(by_dll[dll]):
            iat_rvas["__imp_" + fn] = idata_rva + cur + idx * 8
        cur += (len(by_dll[dll]) + 1) * 8
    iat_size = cur - iat_start

    str_buf = bytearray()
    dll_name_rvas = {}
    hn_rvas = {}
    for dll in dlls:
        dll_name_rvas[dll] = idata_rva + cur + len(str_buf)
        str_buf += dll.encode("ascii") + b"\x00"
        if len(str_buf) & 1:
            str_buf += b"\x00"
        for fn in by_dll[dll]:
            hn_rvas[fn] = idata_rva + cur + len(str_buf)
            str_buf += struct.pack("<H", 0) + fn.encode("ascii") + b"\x00"
            if len(str_buf) & 1:
                str_buf += b"\x00"

    buf = bytearray(cur) + str_buf
    for idx, dll in enumerate(dlls):
        struct.pack_into(
            "<IIIII", buf, idx * 20,
            idata_rva + ilt_offs[dll], 0, 0, dll_name_rvas[dll], idata_rva + iat_offs[dll],
        )
        for j, fn in enumerate(by_dll[dll]):
            struct.pack_into("<Q", buf, ilt_offs[dll] + j * 8, hn_rvas[fn])
            struct.pack_into("<Q", buf, iat_offs[dll] + j * 8, hn_rvas[fn])
    return bytes(buf), iat_rvas, idata_rva + iat_start, iat_size


def link_coff_to_pe64(obj_path, out_exe):
    data = open(obj_path, "rb").read()
    sections, symbols = parse_coff(data)

    # Group COFF sections into .text, .rdata, .data
    buckets = {".text": [], ".rdata": [], ".data": []}
    for s in sections:
        n = s["name"]
        if n.startswith((".debug", ".llvm", ".drectve", ".pdata", ".xdata")):
            continue
        if n.startswith(".text") or (s["chars"] & 0x20):
            buckets[".text"].append(s)
        elif n.startswith((".bss", ".data")) or (s["chars"] & 0x80000000):
            buckets[".data"].append(s)
        elif n.startswith(".rdata") or (s["chars"] & 0x40000000):
            buckets[".rdata"].append(s)

    # Assign RVA to every COFF section
    out_sects = []
    sec_rva = {}
    cur_rva = SECT_ALIGN
    for bname, chars in [
        (".text", 0x60000020),
        (".rdata", 0x40000040),
        (".data", 0xC0000040),
    ]:
        buf = bytearray()
        for s in buckets[bname]:
            off = align(len(buf), 16)
            buf += b"\x00" * (off - len(buf))
            sec_rva[s["idx"]] = cur_rva + off
            buf += s["raw"]
        if not buf:
            buf = bytearray(16)
        out_sects.append({"name": bname, "rva": cur_rva, "buf": buf, "chars": chars})
        cur_rva += align(len(buf), SECT_ALIGN)

    # Collect imports referenced by relocations
    imp_syms = set()
    for bname in (".text", ".rdata", ".data"):
        for s in buckets[bname]:
            for _, sym_idx, _ in s["rels"]:
                sym = symbols[sym_idx]
                if sym["sect"] == 0:
                    if not sym["name"].startswith("__imp_"):
                        raise RuntimeError(f"Unresolved non-import external symbol: {sym['name']}")
                    imp_syms.add(sym["name"])

    idata_rva = cur_rva
    idata_bytes, iat_rvas, iat_dir_rva, iat_dir_sz = build_idata(imp_syms, idata_rva)
    out_sects.append({"name": ".idata", "rva": idata_rva, "buf": bytearray(idata_bytes), "chars": 0xC0000040})
    size_of_image = idata_rva + align(len(idata_bytes), SECT_ALIGN)

    # Resolve symbol RVAs and entry point
    def sym_rva(sym):
        if sym["sect"] == 0:
            return iat_rvas[sym["name"]]
        return sec_rva[sym["sect"]] + sym["val"]

    entry_rva = None
    for sym in symbols.values():
        if sym["name"] == "WinMainCRTStartup" and sym["sect"] > 0:
            entry_rva = sym_rva(sym)
            break
    if entry_rva is None:
        raise RuntimeError("Entry point WinMainCRTStartup not found")

    # Apply relocations
    sect_map = {s["name"]: s for s in out_sects}
    for bname in (".text", ".rdata", ".data"):
        out_s = sect_map[bname]
        for s in buckets[bname]:
            base_off = sec_rva[s["idx"]] - out_s["rva"]
            for r_va, sym_idx, r_ty in s["rels"]:
                pos = base_off + r_va
                patch_rva = out_s["rva"] + pos
                target_rva = sym_rva(symbols[sym_idx])
                if r_ty == IMAGE_REL_AMD64_ADDR64:
                    addend = struct.unpack_from("<q", out_s["buf"], pos)[0]
                    struct.pack_into("<Q", out_s["buf"], pos, IMAGE_BASE + target_rva + addend)
                elif r_ty == IMAGE_REL_AMD64_ADDR32NB:
                    addend = struct.unpack_from("<i", out_s["buf"], pos)[0]
                    struct.pack_into("<I", out_s["buf"], pos, target_rva + addend)
                elif IMAGE_REL_AMD64_REL32 <= r_ty <= IMAGE_REL_AMD64_REL32_5:
                    delta = r_ty - IMAGE_REL_AMD64_REL32
                    addend = struct.unpack_from("<i", out_s["buf"], pos)[0]
                    rel = (target_rva + addend) - (patch_rva + 4 + delta)
                    struct.pack_into("<i", out_s["buf"], pos, rel)
                else:
                    raise RuntimeError(f"Unsupported COFF relocation type {r_ty} in {s['name']}")

    # Assemble PE32+ headers + sections
    dos = bytearray(0x80)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x80)

    nsect = len(out_sects)
    opt_size = 240
    hdrs_size = align(0x80 + 4 + 20 + opt_size + nsect * 40, FILE_ALIGN)

    coff = struct.pack("<HHIIIHH", 0x8664, nsect, 0, 0, 0, opt_size, 0x0022)

    dd = bytearray(16 * 8)
    struct.pack_into("<II", dd, 1 * 8, idata_rva, len(idata_bytes))   # Import Directory
    struct.pack_into("<II", dd, 12 * 8, iat_dir_rva, iat_dir_sz)      # IAT

    text_sz = align(len(sect_map[".text"]["buf"]), FILE_ALIGN)
    opt = struct.pack(
        "<HBBIIIIIQIIHHHHHHIIIIHHQQQQII",
        0x020B, 14, 0,
        text_sz, 0, 0,
        entry_rva, sect_map[".text"]["rva"],
        IMAGE_BASE, SECT_ALIGN, FILE_ALIGN,
        6, 0, 0, 0, 6, 0, 0,
        size_of_image, hdrs_size, 0,
        2, 0x0160,  # WINDOWS_GUI, NX_COMPAT | HIGH_ENTROPY_VA | DYNAMIC_BASE
        0x100000, 0x1000, 0x100000, 0x1000,
        0, 16,
    ) + bytes(dd)

    file_pos = hdrs_size
    sect_hdrs = bytearray()
    sect_blobs = bytearray()
    for s in out_sects:
        raw_sz = align(len(s["buf"]), FILE_ALIGN)
        vsize = len(s["buf"])
        sect_hdrs += struct.pack(
            "<8sIIIIIIHHI",
            s["name"].encode("ascii").ljust(8, b"\x00"),
            vsize, s["rva"], raw_sz, file_pos, 0, 0, 0, 0, s["chars"],
        )
        sect_blobs += s["buf"] + b"\x00" * (raw_sz - len(s["buf"]))
        file_pos += raw_sz

    pe = bytearray(dos + b"PE\x00\x00" + coff + opt + sect_hdrs)
    pe += b"\x00" * (hdrs_size - len(pe))
    pe += sect_blobs

    os.makedirs(os.path.dirname(out_exe), exist_ok=True)
    with open(out_exe, "wb") as f:
        f.write(pe)
    print(f"Wrote {out_exe} ({len(pe)} bytes, entry={IMAGE_BASE + entry_rva:#x}, {len(imp_syms)} imports)")


def main():
    with tempfile.TemporaryDirectory() as tmp:
        obj = os.path.join(tmp, "counter64.obj")
        cmd = [
            "clang", "-target", "x86_64-pc-windows-msvc",
            "-ffreestanding", "-O1", "-fno-stack-protector",
            "-mno-stack-arg-probe", "-fno-asynchronous-unwind-tables",
            "-fno-builtin", "-c", SRC, "-o", obj,
        ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(f"clang failed:\n{r.stderr}")
        link_coff_to_pe64(obj, OUT_EXE)

    # Verify PE64 parse & lift with DAISY's own lifter (if capstone is available).
    py = sys.executable
    for cand in ("/Applications/DAISY.app/Contents/Resources/py/arm64/bin/python3",):
        if os.path.isfile(cand):
            py = cand
            break
    with tempfile.TemporaryDirectory() as tmp:
        r = subprocess.run(
            [py, "-I", "-B", os.path.join(REPO, "pe2mac", "lift_a64.py"), OUT_EXE, "ctr64", tmp],
            capture_output=True, text=True,
        )
        print(r.stdout.strip())
        if r.returncode:
            raise SystemExit(f"lift_a64 failed:\n{r.stderr}")


if __name__ == "__main__":
    main()
