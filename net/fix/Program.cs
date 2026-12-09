// netfix <refs.txt> <out dir> <assembly>...
// A .NET Framework program compiled against .NET 8: what moved is pointed at where it lives now, before ilc reads it.
//  1. A type reference .NET 8 cannot resolve where the program says (mscorlib's MutexSecurity, FileIOPermission;
//     WinForms' MenuItem) is pointed at the framework assembly that defines it now, DAISY.Compat included.
//  2. A call to a member .NET 8 lacks (Control.get_ContextMenu, File.GetAccessControl) becomes a call to DAISY.Compat's
//     replacement: a class marked [Redirect("Ns.Type")], a static method of the same name, the instance first.
//     [Redirect(..., Always = true)] replaces calls to members that exist but are wrong in a compiled program.
// Each rewritten assembly goes to <out dir> under its own file name; a line per rule says how many references moved.
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;
using Mono.Cecil.Rocks;

sealed class Resolver : IAssemblyResolver
{
    readonly Dictionary<string, string> _paths;
    readonly Dictionary<string, AssemblyDefinition> _loaded = new(StringComparer.OrdinalIgnoreCase);
    // a reference names an assembly, and a file can be named otherwise (Foo.Core.dll holding assembly "Foo"): keyed by
    // file name alone, such a reference found nothing and the program's own types were moved to DAISY.Missing
    readonly Dictionary<string, string> _byAsm = new(StringComparer.OrdinalIgnoreCase);
    public Resolver(Dictionary<string, string> paths) { _paths = paths; foreach (var (k, p) in paths) Index(k, p); }
    void Index(string key, string path)
    {
        string an = null;
        try { an = System.Reflection.AssemblyName.GetAssemblyName(path).Name; } catch (Exception) { }   // not .NET metadata: Load says so
        if (an != null && !string.Equals(an, key, StringComparison.OrdinalIgnoreCase) && !_paths.ContainsKey(an)) _byAsm[an] = key;
    }
    string Key(string asm) => _byAsm.TryGetValue(asm, out var k) ? k : asm;
    public AssemblyDefinition Load(string name)
    {
        if (_loaded.TryGetValue(name, out var a)) return a;
        a = null;
        if (_paths.TryGetValue(name, out var p))
            // read from memory: a program with many assemblies (Greenshot's plug-ins) ran out of open files
            try { a = AssemblyDefinition.ReadAssembly(new MemoryStream(File.ReadAllBytes(p)), new ReaderParameters { AssemblyResolver = this, ReadingMode = ReadingMode.Deferred }); }
            catch (BadImageFormatException e) { Console.WriteLine($"netfix: {name}: not readable as .NET metadata, the original is built as it is ({e.Message})"); }
        return _loaded[name] = a;
    }
    public void Add(string name, string path) { _paths[name] = path; _loaded.Remove(name); Index(name, path); }
    public AssemblyDefinition Resolve(AssemblyNameReference n) => Load(Key(n.Name));
    public AssemblyDefinition Resolve(AssemblyNameReference n, ReaderParameters p) => Load(Key(n.Name));
    public void Dispose() { foreach (var a in _loaded.Values) a?.Dispose(); }
}

static class Program
{
    static readonly List<string> attrDropped = new();
    static readonly List<string> attrKept = new();
    static readonly List<string> attrQualified = new();
    static bool HasAssembly(string tn)
    {
        int depth = 0;
        foreach (var ch in tn) { if (ch == '[') depth++; else if (ch == ']') depth--; else if (ch == ',' && depth == 0) return true; }
        return false;
    }
    // whether an assembly-qualified type name points into an assembly the build has (no assembly = this one or the core)
    static bool TypeNameBuilds(string tn, Resolver res)
    {
        int depth = 0, cut = -1;
        for (int i = 0; i < tn.Length && cut < 0; i++)
        {
            if (tn[i] == '[') depth++; else if (tn[i] == ']') depth--;
            else if (tn[i] == ',' && depth == 0) cut = i;
        }
        if (cut < 0) return true;
        var an = tn.Substring(cut + 1).Split(',')[0].Trim();
        return an.Length == 0 || res.Load(an) != null;
    }
    static readonly Dictionary<string, TypeDefinition> attrCache = new();
    static TypeDefinition AttrRes(TypeReference t)
    {
        if (t == null) return null;
        var key = t.FullName + "|" + t.Scope?.Name;
        if (!attrCache.TryGetValue(key, out var d)) attrCache[key] = d = Safe(() => t.Resolve());
        return d;
    }
    // any DynamicallyAccessedMembers annotation on the attribute's members: what makes the compiler run its dataflow
    static bool Annotated(TypeDefinition t)
    {
        static bool Dam(ICustomAttributeProvider p) => p.HasCustomAttributes && p.CustomAttributes.Any(c => c.AttributeType.Name == "DynamicallyAccessedMembersAttribute");
        for (var x = t; x != null; x = AttrRes(x.BaseType))
            if (x.Properties.Any(Dam) || x.Fields.Any(Dam) || x.Methods.Any(m => m.Parameters.Any(Dam))) return true;
        return false;
    }
    static readonly Dictionary<string, TypeDefinition> dumpCache = new();
    static TypeDefinition DumpRes(TypeReference t)
    {
        var key = t.FullName + "|" + t.Scope?.Name;
        if (!dumpCache.TryGetValue(key, out var d)) dumpCache[key] = d = Safe(() => t.Resolve());
        return d;
    }
    static int Main(string[] a)
    {
        if (a.Length < 3) { Console.Error.WriteLine("usage: netfix <refs.txt> <out dir> <assembly>..."); return 2; }
        var refs = File.ReadAllLines(a[0]).Where(l => l.Length > 0).ToList();
        string outd = a[1]; var mine = a.Skip(2).ToList();
        var paths = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (var r in refs.Concat(mine)) paths[Path.GetFileNameWithoutExtension(r)] = r;
        using var res = new Resolver(paths);

        // where each public type is defined in the framework set (definitions, not forwarders); compat last
        var where = new Dictionary<string, AssemblyDefinition>();
        foreach (var r in refs.OrderBy(r => Path.GetFileNameWithoutExtension(r) == "DAISY.Compat" ? 1 : 0))
        {
            var ad = res.Load(Path.GetFileNameWithoutExtension(r));
            if (ad == null) continue;
            foreach (var t in ad.MainModule.Types) if (t.IsPublic && !where.ContainsKey(t.FullName)) where[t.FullName] = ad;
        }
        // DAISY.Compat's redirects: (type, member, parameters counting the instance) -> replacement
        // several per key: overloads with as many parameters (Path.GetFileName(string) and (ReadOnlySpan<char>)) are told
        // apart by their parameter types, so a span overload is never rewritten into a call to the string one (invalid IL)
        var redir = new Dictionary<(string, string, int), List<(MethodDefinition m, bool always)>>();
        var compat = res.Load("DAISY.Compat");
        if (compat != null)
            foreach (var t in compat.MainModule.Types)
            {
                var ca = t.CustomAttributes.FirstOrDefault(c => c.AttributeType.Name == "RedirectAttribute");
                if (ca == null) continue;
                string target = (string)ca.ConstructorArguments[0].Value;
                bool always = ca.Properties.Any(p => p.Name == "Always" && (bool)p.Argument.Value);
                foreach (var m in t.Methods.Where(m => m.IsPublic && m.IsStatic)) { var k = (target, m.Name == "ctor" ? ".ctor" : m.Name, m.Parameters.Count); if (!redir.TryGetValue(k, out var l)) redir[k] = l = new(); l.Add((m, always)); }   // "ctor" stands for a constructor: newobj becomes a call that returns the object
            }

        bool broken = false; int types = 0, calls = 0, auto = 0; var left = new SortedSet<string>(); var comWhy = new SortedSet<string>();
        Directory.CreateDirectory(outd);
        // a Framework type with no home in .NET 8 (System.Web.HttpContext, which log4net's ASP.NET parts derive from) or
        // in an assembly the program does not ship (Office's, for a plug-in): an empty placeholder in DAISY.Missing, so the
        // program compiles; its members are missing, and a use of them fails by name at run time
        var missing = new SortedDictionary<string, bool>();   // full name -> value type (an enum)
        var later = new List<(AssemblyDefinition ad, string path, bool init, string why)>();
        var missIface = new HashSet<string>(); var missMembers = new List<MethodReference>();
        var missFields = new Dictionary<string, (FieldReference f, bool stat)>();   // fields of placeholders, static by the opcode that reads them
        foreach (var path in mine)
        {
            var ad = res.Load(Path.GetFileNameWithoutExtension(path));
            if (ad == null) continue;
            var mod = ad.MainModule; bool changed = false;
            // A C++/CLI assembly's module initializer starts the Windows C runtime (LanguageSupport.Initialize loads
            // api-ms-win-crt-*). NativeAOT runs every module initializer at start, so WPF's DirectWriteForwarder
            // aborted Greenshot before its first window. The native half it would start is not in the program: the
            // initializer keeps only what DAISY added to it (COM wrapper registration).
            var crt = mod.Types.FirstOrDefault(t => t.FullName == "<CrtImplementationDetails>.LanguageSupport") ?? mod.GetType("<CrtImplementationDetails>.LanguageSupport");
            var modcc = mod.GetType("<Module>")?.Methods.FirstOrDefault(x => x.IsConstructor && x.IsStatic && x.HasBody);
            if (crt != null && modcc != null)
            {
                modcc.Body.Instructions.Clear(); modcc.Body.ExceptionHandlers.Clear(); modcc.Body.Variables.Clear();
                modcc.Body.GetILProcessor().Emit(OpCodes.Ret); changed = true;
                Console.WriteLine($"netfix: {ad.Name.Name}: C++/CLI runtime start-up removed");
            }
            // Newtonsoft.Json's .NET Framework builds decide they may generate code by demanding code-access permissions,
            // which .NET 8 grants without a check; a compiled program cannot generate code, so every contract it made
            // threw PlatformNotSupportedException (Greenshot's update check). Its own fallback, late-bound reflection,
            // is taken when the answer is no.
            var jtr = mod.GetType("Newtonsoft.Json.Serialization.JsonTypeReflector");
            var dcg = jtr?.Methods.FirstOrDefault(x => x.Name == "get_DynamicCodeGeneration" && x.IsStatic && x.HasBody && x.ReturnType.FullName == "System.Boolean");
            if (dcg != null)
            {
                dcg.Body.Instructions.Clear(); dcg.Body.ExceptionHandlers.Clear(); dcg.Body.Variables.Clear();
                var il = dcg.Body.GetILProcessor(); il.Emit(OpCodes.Ldc_I4_0); il.Emit(OpCodes.Ret); changed = true;
                Console.WriteLine($"netfix: {ad.Name.Name}: dynamic code generation answered no (late-bound reflection instead)");
            }
            // A C++/CLI method whose body is machine code (code type Native, or Unmanaged; not a P/Invoke) cannot be compiled
            // by NativeAOT, and its RVA points at Windows x86-64 code. DirectWriteForwarder's are its TrueType subsetter
            // (font embedding for XPS printing) and CRT helpers; its calls into DirectWrite are IL (calli) and stay as they
            // are. Each gets an IL body that throws PlatformNotSupportedException naming the method, so a program that
            // reaches one fails by name instead of the build failing. tools/wpf_census.py lists them from the kit.
            if (crt != null)
            {
                var pnse = new TypeReference("System", "PlatformNotSupportedException", mod, mod.TypeSystem.CoreLibrary);
                var pnseCtor = new MethodReference(".ctor", mod.TypeSystem.Void, pnse) { HasThis = true };
                pnseCtor.Parameters.Add(new ParameterDefinition(mod.TypeSystem.String));
                int nb = 0;
                foreach (var t in AllTypes(mod.Types))
                    foreach (var md in t.Methods.Where(x => !x.IsPInvokeImpl && !x.IsAbstract
                        && ((x.ImplAttributes & MethodImplAttributes.CodeTypeMask) == MethodImplAttributes.Native
                            || (x.ImplAttributes & MethodImplAttributes.ManagedMask) == MethodImplAttributes.Unmanaged)))
                    {
                        md.ImplAttributes = (md.ImplAttributes & ~(MethodImplAttributes.CodeTypeMask | MethodImplAttributes.ManagedMask))
                                            | MethodImplAttributes.IL | MethodImplAttributes.Managed;
                        md.Body = new MethodBody(md);
                        var il = md.Body.GetILProcessor();
                        il.Emit(OpCodes.Ldstr, $"{t.FullName}::{md.Name} is native C++/CLI code with no Mac build");
                        il.Emit(OpCodes.Newobj, pnseCtor);
                        il.Emit(OpCodes.Throw);
                        nb++; changed = true;
                    }
                if (nb > 0) Console.WriteLine($"netfix: {ad.Name.Name}: {nb} native C++/CLI method bodies replaced by a throw naming them");
            }
            // MonoGame's DesktopGL build finds SDL2 and OpenAL with FuncLoader.LoadLibraryExt, which builds paths from
            // Assembly.Location and AppDomain.BaseDirectory. In a DAISY program both answer the program's Windows folder
            // (C:\daisy), which dlopen cannot read, and its last try (a bare name) depends on the working folder. The
            // libraries sit beside the Mac program (daisynet), so the method becomes one call to DAISY.Compat's loader.
            // A call inside the same assembly is not reached by redirects, hence a body of its own.
            if (ad.Name.Name == "MonoGame.Framework" && compat != null)
            {
                var loader = compat.MainModule.GetType("DAISY.Compat.NativeLibs")?.Methods.FirstOrDefault(x => x.Name == "Load" && x.IsStatic && x.Parameters.Count == 1);
                int nl = 0;
                if (loader != null)
                    foreach (var t in AllTypes(mod.Types).Where(y => y.Name == "FuncLoader"))
                        foreach (var md in t.Methods.Where(x => x.Name == "LoadLibraryExt" && x.IsStatic && x.HasBody && x.Parameters.Count == 1
                                                             && x.Parameters[0].ParameterType.FullName == "System.String" && x.ReturnType.FullName == "System.IntPtr"))
                        {
                            md.Body.Instructions.Clear(); md.Body.ExceptionHandlers.Clear(); md.Body.Variables.Clear();
                            var lp = md.Body.GetILProcessor();
                            lp.Emit(OpCodes.Ldarg_0); lp.Emit(OpCodes.Call, mod.ImportReference(loader)); lp.Emit(OpCodes.Ret);
                            nl++; changed = true;
                        }
                Console.WriteLine(nl > 0 ? $"netfix: {ad.Name.Name}: {nl} native library loader(s) look beside the Mac program"
                                         : $"netfix: {ad.Name.Name}: no FuncLoader.LoadLibraryExt(string) found; SDL2 and OpenAL load as MonoGame wrote it");
            }
            foreach (var tr in mod.GetTypeReferences().ToList())
            {
                if (tr.DeclaringType != null || Safe(() => tr.Resolve()) != null) continue;
                if (!where.TryGetValue(tr.FullName, out var home))
                {
                    left.Add($"{tr.Scope.Name}: {tr.FullName}");
                    if (tr.Scope is AssemblyNameReference && !string.IsNullOrEmpty(tr.Name))
                    {
                        var ph = mod.AssemblyReferences.FirstOrDefault(x => x.Name == "DAISY.Missing");
                        if (ph == null) { ph = new AssemblyNameReference("DAISY.Missing", new Version(1, 0, 0, 0)); mod.AssemblyReferences.Add(ph); }
                        missing[tr.FullName] = (missing.TryGetValue(tr.FullName, out var v) && v) || tr.IsValueType; tr.Scope = ph; changed = true;
                    }
                    continue;
                }
                var an = mod.AssemblyReferences.FirstOrDefault(x => x.Name == home.Name.Name);
                if (an == null) { an = new AssemblyNameReference(home.Name.Name, home.Name.Version) { PublicKeyToken = home.Name.PublicKeyToken }; mod.AssemblyReferences.Add(an); }
                tr.Scope = an; types++; changed = true;
            }
            // typeof(...) inside attributes ([Editor(typeof(...))], [TypeConverter(typeof(...))]) is a type name of its own:
            // moved or given a placeholder the same way (ilc's attribute dataflow stopped on one it could not load)
            TypeReference FixTypeArg(TypeReference t)
            {
                if (t == null || t is TypeSpecification || t.DeclaringType != null || Safe(() => t.Resolve()) != null) return t;
                if (where.TryGetValue(t.FullName, out var h))
                {
                    var an = mod.AssemblyReferences.FirstOrDefault(x => x.Name == h.Name.Name);
                    if (an == null) { an = new AssemblyNameReference(h.Name.Name, h.Name.Version) { PublicKeyToken = h.Name.PublicKeyToken }; mod.AssemblyReferences.Add(an); }
                    return new TypeReference(t.Namespace, t.Name, mod, an, t.IsValueType);
                }
                var ph = mod.AssemblyReferences.FirstOrDefault(x => x.Name == "DAISY.Missing");
                if (ph == null) { ph = new AssemblyNameReference("DAISY.Missing", new Version(1, 0, 0, 0)); mod.AssemblyReferences.Add(ph); }
                if (!missing.ContainsKey(t.FullName)) missing[t.FullName] = false;
                return new TypeReference(t.Namespace, t.Name, mod, ph, false);
            }
            CustomAttributeArgument FixArg(CustomAttributeArgument x)
            {
                if (x.Value is TypeReference tv) { var n = FixTypeArg(tv); if (n != tv) { changed = true; return new CustomAttributeArgument(x.Type, n); } }
                if (x.Value is CustomAttributeArgument[] arr) { var na = arr.Select(FixArg).ToArray(); return new CustomAttributeArgument(x.Type, na); }
                if (x.Value is CustomAttributeArgument inner) return new CustomAttributeArgument(x.Type, FixArg(inner));
                return x;
            }
            IEnumerable<ICustomAttributeProvider> Providers()
            {
                yield return ad; yield return mod;
                foreach (var t in AllTypes(mod.Types))
                {
                    yield return t;
                    foreach (var m in t.Methods) { yield return m; foreach (var pr in m.Parameters) yield return pr; yield return m.MethodReturnType; }
                    foreach (var f in t.Fields) yield return f; foreach (var pp in t.Properties) yield return pp; foreach (var e in t.Events) yield return e;
                }
            }
            bool dump = Environment.GetEnvironmentVariable("NETFIX_ATTRDUMP") != null;   // a test run: attributes this cannot resolve
            foreach (var pv in Providers())
                if (pv.HasCustomAttributes)
                    foreach (var ca in pv.CustomAttributes)
                    {
                        try
                        {
                            if (dump)
                            {
                                // the compiler's attribute dataflow looks a named property up on the attribute type itself
                                var at = DumpRes(ca.AttributeType);
                                if (at == null) Console.WriteLine($"netfix: attr type unresolved {ca.AttributeType.FullName}");
                                else foreach (var np in ca.Properties)
                                    if (!at.Properties.Any(q => q.Name == np.Name)) Console.WriteLine($"netfix: attr prop on base {ca.AttributeType.FullName}.{np.Name}");
                                foreach (var x in ca.ConstructorArguments.Concat(ca.Properties.Select(q => q.Argument)).Concat(ca.Fields.Select(q => q.Argument)))
                                    if (x.Value is TypeReference tv && DumpRes(tv) == null) Console.WriteLine($"netfix: attr typeof unresolved {tv.FullName} in {ca.AttributeType.Name}");
                            }
                            // The compiler's attribute dataflow looks a named property up on the attribute type itself and
                            // dereferences it, so a property the type does not declare (one .NET 8 dropped, or one declared
                            // on a base class) stops the whole build with a null reference. A property missing from the
                            // whole hierarchy would fail at run time anyway; one on a base is kept unless the attribute
                            // carries dataflow annotations, the only case the compiler walks.
                            // A type named by string ("Type, Assembly") in a parameter the compiler's dataflow follows
                            // (Editor, Designer, TypeConverter, ...) is looked up at compile time; one in an assembly that is
                            // not in the build (System.Design, the WinForms designers) stopped the build with a null
                            // reference. Those name design-time types a running program never loads: the name goes.
                            var cdef = Safe(() => ca.Constructor.Resolve());
                            if (cdef != null)
                                for (int i = 0; i < ca.ConstructorArguments.Count && i < cdef.Parameters.Count; i++)
                                    if (ca.ConstructorArguments[i].Value is string tn && cdef.Parameters[i].HasCustomAttributes
                                        && cdef.Parameters[i].CustomAttributes.Any(c => c.AttributeType.Name == "DynamicallyAccessedMembersAttribute"))
                                    {
                                        // A name with no assembly is looked up from the calling module, and on a type's
                                        // attribute there is none: the compiler dereferences null. The name gets the
                                        // assembly that defines it (this one, as the runtime would look first), or goes.
                                        string nn = tn;
                                        if (!TypeNameBuilds(tn, res)) nn = null;
                                        else if (!HasAssembly(tn)) nn = mod.GetType(tn.Replace('+', '/')) != null ? $"{tn}, {ad.Name.Name}" : null;
                                        if (nn == tn) continue;
                                        if (nn == null) attrDropped.Add($"{ca.AttributeType.Name}(\"{tn.Split(',')[0]}\")"); else attrQualified.Add(tn);
                                        ca.ConstructorArguments[i] = new CustomAttributeArgument(ca.ConstructorArguments[i].Type, nn); changed = true;
                                    }
                            var atd = AttrRes(ca.AttributeType);
                            // an attribute from an assembly that is gone becomes a DAISY.Missing placeholder, which has no
                            // properties: a named property on it is the same missing-property failure
                            if (atd == null && ca.HasProperties)
                            {
                                foreach (var np in ca.Properties) attrDropped.Add($"{ca.AttributeType.Name}.{np.Name}");
                                ca.Properties.Clear(); changed = true;
                            }
                            if (atd != null && ca.HasProperties)
                                for (int i = ca.Properties.Count - 1; i >= 0; i--)
                                {
                                    var pn = ca.Properties[i].Name;
                                    // a getter-only property here (one re-declared over a base setter) is the same failure: no setter to follow
                                    if (atd.Properties.Any(q => q.Name == pn && q.SetMethod != null)) continue;
                                    bool onBase = false;
                                    for (var bt = AttrRes(atd.BaseType); bt != null && !onBase; bt = AttrRes(bt.BaseType)) onBase = bt.Properties.Any(q => q.Name == pn);
                                    if (onBase && !Annotated(atd)) { attrKept.Add($"{ca.AttributeType.Name}.{pn}"); continue; }
                                    attrDropped.Add($"{ca.AttributeType.Name}.{pn}"); ca.Properties.RemoveAt(i); changed = true;
                                }
                            // a placeholder an attribute's constructor takes is an enum (the only other kind a blob can
                            // hold): the compiler reads its value by the enum's underlying type, and a class there is
                            // an invalid image
                            foreach (var cp in ca.Constructor.Parameters)
                            {
                                var pt = cp.ParameterType is ArrayType arr ? arr.ElementType : cp.ParameterType;
                                if (pt.Scope is AssemblyNameReference ps && ps.Name == "DAISY.Missing") missing[pt.FullName] = true;
                            }
                            for (int i = 0; i < ca.ConstructorArguments.Count; i++) ca.ConstructorArguments[i] = FixArg(ca.ConstructorArguments[i]);
                            for (int i = 0; i < ca.Properties.Count; i++) ca.Properties[i] = new CustomAttributeNamedArgument(ca.Properties[i].Name, FixArg(ca.Properties[i].Argument));
                            for (int i = 0; i < ca.Fields.Count; i++) ca.Fields[i] = new CustomAttributeNamedArgument(ca.Fields[i].Name, FixArg(ca.Fields[i].Argument));
                        }
                        catch (Exception e) when (e is ResolutionException || e is AssemblyResolutionException) { }   // a blob Cecil cannot read stays as it is
                    }
            foreach (var t in AllTypes(mod.Types))
                foreach (var ii in t.Interfaces) if (ii.InterfaceType.Scope is AssemblyNameReference sn && sn.Name == "DAISY.Missing") missIface.Add(ii.InterfaceType.FullName);
            foreach (var mr in mod.GetMemberReferences().OfType<MethodReference>())
                if (mr.DeclaringType is TypeReference dt0 && (dt0 is GenericInstanceType gi ? gi.ElementType : dt0) is TypeReference dt && !(dt is TypeSpecification) && dt.Scope is AssemblyNameReference sn2 && sn2.Name == "DAISY.Missing") missMembers.Add(mr);   // a member of Foo`1<T> is declared on Foo`1
            foreach (var t in AllTypes(mod.Types))
                foreach (var m in t.Methods.Where(m => m.HasBody))
                    foreach (var ins in m.Body.Instructions)
                        if (ins.Operand is FieldReference fr && !(fr.DeclaringType is TypeSpecification) && fr.DeclaringType.Scope is AssemblyNameReference fs && fs.Name == "DAISY.Missing")
                        {
                            bool st = ins.OpCode.Code is Code.Ldsfld or Code.Stsfld or Code.Ldsflda;
                            missFields[fr.DeclaringType.FullName + "::" + fr.Name] = (fr, st);
                        }
            // CharSet.Auto means Unicode on Windows, where the program was written: its P/Invokes send W messages and
            // W structures. On a Mac target the compiler would marshal Auto strings as UTF-8, so a TVITEM's text
            // reached the W tree control as UTF-8 bytes read as UTF-16. Auto becomes Unicode, and LPTStr LPWStr.
            foreach (var t in AllTypes(mod.Types))
            {
                if ((t.Attributes & TypeAttributes.StringFormatMask) == TypeAttributes.AutoClass) { t.Attributes = (t.Attributes & ~TypeAttributes.StringFormatMask) | TypeAttributes.UnicodeClass; auto++; changed = true; }
                foreach (var f in t.Fields)
                    if (f.MarshalInfo?.NativeType == NativeType.LPTStr) { f.MarshalInfo = new MarshalInfo(NativeType.LPWStr); auto++; changed = true; }
                    else if (f.MarshalInfo is FixedSysStringMarshalInfo) { }   // ByValTStr follows the type's CharSet, now Unicode
                foreach (var m in t.Methods)
                {
                    if (m.HasPInvokeInfo && (m.PInvokeInfo.Attributes & PInvokeAttributes.CharSetMask) == PInvokeAttributes.CharSetAuto)
                    { m.PInvokeInfo.Attributes = (m.PInvokeInfo.Attributes & ~PInvokeAttributes.CharSetMask) | PInvokeAttributes.CharSetUnicode; auto++; changed = true; }
                    foreach (var pr in m.Parameters.Where(pr => pr.MarshalInfo?.NativeType == NativeType.LPTStr)) { pr.MarshalInfo = new MarshalInfo(NativeType.LPWStr); auto++; changed = true; }
                    if (m.MethodReturnType.MarshalInfo?.NativeType == NativeType.LPTStr) { m.MethodReturnType.MarshalInfo = new MarshalInfo(NativeType.LPWStr); auto++; changed = true; }
                }
            }
            var rhere = new SortedDictionary<string, int>();
            foreach (var t in AllTypes(mod.Types))
                foreach (var m in t.Methods.Where(m => m.HasBody))
                    foreach (var ins in m.Body.Instructions)
                    {
                        if (ins.OpCode == OpCodes.Ldsfld && ins.Operand is FieldReference fr && fr.Name == "SystemDefaultCharSize" && fr.DeclaringType.FullName == "System.Runtime.InteropServices.Marshal")
                        { ins.OpCode = OpCodes.Ldc_I4_2; ins.Operand = null; calls++; changed = true; continue; }   // 2, as on Windows
                        // the path characters, as on Windows: the program builds Windows paths (net/compat/WinPath.cs)
                        if (ins.OpCode == OpCodes.Ldsfld && ins.Operand is FieldReference pf && pf.DeclaringType.FullName == "System.IO.Path" && WinChar.TryGetValue(pf.Name, out int ch))
                        { ins.OpCode = OpCodes.Ldc_I4; ins.Operand = ch; calls++; changed = true; continue; }
                        if (ins.Operand is not MethodReference mr || mr is MethodDefinition || mr.DeclaringType.IsGenericInstance) continue;
                        if (mr.DeclaringType.Scope == mod) continue;
                        var key = (mr.DeclaringType.FullName, mr.Name, mr.Parameters.Count + (mr.HasThis ? 1 : 0));
                        if (mr.Name == ".ctor") key.Item3 = mr.Parameters.Count;
                        var to = redir.TryGetValue(key, out var cands) ? Match(cands, mr) : default;
                        if (to.m == null)
                        {
                            if (!mr.DeclaringType.IsArray && Safe(() => mr.Resolve()) == null && mr.DeclaringType.Scope != null) left.Add($"{mr.DeclaringType.Scope.Name}: {mr.FullName}");
                            continue;
                        }
                        if (!to.always && Safe(() => mr.Resolve()) != null) continue;
                        if (ins.OpCode != OpCodes.Call && ins.OpCode != OpCodes.Callvirt && ins.OpCode != OpCodes.Newobj) continue;
                        ins.OpCode = OpCodes.Call; ins.Operand = mod.ImportReference(to.m); calls++; changed = true;
                        rhere[key.Item1.Substring(key.Item1.LastIndexOf('.') + 1) + "." + key.Item2] = rhere.GetValueOrDefault(key.Item1.Substring(key.Item1.LastIndexOf('.') + 1) + "." + key.Item2) + 1;
                    }
            // each assembly's redirected calls by member: a run's log then shows a redirect reached the assembly that
            // makes the call (a library of the program's, not only its exe)
            if (rhere.Count > 0) Console.WriteLine($"netfix: {ad.Name.Name}: redirected " + string.Join(", ", rhere.OrderBy(kv => kv.Key).Select(kv => $"{kv.Key} x{kv.Value}")));
            // COM: the wrappers .NET's runtime would make while running, written as IL (Com.cs)
            bool hasInit = false;
            var comOnly = Environment.GetEnvironmentVariable("NETFIX_COM_ONLY");   // a test run: the COM pass on these assemblies only
            if (compat != null && (comOnly == null || comOnly.Split(',').Contains(ad.Name.Name)))
            {
                var cp = new ComPass(mod, n => where.TryGetValue(n, out var h) ? mod.ImportReference(h.MainModule.GetType(n)) : throw new InvalidOperationException("netfix: no " + n), compat);
                if (cp.Run())
                {
                    changed = true; comWhy.UnionWith(cp.Why);
                    Console.WriteLine($"netfix: com {ad.Name.Name}: {cp.Interfaces} interfaces, {cp.Classes} object creations, {cp.PInvokes} P/Invokes, {cp.Unsupported} methods unsupported");
                    hasInit = cp.HasInit;
                }
            }
            if (changed)
            {
                // Microsoft's framework builds are ReadyToRun (precompiled code beside the IL): the copy is IL only,
                // which is all ilc reads; the strong-name signature no longer matches and nothing checks it
                mod.Attributes = (mod.Attributes | ModuleAttributes.ILOnly) & ~(ModuleAttributes.ILLibrary | ModuleAttributes.StrongNameSigned);
                // an assembly that cannot be written back (a default value typed by an enum of an assembly the program does
                // not ship: Office's, for a plug-in that needs Office) is left as the program shipped it
                // code inserted into a body (COM calls, redirects) can push a short branch past its one-byte reach, which
                // Cecil writes wrapped (a jump to IL_ffffff8f in DirectoryServices): every branch is made long and then
                // shortened again only where it fits
                foreach (var t in AllTypes(mod.Types))
                    foreach (var m in t.Methods.Where(m => m.HasBody)) { m.Body.SimplifyMacros(); m.Body.OptimizeMacros(); }
                try { mod.Write(Path.Combine(outd, Path.GetFileName(path))); }
                catch (Exception e) when (e is ResolutionException || e is AssemblyResolutionException)
                {   // most often an enum that is now a placeholder: written again once DAISY.Missing exists to resolve it
                    File.Delete(Path.Combine(outd, Path.GetFileName(path))); later.Add((ad, path, hasInit, e.Message)); continue;
                }
                if (Verify.Check(Path.Combine(outd, Path.GetFileName(path))) > 0) broken = true;
                if (hasInit) Console.WriteLine($"netfix: init {ad.Name.Name}");   // after the write: a copy left as shipped has no initializer
            }
        }
        if (attrQualified.Count > 0) Console.WriteLine($"netfix: attribute type names given their assembly {attrQualified.Count}: {string.Join(", ", attrQualified.Distinct().Take(12))}");
        if (attrKept.Count > 0) Console.WriteLine($"netfix: attribute properties on a base, kept {attrKept.Count}: {string.Join(", ", attrKept.Distinct().Take(30))}");
        if (attrDropped.Count > 0) Console.WriteLine($"netfix: attribute properties the compiler cannot find, dropped {attrDropped.Count}: {string.Join(", ", attrDropped.Distinct().Take(30))}");
        if (missing.Count > 0)
        {
            var ma = AssemblyDefinition.CreateAssembly(new AssemblyNameDefinition("DAISY.Missing", new Version(1, 0, 0, 0)), "DAISY.Missing", new ModuleParameters { Kind = ModuleKind.Dll, AssemblyResolver = res });
            var mm = ma.MainModule;
            var vt = mm.ImportReference(new TypeReference("System", "Enum", mm, mm.TypeSystem.CoreLibrary));
            var defs = new Dictionary<string, TypeDefinition>();
            foreach (var (name, isVt) in missing)
            {
                int dot = name.LastIndexOf('.'); bool itf = missIface.Contains(name);
                var td = itf ? new TypeDefinition(dot < 0 ? "" : name[..dot], dot < 0 ? name : name[(dot + 1)..], TypeAttributes.Public | TypeAttributes.Interface | TypeAttributes.Abstract)
                             : new TypeDefinition(dot < 0 ? "" : name[..dot], dot < 0 ? name : name[(dot + 1)..], TypeAttributes.Public | (isVt ? TypeAttributes.Sealed : 0), isVt ? vt : mm.TypeSystem.Object);
                // a generic type gone with its assembly (WinRT's IAsyncOperation`1) keeps its arity, so Foo`1<int> still names it
                int tick = name.LastIndexOf('`');
                if (tick > 0 && int.TryParse(name[(tick + 1)..], out var arity)) for (int g = 0; g < arity; g++) td.GenericParameters.Add(new GenericParameter("T" + g, td));
                if (isVt && !itf) td.Fields.Add(new FieldDefinition("value__", FieldAttributes.Public | FieldAttributes.SpecialName | FieldAttributes.RTSpecialName, mm.TypeSystem.Int32));
                mm.Types.Add(td); defs[name] = td;
            }
            // the members the program uses: an interface's are abstract (classes implementing it name them), a class's throw
            TypeDefinition curTd = null; MethodDefinition curMd = null;   // the placeholder whose members are being written: its T0.. stand for !0..
            TypeReference Map(TypeReference t) => t switch
            {
                ByReferenceType b => new ByReferenceType(Map(b.ElementType)),
                ArrayType a => new ArrayType(Map(a.ElementType), a.Rank),
                PointerType p => new PointerType(Map(p.ElementType)),
                GenericParameter mp when mp.Type == GenericParameterType.Method && curMd != null && mp.Position < curMd.GenericParameters.Count => curMd.GenericParameters[mp.Position],
                GenericParameter gp when gp.Type == GenericParameterType.Type && curTd != null && gp.Position < curTd.GenericParameters.Count => curTd.GenericParameters[gp.Position],
                GenericInstanceType g => MapGeneric(g),
                _ when t.Scope is AssemblyNameReference n && n.Name == "DAISY.Missing" && defs.TryGetValue(t.FullName, out var d) => d,
                _ => mm.ImportReference(t)
            };
            TypeReference MapGeneric(GenericInstanceType g)
            {
                var n = new GenericInstanceType(Map(g.ElementType));
                foreach (var x in g.GenericArguments) n.GenericArguments.Add(Map(x));
                return n;
            }
            var mme = new MethodReference(".ctor", mm.TypeSystem.Void, new TypeReference("System", "MissingMethodException", mm, mm.TypeSystem.CoreLibrary)) { HasThis = true };
            var seen = new HashSet<string>();
            foreach (var mr in missMembers)
            {
                var dtn = mr.DeclaringType.GetElementType().FullName;
                if (!defs.TryGetValue(dtn, out var td) || !seen.Add(dtn + "::" + mr.Name + "(" + string.Join(",", mr.Parameters.Select(x => x.ParameterType.FullName)) + ")" + mr.ReturnType.FullName)) continue;
                try
                {
                    curTd = td;
                    bool ctor = mr.Name == ".ctor"; if (td.IsInterface && (ctor || !mr.HasThis)) continue;
                    var attrs = MethodAttributes.Public | MethodAttributes.HideBySig | (ctor ? MethodAttributes.SpecialName | MethodAttributes.RTSpecialName : 0) | (mr.HasThis ? 0 : MethodAttributes.Static)
                              | (td.IsInterface ? MethodAttributes.Virtual | MethodAttributes.Abstract | MethodAttributes.NewSlot : 0);
                    var md = new MethodDefinition(mr.Name, attrs, mm.TypeSystem.Void);
                    // a generic method keeps its arity: its !!0.. are this definition's own parameters
                    for (int g = 0; g < mr.GenericParameters.Count; g++) md.GenericParameters.Add(new GenericParameter("M" + g, md));
                    curMd = md; md.ReturnType = Map(mr.ReturnType);
                    foreach (var pr in mr.Parameters) md.Parameters.Add(new ParameterDefinition(Map(pr.ParameterType)));
                    td.Methods.Add(md);
                    if (!td.IsInterface) { var il = md.Body.GetILProcessor(); il.Emit(OpCodes.Ldstr, td.FullName + "::" + mr.Name + " (not in .NET 8)"); il.Emit(OpCodes.Newobj, new MethodReference(".ctor", mm.TypeSystem.Void, mme.DeclaringType) { HasThis = true, Parameters = { new ParameterDefinition(mm.TypeSystem.String) } }); il.Emit(OpCodes.Throw); }
                }
                catch (Exception e) when (e is ResolutionException || e is AssemblyResolutionException || e is InvalidOperationException) { }
            }
            foreach (var td in defs.Values.Where(d => !d.IsInterface && !d.IsValueType && !d.Methods.Any(m => m.IsConstructor && !m.IsStatic)))
            {   // a default constructor, so a class deriving from the placeholder (log4net's AspNet appenders) compiles
                var c = new MethodDefinition(".ctor", MethodAttributes.Family | MethodAttributes.HideBySig | MethodAttributes.SpecialName | MethodAttributes.RTSpecialName, mm.TypeSystem.Void);
                var il = c.Body.GetILProcessor(); il.Emit(OpCodes.Ldarg_0); il.Emit(OpCodes.Call, new MethodReference(".ctor", mm.TypeSystem.Void, mm.TypeSystem.Object) { HasThis = true }); il.Emit(OpCodes.Ret); td.Methods.Add(c);
            }
            foreach (var (fr, st) in missFields.Values)
                if (defs.TryGetValue(fr.DeclaringType.FullName, out var ftd) && !ftd.Fields.Any(x => x.Name == fr.Name))
                {   // a field the program reads off a type that is gone holds its default: there is nothing to fill it from
                    curTd = ftd;
                    try { ftd.Fields.Add(new FieldDefinition(fr.Name, FieldAttributes.Public | (st ? FieldAttributes.Static : 0), Map(fr.FieldType))); }
                    catch (Exception e) when (e is ResolutionException || e is AssemblyResolutionException || e is InvalidOperationException) { }
                }
            mm.Attributes |= ModuleAttributes.ILOnly;
            ma.Write(Path.Combine(outd, "DAISY.Missing.dll"));
            res.Add("DAISY.Missing", Path.Combine(outd, "DAISY.Missing.dll"));
            Console.WriteLine($"netfix: placeholders {missing.Count} in DAISY.Missing");
        }
        foreach (var (lad, lpath, linit, why) in later)
        {
            var o = Path.Combine(outd, Path.GetFileName(lpath));
            try { lad.MainModule.Write(o); }
            catch (Exception e) when (e is ResolutionException || e is AssemblyResolutionException)
            { File.Delete(o); Console.WriteLine($"netfix: {lad.Name.Name} left as shipped: {e.Message}"); continue; }
            if (Verify.Check(o) > 0) broken = true;
            if (linit) Console.WriteLine($"netfix: init {lad.Name.Name}");
        }
        Console.WriteLine($"netfix: {types} type references moved, {calls} calls redirected, {auto} CharSet.Auto made Unicode");
        foreach (var l in left) Console.WriteLine($"netfix: no home for {l}");
        foreach (var l in comWhy) Console.WriteLine($"netfix: com unsupported: {l}");
        // NETFIX_DUMP=Type::Method: the IL of that method as the program shipped it (to read what a failing path calls)
        var dumpm = Environment.GetEnvironmentVariable("NETFIX_DUMP");
        if (dumpm != null)
            foreach (var m in mine)
            {
                var dad = Safe(() => res.Load(Path.GetFileNameWithoutExtension(m))); if (dad == null) continue;
                foreach (var t in AllTypes(dad.MainModule.Types))
                    foreach (var md in t.Methods.Where(x => x.HasBody && (t.FullName + "::" + x.Name) == dumpm))
                    {
                        Console.WriteLine($"netfix: dump {dad.Name.Name} {dumpm}");
                        foreach (var ins in md.Body.Instructions) Console.WriteLine("  " + ins);
                    }
            }
        LinkCheck.Run(paths, outd, mine, outd.TrimEnd('/') + ".linkcheck.txt");
        // Settings code (Greenshot's IniConfig, most .NET apps' option binders) builds E[] and List<E>
        // for its enums at run time; a compiled program has only the types the compiler saw made. NETFIX_RDXML: a
        // runtime-directives file asking for them, for every enum of the program's own assemblies (NETFIX_PROGRAM).
        var rdx = Environment.GetEnvironmentVariable("NETFIX_RDXML");
        if (rdx != null)
        {
            var prog = new HashSet<string>((Environment.GetEnvironmentVariable("NETFIX_PROGRAM") ?? "").Split(';'), StringComparer.OrdinalIgnoreCase);
            var core = new List<string>(); int n = 0;
            using var w = new StreamWriter(rdx);
            w.WriteLine("<Directives xmlns=\"http://schemas.microsoft.com/netfx/2013/01/metadata\"><Application>");
            using var rr = new Resolver(new Dictionary<string, string>(paths, StringComparer.OrdinalIgnoreCase));
            foreach (var m in mine)
            {
                var ad2 = rr.Load(Path.GetFileNameWithoutExtension(m)); if (ad2 == null) continue;
                var an = ad2.Name.Name; if (!prog.Contains(an)) continue;   // NETFIX_PROGRAM names assemblies, not files
                var enums = AllTypes(ad2.MainModule.Types).Where(t => t.IsEnum && (t.IsPublic || t.IsNestedPublic) && !t.HasGenericParameters && !t.FullName.Contains('<')).ToList();   // settings expose public enums; E[] and List<E> are what reflection made (a directive per kind for all 316 enums ran the compiler out of memory)
                if (enums.Count == 0) continue;
                w.WriteLine($"<Assembly Name=\"{an}\">");
                foreach (var e in enums)
                {
                    var nm = e.FullName.Replace('/', '+');
                    w.WriteLine($"<Type Name=\"{System.Security.SecurityElement.Escape(nm)}[]\" Dynamic=\"Required All\" />");
                    var q = System.Security.SecurityElement.Escape($"[{nm},{an}]");
                    core.Add($"<Type Name=\"System.Collections.Generic.List`1[{q}]\" Dynamic=\"Required All\" />");
                    n++;
                }
                w.WriteLine("</Assembly>");
            }
            // An attribute array the program casts to ("GetCustomAttributes(typeof(X), ..) as X[]", Greenshot's IniConfig):
            // the runtime makes the X[] it returns, and unless the compiled X[] is registered as made, that copy is a
            // different type and the cast fails. Each such X[] is asked for, in X's own assembly.
            var attrArrays = new SortedDictionary<string, SortedSet<string>>();
            foreach (var m in mine)
            {
                var ad3 = rr.Load(Path.GetFileNameWithoutExtension(m)); if (ad3 == null) continue;
                var an = ad3.Name.Name; if (!prog.Contains(an)) continue;   // NETFIX_PROGRAM names assemblies, not files
                foreach (var t in AllTypes(ad3.MainModule.Types))
                    foreach (var md in t.Methods.Where(x => x.HasBody))
                        foreach (var ins in md.Body.Instructions)
                            if ((ins.OpCode.Code == Code.Isinst || ins.OpCode.Code == Code.Castclass) && ins.Operand is ArrayType at && at.Rank == 1
                                && at.ElementType.Name.EndsWith("Attribute") && Safe(() => at.ElementType.Resolve()) is TypeDefinition et)
                            {
                                var home = et.Module.Assembly.Name.Name;
                                if (home == "System.Runtime" || home == "netstandard" || home == "mscorlib") home = "System.Private.CoreLib";
                                if (!attrArrays.TryGetValue(home, out var set)) attrArrays[home] = set = new SortedSet<string>();
                                set.Add(et.FullName.Replace('/', '+'));
                            }
            }
            foreach (var (home, set) in attrArrays)
            {
                if (home == "System.Private.CoreLib") { foreach (var x in set) core.Add($"<Type Name=\"{System.Security.SecurityElement.Escape(x)}[]\" Dynamic=\"Required All\" />"); continue; }
                w.WriteLine($"<Assembly Name=\"{home}\">"); foreach (var x in set) w.WriteLine($"<Type Name=\"{System.Security.SecurityElement.Escape(x)}[]\" Dynamic=\"Required All\" />"); w.WriteLine("</Assembly>");
            }
            Console.WriteLine($"netfix: runtime directives for {attrArrays.Values.Sum(x => x.Count)} attribute arrays the program casts to");
            // Settings collections the program reads and writes by reflection (Greenshot's IniValue: Activator.CreateInstance
            // of the property's type, then GetProperty("Keys"), GetMethod("GetEnumerator"), "MoveNext", "Current", "Item",
            // "Add" on it): a compiled program keeps a generic collection's code but not its members for reflection, so
            // GetMethod answered null and writing the settings file failed. Every List<T> or Dictionary<K,V> a program's
            // settings field or property holds (one marked with a settings attribute) is asked for whole, with the
            // collections and enumerators those calls reach.
            // generic collections, by the assembly that defines them (List and Dictionary: CoreLib; ObservableCollection:
            // System.ObjectModel): home -> instantiated names, each with the nested enumerators and key/value collections
            var colls = new SortedDictionary<string, SortedSet<string>>(StringComparer.Ordinal);
            // and every other type such a property holds (Color, a point or size struct, an effect class): the settings
            // reader turns text into it with TypeDescriptor.GetConverter, which needs the type's members and its
            // [TypeConverter] type's constructor; both are asked for, in their own assemblies
            var held2 = new SortedDictionary<string, SortedSet<string>>(StringComparer.Ordinal);
            var skipped = new SortedSet<string>(StringComparer.Ordinal);   // said at the end: a type left out is named, not lost
            void HeldName(string home, string name)
            {
                if (!held2.TryGetValue(home, out var set)) held2[home] = set = new SortedSet<string>(StringComparer.Ordinal);
                set.Add(name);
            }
            void Held(TypeDefinition d) => HeldName(Home(d), d.FullName.Replace('/', '+'));
            // one type a settings member or a serialized class holds
            void HeldType(TypeReference ft, string why)
            {
                if (ft.IsGenericParameter || ft.IsPrimitive || ft.FullName == "System.String" || ft.FullName == "System.Object") return;
                if (ft is ArrayType at)   // E[], Color[]: the array type itself, and its element as any held type
                {
                    var q = TypeName(at);
                    if (q == null) { skipped.Add($"{at.FullName} ({why}: an element type that does not resolve, or an array of more than one rank)"); return; }
                    HeldName(q.Value.home, q.Value.name); HeldType(at.ElementType, why); return;
                }
                if (ft is GenericInstanceType gi)
                {
                    if (gi.ContainsGenericParameter) { skipped.Add($"{gi.FullName} ({why}: open generic)"); return; }
                    var def = Safe(() => gi.ElementType.Resolve());
                    if (def == null || def.IsInterface || def.IsAbstract) { skipped.Add($"{gi.FullName} ({why}: {(def == null ? "does not resolve" : "an interface or abstract type has nothing to make")})"); return; }
                    var q = TypeName(gi);
                    if (q == null) { skipped.Add($"{gi.FullName} ({why}: an argument does not resolve)"); return; }
                    // the type, then its nested Enumerator, KeyCollection, ValueCollection and their enumerators, as the
                    // definition has them; each nested one instantiated with the same arguments
                    var inst = q.Value.name.Substring(def.FullName.Length);
                    var kinds = new List<string> { "" };
                    foreach (var n in def.NestedTypes.Where(n => n.IsNestedPublic && (n.Name == "Enumerator" || n.Name == "KeyCollection" || n.Name == "ValueCollection")))
                    {
                        kinds.Add("+" + n.Name);
                        if (n.NestedTypes.Any(e => e.Name == "Enumerator" && e.IsNestedPublic)) kinds.Add("+" + n.Name + "+Enumerator");
                    }
                    if (!colls.TryGetValue(q.Value.home, out var set)) colls[q.Value.home] = set = new SortedSet<string>(StringComparer.Ordinal);
                    foreach (var k in kinds) set.Add(def.FullName.Replace('/', '+') + k + inst);
                    foreach (var a in gi.GenericArguments) HeldType(a, why);   // a List<Color>'s Color is read by its converter too
                    return;
                }
                var hd = Safe(() => ft.Resolve());
                if (hd == null) { skipped.Add($"{ft.FullName} ({why}: does not resolve)"); return; }
                if (hd.IsEnum || hd.IsInterface || hd.HasGenericParameters) return;   // enums: above; the rest has nothing to make
                Held(hd);
                foreach (var ca in hd.CustomAttributes.Where(x => x.AttributeType.Name == "TypeConverterAttribute" && x.HasConstructorArguments))
                    if (ca.ConstructorArguments[0].Value is TypeReference ctr && Safe(() => ctr.Resolve()) is TypeDefinition cd) Held(cd);
            }
            // a settings attribute by its name, "Attribute" dropped (Greenshot's IniProperty and IniSection, .NET's
            // UserScopedSetting and ConfigurationProperty, most binders' own). "Ini" only as a word of its own: a plain
            // "contains" took InitializeOnLoad and similar for settings. Marking every attributed member asked the
            // compiler for whole JSON and SVG model graphs.
            static bool SettingsAttr(CustomAttribute a)
            {
                var n = a.AttributeType.Name; if (n.EndsWith("Attribute")) n = n.Substring(0, n.Length - 9);
                return System.Text.RegularExpressions.Regex.IsMatch(n, "^Ini(?![a-z])|Setting|Config");
            }
            // a class a serializer reads and writes by reflection: one marked for it, or one handed to an XmlSerializer or
            // DataContract serializer as typeof(X); asked for whole, with the types its public properties hold
            static bool SerialAttr(CustomAttribute a) => a.AttributeType.FullName is "System.Runtime.Serialization.DataContractAttribute"
                or "System.Xml.Serialization.XmlRootAttribute" or "System.Xml.Serialization.XmlTypeAttribute";
            static bool SerializerCtor(Instruction i) => i.OpCode.Code == Code.Newobj && i.Operand is MethodReference c
                && c.DeclaringType.Name is "XmlSerializer" or "DataContractSerializer" or "DataContractJsonSerializer";
            var serial = new Dictionary<string, TypeDefinition>(StringComparer.Ordinal);
            void Serial(TypeDefinition d) { if (d != null && !d.HasGenericParameters && !d.IsInterface && !d.IsEnum) serial.TryAdd(d.FullName + "," + Home(d), d); }
            foreach (var m in mine)
            {
                var ad4 = rr.Load(Path.GetFileNameWithoutExtension(m)); if (ad4 == null) continue;
                var an = ad4.Name.Name; if (!prog.Contains(an)) continue;   // NETFIX_PROGRAM names assemblies, not files
                foreach (var t in AllTypes(ad4.MainModule.Types))
                {
                    foreach (var x in t.Properties.Where(x => x.CustomAttributes.Any(SettingsAttr))) HeldType(x.PropertyType, $"{t.FullName}.{x.Name}");
                    foreach (var x in t.Fields.Where(x => x.CustomAttributes.Any(SettingsAttr))) HeldType(x.FieldType, $"{t.FullName}.{x.Name}");
                    if (t.CustomAttributes.Any(SerialAttr)) Serial(t);
                    foreach (var md in t.Methods.Where(x => x.HasBody))
                    {
                        var ins = md.Body.Instructions;
                        for (int i = 0; i < ins.Count; i++)
                            if (ins[i].OpCode.Code == Code.Ldtoken && ins[i].Operand is TypeReference tr)
                                for (int j = i + 1; j < ins.Count && j <= i + 4; j++) if (SerializerCtor(ins[j])) { Serial(Safe(() => tr.Resolve())); break; }
                    }
                }
            }
            foreach (var d in serial.Values)
            {
                Held(d);
                foreach (var p in d.Properties.Where(p => p.GetMethod?.IsPublic == true)) HeldType(p.PropertyType, $"{d.FullName}.{p.Name} (serialized)");
            }
            foreach (var (home, set) in colls)
            {
                if (home == "System.Private.CoreLib") { foreach (var c in set) core.Add($"<Type Name=\"{System.Security.SecurityElement.Escape(c)}\" Dynamic=\"Required All\" />"); continue; }
                w.WriteLine($"<Assembly Name=\"{home}\">"); foreach (var c in set) w.WriteLine($"<Type Name=\"{System.Security.SecurityElement.Escape(c)}\" Dynamic=\"Required All\" />"); w.WriteLine("</Assembly>");
            }
            foreach (var (home, set) in held2)
            {
                if (home == "System.Private.CoreLib") { foreach (var x in set) core.Add($"<Type Name=\"{System.Security.SecurityElement.Escape(x)}\" Dynamic=\"Required All\" />"); continue; }
                w.WriteLine($"<Assembly Name=\"{home}\">"); foreach (var x in set) w.WriteLine($"<Type Name=\"{System.Security.SecurityElement.Escape(x)}\" Dynamic=\"Required All\" />"); w.WriteLine("</Assembly>");
            }
            Console.WriteLine($"netfix: runtime directives for {held2.Values.Sum(x => x.Count)} other settings and serialized types and their converters ({serial.Count} serialized classes)");
            Console.WriteLine($"netfix: runtime directives for {colls.Values.Sum(x => x.Count)} settings collection types (the collections, their enumerators and key/value collections)");
            if (skipped.Count > 0) Console.WriteLine($"netfix: runtime directives: {skipped.Count} settings types left out: " + string.Join("; ", skipped.Take(12)) + (skipped.Count > 12 ? "; ..." : ""));
            w.WriteLine("<Assembly Name=\"System.Private.CoreLib\">"); foreach (var c in core) w.WriteLine(c); w.WriteLine("</Assembly>");
            w.WriteLine("</Application></Directives>");
            Console.WriteLine($"netfix: runtime directives for {n} enums -> {rdx}");
        }
        return broken ? 3 : 0;
    }

    // the replacement whose parameters are the called member's, by type (the instance, a replacement's first parameter,
    // is not compared). A member .NET 8 no longer has (a redirect that is not Always) may be named with types that moved,
    // so for those alone one of the same count serves when no type list matches.
    static (MethodDefinition m, bool always) Match(List<(MethodDefinition m, bool always)> cands, MethodReference mr)
    {
        int skip = mr.HasThis && mr.Name != ".ctor" ? 1 : 0;
        var want = mr.Parameters.Select(p => p.ParameterType.FullName).ToList();
        foreach (var c in cands) if (c.m.Parameters.Skip(skip).Select(p => p.ParameterType.FullName).SequenceEqual(want)) return c;
        foreach (var c in cands) if (!c.always) return c;
        return default;
    }

    // the assembly a definition lives in, as runtime directives name it (the facades' core types are CoreLib's)
    static string Home(TypeDefinition d)
    {
        var asm = d.Module.Assembly.Name.Name;
        return asm == "mscorlib" || asm == "netstandard" || asm == "System.Runtime" ? "System.Private.CoreLib" : asm;
    }
    // a type's name as runtime directives write it, and its home: nested types with '+', a generic instance's arguments
    // each "[Name,Assembly]" (themselves generic instances or arrays, as deep as they go: a nested generic was dropped
    // before), a one-rank array with "[]"; null when any part does not resolve
    static (string name, string home)? TypeName(TypeReference a)
    {
        if (a is ArrayType at) { if (!at.IsVector) return null; var e = TypeName(at.ElementType); return e == null ? null : (e.Value.name + "[]", e.Value.home); }
        if (a.IsGenericParameter || a is ByReferenceType || a is PointerType) return null;
        if (a is GenericInstanceType gi)
        {
            var gd = Safe(() => gi.ElementType.Resolve()); if (gd == null) return null;
            var args = new List<string>();
            foreach (var x in gi.GenericArguments) { var q = TypeName(x); if (q == null) return null; args.Add("[" + q.Value.name + "," + q.Value.home + "]"); }
            return (gd.FullName.Replace('/', '+') + "[" + string.Join(",", args) + "]", Home(gd));
        }
        var d = Safe(() => a.Resolve()); if (d == null) return null;
        return (d.FullName.Replace('/', '+'), Home(d));
    }
    static readonly Dictionary<string, int> WinChar = new() { ["DirectorySeparatorChar"] = '\\', ["AltDirectorySeparatorChar"] = '/', ["VolumeSeparatorChar"] = ':', ["PathSeparator"] = ';' };
    public static IEnumerable<TypeDefinition> AllTypesOf(ModuleDefinition m) => AllTypes(m.Types);
    static T Safe<T>(Func<T> f) where T : class { try { return f(); } catch (Exception e) when (e is AssemblyResolutionException || e is ResolutionException) { return null; } }
    static IEnumerable<TypeDefinition> AllTypes(IEnumerable<TypeDefinition> ts)
    {
        foreach (var t in ts) { yield return t; foreach (var n in AllTypes(t.NestedTypes)) yield return n; }
    }
}
