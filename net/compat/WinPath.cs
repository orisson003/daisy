// Windows paths for the program. It runs its Windows code, so it parses and builds paths the Windows way:
// "C:\daisy\..." is its own folder and "C:\<path>" is the Mac's /<path>, as in DAISY's Windows layer. .NET's own path
// functions on a Mac know only "/", so the program's calls to System.IO.Path and to the places it learns paths from
// (current folder, special folders, its base folder, temp) come here. The file operations themselves are translated
// where .NET reaches the Mac (w64/netpath.c).
using System;
using System.IO;
using System.Text;
using DAISY.Compat;

namespace DAISY.Compat
{
    public static class Win
    {
        static string s_root;
        // C:\daisy = W64_ROOT (managed.c sets it), else the executable's folder
        static string Home => s_root ??= Path.GetFullPath(Environment.GetEnvironmentVariable("W64_ROOT") ?? AppContext.BaseDirectory).TrimEnd('/');

        public static string FromMac(string m)
        {
            if (string.IsNullOrEmpty(m) || m[0] != '/') return m;
            string r = Home;
            string w = m == r ? "C:\\daisy" : m.StartsWith(r + "/", StringComparison.Ordinal) ? "C:\\daisy" + m.Substring(r.Length) : "C:" + m;
            return w.Replace('/', '\\');
        }

        public static bool IsSep(char c) => c == '\\' || c == '/';
        static bool Drive(string p) => p.Length >= 2 && p[1] == ':' && char.IsAsciiLetter(p[0]);

        public static string Root(string p)
        {
            if (string.IsNullOrEmpty(p)) return "";
            if (p.Length >= 2 && IsSep(p[0]) && IsSep(p[1]))   // \\server\share\
            {
                int i = 2; int parts = 0;
                for (; i < p.Length; i++) if (IsSep(p[i]) && ++parts == 2) break;
                return p.Substring(0, Math.Min(i + 1, p.Length)).Replace('/', '\\');
            }
            if (Drive(p)) return p.Length >= 3 && IsSep(p[2]) ? p.Substring(0, 2) + "\\" : p.Substring(0, 2);
            return IsSep(p[0]) ? "\\" : "";
        }

        static string s_cwd()
        {
            return FromMac(Directory.GetCurrentDirectory());
        }

        public static string Full(string p)
        {
            if (p == null) throw new ArgumentNullException("path");
            if (p.Length == 0) throw new ArgumentException("The path is empty.", "path");
            if (p[0] == '/' && !(p.Length > 1 && p[1] == '/')) p = FromMac(p);   // a Mac path the program got from .NET
            string cwd = s_cwd(), rt = Root(p);
            if (rt.Length == 0) p = cwd.TrimEnd('\\') + "\\" + p;
            else if (rt == "\\") p = Root(cwd).TrimEnd('\\') + p;
            else if (rt.Length == 2) p = rt + "\\" + p.Substring(2);   // C:x -> C:\x
            rt = Root(p);
            var parts = new System.Collections.Generic.List<string>();
            foreach (var s in p.Substring(rt.Length).Split('\\', '/'))
            {
                if (s.Length == 0 || s == ".") continue;
                if (s == "..") { if (parts.Count > 0) parts.RemoveAt(parts.Count - 1); continue; }
                parts.Add(s.TrimEnd(' ', '.').Length == 0 ? s : s.TrimEnd(' '));
            }
            string r = rt.Replace('/', '\\') + string.Join("\\", parts);
            if (IsSep(p[p.Length - 1]) && parts.Count > 0) r += "\\";
            return r;
        }
    }
}

namespace System.IO
{
    [Redirect("System.IO.Path", Always = true)]
    public static class PathCompat
    {
        static int LastSep(string p) { for (int i = p.Length - 1; i >= 0; i--) if (Win.IsSep(p[i]) || (i == 1 && p[i] == ':')) return i; return -1; }

        public static string GetFullPath(string path) => Win.Full(path);
        public static string GetFullPath(string path, string basePath) => IsPathRooted(path) ? Win.Full(path) : Win.Full(Combine(basePath, path));
        public static bool IsPathRooted(string path) => !string.IsNullOrEmpty(path) && (Win.IsSep(path[0]) || (path.Length >= 2 && path[1] == ':'));
        public static string GetPathRoot(string path) => path == null ? null : Win.Root(path);
        public static string GetDirectoryName(string path)
        {
            if (string.IsNullOrEmpty(path)) return null;
            string n = path.Replace('/', '\\'), rt = Win.Root(n);
            if (n.Length <= rt.Length) return null;
            int i = n.Length - 1; while (i >= rt.Length && n[i] != '\\') i--;
            if (i < rt.Length) return rt.Length > 0 ? rt : "";
            int e = i; while (e > rt.Length && n[e - 1] == '\\') e--;
            return n.Substring(0, Math.Max(e, rt.Length));
        }
        public static string GetFileName(string path) { if (path == null) return null; int i = LastSep(path); return path.Substring(i + 1); }
        public static string GetFileNameWithoutExtension(string path) { var f = GetFileName(path); if (f == null) return null; int d = f.LastIndexOf('.'); return d < 0 ? f : f.Substring(0, d); }
        public static string GetExtension(string path) { var f = GetFileName(path); if (f == null) return null; int d = f.LastIndexOf('.'); return d < 0 || d == f.Length - 1 ? "" : f.Substring(d); }
        public static bool HasExtension(string path) => GetExtension(path)?.Length > 0;
        public static string ChangeExtension(string path, string ext)
        {
            if (path == null) return null; int s = LastSep(path), d = path.LastIndexOf('.'); string b = d > s ? path.Substring(0, d) : path;
            return ext == null ? b : ext.Length == 0 ? b + "." : b + (ext[0] == '.' ? ext : "." + ext);
        }
        public static string Combine(string a, string b)
        {
            if (a == null || b == null) throw new ArgumentNullException(a == null ? "path1" : "path2");
            if (b.Length == 0) return a; if (a.Length == 0 || IsPathRooted(b)) return b;
            char c = a[a.Length - 1]; return Win.IsSep(c) || c == ':' ? a + b : a + "\\" + b;
        }
        public static string Combine(string a, string b, string c) => Combine(Combine(a, b), c);
        public static string Combine(string a, string b, string c, string d) => Combine(Combine(Combine(a, b), c), d);
        public static string Combine(params string[] paths) { string r = ""; foreach (var p in paths) r = Combine(r, p); return r; }
        public static string GetTempPath() => Win.FromMac(Path.GetTempPath()).TrimEnd('\\') + "\\";
        public static string GetTempFileName() => Win.FromMac(Path.GetTempFileName());
        public static char[] GetInvalidPathChars() => new char[] { '|', '\0', '\u0001', '\u0002', '\u0003', '\u0004', '\u0005', '\u0006', '\a', '\b', '\t', '\n', '\v', '\f', '\r', '\u000e', '\u000f', '\u0010', '\u0011', '\u0012', '\u0013', '\u0014', '\u0015', '\u0016', '\u0017', '\u0018', '\u0019', '\u001a', '\u001b', '\u001c', '\u001d', '\u001e', '\u001f' };
        public static char[] GetInvalidFileNameChars() { var a = new char[41]; int k = 0; foreach (var c in "\"<>|:*?\\/") a[k++] = c; for (int i = 0; i < 32; i++) a[k++] = (char)i; return a; }
    }

    [Redirect("System.IO.Directory", Always = true)]
    public static class DirectoryPathCompat
    {
        public static string GetCurrentDirectory() => Win.FromMac(Directory.GetCurrentDirectory());
    }
}

namespace System
{
    [Redirect("System.Environment", Always = true)]
    public static class EnvironmentPathCompat
    {
        public static string get_CurrentDirectory() => Win.FromMac(Directory.GetCurrentDirectory());
        public static void set_CurrentDirectory(string v) => Directory.SetCurrentDirectory(v);
        public static string GetFolderPath(Environment.SpecialFolder f) => GetFolderPath(f, Environment.SpecialFolderOption.None);
        public static string GetFolderPath(Environment.SpecialFolder f, Environment.SpecialFolderOption o)
        {
            string h = Environment.GetEnvironmentVariable("HOME") ?? "/", m;
            switch (f)
            {
                case Environment.SpecialFolder.ApplicationData: case Environment.SpecialFolder.LocalApplicationData: m = h + "/Library/Application Support"; break;
                case Environment.SpecialFolder.CommonApplicationData: m = "/Users/Shared"; break;
                case Environment.SpecialFolder.MyDocuments: m = h + "/Documents"; break;
                case Environment.SpecialFolder.Desktop: case Environment.SpecialFolder.DesktopDirectory: m = h + "/Desktop"; break;
                case Environment.SpecialFolder.MyMusic: m = h + "/Music"; break;
                case Environment.SpecialFolder.MyPictures: m = h + "/Pictures"; break;
                case Environment.SpecialFolder.MyVideos: m = h + "/Movies"; break;
                case Environment.SpecialFolder.UserProfile: m = h; break;
                case Environment.SpecialFolder.Fonts: m = "/Library/Fonts"; break;
                case Environment.SpecialFolder.Windows: return "C:\\Windows";
                case Environment.SpecialFolder.System: case Environment.SpecialFolder.SystemX86: return "C:\\Windows\\System32";
                case Environment.SpecialFolder.ProgramFiles: case Environment.SpecialFolder.ProgramFilesX86: return "C:\\Program Files";
                default: m = Environment.GetFolderPath(f, o); break;
            }
            if (string.IsNullOrEmpty(m)) return "";
            if (o == Environment.SpecialFolderOption.Create) Directory.CreateDirectory(m);
            return Win.FromMac(m);
        }
        public static string[] GetCommandLineArgs() { var a = Environment.GetCommandLineArgs(); if (a.Length > 0) a[0] = Win.FromMac(Path.Combine(DAISY.Compat.AssemblyCompat.Dir(), DAISY.Compat.AssemblyCompat.EntryName())); return a; }   // the exe's own folder, below C:\daisy when it sits in one
    }

    [Redirect("System.AppContext", Always = true)]
    // the folder the program's exe is in, as Assembly.Location says it: C:\daisy, or C:\daisy\<sub> for a program that
    // sits below its game's files (W64_SUB); C:\daisy\ alone made such a program look for its files one folder up
    public static class AppContextCompat { public static string get_BaseDirectory() => Win.FromMac(DAISY.Compat.AssemblyCompat.Dir()).TrimEnd('\\') + "\\"; }

    [Redirect("System.AppDomain", Always = true)]
    public static class AppDomainCompat { public static string get_BaseDirectory(AppDomain d) => AppContextCompat.get_BaseDirectory(); }
}
