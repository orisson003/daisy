# DAISY for .NET games: XNA 4.0, FNA and MonoGame

A game built on XNA 4.0 or MonoGame goes through the same managed route as every .NET
program (tools/daisynet.py: netfix rewrites the IL, NativeAOT compiles it, w64 is linked in), with one extra step:
the game framework it was built on, which is Windows-only, is swapped for its Mac-capable twin before compiling.
Nothing is translated or interpreted while the game runs.

## Which route

Read from the assemblies' own metadata (names, versions, references), in this order:

1. `MonoGame.Framework.dll` in the folder: its references name the build. SharpDX -> **WindowsDX**: the DesktopGL
   build of the same version replaces it and SharpDX*.dll leave; if the game's own code references SharpDX, the
   game keeps WindowsDX and SharpDX, whose Direct3D 11 calls go to DAISY's own Direct3D 11 (a swap cannot move Direct3D
   calls of its own onto OpenGL). OpenTK -> WindowsGL, and MonoGame before 3.7: the nearest DesktopGL build takes its
   place. Neither -> **DesktopGL**: kept as shipped (games ship modified MonoGame builds), only the native libraries
   are added.
2. `FNA.dll` in the folder -> **FNA game**: its own FNA.dll is kept (the version it was tested with).
3. Any assembly referencing `Microsoft.Xna.Framework*` -> **XNA**. 4.0 onto FNA (FNA is XNA 4.0); XNA 3.x onto FNA
   too, with netfix listing the members 3.x had and 4.0 removed. XNA's own files, if the game ships them, leave the
   build.

## XNA -> FNA

netfix already moves a type reference that resolves nowhere to the assembly in the build that defines a type of that
full name (`where`, Program.cs). XNA's assemblies are never in the build, so listing the kit's `FNA.dll` and
`FNA.NetStub.dll` as homes (the `.refs` file daisynet writes, before DAISY.Compat) moves every reference to
Microsoft.Xna.Framework, .Game, .Graphics, .Xact, .Input.Touch, .Storage, .Video onto FNA and .GamerServices / .Net
onto FNA.NetStub, by full type name. Avatar and anything else in neither become DAISY.Missing placeholders and fail by
name if used; daisynet prints that list (`XNA types FNA does not have`) before compiling.

Content: `.xnb` files are read unchanged. FNA strips XNA's assembly names from type-reader names. Its generic readers
are made with MakeGenericType, which a compiled program can only do for instantiations compiled in: daisynet writes
`xnb.rd.xml` with Array/List/Nullable readers over the common value types (primitives, Vector2/3/4, Color, Matrix,
Rectangle, ...), each reader over object (the shared code every reference type uses), and EnumReader over each of the
program's enums (at most 400). Only names FNA.dll defines are written (ilc stops on a directive it cannot resolve).

Paths: FNA reads content through its title location, AppDomain.BaseDirectory, which netfix already answers with
C:\daisy (the game's data folder) and w64's System.Native path layer opens. FNA's video (Theorafile tf_fopen) opens
its file from native code, which does not read Windows paths: check it on the first game with video.

## Native libraries

| route | files beside the Mac program (Contents/MacOS) | how the game reaches them |
|---|---|---|
| XNA, FNA | libSDL2-2.0.0.dylib, libFNA3D.0.dylib, libFAudio.0.dylib, libtheorafile.dylib, plus links libSDL2.dylib, libFNA3D.dylib, libFAudio.dylib | FNA's DllImport("SDL2"/"FNA3D"/"FAudio"/"libtheorafile"): not in the direct P/Invoke list (w64 has none of them), so the runtime loads them on first call; its search looks in the executable's folder and tries lib<name>.dylib. The versioned names are what FNA.dll.config maps to on macOS, for FNA builds whose resolver reads it |
| MonoGame | the names its NuGet package uses (libSDL2-2.0.0.dylib, libopenal.1.dylib, ...) | MonoGame's FuncLoader (dlopen + dlsym), whose LoadLibraryExt netfix replaces with `DAISY.Compat.NativeLibs.Load`: the executable's folder, then Contents/Frameworks, then the system search |

Each library has install name `@rpath/<name>` and `@loader_path` on its search path, so FNA3D and FAudio find SDL2
beside them. daisynet refuses a library without code for the chip being built, and drops those DllImport names from
the "imports DAISY has no function for" report.

## The kit: tools/fnalibs.sh

Built from source into `<kit>/fnalibs` (daisynet looks in `--kit`/fnalibs; `--fnalibs` or `DAISY_FNALIBS` override):
SDL2 (`SDL2_TAG`, default release-2.30.10), FNA (`FNA_TAG`, default 24.12) with FNA3D, FAudio and Theorafile from its
own submodules at that tag (so the native half matches the FNA.dll), FNA.dll from FNA.Core.csproj and FNA.NetStub.dll
with `dotnet build`, OpenAL Soft (`OPENAL_TAG`, default 1.23.1), and MonoGame DesktopGL's managed assembly from its
NuGet package for each of `MONOGAME_VERSIONS` (SHA-512 recorded on first fetch in `<kit>/fnalibs-monogame.sha512`,
checked after). MonoGame's natives are ours (SDL2 and OpenAL Soft), under the package's file names. Every dylib is
universal (x86_64 + arm64), stripped, ad-hoc signed, and checked for build-machine paths (built with
`-ffile-prefix-map`). VERSIONS.txt records each tag and commit; LICENSES/ holds every licence.

Licences: FNA, FNA.NetStub, MonoGame MS-PL; SDL2, FNA3D, FAudio, Theorafile, MojoShader zlib; libogg, libvorbis,
libtheora BSD-3-Clause; OpenAL Soft LGPL-2.0-or-later (a separate library loaded at run time).

