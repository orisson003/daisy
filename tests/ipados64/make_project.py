#!/usr/bin/env python3
"""Generate tests/ipados64/DaisyProbe64.xcodeproj supporting both iphoneos and iphonesimulator."""
import hashlib
import os
import re

HERE = os.path.dirname(os.path.abspath(__file__))


def _uid(seed):
    return hashlib.sha1(seed.encode("utf-8")).hexdigest()[:24].upper()


def _pbx(s):
    if re.fullmatch(r"[A-Za-z0-9_./$+-]+", s):
        return s
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def main():
    name = "DaisyProbe64"
    proj_dir = os.path.join(HERE, f"{name}.xcodeproj")
    os.makedirs(proj_dir, exist_ok=True)

    root_id = _uid("p64:project")
    main_grp, src_grp, res_grp, fw_grp, prod_grp = (
        _uid("p64:grp:main"), _uid("p64:grp:src"), _uid("p64:grp:res"), _uid("p64:grp:fw"), _uid("p64:grp:prod")
    )
    target_id, app_prod_id = _uid("p64:target"), _uid("p64:product")
    src_phase, fw_phase, res_phase = _uid("p64:phase:src"), _uid("p64:phase:fw"), _uid("p64:phase:res")
    proj_cfgs, tgt_cfgs = _uid("p64:cfgs:proj"), _uid("p64:cfgs:tgt")
    p_dbg, p_rel, t_dbg, t_rel = _uid("p64:p:dbg"), _uid("p64:p:rel"), _uid("p64:t:dbg"), _uid("p64:t:rel")

    sources = [
        ("App.m", ""),
        ("Probe64.m", ""),
        ("guest/p64a_000.c", "-O2 -w -fno-strict-aliasing"),
        ("guest/p64a_map.c", "-w"),
        ("guest/probe64_img.c", "-w"),
        ("guest/ProbeNatives_thk.c", "-w"),
        ("../../w64/a64glue.c", "-O2 -w"),
        ("../../w64/loader.c", "-w"),
        ("../../w64/seh.c", "-w"),
    ]
    frameworks = ["UIKit", "Foundation"]

    file_refs, build_files = [], []
    src_refs, src_bfs, res_refs, fw_refs, fw_bfs = [], [], [], [], []

    def add(path, kind, grp_list, bf_list, flags=None, stree="<group>"):
        fid = _uid("p64:f:" + path)
        bid = _uid("p64:b:" + path)
        nm = os.path.basename(path)
        file_refs.append((fid, nm, path, kind, stree))
        grp_list.append(fid)
        if bf_list is not None:
            sett = f"COMPILER_FLAGS = {_pbx(flags)}; " if flags else None
            build_files.append((bid, fid, nm, sett))
            bf_list.append(bid)

    for p, fl in sources:
        ftype = "sourcecode.c.objc" if p.endswith(".m") else "sourcecode.c.c"
        add(p, ftype, src_refs, src_bfs, flags=fl or None)
    add("Info.plist", "text.plist.xml", res_refs, None)
    for fw in frameworks:
        add(f"System/Library/Frameworks/{fw}.framework", "wrapper.framework", fw_refs, fw_bfs, stree="SDKROOT")

    def render(d):
        lines = []
        for k, v in d.items():
            if isinstance(v, list):
                lines.append(f"\t\t\t\t{_pbx(k)} = (" + ", ".join(_pbx(x) for x in v) + ");")
            else:
                lines.append(f"\t\t\t\t{_pbx(k)} = {_pbx(str(v))};")
        return "\n".join(lines)

    common_t = {
        "ARCHS[sdk=iphonesimulator*]": "arm64",
        "CLANG_ENABLE_OBJC_ARC": "YES",
        "CODE_SIGN_STYLE": "Automatic",
        "CURRENT_PROJECT_VERSION": "1",
        "ENABLE_DEBUG_DYLIB": "NO",
        "EXCLUDED_ARCHS[sdk=iphonesimulator*]": "x86_64",
        "GCC_PREPROCESSOR_DEFINITIONS": ["$(inherited)", "DAISY_EXTERNAL_W64_IMAGES=1"],
        "HEADER_SEARCH_PATHS": ["$(inherited)", "$(SRCROOT)", "$(SRCROOT)/guest", "$(SRCROOT)/../../w64", "$(SRCROOT)/../../runtime/arm64"],
        "INFOPLIST_FILE": "Info.plist",
        "IPHONEOS_DEPLOYMENT_TARGET": "18.0",
        "MARKETING_VERSION": "1.0",
        "OTHER_LDFLAGS": ["$(inherited)", "-Wl,-U,_a64lift_begin", "-Wl,-U,_a64lift_end"],
        "PRODUCT_BUNDLE_IDENTIFIER": "local.daisy.DaisyProbe64",
        "PRODUCT_NAME": "$(TARGET_NAME)",
        "SDKROOT": "iphoneos",
        "SUPPORTED_PLATFORMS": "iphoneos iphonesimulator",
        "TARGETED_DEVICE_FAMILY": "1,2",
    }
    dbg_t = dict(common_t, GCC_OPTIMIZATION_LEVEL="1")
    rel_t = dict(common_t, GCC_OPTIMIZATION_LEVEL="s")

    out = ["// !$*UTF8*$!", "{", "\tarchiveVersion = 1;", "\tclasses = {};", "\tobjectVersion = 56;", "\tobjects = {"]
    out.append("/* Begin PBXBuildFile section */")
    for bid, fid, nm, sett in build_files:
        s = f" settings = {{{sett}}};" if sett else ""
        out.append(f"\t\t{bid} /* {nm} */ = {{isa = PBXBuildFile; fileRef = {fid} /* {nm} */;{s} }};")
    out.append("/* End PBXBuildFile section */")

    out.append("/* Begin PBXFileReference section */")
    out.append(f"\t\t{app_prod_id} /* {name}.app */ = {{isa = PBXFileReference; explicitFileType = wrapper.application; includeInIndex = 0; path = {name}.app; sourceTree = BUILT_PRODUCTS_DIR; }};")
    for fid, nm, p, kind, st in file_refs:
        out.append(f"\t\t{fid} /* {nm} */ = {{isa = PBXFileReference; lastKnownFileType = {kind}; name = {_pbx(nm)}; path = {_pbx(p)}; sourceTree = {_pbx(st)}; }};")
    out.append("/* End PBXFileReference section */")

    out.append("/* Begin PBXFrameworksBuildPhase section */")
    out.append(f"\t\t{fw_phase} = {{\n\t\t\tisa = PBXFrameworksBuildPhase;\n\t\t\tbuildActionMask = 2147483647;\n\t\t\tfiles = (\n"
               + "".join(f"\t\t\t\t{x},\n" for x in fw_bfs) + "\t\t\t);\n\t\t\trunOnlyForDeploymentPostprocessing = 0;\n\t\t};")
    out.append("/* End PBXFrameworksBuildPhase section */")

    out.append("/* Begin PBXGroup section */")
    def grp(gid, nm, ch):
        return f"\t\t{gid} /* {nm} */ = {{\n\t\t\tisa = PBXGroup;\n\t\t\tchildren = (\n" + "".join(f"\t\t\t\t{c},\n" for c in ch) + f"\t\t\t);\n\t\t\tname = {_pbx(nm)};\n\t\t\tsourceTree = \"<group>\";\n\t\t}};"
    out.append(grp(main_grp, "Main", [src_grp, res_grp, fw_grp, prod_grp]))
    out.append(grp(src_grp, "Sources", src_refs))
    out.append(grp(res_grp, "Resources", res_refs))
    out.append(grp(fw_grp, "Frameworks", fw_refs))
    out.append(grp(prod_grp, "Products", [app_prod_id]))
    out.append("/* End PBXGroup section */")

    out.append("/* Begin PBXNativeTarget section */")
    out.append(f"\t\t{target_id} /* {name} */ = {{\n\t\t\tisa = PBXNativeTarget;\n\t\t\tbuildConfigurationList = {tgt_cfgs};\n"
               f"\t\t\tbuildPhases = (\n\t\t\t\t{src_phase},\n\t\t\t\t{fw_phase},\n\t\t\t\t{res_phase},\n\t\t\t);\n"
               f"\t\t\tbuildRules = ();\n\t\t\tdependencies = ();\n\t\t\tname = {name};\n\t\t\tproductName = {name};\n"
               f"\t\t\tproductReference = {app_prod_id};\n\t\t\tproductType = \"com.apple.product-type.application\";\n\t\t}};")
    out.append("/* End PBXNativeTarget section */")

    out.append("/* Begin PBXProject section */")
    out.append(f"\t\t{root_id} = {{\n\t\t\tisa = PBXProject;\n\t\t\tbuildConfigurationList = {proj_cfgs};\n"
               f"\t\t\tcompatibilityVersion = \"Xcode 14.0\";\n\t\t\tdevelopmentRegion = en;\n\t\t\thasScannedForEncodings = 0;\n"
               f"\t\t\tknownRegions = (en, Base);\n\t\t\tmainGroup = {main_grp};\n\t\t\tproductRefGroup = {prod_grp};\n"
               f"\t\t\tprojectDirPath = \"\";\n\t\t\tprojectRoot = \"\";\n\t\t\ttargets = (\n\t\t\t\t{target_id},\n\t\t\t);\n\t\t}};")
    out.append("/* End PBXProject section */")

    out.append("/* Begin PBXResourcesBuildPhase section */")
    out.append(f"\t\t{res_phase} = {{\n\t\t\tisa = PBXResourcesBuildPhase;\n\t\t\tbuildActionMask = 2147483647;\n\t\t\tfiles = ();\n\t\t\trunOnlyForDeploymentPostprocessing = 0;\n\t\t}};")
    out.append("/* End PBXResourcesBuildPhase section */")

    out.append("/* Begin PBXSourcesBuildPhase section */")
    out.append(f"\t\t{src_phase} = {{\n\t\t\tisa = PBXSourcesBuildPhase;\n\t\t\tbuildActionMask = 2147483647;\n\t\t\tfiles = (\n"
               + "".join(f"\t\t\t\t{x},\n" for x in src_bfs) + "\t\t\t);\n\t\t\trunOnlyForDeploymentPostprocessing = 0;\n\t\t};")
    out.append("/* End PBXSourcesBuildPhase section */")

    out.append("/* Begin XCBuildConfiguration section */")
    p_common = {"ALWAYS_SEARCH_USER_PATHS": "NO", "CLANG_ENABLE_MODULES": "YES", "SDKROOT": "iphoneos"}
    for cid, cn, st in [(p_dbg, "Debug", p_common), (p_rel, "Release", p_common), (t_dbg, "Debug", dbg_t), (t_rel, "Release", rel_t)]:
        out.append(f"\t\t{cid} /* {cn} */ = {{\n\t\t\tisa = XCBuildConfiguration;\n\t\t\tbuildSettings = {{\n" + render(st) + f"\n\t\t\t}};\n\t\t\tname = {cn};\n\t\t}};")
    out.append("/* End XCBuildConfiguration section */")

    out.append("/* Begin XCConfigurationList section */")
    for lid, d, r in [(proj_cfgs, p_dbg, p_rel), (tgt_cfgs, t_dbg, t_rel)]:
        out.append(f"\t\t{lid} = {{\n\t\t\tisa = XCConfigurationList;\n\t\t\tbuildConfigurations = (\n\t\t\t\t{d},\n\t\t\t\t{r},\n\t\t\t);\n"
                   f"\t\t\tdefaultConfigurationIsVisible = 0;\n\t\t\tdefaultConfigurationName = Release;\n\t\t}};")
    out.append("/* End XCConfigurationList section */")
    out.append("\t};")
    out.append(f"\trootObject = {root_id};")
    out.append("}")

    with open(os.path.join(proj_dir, "project.pbxproj"), "w", encoding="utf-8") as f:
        f.write("\n".join(out) + "\n")

    schemes = os.path.join(proj_dir, "xcshareddata", "xcschemes")
    os.makedirs(schemes, exist_ok=True)
    ref = (
        f'            <BuildableReference\n'
        f'               BuildableIdentifier = "primary"\n'
        f'               BlueprintIdentifier = "{target_id}"\n'
        f'               BuildableName = "{name}.app"\n'
        f'               BlueprintName = "{name}"\n'
        f'               ReferencedContainer = "container:{name}.xcodeproj">\n'
        f'            </BuildableReference>'
    )
    scheme_xml = f"""<?xml version="1.0" encoding="UTF-8"?>
<Scheme LastUpgradeVersion = "1600" version = "1.3">
   <BuildAction parallelizeBuildables = "YES" buildImplicitDependencies = "YES">
      <BuildActionEntries>
         <BuildActionEntry buildForTesting = "YES" buildForRunning = "YES" buildForProfiling = "YES" buildForArchiving = "YES" buildForAnalyzing = "YES">
{ref}
         </BuildActionEntry>
      </BuildActionEntries>
   </BuildAction>
   <TestAction buildConfiguration = "Debug" selectedDebuggerIdentifier = "Xcode.DebuggerFoundation.Debugger.LLDB" selectedLauncherIdentifier = "Xcode.DebuggerFoundation.Launcher.LLDB" shouldUseLaunchSchemeArgsEnv = "YES">
      <MacroExpansion>
{ref}
      </MacroExpansion>
   </TestAction>
   <LaunchAction buildConfiguration = "Debug" selectedDebuggerIdentifier = "Xcode.DebuggerFoundation.Debugger.LLDB" selectedLauncherIdentifier = "Xcode.DebuggerFoundation.Launcher.LLDB" launchStyle = "0" useCustomWorkingDirectory = "NO" ignoresPersistentStateOnLaunch = "NO" debugDocumentVersioning = "YES" debugServiceExtension = "internal" allowLocationSimulation = "YES">
      <BuildableProductRunnable runnableDebuggingMode = "0">
{ref}
      </BuildableProductRunnable>
   </LaunchAction>
   <ProfileAction buildConfiguration = "Release" shouldUseLaunchSchemeArgsEnv = "YES" savedToolIdentifier = "" useCustomWorkingDirectory = "NO" debugDocumentVersioning = "YES">
      <BuildableProductRunnable runnableDebuggingMode = "0">
{ref}
      </BuildableProductRunnable>
   </ProfileAction>
   <AnalyzeAction buildConfiguration = "Debug"></AnalyzeAction>
   <ArchiveAction buildConfiguration = "Release" revealArchiveInOrganizer = "YES"></ArchiveAction>
</Scheme>
"""
    with open(os.path.join(schemes, f"{name}.xcscheme"), "w", encoding="utf-8") as f:
        f.write(scheme_xml)
    print(f"Generated {proj_dir}")


if __name__ == "__main__":
    main()
