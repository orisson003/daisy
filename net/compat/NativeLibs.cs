// A native library a game framework loads by name at run time (MonoGame's SDL2 and OpenAL, through its FuncLoader):
// found beside the Mac program, where daisynet places the game kit's libraries, then in the app's Frameworks folder,
// then by the system's own search. netfix gives MonoGame's FuncLoader.LoadLibraryExt a body that calls Load.
// This assembly is not rewritten by netfix, so AppContext.BaseDirectory here is the Mac executable's folder, not the
// program's Windows one (C:\daisy).
using System;
using System.IO;
using System.Runtime.InteropServices;

namespace DAISY.Compat
{
    public static class NativeLibs
    {
        public static IntPtr Load(string name)
        {
            if (string.IsNullOrEmpty(name)) throw new DllNotFoundException("native library: no name");
            // the caller may pass a path it built from the Windows folder: only the file name means anything here
            int cut = Math.Max(name.LastIndexOf('/'), name.LastIndexOf('\\'));
            string leaf = cut >= 0 ? name.Substring(cut + 1) : name;
            string exe = AppContext.BaseDirectory;
            foreach (var d in new[] { exe, Path.Combine(exe, "..", "Frameworks") })
                if (NativeLibrary.TryLoad(Path.Combine(d, leaf), out var h)) return h;
            if (NativeLibrary.TryLoad(leaf, out var h2)) return h2;
            // MonoGame's own loader throws here too; the message names the file and where it was looked for
            throw new DllNotFoundException($"native library {leaf}: not beside the program ({exe}) nor in its Frameworks folder");
        }
    }
}
