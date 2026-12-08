#!/usr/bin/env python3
"""Build a 32-bit Windows program into a native arm64 iOS / iPadOS Xcode project using DAISY.

Example:
  python3 tools/build_ios.py /path/to/game build/MyGame MyGame.exe --auto \\
      --name MyGame --bundle-id local.daisy.MyGame --provision-steam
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

try:
    import capstone  # noqa: F401
except ImportError:
    for _cand in (
        "/Applications/DAISY.app/Contents/Resources/py/arm64/bin/python3",
        os.path.expanduser("~/Applications/DAISY.app/Contents/Resources/py/arm64/bin/python3"),
    ):
        if os.path.isfile(_cand) and os.path.realpath(sys.executable) != os.path.realpath(_cand):
            os.execv(_cand, [_cand] + sys.argv)
    raise SystemExit("Python package 'capstone' is required (or install DAISY.app in /Applications).")

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "tools"))

import build as daisy_build  # noqa: E402

RUNTIME_SKIP = {
    "main.c", "plughost.c", "steam32.c", "user32.m", "gl32.m",
    "gui32.m", "gui32_font.m", "gui32_more.m", "gui32_wapi.m", "w32glue.m",
}
MRC_FILES = {"d3d9_api.m", "d3d9_device.m", "d3d9_draw.m", "d3dx9.m", "ddraw.m", "wic.m", "wininet32.m"}
IOS_FRAMEWORKS = [
    "UIKit", "Foundation", "Metal", "QuartzCore", "CoreGraphics",
    "CoreText", "ImageIO", "AVFoundation", "AudioToolbox", "Security",
]


def xcode_env():
    env = dict(os.environ)
    r = subprocess.run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], capture_output=True, text=True, env=env)
    if r.returncode != 0 and os.path.isdir("/Applications/Xcode.app/Contents/Developer"):
        env["DEVELOPER_DIR"] = "/Applications/Xcode.app/Contents/Developer"
        r = subprocess.run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], capture_output=True, text=True, env=env)
    if r.returncode != 0:
        raise SystemExit("Could not locate iOS SDK via xcrun. Install Xcode and set DEVELOPER_DIR.")
    return env, r.stdout.strip()


def lift_and_compile_ios(job):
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
        return f"{os.path.basename(path)}: up to date (ios-arm64)"
    if os.path.exists(o):
        os.remove(o)
    r = subprocess.run(
        [sys.executable, "-I", "-B", lf, path, pfx, d, "--base", hex(base)],
        capture_output=True, text=True,
    )
    if r.returncode:
        return f"LIFT FAILED {path}\n{r.stderr[-3000:]}"

    env = dict(os.environ)
    if dev_dir:
        env["DEVELOPER_DIR"] = dev_dir
    cc = ["xcrun", "--sdk", "iphoneos", "clang", "-target", f"arm64-apple-ios{min_ios}", "-isysroot", sdk]
    cs = sorted(os.path.join(d, f) for f in os.listdir(d) if f.startswith(pfx + "_") and f.endswith(".c"))
    objs = []
    for c in cs:
        obj = c[:-2] + ".ios.o"
        k = subprocess.run(
            cc + [
                "-O2", "-w", "-fno-strict-aliasing",
                "-I", os.path.join(HERE, "runtime", "arm64"),
                "-I", os.path.join(HERE, "runtime"),
                "-I", d, "-c", c, "-o", obj,
            ],
            capture_output=True, text=True, env=env,
        )
        if k.returncode:
            return f"COMPILE FAILED {c}\n{k.stderr[:3000]}"
        objs.append(obj)
    k = subprocess.run(cc + ["-r", "-nostdlib", "-o", o] + objs, capture_output=True, text=True, env=env)
    if k.returncode:
        return f"COMBINE FAILED {path}\n{k.stderr[:3000]}"
    open(stamp, "w").write(f"{hex(base)}:{min_ios}")
    return r.stdout.strip()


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
            f.write(f'    {{"{n}", &{p}_mod, {sz:#x}, "{rel}"}},\n')
        f.write("    {0, 0, 0, 0}\n};\n")
        f.write(f'const char *pe2_program_exe = "{exe_name}";\n')
        f.write("const pe2_apiarg pe2_api_args[] = {\n")
        for b, n, k in sorted(rows):
            f.write(f'    {{"{b}", "{n}", {k}}},\n')
        f.write(f"    {{0, 0, 0}}\n}};\nconst uint32_t pe2_napi_args = {len(rows)};\n")
        f.write(f'const char *pe2_ios_app_name = "{app_name}";\n')
        f.write(f"const uint32_t pe2_ios_steam_appid = {steam_appid}u;\n")
        f.write(f'const char *pe2_ios_movies_dir = "{movies_dir_name}";\n')
        f.write(f'const char *pe2_ios_bundle_id = "{bundle_id}";\n')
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
                    sources, resources, guest_lib, runtime_dir, ios_dir):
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
        ftype = "sourcecode.c.objc" if ext == ".m" else "sourcecode.c.c"
        settings = f'COMPILER_FLAGS = {_pbx_str(flags)}; ' if flags else None
        add_file(rel, ftype, src_ref_ids, src_bf_ids, extra_settings=settings)

    for res_path, is_folder in resources:
        rel = os.path.relpath(res_path, outdir)
        ftype = "folder" if is_folder else ("text.plist.xml" if res_path.endswith(".plist") else "file")
        add_file(rel, ftype, res_ref_ids, res_bf_ids)

    add_file("Info.plist", "text.plist.xml", res_ref_ids, None)

    guest_rel = os.path.relpath(guest_lib, outdir)
    add_file(guest_rel, "archive.ar", fw_ref_ids, fw_bf_ids)
    for fw in IOS_FRAMEWORKS:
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
                items = ", ".join(_pbx_str(x) for x in v)
                lines.append(f"\t\t\t\t{_pbx_str(k)} = ({items});")
            else:
                lines.append(f"\t\t\t\t{_pbx_str(k)} = {_pbx_str(str(v))};")
        return "\n".join(lines)

    common_target = {
        "ASSETCATALOG_COMPILER_APPICON_NAME": "AppIcon",
        "CLANG_ENABLE_OBJC_ARC": "YES",
        "CODE_SIGN_STYLE": "Automatic",
        "CURRENT_PROJECT_VERSION": "1",
        "ENABLE_DEBUG_DYLIB": "NO",
        "GCC_PREPROCESSOR_DEFINITIONS": ["$(inherited)", "PE2_IOS_GDI=1", "DAISY_EXTERNAL_GUEST_WINDOW=1"],
        "HEADER_SEARCH_PATHS": ["$(inherited)", f"$(SRCROOT)/{rt_rel}", f"$(SRCROOT)/{rt_a64_rel}", f"$(SRCROOT)/{ios_rel}"],
        "INFOPLIST_FILE": "Info.plist",
        "IPHONEOS_DEPLOYMENT_TARGET": min_ios,
        "LD_RUNPATH_SEARCH_PATHS": ["$(inherited)", "@executable_path/Frameworks"],
        "LIBRARY_SEARCH_PATHS": ["$(inherited)", "$(SRCROOT)"],
        "MARKETING_VERSION": "1.0",
        "OTHER_LDFLAGS": ["$(inherited)", "-Wl,-U,_pe2_layer_trace", "-Wl,-U,_pe2_present_surface"],
        "PRODUCT_BUNDLE_IDENTIFIER": bundle_id,
        "PRODUCT_NAME": "$(TARGET_NAME)",
        "SDKROOT": "iphoneos",
        "SUPPORTED_PLATFORMS": "iphoneos",
        "TARGETED_DEVICE_FAMILY": dev_fam,
    }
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
    proj_common = {"ALWAYS_SEARCH_USER_PATHS": "NO", "CLANG_ENABLE_MODULES": "YES", "SDKROOT": "iphoneos"}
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


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("gamedir", help="Directory containing the 32-bit Windows game and its assets")
    p.add_argument("outdir", help="Output build directory for lifted objects and generated .xcodeproj")
    p.add_argument("exe", help="Main 32-bit Windows executable filename inside gamedir")
    p.add_argument("dlls", nargs="*", help="Additional DLLs to lift, or --auto to discover automatically")
    p.add_argument("--auto", action="store_true", help="Automatically discover dependent 32-bit DLLs")
    p.add_argument("--name", help="iOS app display / target name (default: stem of exe)")
    p.add_argument("--bundle-id", help="iOS bundle identifier (default: local.daisy.<name>)")
    p.add_argument("--team-id", default="", help="Optional Apple Developer Team ID for automatic signing")
    p.add_argument("--steam-appid", type=int, default=None, help="Steam AppID (0 to disable; auto-detected if omitted)")
    p.add_argument("--provision-steam", action="store_true", help="Verify ownership on Mac Steam and embed SteamProfile.plist")
    p.add_argument("--prepare-wifi", action="store_true", help="Generate TLS-pinned WiFiPairing.plist for live LAN verification")
    p.add_argument("--movies-dir", help="Optional folder of pre-transcoded MP4 cutscenes to bundle")
    p.add_argument("--min-ios", default="18.0", help="Minimum iOS / iPadOS deployment target (default: 18.0)")
    p.add_argument("--device-family", choices=["ipad", "universal"], default="ipad")
    args = p.parse_args()

    gamedir = os.path.abspath(args.gamedir)
    outdir = os.path.abspath(args.outdir)
    os.makedirs(outdir, exist_ok=True)
    app_name = args.name or re.sub(r"[^A-Za-z0-9]", "", os.path.splitext(os.path.basename(args.exe))[0]) or "DaisyGame"
    bundle_id = args.bundle_id or f"local.daisy.{app_name}"

    env, sdk = xcode_env()
    dev_dir = env.get("DEVELOPER_DIR", "")
    print(f"Using iOS SDK: {sdk}")

    dlls = list(args.dlls)
    optional = set()
    if args.auto or dlls == ["--auto"]:
        vc = daisy_build.add_vc32(gamedir)
        need, opt = daisy_build.auto_modules(gamedir, args.exe)
        need += [d for d in vc if d not in need and d not in opt]
        # Skip steam_api.dll lifting when handled by ios/steam_ios.m.
        dlls = [d for d in (need + opt) if d.lower() != "steam_api.dll"]
        optional = {daisy_build.prefix(d) for d in opt}
        print("modules:", " ".join(dlls) if dlls else "(exe only)")

    jobs, regs, base = [], [], 0x01000000
    exe_lo = exe_hi = 0
    for name in [args.exe] + dlls:
        path = daisy_build.find(gamedir, name)
        b = open(path, "rb").read(4096)
        pe = struct.unpack_from("<I", b, 0x3c)[0]
        size = struct.unpack_from("<I", b, pe + 24 + 56)[0]
        if name == args.exe:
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

    workers = max(1, min(len(jobs), os.cpu_count() or 4))
    with ProcessPoolExecutor(max_workers=workers) as ex:
        for j, res in zip(jobs, ex.map(lift_and_compile_ios, jobs)):
            print(res, flush=True)

    bad = [j for j in jobs if not os.path.exists(j[3] + ".ios.o")]
    if any(j[1] not in optional for j in bad):
        raise SystemExit("Needed module failed to lift/compile: " + " ".join(os.path.basename(j[0]) for j in bad if j[1] not in optional))
    jobs = [j for j in jobs if j not in bad]
    bad_pfx = {j[1] for j in bad}
    regs = [r for r in regs if r[1] not in bad_pfx]

    guest_lib = os.path.join(outdir, f"lib{app_name}Guest.a")
    if os.path.exists(guest_lib):
        os.remove(guest_lib)
    subprocess.run(["xcrun", "--sdk", "iphoneos", "libtool", "-static", "-o", guest_lib] + [j[3] + ".ios.o" for j in jobs],
                   check=True, env=env)
    print(f"Archived guest code: {guest_lib}")

    steam_appid = args.steam_appid if args.steam_appid is not None else detect_steam_appid(gamedir)
    helper_dir = os.path.join(outdir, "helper")
    if steam_appid:
        print(f"Steam AppID: {steam_appid}")
        if args.provision_steam:
            subprocess.run([sys.executable, "-u", os.path.join(HERE, "tools", "steam_ios_helper.py"),
                            "--app-id", str(steam_appid), "--out-dir", helper_dir, "--provision"], check=True)
        if args.prepare_wifi:
            subprocess.run([sys.executable, "-u", os.path.join(HERE, "tools", "steam_ios_helper.py"),
                            "--app-id", str(steam_appid), "--out-dir", helper_dir, "--prepare-wifi"], check=True)

    movies_dir_name = os.path.basename(os.path.abspath(args.movies_dir)) if args.movies_dir else "Films"
    exe_basename = os.path.basename(daisy_build.find(gamedir, args.exe))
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
        if f.endswith((".c", ".m")):
            flags = "-O2" if f == "gdi_uikit.m" else ""
            sources.append((os.path.join(ios_dir, f), flags))

    proj_dir = write_xcodeproj(
        outdir, app_name, bundle_id, args.min_ios, args.device_family, args.team_id,
        sources, resources, guest_lib, rt_dir, ios_dir,
    )
    print(f"Generated Xcode project: {proj_dir}")
    print(f"Next: open {proj_dir} in Xcode (select your Development Team & iPad) and press Run.")


if __name__ == "__main__":
    main()
