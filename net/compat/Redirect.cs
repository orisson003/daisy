using System.Linq;
// netfix's contract with this assembly. A class marked [Redirect("Ns.Type")] holds replacements for members of that
// Framework type: each public static method stands for the member of the same name; for an instance member its first
// parameter is the instance. Without Always, a call is redirected only when .NET 8 lacks the member; with Always,
// every call is (a member that exists but behaves wrongly in a compiled program, such as Assembly.Location).
using System;
using System.IO;
using System.Reflection;
using System.Security.AccessControl;

namespace DAISY.Compat
{
    [AttributeUsage(AttributeTargets.Class)]
    public sealed class RedirectAttribute : Attribute
    {
        public RedirectAttribute(string type) { Type = type; }
        public string Type { get; }
        public bool Always { get; set; }
    }

    // .NET off Windows has no COM apartments: every thread reports Unknown and SetApartmentState(STA) fails. WPF
    // stops at its first window ("The calling thread must be STA") and WinForms' drag-and-drop and clipboard check the
    // same thing. Windows' answers are given instead: the main thread runs Main, which a Windows UI program marks
    // [STAThread] (WPF's generated Main always does), so it is STA; a thread the program asked to be STA or MTA is
    // what it asked for; any other thread (the thread pool's) is MTA.
    [Redirect("System.Threading.Thread", Always = true)]
    public static class ThreadCompat
    {
        static readonly System.Runtime.CompilerServices.ConditionalWeakTable<System.Threading.Thread, object> asked = new();
        const int main = 1;   // the runtime's first thread (ManagedThreadId 1) runs Main

        public static System.Threading.ApartmentState GetApartmentState(System.Threading.Thread t)
        {
            if (asked.TryGetValue(t, out var s)) return (System.Threading.ApartmentState)s;
            return t.ManagedThreadId == main ? System.Threading.ApartmentState.STA : System.Threading.ApartmentState.MTA;
        }
        public static System.Threading.ApartmentState get_ApartmentState(System.Threading.Thread t) => GetApartmentState(t);
        public static void set_ApartmentState(System.Threading.Thread t, System.Threading.ApartmentState s) => asked.AddOrUpdate(t, s);
        public static void SetApartmentState(System.Threading.Thread t, System.Threading.ApartmentState s) => asked.AddOrUpdate(t, s);
        public static bool TrySetApartmentState(System.Threading.Thread t, System.Threading.ApartmentState s) { asked.AddOrUpdate(t, s); return true; }
    }

    // A compiled program has no assembly files, so Location is "" and programs that build paths from it (their
    // settings, languages and plug-in folders) looked in the current directory. The program's IL files sit beside the
    // Mac program (convert.sh), so the answer is the file a Windows run would have given.
    [Redirect("System.Reflection.Assembly", Always = true)]
    public static class AssemblyCompat
    {
        // GetCallingAssembly() needs the caller's frame, which compiled code does not keep: .NET throws
        // PlatformNotSupported, and log4net's XmlConfigurator.Configure (Greenshot's log set-up) stopped on it. Its
        // callers pick a per-assembly repository or resource root; the program's own assembly serves.
        public static Assembly GetCallingAssembly() => Assembly.GetEntryAssembly();

        // GetType(name, throwOnError, ignoreCase: true): when the runtime's own lookup finds nothing, the assembly's
        // types are compared ignoring case, as Windows does.
        [System.Diagnostics.CodeAnalysis.RequiresUnreferencedCode("Types might be removed")]   // as .NET's own: the compiler warns at the caller
        public static Type GetType(Assembly a, string name, bool throwOnError, bool ignoreCase)
        {
            var t = a.GetType(name, false, ignoreCase);
            if (t == null && ignoreCase && name != null)
            {
                Type[] all;
                try { all = a.GetTypes(); } catch (ReflectionTypeLoadException x) { all = x.Types; }
                t = all.FirstOrDefault(x => x != null && string.Equals(x.FullName, name, StringComparison.OrdinalIgnoreCase));
            }
            return t ?? (throwOnError ? a.GetType(name, true, ignoreCase) : null);
        }

        // GetCustomAttributes(typeof(X), ..) gives an X[] on Windows and programs cast it ("as AssemblyProductAttribute[]",
        // Greenshot's IniConfig): the result is returned as an array of the asked type
        public static object[] GetCustomAttributes(Assembly a, Type t, bool inherit)
        {
            var r = a.GetCustomAttributes(t, inherit);
            if (Environment.GetEnvironmentVariable("DAISY_TRACE_EXCEPTIONS") == "1")
                Console.Error.WriteLine($"daisy: {a.GetName().Name}.GetCustomAttributes({t.Name}) -> {r.Length} as {r.GetType().Name}");
            if (r.GetType().GetElementType() == t || !typeof(Attribute).IsAssignableFrom(t)) return r;
            var typed = (object[])Array.CreateInstance(t, r.Length); Array.Copy(r, typed, r.Length); return typed;
        }

        // A compiled program loads no code from files: every assembly the program ships (its plug-ins too, which
        // daisynet roots) is already in it. LoadFrom and LoadFile answer with that assembly, named by the file's own
        // metadata (its file name when the file cannot be read), and fail as Windows does when the program has no such
        // assembly. Greenshot's PluginHelper loaded every plug-in this way and got PlatformNotSupportedException.
        public static Assembly LoadFrom(string path) => Compiled(path);
        public static Assembly LoadFile(string path) => Compiled(path);
        static Assembly Compiled(string path)
        {
            if (path == null) throw new ArgumentNullException(nameof(path));
            AssemblyName n;
            try { n = AssemblyName.GetAssemblyName(path); }
            catch (Exception) { n = new AssemblyName(Path.GetFileNameWithoutExtension(path.Replace('\\', '/'))); }
            try { return Assembly.Load(n); }
            catch (Exception e) when (e is FileNotFoundException || e is FileLoadException || e is PlatformNotSupportedException)
            { throw new FileNotFoundException($"Could not load file or assembly '{n.FullName}' (not compiled into this program).", path); }
        }

        // in the program's Windows form, C:\daisy\<name>.exe or .dll
        public static string get_Location(Assembly a)
        {
            string n = a.GetName().Name, d = Dir();
            foreach (var e in new[] { ".exe", ".dll" })
                if (File.Exists(Path.Combine(d, n + e))) return Win.FromMac(Path.Combine(d, n + e));
            return Win.FromMac(Path.Combine(d, n + (a == Assembly.GetEntryAssembly() ? ".exe" : ".dll")));
        }
        // the program's own folder: C:\daisy, or the sub-folder its exe sits in when the game keeps files above it
        internal static string Dir()
        {
            string r = Environment.GetEnvironmentVariable("W64_ROOT") ?? AppContext.BaseDirectory, s = Environment.GetEnvironmentVariable("W64_SUB");
            return string.IsNullOrEmpty(s) ? r : Path.Combine(r, s.Replace('\\', '/'));
        }
        public static string EntryName() { var a = Assembly.GetEntryAssembly(); string n = a?.GetName().Name ?? "app"; string d = Dir() ?? AppContext.BaseDirectory; return File.Exists(Path.Combine(d, n + ".exe")) ? n + ".exe" : n + ".dll"; }
        public static string get_CodeBase(Assembly a) => "file:///" + get_Location(a).Replace('\\', '/');
        public static string get_EscapedCodeBase(Assembly a) => Uri.EscapeUriString(get_CodeBase(a));
    }

    // A named mutex with Windows access rules: the rules have no meaning for a Mac user's own processes, the mutex does
    [Redirect("System.Threading.Mutex")]
    public static class MutexCompat
    {
        public static System.Threading.Mutex ctor(bool initiallyOwned, string name, out bool createdNew, MutexSecurity mutexSecurity)
            => new System.Threading.Mutex(initiallyOwned, name, out createdNew);
        public static MutexSecurity GetAccessControl(System.Threading.Mutex m) => new MutexSecurity();
        public static void SetAccessControl(System.Threading.Mutex m, MutexSecurity s) { }
    }

    // "Auto" strings are UTF-16 on Windows, where both the program and WinForms were written (TreeNode passes its text
    // to the W tree control through StringToHGlobalAuto); on a Mac target they would be UTF-8
    [Redirect("System.Runtime.InteropServices.Marshal", Always = true)]
    public static class MarshalCompat
    {
        public static IntPtr StringToHGlobalAuto(string s) => System.Runtime.InteropServices.Marshal.StringToHGlobalUni(s);
        public static IntPtr StringToCoTaskMemAuto(string s) => System.Runtime.InteropServices.Marshal.StringToCoTaskMemUni(s);
        public static string PtrToStringAuto(IntPtr p) => System.Runtime.InteropServices.Marshal.PtrToStringUni(p);
        public static string PtrToStringAuto(IntPtr p, int n) => System.Runtime.InteropServices.Marshal.PtrToStringUni(p, n);
        public static IntPtr SecureStringToGlobalAllocAuto(System.Security.SecureString s) => System.Runtime.InteropServices.Marshal.SecureStringToGlobalAllocUnicode(s);
        public static IntPtr SecureStringToCoTaskMemAuto(System.Security.SecureString s) => System.Runtime.InteropServices.Marshal.SecureStringToCoTaskMemUnicode(s);
        // Built-in COM is not in a compiled program; DAISY's wrapper (Com.cs) stands in.
        public static IntPtr GetIUnknownForObject(object o) => ComCcw.For(o);
        public static IntPtr GetComInterfaceForObject(object o, Type t)
        {
            if (o == null) return IntPtr.Zero;
            var p = ComCcw.For(o, t.GUID); if (p == IntPtr.Zero) throw new InvalidCastException();
            return p;
        }
        public static object GetObjectForIUnknown(IntPtr p) => ComRcw.Borrow(p);
        public static object GetTypedObjectForIUnknown(IntPtr p, Type t) => ComRcw.Borrow(p);
        public static object GetUniqueObjectForIUnknown(IntPtr p) => ComRcw.Borrow(p);
        public static int ReleaseComObject(object o) => ComRcw.Release(o);
        public static int FinalReleaseComObject(object o) => ComRcw.Release(o);
        public static bool IsComObject(object o) => ComRcw.IsComObject(o);
    }

    // A Windows program is told it runs on Windows, as it does here: its Windows code (user32, the registry, Windows paths
    // in its settings) is what DAISY provides. Told "Unix", KeePass looked for gsettings, libgcrypt and libargon2.so.
    [Redirect("System.Environment", Always = true)]
    public static class EnvironmentCompat
    {
        static readonly OperatingSystem s_os = new OperatingSystem(PlatformID.Win32NT, new Version(10, 0, 19045, 0));
        public static OperatingSystem get_OSVersion() => s_os;
        // the names DAISY's Windows layer gives (GetUserName, GetComputerName, the identity in gap2.c): one account,
        // MAC\Player, never the Mac's own user or host name (programs log them and send them to servers)
        public static string get_UserName() => "Player";
        public static string get_UserDomainName() => "MAC";
        public static string get_MachineName() => "MAC";
        public static string get_NewLine() => "\r\n";
    }

    [Redirect("System.Runtime.InteropServices.RuntimeInformation", Always = true)]
    public static class RuntimeInformationCompat
    {
        public static bool IsOSPlatform(System.Runtime.InteropServices.OSPlatform p) => p == System.Runtime.InteropServices.OSPlatform.Windows;
        public static string get_OSDescription() => "Microsoft Windows 10.0.19045";
    }

    [Redirect("System.OperatingSystem", Always = true)]
    public static class OperatingSystemCompat
    {
        public static bool IsWindows() => true;
        public static bool IsWindowsVersionAtLeast(int major, int minor, int build, int revision) => new Version(10, 0, 19045, 0) >= new Version(major, minor, build, revision);
        public static bool IsMacOS() => false; public static bool IsOSX() => false; public static bool IsLinux() => false; public static bool IsFreeBSD() => false;
        public static bool IsMacOSVersionAtLeast(int major, int minor, int build) => false;
        public static bool IsOSPlatform(string p) => string.Equals(p, "windows", StringComparison.OrdinalIgnoreCase);
        public static bool IsOSPlatformVersionAtLeast(string p, int major, int minor, int build, int revision) => IsOSPlatform(p) && IsWindowsVersionAtLeast(major, minor, build, revision);
    }

    // File/Directory access-control statics became extension methods on FileInfo/DirectoryInfo in .NET Core
    [Redirect("System.IO.File")]
    public static class FileCompat
    {
        public static FileSecurity GetAccessControl(string path) => new FileInfo(path).GetAccessControl();
        public static FileSecurity GetAccessControl(string path, AccessControlSections s) => new FileInfo(path).GetAccessControl(s);
        public static void SetAccessControl(string path, FileSecurity fs) => new FileInfo(path).SetAccessControl(fs);
    }

    [Redirect("System.IO.Directory")]
    public static class DirectoryCompat
    {
        public static DirectorySecurity GetAccessControl(string path) => new DirectoryInfo(path).GetAccessControl();
        public static DirectorySecurity GetAccessControl(string path, AccessControlSections s) => new DirectoryInfo(path).GetAccessControl(s);
        public static void SetAccessControl(string path, DirectorySecurity ds) => new DirectoryInfo(path).SetAccessControl(ds);
    }
}

namespace System.Security.Cryptography
{
    public enum MemoryProtectionScope { SameProcess = 0, CrossProcess = 1, SameLogon = 2 }

    // DPAPI's in-memory protection (CryptProtectMemory): the data is encrypted in place with a key that lives only in
    // this process, block size 16 as on Windows. SameProcess is all a key that dies with the process can give; the
    // wider scopes are accepted and given the same protection.
    public static class ProtectedMemory
    {
        static readonly byte[] s_key = RandomNumberGenerator.GetBytes(32);
        static void Run(byte[] d, bool enc)
        {
            if (d == null) throw new ArgumentNullException("userData");
            if (d.Length % 16 != 0) throw new CryptographicException("The length of the data should be a multiple of 16 bytes.");
            using var a = Aes.Create(); a.Key = s_key;
            byte[] r = enc ? a.EncryptEcb(d, PaddingMode.None) : a.DecryptEcb(d, PaddingMode.None);
            Buffer.BlockCopy(r, 0, d, 0, d.Length);
        }
        public static void Protect(byte[] userData, MemoryProtectionScope scope) => Run(userData, true);
        public static void Unprotect(byte[] encryptedData, MemoryProtectionScope scope) => Run(encryptedData, false);
    }
}

namespace DAISY.Compat
{
    // The variables every Windows process starts with. WPF's font cache builds its Fonts location from %windir%
    // ("\Fonts\" without it, an invalid URI that stopped Greenshot's first window); programs read the others the same
    // way. Set only when absent; the values match DAISY's Windows identity (MAC\Player, C:\Windows).
    public static class WindowsEnvironment
    {
        [System.Runtime.CompilerServices.ModuleInitializer]
        public static void Init()
        {
            foreach (var (k, v) in new[] { ("windir", @"C:\Windows"), ("SystemRoot", @"C:\Windows"), ("SystemDrive", "C:"),
                                           ("OS", "Windows_NT"), ("COMPUTERNAME", "MAC"), ("USERNAME", "Player"), ("USERDOMAIN", "MAC") })
                if (string.IsNullOrEmpty(Environment.GetEnvironmentVariable(k))) Environment.SetEnvironmentVariable(k, v);
        }
    }

    // A name no compiled assembly has: the one whose name has the same words in any order. A plug-in renamed after its
    // XAML was written still names its old self there (Greenshot's Confluence plug-in, Greenshot.Plugin.Confluence, is
    // "GreenshotConfluencePlugin" in its BAML), and its settings window would not open.
    public static class AssemblyNames
    {
        [System.Runtime.CompilerServices.ModuleInitializer]
        public static void Init() => AppDomain.CurrentDomain.AssemblyResolve += (s, e) => Find(new AssemblyName(e.Name).Name);

        static string Words(string n) => n == null ? "" : string.Join("|", System.Text.RegularExpressions.Regex
            .Matches(n, "[A-Z]?[a-z0-9]+|[A-Z]+(?![a-z])").Select(m => m.Value.ToLowerInvariant()).OrderBy(w => w, StringComparer.Ordinal));

        static Assembly Find(string name)
        {
            var want = Words(name); if (want.Length == 0) return null;
            foreach (var a in AppDomain.CurrentDomain.GetAssemblies())
            {
                var n = a.GetName().Name;
                if (!string.Equals(n, name, StringComparison.OrdinalIgnoreCase) && Words(n) == want) return a;
            }
            return null;
        }
    }

    // DAISY_TRACE_EXCEPTIONS=1: every exception the program throws, where it is thrown, even one the program catches and
    // hides (a Windows program's catch-all often turns a missing piece of Windows into a blank panel). Off unless set.
    public static class Trace
    {
        [System.Runtime.CompilerServices.ModuleInitializer]
        public static void Init()
        {
            if (Environment.GetEnvironmentVariable("DAISY_TRACE_EXCEPTIONS") != "1") return;
            AppDomain.CurrentDomain.FirstChanceException += (s, e) =>
            {
                var x = e.Exception; var st = Environment.StackTrace.Split('\n');   // the stack at the throw: this handler is called there
                var m = x.Message.Replace("\r", "").Replace('\n', ' ');   // the whole message: a CultureNotFoundException names the culture on its second line for (var i = x.InnerException; i != null; i = i.InnerException) m += " <- " + i.GetType().Name + ": " + i.Message.Split('\n')[0];
                Console.Error.WriteLine($"daisy: exception {x.GetType().FullName}: {m}\n   " + string.Join("\n   ", st.Skip(4).Take(8)).Trim());
            };
        }
    }

    // Activator.CreateInstance(typeof(SomeComClass)): the COM object, made through CoCreateInstance (Com.cs)
    [Redirect("System.Activator", Always = true)]
    public static class ActivatorCompat
    {
        // annotated as .NET's own is: without it the compiler saw typeof(X) flow into an unannotated parameter and kept
        // no constructor for X, so CreateInstance failed at run time for a type made nowhere else
        public static object CreateInstance([System.Diagnostics.CodeAnalysis.DynamicallyAccessedMembers(System.Diagnostics.CodeAnalysis.DynamicallyAccessedMemberTypes.PublicParameterlessConstructor)] Type t)
        {
            if (t != null && t.IsImport && t.IsClass && t.GUID != Guid.Empty) return ComRcw.CreateClsid(t.GUID);
            return Activator.CreateInstance(t);
        }
    }
}
