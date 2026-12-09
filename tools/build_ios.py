#!/usr/bin/env python3
"""Build a 32-bit or 64-bit Windows program into a native arm64 iOS / iPadOS Xcode project using DAISY.

Example (32-bit or 64-bit auto-detected from the PE header):
  python3 tools/build_ios.py /path/to/game build/MyGame MyGame.exe --auto \\
      --name MyGame --bundle-id local.daisy.MyGame
"""
import argparse
from concurrent.futures import ProcessPoolExecutor
import gzip
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import struct
import subprocess
import sys


def ensure_capstone():
    """The lifter needs capstone: without it, rerun this script with DAISY.app's Python, which has it."""
    try:
        import capstone  # noqa: F401
    except ImportError:
        for cand in (
            "/Applications/DAISY.app/Contents/Resources/py/arm64/bin/python3",
            os.path.expanduser("~/Applications/DAISY.app/Contents/Resources/py/arm64/bin/python3"),
        ):
            if os.path.isfile(cand) and os.path.realpath(sys.executable) != os.path.realpath(cand):
                os.execv(cand, [cand] + sys.argv)
        raise SystemExit("Python package 'capstone' is required (or install DAISY.app in /Applications).")

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "tools"))

import build as daisy_build  # noqa: E402


def c_str(s):
    """A C string literal for s (UTF-8), safe whatever it holds: quotes, backslashes, newlines, '?' or non-ASCII."""
    out = []
    for b in str(s).encode("utf-8", "surrogateescape"):
        ch = chr(b)
        if 0x20 <= b < 0x7f and ch not in '"\\?':
            out.append(ch)
        else:
            out.append(f"\\{b:03o}")
    return '"' + "".join(out) + '"'


def check_name(name):
    """An app name becomes a folder, file and Xcode target name: no path separators or control characters."""
    if not name or name in (".", "..") or "/" in name or ":" in name or any(ord(c) < 0x20 or ord(c) == 0x7f for c in name):
        raise SystemExit(f"--name {name!r} cannot be used as an app name (no '/', ':' or control characters).")
    return name


def check_bundle_id(bundle_id):
    if not re.fullmatch(r"[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)+", bundle_id):
        raise SystemExit(f"--bundle-id {bundle_id!r} is not a valid bundle identifier "
                         "(letters, digits and '-', in dot-separated parts, e.g. local.daisy.MyGame).")
    return bundle_id


def build_jobs(n):
    """Parallel lifts and compiles: one per core, capped at one per 2 GB of memory (big programs need that much each)."""
    env = int(os.environ.get("DAISY_JOBS") or 0)
    if env > 0:
        return env
    try:
        mem = os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE")
    except (ValueError, OSError):
        mem = 8 << 30
    return max(1, min(n, os.cpu_count() or 4, mem // (2 << 30)))


def file_stem(name):
    """name reduced to letters, digits, '-' and '_', for generated file names used unquoted in build settings."""
    return re.sub(r"[^A-Za-z0-9_-]", "", name) or "App"


def warn(msg):
    print(f"warning: {msg}", file=sys.stderr, flush=True)

RUNTIME_SKIP = {
    "main.c", "plughost.c", "steam32.c", "user32.m", "gl32.m",
    "gui32.m", "gui32_font.m", "gui32_more.m", "gui32_wapi.m", "w32glue.m",
}
IOS32_SKIP = {"AppHost64.m"}
W64_SKIP = {"seh.s", "steam64.m"}
MRC_FILES = {"d3d9_api.m", "d3d9_device.m", "d3d9_draw.m", "d3dx9.m", "ddraw.m", "wic.m", "wininet32.m"}
IOS_FRAMEWORKS = [
    "UIKit", "Foundation", "Metal", "QuartzCore", "CoreGraphics",
    "CoreText", "ImageIO", "AVFoundation", "AudioToolbox", "Security",
]
IOS64_EXTRA_FRAMEWORKS = ["GameController"]
DEFAULT_BASE64 = "0x10000000000"


def xcode_env(sdk_name="iphoneos"):
    env = dict(os.environ)
    r = subprocess.run(["xcrun", "--sdk", sdk_name, "--show-sdk-path"], capture_output=True, text=True, env=env)
    if r.returncode != 0 and os.path.isdir("/Applications/Xcode.app/Contents/Developer"):
        env["DEVELOPER_DIR"] = "/Applications/Xcode.app/Contents/Developer"
        r = subprocess.run(["xcrun", "--sdk", sdk_name, "--show-sdk-path"], capture_output=True, text=True, env=env)
    if r.returncode != 0:
        raise SystemExit(f"Could not locate {sdk_name} SDK via xcrun. Install Xcode and set DEVELOPER_DIR.")
    return env, r.stdout.strip()


def is_pe64(path):
    with open(path, "rb") as f:
        b = f.read(4096)
    if len(b) < 0x40 or b[:2] != b"MZ":
        return False
    pe = struct.unpack_from("<I", b, 0x3c)[0]
    if pe + 26 > len(b) or b[pe:pe + 4] != b"PE\0\0":
        return False
    return struct.unpack_from("<H", b, pe + 24)[0] == 0x20b


def find_exe(gamedir, name):
    """Locate a Windows binary inside gamedir.

    - If `name` includes a directory component (e.g. `x64/App.exe`), resolve that exact relative path
      (case-insensitively) and fail if it does not exist rather than silently picking another copy.
    - If `name` is a bare filename, search `gamedir` (including `x64/` and `Win64/`), preferring the
      shallowest match.
    """
    norm = name.replace("\\", "/").lstrip("/")
    # Resolve each component to its spelling on disk (exact first, else case-insensitive): the Mac's disk ignores
    # case but iOS's does not, so the name the app is built with must be the file's real one.
    parts = [p for p in norm.split("/") if p and p != "."]
    cur = gamedir
    for part in parts:
        try:
            entries = os.listdir(cur)
        except OSError:
            cur = None
            break
        match = part if part in entries else next((e for e in entries if e.lower() == part.lower()), None)
        if not match:
            cur = None
            break
        cur = os.path.join(cur, match)
    if cur and os.path.isfile(cur):
        return cur
    if len(parts) > 1:
        raise SystemExit(f"{name} not in {gamedir}")
    target = norm.lower()
    best = None
    for root, dirs, files in os.walk(gamedir):
        depth = 0 if root == gamedir else os.path.relpath(root, gamedir).count(os.sep) + 1
        if depth >= 4:
            dirs[:] = []
            continue
        dirs[:] = sorted(d for d in dirs if d.lower() not in ("_commonredist", "redist", "sdk", "linux64", "osx64"))
        for f in sorted(files):
            if f.lower() == target:
                cand = (depth, os.path.join(root, f))
                if best is None or cand[0] < best[0]:
                    best = cand
    if best:
        return best[1]
    raise SystemExit(f"{name} not in {gamedir}")


def _ios_env(dev_dir):
    env = dict(os.environ)
    if dev_dir:
        env["DEVELOPER_DIR"] = dev_dir
    return env


def _ios_cc(sdk, min_ios):
    return ["xcrun", "--sdk", "iphoneos", "clang", "-target", f"arm64-apple-ios{min_ios}", "-isysroot", sdk]


def _lift32(job):
    """Lift one 32-bit module to C shards. Returns (job, shards to compile or None if up to date, message)."""
    path, pfx, base, out, sdk, min_ios, dev_dir = job
    o, d = out + ".ios.o", out + ".a64"
    lf = os.path.join(HERE, "pe2mac", "lift_a64.py")
    newest = max(
        os.path.getmtime(lf),
        os.path.getmtime(os.path.join(HERE, "pe2mac", "rewrite.py")),
        os.path.getmtime(os.path.join(HERE, "runtime", "arm64", "x86cpu.h")),
        os.path.getmtime(path),
    )
    stamp = d + ".ios.base"
    if os.path.exists(o) and os.path.exists(stamp) and open(stamp).read() == f"{hex(base)}:{min_ios}" and os.path.getmtime(o) > newest:
        return job, None, f"{os.path.basename(path)}: up to date (ios-arm64)"
    for stale in (o, stamp):
        if os.path.exists(stale):
            os.remove(stale)
    r = subprocess.run(
        [sys.executable, "-I", "-B", lf, path, pfx, d, "--base", hex(base)],
        capture_output=True, text=True,
    )
    if r.returncode:
        return job, None, f"LIFT FAILED {path}\n{r.stderr[-3000:]}"
    cs = sorted(os.path.join(d, f) for f in os.listdir(d) if f.startswith(pfx + "_") and f.endswith(".c"))
    return job, cs, r.stdout.strip()


def _compile_shard32(job):
    c, sdk, min_ios, dev_dir = job
    d = os.path.dirname(c)
    obj = c[:-2] + ".ios.o"
    k = subprocess.run(
        _ios_cc(sdk, min_ios) + [
            "-O2", "-w", "-fno-strict-aliasing",
            "-I", os.path.join(HERE, "runtime", "arm64"),
            "-I", os.path.join(HERE, "runtime"),
            "-I", d, "-c", c, "-o", obj,
        ],
        capture_output=True, text=True, env=_ios_env(dev_dir),
    )
    return c, obj, k.returncode, k.stderr[:3000]


def lift_and_compile_all_32(jobs):
    """Lift every 32-bit module, then compile all their C shards in one pool (a big .exe has hundreds of shards, so
    compiling per module left all but one core idle), then combine each module's shards into <out>.ios.o."""
    workers = build_jobs(len(jobs))
    to_compile = {}
    with ProcessPoolExecutor(max_workers=workers) as ex:
        for job, shards, msg in ex.map(_lift32, jobs):
            print(msg, flush=True)
            if shards is not None:
                to_compile[job] = shards
    shard_jobs = [(c, job[4], job[5], job[6]) for job, cs in to_compile.items() for c in cs]
    failed = set()
    if shard_jobs:
        print(f"Compiling {len(shard_jobs)} lifted C files on {build_jobs(len(shard_jobs))} workers…", flush=True)
        owner = {c: job for job, cs in to_compile.items() for c in cs}
        with ProcessPoolExecutor(max_workers=build_jobs(len(shard_jobs))) as ex:
            for c, obj, rc, err in ex.map(_compile_shard32, shard_jobs):
                if rc:
                    job = owner[c]
                    if job not in failed:
                        print(f"COMPILE FAILED {c}\n{err}", flush=True)
                    failed.add(job)
    for job, cs in to_compile.items():
        if job in failed:
            continue
        path, pfx, base, out, sdk, min_ios, dev_dir = job
        objs = [c[:-2] + ".ios.o" for c in cs]
        k = subprocess.run(_ios_cc(sdk, min_ios) + ["-r", "-nostdlib", "-o", out + ".ios.o"] + objs,
                           capture_output=True, text=True, env=_ios_env(dev_dir))
        if k.returncode:
            print(f"COMBINE FAILED {path}\n{k.stderr[:3000]}", flush=True)
            continue
        with open(out + ".a64.ios.base", "w") as f:
            f.write(f"{hex(base)}:{min_ios}")


def detect_steam_appid(gamedir):
    txt = os.path.join(gamedir, "steam_appid.txt")
    if os.path.isfile(txt):
        m = re.search(r"\d+", open(txt, errors="replace").read())
        if m:
            return int(m.group(0))
    r = subprocess.run([sys.executable, "-I", "-B", os.path.join(HERE, "tools", "steam_appid.py"), gamedir],
                       capture_output=True, text=True)
    if r.returncode == 0 and r.stdout.strip().isdigit():
        return int(r.stdout.strip())
    return 0


def write_manifest(outdir, app_name, bundle_id, exe_name, regs, jobs, steam_appid, movies_dir_name):
    manifest_path = os.path.join(outdir, "ios_manifest.c")
    try:
        sizes = json.load(gzip.open(os.path.join(HERE, "tools", "apiargs.json.gz"), "rt"))
    except OSError:
        sizes = {}
    mine = {n.lower() for n, *_ in regs}
    rows = set()
    for dll, names in daisy_build.os_imports([j[0] for j in jobs]).items():
        if dll in mine:
            continue
        b = dll.rsplit(".", 1)[0]
        t = sizes.get(b, {})
        for n in names:
            if n in t:
                rows.add((b, n, t[n]))
            elif daisy_build.crt_family(b):
                rows.add((b, n, 0))
    with open(manifest_path, "w") as f:
        f.write('#include "pe2.h"\n')
        for _, p, _, _ in regs:
            f.write(f"extern const pe2_moddesc {p}_mod;\n")
        f.write("const pe2_modreg pe2_modules[] = {\n")
        for n, p, sz, rel in regs:
            f.write(f'    {{{c_str(n)}, &{p}_mod, {sz:#x}, {c_str(rel)}}},\n')
        f.write("    {0, 0, 0, 0}\n};\n")
        f.write(f'const char *pe2_program_exe = {c_str(exe_name)};\n')
        f.write("const pe2_apiarg pe2_api_args[] = {\n")
        for b, n, k in sorted(rows):
            f.write(f'    {{{c_str(b)}, {c_str(n)}, {k}}},\n')
        f.write(f"    {{0, 0, 0}}\n}};\nconst uint32_t pe2_napi_args = {len(rows)};\n")
        f.write(f'const char *pe2_ios_app_name = {c_str(app_name)};\n')
        f.write(f"const uint32_t pe2_ios_steam_appid = {steam_appid}u;\n")
        f.write(f'const char *pe2_ios_movies_dir = {c_str(movies_dir_name)};\n')
        f.write(f'const char *pe2_ios_bundle_id = {c_str(bundle_id)};\n')
    return manifest_path


def write_info_plist(outdir, app_name, bundle_id, steam_appid):
    plist = {
        "CFBundleDevelopmentRegion": "$(DEVELOPMENT_LANGUAGE)",
        "CFBundleDisplayName": app_name,
        "CFBundleExecutable": "$(EXECUTABLE_NAME)",
        "CFBundleIdentifier": "$(PRODUCT_BUNDLE_IDENTIFIER)",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "$(PRODUCT_NAME)",
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": "1.0",
        "CFBundleVersion": "1",
        "LSRequiresIPhoneOS": True,
        "UIApplicationSceneManifest": {
            "UIApplicationSupportsMultipleScenes": False,
            "UISceneConfigurations": {
                "UIWindowSceneSessionRoleApplication": [
                    {
                        "UISceneConfigurationName": "Default Configuration",
                        "UISceneDelegateClassName": "DaisySceneDelegate",
                    }
                ]
            },
        },
        "UIApplicationSupportsIndirectInputEvents": True,
        "UIRequiresFullScreen": True,
        "UIStatusBarHidden": True,
        "UILaunchScreen": {},
        "UISupportedInterfaceOrientations": [
            "UIInterfaceOrientationLandscapeLeft",
            "UIInterfaceOrientationLandscapeRight",
            "UIInterfaceOrientationPortrait",
        ],
        "UISupportedInterfaceOrientations~ipad": [
            "UIInterfaceOrientationLandscapeLeft",
            "UIInterfaceOrientationLandscapeRight",
            "UIInterfaceOrientationPortrait",
            "UIInterfaceOrientationPortraitUpsideDown",
        ],
    }
    if steam_appid:
        plist["NSLocalNetworkUsageDescription"] = f"Connect to the paired Mac for {app_name}'s Steam verification."
        plist["NSAppTransportSecurity"] = {"NSAllowsLocalNetworking": True}
    path = os.path.join(outdir, "Info.plist")
    with open(path, "wb") as f:
        plistlib.dump(plist, f, fmt=plistlib.FMT_XML)
    return path


def _uid(seed):
    return hashlib.sha1(seed.encode("utf-8")).hexdigest()[:24].upper()


def _pbx_str(s):
    if re.fullmatch(r"[A-Za-z0-9_./$+-]+", s):
        return s
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def write_xcodeproj(outdir, app_name, bundle_id, min_ios, device_family, team_id,
                    sources, resources, guest_lib, runtime_dir, ios_dir,
                    extra_frameworks=None, extra_header_paths=None, preproc_defs=None,
                    other_ldflags=None, supported_platforms="iphoneos", sdk_guest_libs=None,
                    sdkroot="iphoneos"):
    proj_dir = os.path.join(outdir, f"{app_name}.xcodeproj")
    os.makedirs(proj_dir, exist_ok=True)

    root_id = _uid("project")
    main_grp = _uid("group:main")
    prod_grp = _uid("group:products")
    src_grp = _uid("group:sources")
    res_grp = _uid("group:resources")
    fw_grp = _uid("group:frameworks")
    target_id = _uid("target:app")
    app_prod_id = _uid("product:app")
    src_phase = _uid("phase:sources")
    fw_phase = _uid("phase:frameworks")
    res_phase = _uid("phase:resources")
    proj_cfg_list = _uid("cfglist:project")
    tgt_cfg_list = _uid("cfglist:target")
    proj_dbg, proj_rel = _uid("cfg:proj:Debug"), _uid("cfg:proj:Release")
    tgt_dbg, tgt_rel = _uid("cfg:tgt:Debug"), _uid("cfg:tgt:Release")

    file_refs = []
    build_files = []
    src_ref_ids, src_bf_ids = [], []
    res_ref_ids, res_bf_ids = [], []
    fw_ref_ids, fw_bf_ids = [], []

    def add_file(rel_or_abs, kind, group_list, bf_list, extra_settings=None, source_tree="<group>"):
        fid = _uid(f"file:{rel_or_abs}")
        bid = _uid(f"build:{rel_or_abs}")
        name = os.path.basename(rel_or_abs)
        file_refs.append((fid, name, rel_or_abs, kind, source_tree))
        group_list.append(fid)
        if bf_list is not None:
            build_files.append((bid, fid, name, extra_settings))
            bf_list.append(bid)
        return fid

    for src_path, flags in sources:
        rel = os.path.relpath(src_path, outdir)
        ext = os.path.splitext(src_path)[1].lower()
        ftype = "sourcecode.c.objc" if ext == ".m" else ("sourcecode.asm" if ext == ".s" else "sourcecode.c.c")
        settings = f'COMPILER_FLAGS = {_pbx_str(flags)}; ' if flags else None
        add_file(rel, ftype, src_ref_ids, src_bf_ids, extra_settings=settings)

    for res_path, is_folder in resources:
        rel = os.path.relpath(res_path, outdir)
        ftype = "folder" if is_folder else ("text.plist.xml" if res_path.endswith(".plist") else "file")
        add_file(rel, ftype, res_ref_ids, res_bf_ids)

    add_file("Info.plist", "text.plist.xml", res_ref_ids, None)

    if guest_lib and not sdk_guest_libs:
        guest_rel = os.path.relpath(guest_lib, outdir)
        add_file(guest_rel, "archive.ar", fw_ref_ids, fw_bf_ids)
    for fw in IOS_FRAMEWORKS + list(extra_frameworks or []):
        add_file(f"System/Library/Frameworks/{fw}.framework", "wrapper.framework",
                 fw_ref_ids, fw_bf_ids, source_tree="SDKROOT")
    add_file("usr/lib/libz.tbd", "sourcecode.text-based-dylib-definition",
             fw_ref_ids, fw_bf_ids, source_tree="SDKROOT")

    rt_rel = os.path.relpath(runtime_dir, outdir)
    rt_a64_rel = os.path.relpath(os.path.join(runtime_dir, "arm64"), outdir)
    ios_rel = os.path.relpath(ios_dir, outdir)
    dev_fam = "2" if device_family == "ipad" else "1,2"

    def render_settings(d):
        lines = []
        for k, v in d.items():
            if isinstance(v, list):
                # Xcode splits each list entry on whitespace; quote entries that contain any (a repo under
                # "Application Support" or "My Projects" otherwise breaks every header and library path).
                items = ", ".join(_pbx_str(f'"{x}"' if re.search(r"\s", x) and not x.startswith('"') else x) for x in v)
                lines.append(f"\t\t\t\t{_pbx_str(k)} = ({items});")
            else:
                lines.append(f"\t\t\t\t{_pbx_str(k)} = {_pbx_str(str(v))};")
        return "\n".join(lines)

    hdr_paths = ["$(inherited)"]
    for hp in (extra_header_paths or []):
        hdr_paths.append(f"$(SRCROOT)/{os.path.relpath(hp, outdir)}")
    hdr_paths += [f"$(SRCROOT)/{rt_a64_rel}", f"$(SRCROOT)/{rt_rel}", f"$(SRCROOT)/{ios_rel}"]

    common_target = {
        "ASSETCATALOG_COMPILER_APPICON_NAME": "AppIcon",
        "CLANG_ENABLE_OBJC_ARC": "YES",
        "CODE_SIGN_STYLE": "Automatic",
        "CURRENT_PROJECT_VERSION": "1",
        "ENABLE_DEBUG_DYLIB": "NO",
        "GCC_PREPROCESSOR_DEFINITIONS": ["$(inherited)"] + list(
            preproc_defs if preproc_defs is not None else ["PE2_IOS_GDI=1", "DAISY_EXTERNAL_GUEST_WINDOW=1"]
        ),
        "HEADER_SEARCH_PATHS": hdr_paths,
        "INFOPLIST_FILE": "Info.plist",
        "IPHONEOS_DEPLOYMENT_TARGET": min_ios,
        "LD_RUNPATH_SEARCH_PATHS": ["$(inherited)", "@executable_path/Frameworks"],
        "LIBRARY_SEARCH_PATHS": ["$(inherited)", "$(SRCROOT)"],
        "MARKETING_VERSION": "1.0",
        "OTHER_LDFLAGS": ["$(inherited)"] + list(
            other_ldflags if other_ldflags is not None else ["-Wl,-U,_pe2_layer_trace", "-Wl,-U,_pe2_present_surface"]
        ),
        "PRODUCT_BUNDLE_IDENTIFIER": bundle_id,
        "PRODUCT_NAME": "$(TARGET_NAME)",
        "SDKROOT": sdkroot,
        "SUPPORTED_PLATFORMS": supported_platforms,
        "TARGETED_DEVICE_FAMILY": dev_fam,
    }
    if "iphonesimulator" in supported_platforms:
        common_target["ARCHS[sdk=iphonesimulator*]"] = "arm64"
        common_target["EXCLUDED_ARCHS[sdk=iphonesimulator*]"] = "x86_64"
    if sdk_guest_libs:
        for sdk_key, lib_path in sdk_guest_libs.items():
            rel_lib = os.path.relpath(lib_path, outdir)
            common_target[f"OTHER_LDFLAGS[sdk={sdk_key}*]"] = [
                "$(inherited)",
                f"-Wl,-force_load,$(SRCROOT)/{rel_lib}",
            ]
    if team_id:
        common_target["DEVELOPMENT_TEAM"] = team_id

    dbg_target = dict(common_target, GCC_OPTIMIZATION_LEVEL="1")
    rel_target = dict(common_target, GCC_OPTIMIZATION_LEVEL="s")

    out = ["// !$*UTF8*$!", "{", "\tarchiveVersion = 1;", "\tclasses = {};", "\tobjectVersion = 56;", "\tobjects = {"]

    out.append("/* Begin PBXBuildFile section */")
    for bid, fid, name, extra in build_files:
        sett = f" settings = {{{extra}}};" if extra else ""
        out.append(f"\t\t{bid} /* {name} */ = {{isa = PBXBuildFile; fileRef = {fid} /* {name} */;{sett} }};")
    out.append("/* End PBXBuildFile section */")

    out.append("/* Begin PBXFileReference section */")
    out.append(f"\t\t{app_prod_id} /* {app_name}.app */ = {{isa = PBXFileReference; explicitFileType = wrapper.application; includeInIndex = 0; path = {_pbx_str(app_name + '.app')}; sourceTree = BUILT_PRODUCTS_DIR; }};")
    for fid, name, path, kind, stree in file_refs:
        out.append(f"\t\t{fid} /* {name} */ = {{isa = PBXFileReference; lastKnownFileType = {kind}; name = {_pbx_str(name)}; path = {_pbx_str(path)}; sourceTree = {_pbx_str(stree)}; }};")
    out.append("/* End PBXFileReference section */")

    out.append("/* Begin PBXFrameworksBuildPhase section */")
    out.append(f"\t\t{fw_phase} /* Frameworks */ = {{\n\t\t\tisa = PBXFrameworksBuildPhase;\n\t\t\tbuildActionMask = 2147483647;\n\t\t\tfiles = (\n"
               + "".join(f"\t\t\t\t{x},\n" for x in fw_bf_ids)
               + "\t\t\t);\n\t\t\trunOnlyForDeploymentPostprocessing = 0;\n\t\t};")
    out.append("/* End PBXFrameworksBuildPhase section */")

    out.append("/* Begin PBXGroup section */")
    def grp(gid, name, children):
        return (f"\t\t{gid} /* {name} */ = {{\n\t\t\tisa = PBXGroup;\n\t\t\tchildren = (\n"
                + "".join(f"\t\t\t\t{c},\n" for c in children)
                + f"\t\t\t);\n\t\t\tname = {_pbx_str(name)};\n\t\t\tsourceTree = \"<group>\";\n\t\t}};")
    out.append(grp(main_grp, "Main", [src_grp, res_grp, fw_grp, prod_grp]))
    out.append(grp(src_grp, "Sources", src_ref_ids))
    out.append(grp(res_grp, "Resources", res_ref_ids))
    out.append(grp(fw_grp, "Frameworks", fw_ref_ids))
    out.append(grp(prod_grp, "Products", [app_prod_id]))
    out.append("/* End PBXGroup section */")

    out.append("/* Begin PBXNativeTarget section */")
    out.append(
        f"\t\t{target_id} /* {app_name} */ = {{\n"
        f"\t\t\tisa = PBXNativeTarget;\n"
        f"\t\t\tbuildConfigurationList = {tgt_cfg_list};\n"
        f"\t\t\tbuildPhases = (\n\t\t\t\t{src_phase},\n\t\t\t\t{fw_phase},\n\t\t\t\t{res_phase},\n\t\t\t);\n"
        f"\t\t\tbuildRules = ();\n\t\t\tdependencies = ();\n"
        f"\t\t\tname = {_pbx_str(app_name)};\n"
        f"\t\t\tproductName = {_pbx_str(app_name)};\n"
        f"\t\t\tproductReference = {app_prod_id};\n"
        f'\t\t\tproductType = "com.apple.product-type.application";\n'
        f"\t\t}};"
    )
    out.append("/* End PBXNativeTarget section */")

    out.append("/* Begin PBXProject section */")
    out.append(
        f"\t\t{root_id} /* Project object */ = {{\n"
        f"\t\t\tisa = PBXProject;\n"
        f"\t\t\tbuildConfigurationList = {proj_cfg_list};\n"
        f'\t\t\tcompatibilityVersion = "Xcode 14.0";\n'
        f"\t\t\tdevelopmentRegion = en;\n"
        f"\t\t\thasScannedForEncodings = 0;\n"
        f"\t\t\tknownRegions = (en, Base);\n"
        f"\t\t\tmainGroup = {main_grp};\n"
        f"\t\t\tproductRefGroup = {prod_grp};\n"
        f'\t\t\tprojectDirPath = "";\n\t\t\tprojectRoot = "";\n'
        f"\t\t\ttargets = (\n\t\t\t\t{target_id},\n\t\t\t);\n"
        f"\t\t}};"
    )
    out.append("/* End PBXProject section */")

    out.append("/* Begin PBXResourcesBuildPhase section */")
    out.append(f"\t\t{res_phase} /* Resources */ = {{\n\t\t\tisa = PBXResourcesBuildPhase;\n\t\t\tbuildActionMask = 2147483647;\n\t\t\tfiles = (\n"
               + "".join(f"\t\t\t\t{x},\n" for x in res_bf_ids)
               + "\t\t\t);\n\t\t\trunOnlyForDeploymentPostprocessing = 0;\n\t\t};")
    out.append("/* End PBXResourcesBuildPhase section */")

    out.append("/* Begin PBXSourcesBuildPhase section */")
    out.append(f"\t\t{src_phase} /* Sources */ = {{\n\t\t\tisa = PBXSourcesBuildPhase;\n\t\t\tbuildActionMask = 2147483647;\n\t\t\tfiles = (\n"
               + "".join(f"\t\t\t\t{x},\n" for x in src_bf_ids)
               + "\t\t\t);\n\t\t\trunOnlyForDeploymentPostprocessing = 0;\n\t\t};")
    out.append("/* End PBXSourcesBuildPhase section */")

    out.append("/* Begin XCBuildConfiguration section */")
    proj_common = {"ALWAYS_SEARCH_USER_PATHS": "NO", "CLANG_ENABLE_MODULES": "YES", "SDKROOT": sdkroot}
    for cid, cname, sett in [
        (proj_dbg, "Debug", proj_common),
        (proj_rel, "Release", proj_common),
        (tgt_dbg, "Debug", dbg_target),
        (tgt_rel, "Release", rel_target),
    ]:
        out.append(f"\t\t{cid} /* {cname} */ = {{\n\t\t\tisa = XCBuildConfiguration;\n\t\t\tbuildSettings = {{\n"
                   + render_settings(sett) + f"\n\t\t\t}};\n\t\t\tname = {cname};\n\t\t}};")
    out.append("/* End XCBuildConfiguration section */")

    out.append("/* Begin XCConfigurationList section */")
    for lid, d_id, r_id in [(proj_cfg_list, proj_dbg, proj_rel), (tgt_cfg_list, tgt_dbg, tgt_rel)]:
        out.append(f"\t\t{lid} = {{\n\t\t\tisa = XCConfigurationList;\n\t\t\tbuildConfigurations = (\n"
                   f"\t\t\t\t{d_id},\n\t\t\t\t{r_id},\n\t\t\t);\n\t\t\tdefaultConfigurationIsVisible = 0;\n"
                   f"\t\t\tdefaultConfigurationName = Release;\n\t\t}};")
    out.append("/* End XCConfigurationList section */")

    out.append("\t};")
    out.append(f"\trootObject = {root_id} /* Project object */;")
    out.append("}")

    pbx_path = os.path.join(proj_dir, "project.pbxproj")
    with open(pbx_path, "w", encoding="utf-8") as f:
        f.write("\n".join(out) + "\n")

    schemes_dir = os.path.join(proj_dir, "xcshareddata", "xcschemes")
    os.makedirs(schemes_dir, exist_ok=True)
    x_name = app_name.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace('"', "&quot;")
    ref = (
        f'            <BuildableReference\n'
        f'               BuildableIdentifier = "primary"\n'
        f'               BlueprintIdentifier = "{target_id}"\n'
        f'               BuildableName = "{x_name}.app"\n'
        f'               BlueprintName = "{x_name}"\n'
        f'               ReferencedContainer = "container:{x_name}.xcodeproj">\n'
        f'            </BuildableReference>'
    )
    scheme_xml = f"""<?xml version="1.0" encoding="UTF-8"?>
<Scheme
   LastUpgradeVersion = "1600"
   version = "1.3">
   <BuildAction
      parallelizeBuildables = "YES"
      buildImplicitDependencies = "YES">
      <BuildActionEntries>
         <BuildActionEntry
            buildForTesting = "YES"
            buildForRunning = "YES"
            buildForProfiling = "YES"
            buildForArchiving = "YES"
            buildForAnalyzing = "YES">
{ref}
         </BuildActionEntry>
      </BuildActionEntries>
   </BuildAction>
   <TestAction
      buildConfiguration = "Debug"
      selectedDebuggerIdentifier = "Xcode.DebuggerFoundation.Debugger.LLDB"
      selectedLauncherIdentifier = "Xcode.DebuggerFoundation.Launcher.LLDB"
      shouldUseLaunchSchemeArgsEnv = "YES">
      <MacroExpansion>
{ref}
      </MacroExpansion>
   </TestAction>
   <LaunchAction
      buildConfiguration = "Debug"
      selectedDebuggerIdentifier = "Xcode.DebuggerFoundation.Debugger.LLDB"
      selectedLauncherIdentifier = "Xcode.DebuggerFoundation.Launcher.LLDB"
      launchStyle = "0"
      useCustomWorkingDirectory = "NO"
      ignoresPersistentStateOnLaunch = "NO"
      debugDocumentVersioning = "YES"
      debugServiceExtension = "internal"
      allowLocationSimulation = "YES">
      <BuildableProductRunnable
         runnableDebuggingMode = "0">
{ref}
      </BuildableProductRunnable>
   </LaunchAction>
   <ProfileAction
      buildConfiguration = "Release"
      shouldUseLaunchSchemeArgsEnv = "YES"
      savedToolIdentifier = ""
      useCustomWorkingDirectory = "NO"
      debugDocumentVersioning = "YES">
      <BuildableProductRunnable
         runnableDebuggingMode = "0">
{ref}
      </BuildableProductRunnable>
   </ProfileAction>
   <AnalyzeAction
      buildConfiguration = "Debug">
   </AnalyzeAction>
   <ArchiveAction
      buildConfiguration = "Release"
      revealArchiveInOrganizer = "YES">
   </ArchiveAction>
</Scheme>
"""
    with open(os.path.join(schemes_dir, f"{app_name}.xcscheme"), "w", encoding="utf-8") as f:
        f.write(scheme_xml)
    return proj_dir


def _compile_obj64(job):
    src, obj, sdk_name, sdk_path, target_triple, dev_dir, extra_flags = job
    env = dict(os.environ)
    if dev_dir:
        env["DEVELOPER_DIR"] = dev_dir
    cmd = [
        "xcrun", "--sdk", sdk_name, "clang",
        "-target", target_triple, "-isysroot", sdk_path,
        "-w", "-c", src, "-o", obj,
    ] + extra_flags
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
    return src, r.returncode, r.stderr


def _gen_thunk64(job):
    src, out, sdk_path, min_ios, dev_dir = job
    env = dict(os.environ)
    if dev_dir:
        env["DEVELOPER_DIR"] = dev_dir
    cc_path = subprocess.run(["xcrun", "--sdk", "iphoneos", "--find", "clang"],
                             capture_output=True, text=True, env=env, check=True).stdout.strip()
    env["PATH"] = os.path.dirname(cc_path) + os.pathsep + env.get("PATH", "")
    cmd = [
        sys.executable, "-I", "-B", os.path.join(HERE, "tools", "a64thunks.py"),
        src, out,
        "-target", f"arm64-apple-ios{min_ios}",
        "-isysroot", sdk_path,
        "-I", HERE,
        "-I", os.path.join(HERE, "w64"),
        "-I", os.path.join(HERE, "runtime", "arm64"),
    ]
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
    return src, out, r.returncode, r.stdout.strip(), r.stderr.strip()


def _lift64(job):
    """Lift one 64-bit module; write its image and the assembly that embeds it. Runs in a worker process."""
    from pe2mac import lift_a64
    path, pfx, b, src_dir = job
    a64_dir = os.path.join(src_dir, f"{pfx}_a64")
    os.makedirs(a64_dir, exist_ok=True)
    pe_obj, _, lf, _ = lift_a64.lift(path, pfx + "a", a64_dir, b)
    bad = sum(len(v) for v in lf.unimpl.values())
    msg = (f"{os.path.basename(path)}: base {pe_obj.base:#x}, lifted {lf.stats['instructions']} insns "
           f"in {lf.stats['blocks']} blocks" + (f", {bad} unlifted" if bad else ""))
    with open(os.path.join(src_dir, f"{pfx}.img"), "wb") as imf:
        imf.write(bytes(pe_obj.img[:pe_obj.size]))
    nm = os.path.basename(path).lower().encode("utf-8", "surrogateescape") + b"\0"
    asm_path = os.path.join(src_dir, f"{pfx}.s")
    with open(asm_path, "w") as sf:
        sf.write(
            f'.section __DATA,__a64img\n.p2align 14\n.globl _{pfx}_img\n_{pfx}_img:\n.incbin "{pfx}.img"\n'
            f'.section __DATA,__data\n.p2align 3\n_{pfx}_slot:\n.quad 0\n'
            f'.section __DATA,__const\n.p2align 3\n.globl _{pfx}_mod\n_{pfx}_mod:\n'
            f'.quad {pe_obj.base:#x}, {pe_obj.size:#x}, {pe_obj.entry:#x}\n.quad _{pfx}_slot\n'
        )
        sf.write(".byte " + ", ".join(str(c) for c in nm) + "\n")
    cs = sorted(os.path.join(a64_dir, x) for x in os.listdir(a64_dir) if x.endswith(".c"))
    return pfx, msg, cs, asm_path


def build_ios_64(args, gamedir, outdir, app_name, bundle_id, env, dev_dir, exe_path):
    from pe2mac import pe64
    from anticheat import AC

    print("Detected 64-bit Windows executable (PE32+ / w64).")
    exe_dir = os.path.dirname(exe_path)
    exe_base = os.path.basename(exe_path).lower()

    NATIVE = ("api-ms-", "ext-ms-", "ucrtbase", "msvcrt.", "dbghelp", "d3dcompiler", "xinput", "steamclient64.dll")
    CEF = ("libcef.dll", "chrome_elf.dll")

    files = {}
    for f in sorted(os.listdir(exe_dir)):
        fp = os.path.join(exe_dir, f)
        if os.path.isfile(fp) and f.lower().endswith((".exe", ".dll")):
            files[f.lower()] = fp
    files[exe_base] = exe_path

    if "steam_api64.dll" in files:
        warn("this program ships steam_api64.dll; Steam is not supported for 64-bit programs yet, so a program that "
             "requires Steam will not get past its Steam check.")
    skip = {"steamclient64.dll", "steamclient.dll"}
    skip |= {f for f in files if AC.search(f)}
    order, seen, cef_out = [], set(), []

    def uses_cef(f):
        try:
            return any(d in CEF for d, _ in pe64.PE64(files[f]).imports())
        except Exception:
            return False

    def visit(f):
        if f in seen or f not in files:
            return
        seen.add(f)
        if f in CEF or (f != exe_base and uses_cef(f)):
            skip.add(f)
            cef_out.append(os.path.basename(files[f]))
            print(f"not built (CEF/JIT): {f}", flush=True)
            return
        try:
            p = pe64.PE64(files[f])
            if not p.is64:
                return
        except Exception:
            return
        for d in sorted({d for d, _ in p.imports()}):
            if d in files and d not in skip and not d.startswith(NATIVE):
                visit(d)
        order.append(f)

    if args.auto or list(args.dlls) == ["--auto"]:
        visit(exe_base)
    else:
        for d in args.dlls:
            dp = find_exe(exe_dir, d) if os.path.exists(os.path.join(exe_dir, d)) else find_exe(gamedir, d)
            dn = os.path.basename(dp).lower()
            files[dn] = dp
            visit(dn)
        visit(exe_base)

    order = [f for f in order if f != exe_base] + [exe_base]
    print("64-bit modules:", " ".join(order))

    src_dir = os.path.join(outdir, "src64")
    thk_dir = os.path.join(outdir, "w64_thk")
    os.makedirs(src_dir, exist_ok=True)
    os.makedirs(thk_dir, exist_ok=True)

    base = int(args.base64, 0)
    regs = []
    lifted_cs = []
    asm_files = []

    lift_jobs = []
    for i, f in enumerate(order):
        path = files[f]
        p = pe64.PE64(path)
        b = None
        if f != exe_base or p.base < 0x100000000:
            b = base
            base += (p.size + 0x2ffffff) & ~0xffffff
        lift_jobs.append((path, f"m{i}", b, src_dir))

    # Modules lift independently: in parallel, capped by memory (a big DLL's lift takes gigabytes).
    workers = build_jobs(len(lift_jobs))
    with ProcessPoolExecutor(max_workers=workers) as ex:
        for pfx, msg, cs, asm_path in ex.map(_lift64, lift_jobs):
            print(msg, flush=True)
            lifted_cs += cs
            asm_files.append(asm_path)
            regs.append(pfx)

    mods_c = os.path.join(src_dir, "mods.c")
    with open(mods_c, "w") as f:
        f.write('#include "w64/w64.h"\n')
        f.write("const char *const app_standins[] = {" + "".join(f'{c_str(x)}, ' for x in cef_out if x.lower() not in CEF) + "0};\n")
        for r in regs:
            f.write(f"extern const w64_mod {r}_mod;\n")
        f.write("const w64_mod *const app_mods[] = {" + ", ".join(f"&{r}_mod" for r in regs) + ", 0};\n")
        f.write("const void *const app_late[] = {0};\n")
        f.write("typedef struct { const w64_mod *m; const void *code; const uint8_t *img; } a64_reg;\n")
        for r in regs:
            f.write(f"extern const char {r}a_mod[]; extern const uint8_t {r}_img[];\n")
        f.write("const a64_reg app_a64[] = {" + ", ".join(f"{{&{r}_mod, {r}a_mod, {r}_img}}" for r in regs) + ", {0}};\n")

    mark_a = os.path.join(src_dir, "mark_a.c")
    mark_z = os.path.join(src_dir, "mark_z.c")
    with open(mark_a, "w") as f:
        f.write('__attribute__((used, aligned(16))) void a64lift_begin(void) { __asm__ volatile("nop"); }\n')
    with open(mark_z, "w") as f:
        f.write('__attribute__((used, aligned(16))) void a64lift_end(void) { __asm__ volatile("nop"); }\n')

    sub_rel = os.path.relpath(exe_dir, gamedir)
    sub_rel = "" if sub_rel == "." else sub_rel.replace(os.sep, "/")
    cfg_c = os.path.join(src_dir, "ios_app64_config.c")
    with open(cfg_c, "w") as f:
        f.write(f'const char *daisy64_ios_app_name = {c_str(app_name)};\n')
        f.write(f'const char *daisy64_ios_sub = {c_str(sub_rel)};\n')
        f.write(f'const char *daisy64_ios_args = {c_str(args.args)};\n')
        f.write(f"int w64_offline = {1 if args.offline else 0};\n")

    # Generate iOS Arm64 thunks for all w64 runtime files (except a64glue.c, seh.s, steam64.m).
    _, ios_sdk_path = xcode_env("iphoneos")
    w64_dir = os.path.join(HERE, "w64")
    thk_jobs = []
    for f in sorted(os.listdir(w64_dir)):
        if not f.endswith((".c", ".m")) or f in W64_SKIP or f == "a64glue.c":
            continue
        stem, ext = os.path.splitext(f)
        thk_jobs.append((os.path.join(w64_dir, f), os.path.join(thk_dir, f"{stem}.a64{ext}"), ios_sdk_path, args.min_ios, dev_dir))

    workers = max(1, min(len(thk_jobs), os.cpu_count() or 4))
    thk_outputs = []
    with ProcessPoolExecutor(max_workers=workers) as ex:
        for src, out, rc, so, se in ex.map(_gen_thunk64, thk_jobs):
            if rc:
                raise SystemExit(f"a64thunks failed on {src}:\n{so}\n{se}")
            thk_outputs.append(out)
    print(f"Generated iOS Arm64 thunks for {len(thk_outputs)} w64 runtime files.", flush=True)

    # Compile lifted guest code + image embeds into static archive(s) per selected SDK.
    sdk_modes = ["iphoneos", "iphonesimulator"] if args.sdk == "both" else [args.sdk]
    sdk_guest_libs = {}
    for sdk_name in sdk_modes:
        s_env, s_path = xcode_env(sdk_name)
        triple = f"arm64-apple-ios{args.min_ios}" + ("-simulator" if sdk_name == "iphonesimulator" else "")
        obj_dir = os.path.join(outdir, f"obj64_{sdk_name}")
        os.makedirs(obj_dir, exist_ok=True)
        c_inc = ["-I", HERE, "-I", w64_dir, "-I", os.path.join(HERE, "runtime", "arm64")]

        compile_jobs = []
        lifted_objs = []
        for idx, c in enumerate([mark_a] + lifted_cs + [mark_z]):
            obj = os.path.join(obj_dir, f"lift_{idx:05d}.o")
            compile_jobs.append((c, obj, sdk_name, s_path, triple, dev_dir, ["-O2", "-fno-strict-aliasing"] + c_inc))
            lifted_objs.append(obj)
        extra_objs = []
        for s in asm_files:
            obj = os.path.join(obj_dir, os.path.basename(s) + ".o")
            compile_jobs.append((s, obj, sdk_name, s_path, triple, dev_dir, [f"-Wa,-I{src_dir}"]))
            extra_objs.append(obj)
        mods_o = os.path.join(obj_dir, "mods.o")
        compile_jobs.append((mods_c, mods_o, sdk_name, s_path, triple, dev_dir, ["-O1"] + c_inc))
        extra_objs.append(mods_o)

        cworkers = build_jobs(len(compile_jobs))
        with ProcessPoolExecutor(max_workers=cworkers) as ex:
            for src, rc, se in ex.map(_compile_obj64, compile_jobs):
                if rc:
                    raise SystemExit(f"Compile failed ({sdk_name}) for {src}:\n{se[:3000]}")

        # Combine mark_a + lifted_objs + mark_z with `ld -r` so a64lift_begin..a64lift_end stay contiguous.
        lifted_combined = os.path.join(obj_dir, "lifted_all.o")
        subprocess.run(
            ["xcrun", "--sdk", sdk_name, "clang", "-target", triple, "-isysroot", s_path,
             "-r", "-nostdlib", "-o", lifted_combined] + lifted_objs,
            check=True, env=s_env,
        )
        lib_name = f"lib{file_stem(app_name)}Guest64-{sdk_name}.a" if len(sdk_modes) > 1 else f"lib{file_stem(app_name)}Guest64.a"
        guest_lib = os.path.join(outdir, lib_name)
        if os.path.exists(guest_lib):
            os.remove(guest_lib)
        subprocess.run(
            ["xcrun", "--sdk", sdk_name, "libtool", "-static", "-o", guest_lib, lifted_combined] + extra_objs,
            check=True, env=s_env,
        )
        sdk_guest_libs[sdk_name] = guest_lib
        print(f"Archived 64-bit guest code ({sdk_name}): {guest_lib}", flush=True)

    write_info_plist(outdir, app_name, bundle_id, 0)

    data_link = os.path.join(outdir, "data")
    if os.path.islink(data_link):
        os.unlink(data_link)
    if not os.path.exists(data_link):
        os.symlink(gamedir, data_link)
    resources = [(data_link, True)]

    rt_dir = os.path.join(HERE, "runtime")
    ios_dir = os.path.join(HERE, "ios")
    sources = [
        (cfg_c, ""),
        (os.path.join(w64_dir, "a64glue.c"), "-O2 -w"),
        (os.path.join(ios_dir, "AppHost64.m"), ""),
        (os.path.join(ios_dir, "seed_data.m"), ""),
    ]
    for p in thk_outputs:
        flags = "-fno-objc-arc -w" if p.endswith(".m") else "-w"
        sources.append((p, flags))

    supported = " ".join(sdk_modes)
    sdkroot = "iphonesimulator" if args.sdk == "iphonesimulator" else "iphoneos"
    single_lib = None if len(sdk_guest_libs) > 1 else next(iter(sdk_guest_libs.values()))
    proj_dir = write_xcodeproj(
        outdir, app_name, bundle_id, args.min_ios, args.device_family, args.team_id,
        sources, resources, single_lib, rt_dir, ios_dir,
        extra_frameworks=IOS64_EXTRA_FRAMEWORKS,
        extra_header_paths=[HERE, w64_dir],
        preproc_defs=["DAISY_EXTERNAL_W64_IMAGES=1"],
        other_ldflags=([] if len(sdk_guest_libs) > 1 else [f"-Wl,-force_load,$(SRCROOT)/{os.path.relpath(single_lib, outdir)}"]),
        supported_platforms=supported,
        sdk_guest_libs=(sdk_guest_libs if len(sdk_guest_libs) > 1 else None),
        sdkroot=sdkroot,
    )
    print(f"Generated 64-bit Xcode project: {proj_dir}")
    if args.sdk == "both":
        print(f"Next: open {proj_dir} in Xcode (choose iPad Simulator or a paired iPad) and press Run.")
    elif args.sdk == "iphonesimulator":
        print(f"Next: open {proj_dir} in Xcode (choose iPad Simulator) and press Run.")
    else:
        print(f"Next: open {proj_dir} in Xcode (select your Development Team & iPad) and press Run.")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("gamedir", help="Directory containing the Windows program (32-bit or 64-bit) and its assets")
    p.add_argument("outdir", help="Output build directory for lifted objects and generated .xcodeproj")
    p.add_argument("exe", help="Main Windows executable filename inside gamedir")
    p.add_argument("dlls", nargs="*", help="Additional DLLs to lift, or --auto to discover automatically")
    p.add_argument("--auto", action="store_true", help="Automatically discover dependent DLLs")
    p.add_argument("--name", help="iOS app display / target name (default: stem of exe)")
    p.add_argument("--bundle-id", help="iOS bundle identifier (default: local.daisy.<name>)")
    p.add_argument("--team-id", default="", help="Optional Apple Developer Team ID for automatic signing")
    p.add_argument("--steam-appid", type=int, default=None, help="Steam AppID (0 to disable; auto-detected if omitted)")
    p.add_argument("--provision-steam", action="store_true", help="Verify ownership on Mac Steam and embed SteamProfile.plist")
    p.add_argument("--prepare-wifi", action="store_true", help="Generate TLS-pinned WiFiPairing.plist for live LAN verification")
    p.add_argument("--movies-dir", help="Optional folder of pre-transcoded MP4 cutscenes to bundle")
    p.add_argument("--min-ios", default="18.0", help="Minimum iOS / iPadOS deployment target (default: 18.0)")
    p.add_argument("--device-family", choices=["ipad", "universal"], default="ipad")
    p.add_argument("--sdk", choices=["iphoneos", "iphonesimulator", "both"], default="iphoneos",
                   help="Target SDK for 64-bit builds (default: iphoneos; use 'both' or 'iphonesimulator' for iPad Simulator)")
    p.add_argument("--base64", default=DEFAULT_BASE64, help="Base virtual address for relocated 64-bit modules (default: 0x10000000000)")
    p.add_argument("--args", default="", help="Optional comma-separated command-line arguments for 64-bit programs")
    p.add_argument("--offline", action="store_true", help="Disable outbound network access for 64-bit programs")
    args = p.parse_args()

    gamedir = os.path.abspath(args.gamedir)
    outdir = os.path.abspath(args.outdir)
    os.makedirs(outdir, exist_ok=True)
    app_name = check_name(args.name) if args.name is not None else (
        re.sub(r"[^A-Za-z0-9]", "", os.path.splitext(os.path.basename(args.exe))[0]) or "DaisyGame")
    bundle_id = check_bundle_id(args.bundle_id or f"local.daisy.{file_stem(app_name).replace('_', '-')}")

    env, sdk = xcode_env("iphoneos")
    dev_dir = env.get("DEVELOPER_DIR", "")
    print(f"Using iOS SDK: {sdk}")

    exe_path = find_exe(gamedir, args.exe)
    if is_pe64(exe_path):
        ignored = [flag for flag, used in (
            ("--provision-steam", args.provision_steam), ("--prepare-wifi", args.prepare_wifi),
            ("--steam-appid", bool(args.steam_appid)), ("--movies-dir", bool(args.movies_dir)),
        ) if used]
        if ignored:
            warn(f"{', '.join(ignored)} {'is' if len(ignored) == 1 else 'are'} not supported for 64-bit programs "
                 "yet and will be ignored.")
        build_ios_64(args, gamedir, outdir, app_name, bundle_id, env, dev_dir, exe_path)
        return

    if args.sdk != "iphoneos":
        raise SystemExit(f"--sdk {args.sdk}: {os.path.basename(exe_path)} is a 32-bit program, and 32-bit programs "
                         "are built for physical devices only.")
    ignored = [flag for flag, used in (
        ("--base64", args.base64 != DEFAULT_BASE64), ("--args", bool(args.args)), ("--offline", args.offline),
    ) if used]
    if ignored:
        warn(f"{', '.join(ignored)} only apply to 64-bit programs and will be ignored.")

    exe_basename = os.path.basename(exe_path)
    dlls = list(args.dlls)
    optional = set()
    if args.auto or dlls == ["--auto"]:
        vc = daisy_build.add_vc32(gamedir)
        need, opt = daisy_build.auto_modules(gamedir, exe_basename)
        need += [d for d in vc if d not in need and d not in opt]
        # Skip steam_api.dll lifting when handled by ios/steam_ios.m.
        dlls = [d for d in (need + opt) if d.lower() != "steam_api.dll"]
        optional = {daisy_build.prefix(d) for d in opt}
        print("modules:", " ".join(dlls) if dlls else "(exe only)")

    jobs, regs, base = [], [], 0x01000000
    exe_lo = exe_hi = 0
    for idx, name in enumerate([exe_basename] + dlls):
        path = exe_path if idx == 0 else daisy_build.find(gamedir, name)
        b = open(path, "rb").read(4096)
        pe = struct.unpack_from("<I", b, 0x3c)[0]
        size = struct.unpack_from("<I", b, pe + 24 + 56)[0]
        if idx == 0:
            mb = struct.unpack_from("<I", b, pe + 24 + 28)[0]
            exe_lo, exe_hi = mb, mb + size
        else:
            if base < exe_hi and base + size > exe_lo:
                base = (exe_hi + 0xffff) & ~0xffff
            mb = base
            base = (base + size + 0xffff) & ~0xffff
        jobs.append((path, daisy_build.prefix(name), mb, os.path.join(outdir, daisy_build.prefix(name)), sdk, args.min_ios, dev_dir))
        regs.append((os.path.basename(path), daisy_build.prefix(name), size, os.path.relpath(path, gamedir).replace(os.sep, "/")))

    if base > 0x1f000000:
        raise SystemExit("Modules exceed 32-bit guest address limit (0x1f000000).")

    lift_and_compile_all_32(jobs)

    bad = [j for j in jobs if not os.path.exists(j[3] + ".ios.o")]
    if any(j[1] not in optional for j in bad):
        raise SystemExit("Needed module failed to lift/compile: " + " ".join(os.path.basename(j[0]) for j in bad if j[1] not in optional))
    jobs = [j for j in jobs if j not in bad]
    bad_pfx = {j[1] for j in bad}
    regs = [r for r in regs if r[1] not in bad_pfx]

    guest_lib = os.path.join(outdir, f"lib{file_stem(app_name)}Guest.a")
    if os.path.exists(guest_lib):
        os.remove(guest_lib)
    subprocess.run(["xcrun", "--sdk", "iphoneos", "libtool", "-static", "-o", guest_lib] + [j[3] + ".ios.o" for j in jobs],
                   check=True, env=env)
    print(f"Archived guest code: {guest_lib}")

    steam_appid = args.steam_appid if args.steam_appid is not None else detect_steam_appid(gamedir)
    helper_dir = os.path.join(outdir, "helper")
    if steam_appid:
        print(f"Steam AppID: {steam_appid}")
        have = [n for n in ("SteamProfile.plist", "WiFiPairing.plist") if os.path.isfile(os.path.join(helper_dir, n))]
        if not (args.provision_steam or args.prepare_wifi or have):
            warn(f"this is a Steam game (AppID {steam_appid}) and the build has no Steam profile: Steam calls will "
                 "fail, and a game that requires Steam will stop at launch with a message saying so. Add "
                 "--provision-steam (Steam signed in on this Mac) or --prepare-wifi, or --steam-appid 0 if the game "
                 "runs without Steam.")
        if args.provision_steam:
            subprocess.run([sys.executable, "-u", os.path.join(HERE, "tools", "steam_ios_helper.py"),
                            "--app-id", str(steam_appid), "--out-dir", helper_dir, "--provision"], check=True)
        if args.prepare_wifi:
            subprocess.run([sys.executable, "-u", os.path.join(HERE, "tools", "steam_ios_helper.py"),
                            "--app-id", str(steam_appid), "--out-dir", helper_dir, "--prepare-wifi"], check=True)

    movies_dir_name = os.path.basename(os.path.abspath(args.movies_dir)) if args.movies_dir else "Films"
    manifest_c = write_manifest(outdir, app_name, bundle_id, exe_basename, regs, jobs, steam_appid, movies_dir_name)
    write_info_plist(outdir, app_name, bundle_id, steam_appid)

    # Link game data folder cleanly (symlink into outdir/data so Xcode bundles it as a folder reference).
    data_link = os.path.join(outdir, "data")
    if os.path.islink(data_link) or os.path.exists(data_link):
        if os.path.islink(data_link):
            os.unlink(data_link)
    if not os.path.exists(data_link):
        os.symlink(gamedir, data_link)

    resources = [(data_link, True)]
    if args.movies_dir and os.path.isdir(args.movies_dir):
        movies_link = os.path.join(outdir, movies_dir_name)
        if os.path.islink(movies_link):
            os.unlink(movies_link)
        if not os.path.exists(movies_link):
            os.symlink(os.path.abspath(args.movies_dir), movies_link)
        resources.append((movies_link, True))

    for plist_name in ("SteamProfile.plist", "WiFiPairing.plist"):
        pfile = os.path.join(helper_dir, plist_name)
        if os.path.isfile(pfile):
            resources.append((pfile, False))

    rt_dir = os.path.join(HERE, "runtime")
    ios_dir = os.path.join(HERE, "ios")
    sources = [(manifest_c, "")]
    for f in sorted(os.listdir(rt_dir)):
        if not f.endswith((".c", ".m")) or f in RUNTIME_SKIP:
            continue
        flags = "-fno-objc-arc -w" if f in MRC_FILES else "-w"
        if f in ("dsound.c",):
            flags += " -O2"
        sources.append((os.path.join(rt_dir, f), flags))
    sources.append((os.path.join(rt_dir, "arm64", "glue.c"), "-O2 -w"))
    for f in sorted(os.listdir(ios_dir)):
        if f.endswith((".c", ".m")) and f not in IOS32_SKIP:
            flags = "-O2" if f == "gdi_uikit.m" else ""
            sources.append((os.path.join(ios_dir, f), flags))

    proj_dir = write_xcodeproj(
        outdir, app_name, bundle_id, args.min_ios, args.device_family, args.team_id,
        sources, resources, guest_lib, rt_dir, ios_dir,
    )
    print(f"Generated Xcode project: {proj_dir}")
    print(f"Next: open {proj_dir} in Xcode (select your Development Team & iPad) and press Run.")


if __name__ == "__main__":
    ensure_capstone()
    main()
