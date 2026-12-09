// COM for a program compiled ahead of time: the wrappers .NET's runtime would make while running, written here as IL.
// For every COM interface an assembly declares ([ComImport, Guid]):
//   caller half  - interface <I>__DaisyRcw, [DynamicInterfaceCastableImplementation]: each method of I calls the COM
//                  object's vtable slot (calli), converting arguments the way the runtime's marshaller would;
//                  DAISY.Compat's ComObject (a native object seen from .NET) answers casts to I with it
//   callee half  - [UnmanagedCallersOnly] entry points <I>__DaisyCcw.Mk: native code calling a managed object that
//                  implements I (an event sink, a drop target) lands there and calls the object
// and in the program's code: `new ComClass()` creates the object through CoCreateInstance; P/Invokes that take or
// return COM interfaces get a wrapper doing the same conversions around a native signature of plain pointers.
// A conversion with no rule here (VARIANT, SAFEARRAY, delegates) makes that one method throw NotSupportedException
// naming it, never a silent wrong answer. The module initializer registers both halves (daisynet passes
// --initassembly for every assembly this changes).
using System;
using System.Collections.Generic;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

sealed class ComPass
{
    enum K { Blit, Bool, Str, Sb, Iface, Arr, HRef, Safe, Bad }   // HRef: HandleRef, Safe: a SafeHandle (both passed as their handle)
    sealed class P { public K k; public TypeReference t; public bool byref, isOut; public int strKind, boolSize; public string iid, why; }

    const string IUnknownIid = "00000000-0000-0000-c000-000000000046";
    readonly ModuleDefinition mod; readonly Func<string, TypeReference> fw;
    readonly TypeDefinition rcw, ccw;
    readonly List<Action<ILProcessor>> init = new();
    public int Interfaces, Classes, PInvokes, Unsupported;
    // a module that already has an initializer is C++/CLI (its CRT start-up, which cannot run here): its wrappers register
    // when that initializer runs, and the assembly is not listed to run at start
    bool ownInit;
    public bool HasInit => init.Count > 0 && !ownInit;
    public readonly SortedSet<string> Why = new();

    public ComPass(ModuleDefinition m, Func<string, TypeReference> fwType, AssemblyDefinition compat)
    {
        mod = m; fw = fwType;
        rcw = compat.MainModule.GetType("DAISY.Compat.ComRcw"); ccw = compat.MainModule.GetType("DAISY.Compat.ComCcw");
    }

    MethodReference H(TypeDefinition t, string name, int argc = -1) => mod.ImportReference(t.Methods.First(x => x.Name == name && (argc < 0 || x.Parameters.Count == argc)));
    TypeReference IntPtrT => mod.TypeSystem.IntPtr;

    public static string GuidOf(ICustomAttributeProvider t) => t.CustomAttributes.FirstOrDefault(c => c.AttributeType.FullName == "System.Runtime.InteropServices.GuidAttribute")?.ConstructorArguments[0].Value as string;
    static int IfaceKind(TypeDefinition t)
    {
        var ca = t.CustomAttributes.FirstOrDefault(c => c.AttributeType.FullName == "System.Runtime.InteropServices.InterfaceTypeAttribute");
        return ca == null ? 0 : Convert.ToInt32(ca.ConstructorArguments[0].Value);   // 0 dual, 1 IUnknown, 2 IDispatch, 3 IInspectable
    }
    public static bool IsComIface(TypeDefinition t) => t != null && t.IsInterface && t.IsImport && GuidOf(t) != null;
    public static bool IsComClass(TypeDefinition t) => t != null && t.IsClass && !t.IsInterface && t.IsImport && GuidOf(t) != null;
    static TypeDefinition Res(TypeReference t) { try { return t.Resolve(); } catch (Exception e) when (e is AssemblyResolutionException || e is ResolutionException) { return null; } }

    // ---- what a parameter becomes on the native side
    P Classify(TypeReference type, MarshalInfo mi, bool isOut, bool com, bool unicode)
    {
        var p = new P { isOut = isOut };
        if (type is ByReferenceType br) { p.byref = true; type = br.ElementType; }
        p.t = type;
        var nt = mi?.NativeType ?? NativeType.None;
        if (type.IsPointer || type.IsFunctionPointer) { p.k = K.Blit; return p; }
        switch (type.MetadataType)
        {
            case MetadataType.Boolean:
                p.k = K.Bool; p.boolSize = nt == NativeType.Boolean ? 4 : nt == NativeType.U1 || nt == NativeType.I1 ? 1 : nt == NativeType.VariantBool ? 2 : com ? 2 : 4; return p;
            case MetadataType.Char: case MetadataType.SByte: case MetadataType.Byte: case MetadataType.Int16: case MetadataType.UInt16:
            case MetadataType.Int32: case MetadataType.UInt32: case MetadataType.Int64: case MetadataType.UInt64:
            case MetadataType.Single: case MetadataType.Double: case MetadataType.IntPtr: case MetadataType.UIntPtr:
                p.k = K.Blit; return p;
            case MetadataType.String:
                p.k = K.Str; p.strKind = nt == NativeType.BStr ? 0 : nt == NativeType.LPWStr ? 1 : nt == NativeType.LPStr ? 2 : com ? 0 : unicode ? 1 : 2; return p;
        }
        if (type is ArrayType at)
        {
            if (!p.byref && at.IsVector && (nt == NativeType.Array || (!com && nt == NativeType.None)) && Blittable(at.ElementType)) { p.k = K.Arr; return p; }
            return Bad(p, "array " + type.FullName + (com && nt == NativeType.None ? " (SAFEARRAY)" : ""));
        }
        if (type.FullName == "System.Text.StringBuilder" && !p.byref) { p.k = K.Sb; return p; }
        // a Windows handle in a wrapper (WPF's interop passes HandleRef and SafeHandle subclasses): the handle itself
        if (type.FullName == "System.Runtime.InteropServices.HandleRef" && !p.byref) { p.k = K.HRef; return p; }
        if (!p.byref && !type.IsValueType)
            for (var bt = Res(type); bt != null; bt = bt.BaseType == null ? null : Res(bt.BaseType))
                if (bt.FullName == "System.Runtime.InteropServices.SafeHandle") { p.k = K.Safe; return p; }
        if (type.MetadataType == MetadataType.Object)
        {
            if (nt == NativeType.IUnknown || nt == NativeType.IntF || nt == NativeType.IDispatch) { p.k = K.Iface; p.iid = nt == NativeType.IDispatch ? "00020400-0000-0000-c000-000000000046" : IUnknownIid; return p; }
            return Bad(p, "object (VARIANT)");
        }
        var d = Res(type);
        if (d == null) return Bad(p, "unresolved " + type.FullName);
        if (d.IsEnum || (d.IsValueType && Blittable(type))) { p.k = K.Blit; return p; }
        if (d.IsInterface)
        {
            if (IsComIface(d)) { p.k = K.Iface; p.iid = GuidOf(d).ToLowerInvariant(); return p; }
            if (nt == NativeType.IUnknown) { p.k = K.Iface; p.iid = IUnknownIid; return p; }
            return Bad(p, "interface " + type.FullName);
        }
        return Bad(p, type.FullName);
    }
    P Bad(P p, string why) { p.k = K.Bad; p.why = why; return p; }

    readonly Dictionary<string, bool> blit = new();
    bool Blittable(TypeReference t)
    {
        if (t.IsPointer) return true;
        switch (t.MetadataType)
        {
            case MetadataType.Boolean: case MetadataType.String: case MetadataType.Object: return false;
            case MetadataType.Char: case MetadataType.SByte: case MetadataType.Byte: case MetadataType.Int16: case MetadataType.UInt16:
            case MetadataType.Int32: case MetadataType.UInt32: case MetadataType.Int64: case MetadataType.UInt64:
            case MetadataType.Single: case MetadataType.Double: case MetadataType.IntPtr: case MetadataType.UIntPtr: return true;
        }
        if (t is GenericInstanceType || t is ArrayType) return false;
        if (blit.TryGetValue(t.FullName, out var b)) return b;
        blit[t.FullName] = false;
        var d = Res(t); if (d == null || !d.IsValueType) return false;
        if (d.IsEnum) return blit[t.FullName] = true;
        b = d.Fields.Where(f => !f.IsStatic).All(f => f.MarshalInfo == null && Blittable(f.FieldType));
        return blit[t.FullName] = b;
    }

    TypeReference NativeOf(P p)
    {
        if (p.byref || p.k != K.Blit && p.k != K.Bool) return IntPtrT;
        if (p.k == K.Bool) return p.boolSize == 1 ? mod.TypeSystem.Byte : p.boolSize == 2 ? mod.TypeSystem.Int16 : mod.TypeSystem.Int32;
        return mod.ImportReference(p.t);
    }
    void BoolToNative(ILProcessor il, P p) { il.Emit(OpCodes.Ldc_I4_0); il.Emit(OpCodes.Cgt_Un); if (p.boolSize == 2) { il.Emit(OpCodes.Neg); il.Emit(OpCodes.Conv_I2); } else if (p.boolSize == 1) il.Emit(OpCodes.Conv_U1); }
    void LoadBoolNative(ILProcessor il, P p) => il.Emit(p.boolSize == 1 ? OpCodes.Ldind_U1 : p.boolSize == 2 ? OpCodes.Ldind_I2 : OpCodes.Ldind_I4);
    void StoreBoolNative(ILProcessor il, P p) => il.Emit(p.boolSize == 1 ? OpCodes.Stind_I1 : p.boolSize == 2 ? OpCodes.Stind_I2 : OpCodes.Stind_I4);
    // ldarg by parameter (an integer operand is not an argument index to Cecil): 0 is `this` in an instance method
    static void Ld(ILProcessor il, MethodDefinition m, int a)
    {
        if (m.HasThis) { if (a == 0) il.Emit(OpCodes.Ldarg_0); else il.Emit(OpCodes.Ldarg, m.Parameters[a - 1]); }
        else il.Emit(OpCodes.Ldarg, m.Parameters[a]);
    }
    VariableDefinition Local(MethodDefinition m, TypeReference t) { var v = new VariableDefinition(t); m.Body.Variables.Add(v); return v; }

    void Throw(ILProcessor il, string what)
    {
        il.Emit(OpCodes.Ldstr, what); il.Emit(OpCodes.Call, H(rcw, "Unsupported")); il.Emit(OpCodes.Throw);
    }

    // ---- managed -> native: the body of a caller-half method or of a P/Invoke wrapper.
    // argBase: 1 when arg 0 is `this`. pushThis: COM's interface pointer, pushed first. call: emits the native call.
    bool EmitCaller(MethodDefinition m, int argBase, List<P> ps, P ret, bool preserveSig, Action<ILProcessor> pushThis, Action<ILProcessor, TypeReference, List<TypeReference>> call)
    {
        var il = m.Body.GetILProcessor(); m.Body.InitLocals = true;
        var bad = ps.Concat(ret == null ? Array.Empty<P>() : new[] { ret }).FirstOrDefault(p => p.k == K.Bad || (p.k == K.Sb || p.k == K.Arr || p.k == K.HRef || p.k == K.Safe) && p == ret);
        if (bad != null) { Throw(il, bad.why ?? bad.t.FullName); Unsupported++; Why.Add(bad.why ?? bad.t.FullName); return false; }
        var post = new List<Action>(); var natives = new List<TypeReference>(); var pushes = new List<Action>();
        if (pushThis != null) natives.Add(IntPtrT);
        for (int i = 0; i < ps.Count; i++)
        {
            var p = ps[i]; int a = i + argBase; natives.Add(NativeOf(p));
            switch (p.k)
            {
                case K.Blit when !p.byref: pushes.Add(() => Ld(il, m, a)); break;
                case K.Blit:
                {
                    var pin = Local(m, new PinnedType(new ByReferenceType(mod.ImportReference(p.t))));
                    Ld(il, m, a); il.Emit(OpCodes.Stloc, pin);
                    pushes.Add(() => { il.Emit(OpCodes.Ldloc, pin); il.Emit(OpCodes.Conv_U); }); break;
                }
                case K.Bool when !p.byref: pushes.Add(() => { Ld(il, m, a); BoolToNative(il, p); }); break;
                case K.Bool:
                {
                    var n = Local(m, NativeOfValue(p));
                    if (!p.isOut) { Ld(il, m, a); il.Emit(OpCodes.Ldind_U1); BoolToNative(il, p); il.Emit(OpCodes.Stloc, n); }
                    pushes.Add(() => { il.Emit(OpCodes.Ldloca, n); il.Emit(OpCodes.Conv_U); });
                    post.Add(() => { Ld(il, m, a); il.Emit(OpCodes.Ldloc, n); il.Emit(OpCodes.Ldc_I4_0); il.Emit(OpCodes.Cgt_Un); il.Emit(OpCodes.Stind_I1); }); break;
                }
                case K.Str:
                {
                    var n = Local(m, IntPtrT);
                    if (!p.byref || !p.isOut) { Ld(il, m, a); if (p.byref) il.Emit(OpCodes.Ldind_Ref); il.Emit(OpCodes.Ldc_I4, p.strKind); il.Emit(OpCodes.Call, H(rcw, "StrIn")); il.Emit(OpCodes.Stloc, n); }
                    if (!p.byref) pushes.Add(() => il.Emit(OpCodes.Ldloc, n));
                    else { pushes.Add(() => { il.Emit(OpCodes.Ldloca, n); il.Emit(OpCodes.Conv_U); }); post.Add(() => { Ld(il, m, a); il.Emit(OpCodes.Ldloc, n); il.Emit(OpCodes.Ldc_I4, p.strKind); il.Emit(OpCodes.Call, H(rcw, "StrOut")); il.Emit(OpCodes.Stind_Ref); }); }
                    post.Add(() => { il.Emit(OpCodes.Ldloc, n); il.Emit(OpCodes.Ldc_I4, p.strKind); il.Emit(OpCodes.Call, H(rcw, "StrFree")); }); break;
                }
                case K.Sb:
                {
                    var n = Local(m, IntPtrT); Ld(il, m, a); il.Emit(OpCodes.Call, H(rcw, "SbIn")); il.Emit(OpCodes.Stloc, n);
                    pushes.Add(() => il.Emit(OpCodes.Ldloc, n)); post.Add(() => { Ld(il, m, a); il.Emit(OpCodes.Ldloc, n); il.Emit(OpCodes.Call, H(rcw, "SbOut")); }); break;
                }
                case K.Iface:
                {
                    var n = Local(m, IntPtrT);
                    if (!p.byref || !p.isOut) { Ld(il, m, a); if (p.byref) il.Emit(OpCodes.Ldind_Ref); il.Emit(OpCodes.Ldstr, p.iid); il.Emit(OpCodes.Call, H(rcw, "ToNative")); il.Emit(OpCodes.Stloc, n); }
                    if (!p.byref) { pushes.Add(() => il.Emit(OpCodes.Ldloc, n)); post.Add(() => { il.Emit(OpCodes.Ldloc, n); il.Emit(OpCodes.Call, H(rcw, "Rel")); }); }
                    else { pushes.Add(() => { il.Emit(OpCodes.Ldloca, n); il.Emit(OpCodes.Conv_U); }); post.Add(() => { Ld(il, m, a); il.Emit(OpCodes.Ldloc, n); il.Emit(OpCodes.Call, H(rcw, "Own")); il.Emit(OpCodes.Stind_Ref); }); }
                    break;
                }
                case K.HRef:
                {
                    var href = Local(m, mod.ImportReference(p.t)); Ld(il, m, a); il.Emit(OpCodes.Stloc, href);
                    var gh = new MethodReference("get_Handle", IntPtrT, mod.ImportReference(p.t)) { HasThis = true };
                    pushes.Add(() => { il.Emit(OpCodes.Ldloca, href); il.Emit(OpCodes.Call, gh); }); break;
                }
                case K.Safe:
                {
                    var sht = new TypeReference("System.Runtime.InteropServices", "SafeHandle", mod, mod.TypeSystem.CoreLibrary);
                    var dg = new MethodReference("DangerousGetHandle", IntPtrT, sht) { HasThis = true };
                    pushes.Add(() => { Ld(il, m, a); il.Emit(OpCodes.Callvirt, dg); }); break;
                }
                case K.Arr:
                {
                    var n = Local(m, IntPtrT); var h = Local(m, IntPtrT);
                    Ld(il, m, a); il.Emit(OpCodes.Ldloca, h); il.Emit(OpCodes.Call, H(rcw, "Pin")); il.Emit(OpCodes.Stloc, n);
                    pushes.Add(() => il.Emit(OpCodes.Ldloc, n)); post.Add(() => { il.Emit(OpCodes.Ldloc, h); il.Emit(OpCodes.Call, H(rcw, "Unpin")); }); break;
                }
            }
        }
        // the return value: a trailing out pointer when the native method returns an HRESULT
        VariableDefinition rn = null, rm = null; TypeReference nret;
        if (ret != null && !preserveSig) { ret.byref = true; ret.isOut = true; rn = Local(m, NativeOfValue(ret)); natives.Add(IntPtrT); pushes.Add(() => { il.Emit(OpCodes.Ldloca, rn); il.Emit(OpCodes.Conv_U); }); }
        nret = !preserveSig ? mod.TypeSystem.Int32 : ret == null ? mod.TypeSystem.Void : NativeOf(ret);
        if (ret != null) rm = Local(m, mod.ImportReference(m.ReturnType));
        pushThis?.Invoke(il);
        foreach (var x in pushes) x();
        call(il, nret, natives);
        VariableDefinition hr = null;
        if (!preserveSig) { hr = Local(m, mod.TypeSystem.Int32); il.Emit(OpCodes.Stloc, hr); }
        if (ret != null)
        {
            if (preserveSig) { rn = Local(m, nret); il.Emit(OpCodes.Stloc, rn); }
            il.Emit(OpCodes.Ldloc, rn);
            switch (ret.k)
            {
                case K.Bool: il.Emit(OpCodes.Ldc_I4_0); il.Emit(OpCodes.Cgt_Un); break;
                case K.Str: il.Emit(OpCodes.Ldc_I4, ret.strKind); il.Emit(OpCodes.Call, H(rcw, "StrOut")); break;
                case K.Iface: il.Emit(OpCodes.Call, H(rcw, "Own")); break;
            }
            il.Emit(OpCodes.Stloc, rm);
            if (ret.k == K.Str) { il.Emit(OpCodes.Ldloc, rn); il.Emit(OpCodes.Ldc_I4, ret.strKind); il.Emit(OpCodes.Call, H(rcw, "StrFree")); }
        }
        foreach (var x in post) x();
        if (hr != null) { il.Emit(OpCodes.Ldloc, hr); il.Emit(OpCodes.Call, H(rcw, "Check")); }
        if (rm != null) il.Emit(OpCodes.Ldloc, rm);
        il.Emit(OpCodes.Ret);
        return true;
    }
    // the native value behind a by-reference parameter
    TypeReference NativeOfValue(P p) { var b = p.byref; p.byref = false; var t = p.k == K.Blit || p.k == K.Bool ? NativeOf(p) : IntPtrT; p.byref = b; return t; }

    List<P> Params(MethodDefinition m, bool com, bool unicode) =>
        m.Parameters.Select(x => Classify(x.ParameterType, x.MarshalInfo, x.IsOut && !x.IsIn, com, unicode)).ToList();
    P Ret(MethodDefinition m, bool com, bool unicode) => m.ReturnType.MetadataType == MetadataType.Void ? null : Classify(m.ReturnType, m.MethodReturnType.MarshalInfo, false, com, unicode);

    // ---- caller half for interface I
    void Rcw(TypeDefinition I, int baseSlot)
    {
        string iid = GuidOf(I).ToLowerInvariant();
        bool here = I.Module == mod, nest = here && I.IsNested;
        var impl = new TypeDefinition(nest ? "" : here ? I.Namespace : "DAISY.Com", (here ? I.Name : I.FullName.Replace('.', '_').Replace('/', '_')) + "__DaisyRcw", TypeAttributes.Interface | TypeAttributes.Abstract | (nest ? TypeAttributes.NestedAssembly : TypeAttributes.NotPublic));
        impl.Interfaces.Add(new InterfaceImplementation(mod.ImportReference(I)));
        impl.CustomAttributes.Add(new CustomAttribute(mod.ImportReference(Res(fw("System.Runtime.InteropServices.DynamicInterfaceCastableImplementationAttribute")).Methods.First(x => x.IsConstructor && !x.IsStatic && x.Parameters.Count == 0))));
        if (nest) I.DeclaringType.NestedTypes.Add(impl); else mod.Types.Add(impl);
        int k = 0;
        foreach (var im in I.Methods.ToList())
        {
            int slot = baseSlot + k++;
            if (im.IsStatic || !im.IsVirtual) continue;
            var md = new MethodDefinition(I.FullName.Replace('/', '.') + "." + im.Name, MethodAttributes.Private | MethodAttributes.Final | MethodAttributes.Virtual | MethodAttributes.HideBySig | MethodAttributes.NewSlot, mod.ImportReference(im.ReturnType));
            foreach (var x in im.Parameters) md.Parameters.Add(new ParameterDefinition(x.Name, x.Attributes & ~ParameterAttributes.HasFieldMarshal, mod.ImportReference(x.ParameterType)));   // managed code: no marshalling descriptor (one copied from another assembly names that assembly's types)
            md.Overrides.Add(mod.ImportReference(im));
            impl.Methods.Add(md);
            bool ps = (im.ImplAttributes & MethodImplAttributes.PreserveSig) != 0;
            if (baseSlot < 0) { Throw(md.Body.GetILProcessor(), "IDispatch-only interface " + I.FullName); Unsupported++; Why.Add("IDispatch-only " + I.FullName); continue; }
            VariableDefinition pv = null;
            EmitCaller(md, 1, Params(im, true, true), Ret(im, true, true), ps,
                il =>
                {
                    pv = Local(md, IntPtrT);
                    // the interface pointer, computed before the arguments are pushed
                    var first = md.Body.Instructions.FirstOrDefault();
                    var seq = new List<Instruction> { il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldstr, iid), il.Create(OpCodes.Call, H(rcw, "Ptr")), il.Create(OpCodes.Stloc, pv) };
                    if (first == null) foreach (var s in seq) il.Append(s); else foreach (var s in seq) il.InsertBefore(first, s);
                    il.Emit(OpCodes.Ldloc, pv);
                },
                (il, nret, natives) =>
                {
                    il.Emit(OpCodes.Ldloc, pv); il.Emit(OpCodes.Ldind_I); il.Emit(OpCodes.Ldc_I4, slot); il.Emit(OpCodes.Sizeof, IntPtrT); il.Emit(OpCodes.Mul); il.Emit(OpCodes.Add); il.Emit(OpCodes.Ldind_I);
                    var cs = new CallSite(nret) { CallingConvention = MethodCallingConvention.C };
                    foreach (var n in natives) cs.Parameters.Add(new ParameterDefinition(n));
                    il.Emit(OpCodes.Calli, cs);
                });
        }
        init.Add(il => { il.Emit(OpCodes.Ldtoken, mod.ImportReference(I)); il.Emit(OpCodes.Ldtoken, impl); il.Emit(OpCodes.Ldstr, iid); il.Emit(OpCodes.Call, H(rcw, "Register")); });
    }

    // ---- callee half for interface I
    void Ccw(TypeDefinition I, int baseSlot)
    {
        string iid = GuidOf(I).ToLowerInvariant();
        bool here = I.Module == mod, nest = here && I.IsNested;
        var holder = new TypeDefinition(nest ? "" : here ? I.Namespace : "DAISY.Com", (here ? I.Name : I.FullName.Replace('.', '_').Replace('/', '_')) + "__DaisyCcw", TypeAttributes.Class | TypeAttributes.Abstract | TypeAttributes.Sealed | (nest ? TypeAttributes.NestedAssembly : TypeAttributes.NotPublic), mod.TypeSystem.Object);
        if (nest) I.DeclaringType.NestedTypes.Add(holder); else mod.Types.Add(holder);
        var uco = mod.ImportReference(Res(fw("System.Runtime.InteropServices.UnmanagedCallersOnlyAttribute")).Methods.First(x => x.IsConstructor && !x.IsStatic));
        var entries = new List<(int, MethodDefinition)>(); int k = 0;
        foreach (var im in I.Methods.ToList())
        {
            int slot = baseSlot + k++;
            if (im.IsStatic || !im.IsVirtual || baseSlot < 0) continue;
            bool ps = (im.ImplAttributes & MethodImplAttributes.PreserveSig) != 0;
            var pl = Params(im, true, true); var ret = Ret(im, true, true);
            if (pl.Concat(ret == null ? Array.Empty<P>() : new[] { ret }).Any(p => p.k == K.Bad || p.k == K.Sb || p.k == K.Arr || p.k == K.HRef || p.k == K.Safe)) continue;   // the slot answers E_NOTIMPL
            var nret = !ps ? mod.TypeSystem.Int32 : ret == null ? mod.TypeSystem.Void : NativeOf(ret);
            if (ps && ret != null && ret.k != K.Blit && ret.k != K.Bool) continue;
            var md = new MethodDefinition("M" + slot + "_" + im.Name, MethodAttributes.Assembly | MethodAttributes.Static | MethodAttributes.HideBySig, nret);
            md.CustomAttributes.Add(new CustomAttribute(uco));
            md.Parameters.Add(new ParameterDefinition("self", ParameterAttributes.None, IntPtrT));
            foreach (var p in pl) md.Parameters.Add(new ParameterDefinition(NativeOf(p)));
            if (!ps && ret != null) md.Parameters.Add(new ParameterDefinition("ret", ParameterAttributes.None, IntPtrT));
            holder.Methods.Add(md);
            var il = md.Body.GetILProcessor(); md.Body.InitLocals = true;
            var res = nret.MetadataType == MetadataType.Void ? null : Local(md, nret);
            var post = new List<Action>(); var done = il.Create(OpCodes.Nop);
            var tryStart = il.Create(OpCodes.Ldarg_0); il.Append(tryStart);
            il.Emit(OpCodes.Call, H(ccw, "Target")); il.Emit(OpCodes.Castclass, mod.ImportReference(I));
            for (int i = 0; i < pl.Count; i++)
            {
                var p = pl[i]; int a = i + 1;
                switch (p.k)
                {
                    case K.Blit: Ld(il, md, a); break;   // by reference: the native pointer is the managed reference
                    case K.Bool when !p.byref: Ld(il, md, a); il.Emit(OpCodes.Ldc_I4_0); il.Emit(OpCodes.Cgt_Un); break;
                    case K.Bool:
                    {
                        var v = Local(md, mod.TypeSystem.Boolean);
                        if (!p.isOut) { Ld(il, md, a); LoadBoolNative(il, p); il.Emit(OpCodes.Ldc_I4_0); il.Emit(OpCodes.Cgt_Un); il.Emit(OpCodes.Stloc, v); }
                        il.Emit(OpCodes.Ldloca, v);
                        post.Add(() => { Ld(il, md, a); il.Emit(OpCodes.Ldloc, v); BoolToNative(il, p); StoreBoolNative(il, p); }); break;
                    }
                    case K.Str when !p.byref: Ld(il, md, a); il.Emit(OpCodes.Ldc_I4, p.strKind); il.Emit(OpCodes.Call, H(rcw, "StrOut")); break;
                    case K.Str:
                    {
                        var v = Local(md, mod.TypeSystem.String);
                        if (!p.isOut) { Ld(il, md, a); il.Emit(OpCodes.Ldind_I); il.Emit(OpCodes.Ldc_I4, p.strKind); il.Emit(OpCodes.Call, H(rcw, "StrOut")); il.Emit(OpCodes.Stloc, v); }
                        il.Emit(OpCodes.Ldloca, v);
                        post.Add(() => { Ld(il, md, a); il.Emit(OpCodes.Ldloc, v); il.Emit(OpCodes.Ldc_I4, p.strKind); il.Emit(OpCodes.Call, H(rcw, "StrIn")); il.Emit(OpCodes.Stind_I); }); break;
                    }
                    case K.Iface when !p.byref: Ld(il, md, a); il.Emit(OpCodes.Call, H(rcw, "Borrow")); if (p.t.MetadataType != MetadataType.Object) il.Emit(OpCodes.Castclass, mod.ImportReference(p.t)); break;
                    case K.Iface:
                    {
                        var v = Local(md, mod.ImportReference(p.t));
                        if (!p.isOut) { Ld(il, md, a); il.Emit(OpCodes.Ldind_I); il.Emit(OpCodes.Call, H(rcw, "Borrow")); if (p.t.MetadataType != MetadataType.Object) il.Emit(OpCodes.Castclass, mod.ImportReference(p.t)); il.Emit(OpCodes.Stloc, v); }
                        il.Emit(OpCodes.Ldloca, v);
                        post.Add(() => { Ld(il, md, a); il.Emit(OpCodes.Ldloc, v); il.Emit(OpCodes.Ldstr, p.iid); il.Emit(OpCodes.Call, H(rcw, "ToNative")); il.Emit(OpCodes.Stind_I); }); break;
                    }
                }
            }
            il.Emit(OpCodes.Callvirt, mod.ImportReference(im));
            if (ret != null)
            {
                var mv = Local(md, mod.ImportReference(im.ReturnType)); il.Emit(OpCodes.Stloc, mv);
                if (!ps) Ld(il, md, pl.Count + 1);
                il.Emit(OpCodes.Ldloc, mv);
                switch (ret.k)
                {
                    case K.Bool: BoolToNative(il, ret); break;
                    case K.Str: il.Emit(OpCodes.Ldc_I4, ret.strKind); il.Emit(OpCodes.Call, H(rcw, "StrIn")); break;
                    case K.Iface: il.Emit(OpCodes.Ldstr, ret.iid); il.Emit(OpCodes.Call, H(rcw, "ToNative")); break;
                }
                if (!ps)
                {
                    if (ret.k == K.Blit) il.Emit(OpCodes.Stobj, mod.ImportReference(ret.t));
                    else if (ret.k == K.Bool) StoreBoolNative(il, ret);
                    else il.Emit(OpCodes.Stind_I);
                }
                else il.Emit(OpCodes.Stloc, res);
            }
            foreach (var x in post) x();
            if (!ps) { il.Emit(OpCodes.Ldc_I4_0); il.Emit(OpCodes.Stloc, res); }
            il.Emit(OpCodes.Leave, done);
            var hs = il.Create(OpCodes.Call, H(ccw, "HResult")); il.Append(hs);
            if (res != null && (!ps || res.VariableType.MetadataType == MetadataType.Int32)) il.Emit(OpCodes.Stloc, res); else il.Emit(OpCodes.Pop);
            il.Emit(OpCodes.Leave, done);
            il.Append(done);
            if (res != null) il.Emit(OpCodes.Ldloc, res);
            il.Emit(OpCodes.Ret);
            md.Body.ExceptionHandlers.Add(new ExceptionHandler(ExceptionHandlerType.Catch) { TryStart = tryStart, TryEnd = hs, HandlerStart = hs, HandlerEnd = done, CatchType = mod.ImportReference(fw("System.Exception")) });
            entries.Add((slot, md));
        }
        int slots = Math.Max(baseSlot + k, 3);
        init.Add(il =>
        {
            var v = new VariableDefinition(IntPtrT); il.Body.Variables.Add(v);
            il.Emit(OpCodes.Ldc_I4, slots); il.Emit(OpCodes.Ldc_I4, Math.Max(baseSlot, 3)); il.Emit(OpCodes.Call, H(ccw, "NewVtbl")); il.Emit(OpCodes.Stloc, v);
            foreach (var (slot, md) in entries)
            { il.Emit(OpCodes.Ldloc, v); il.Emit(OpCodes.Ldc_I4, slot); il.Emit(OpCodes.Sizeof, IntPtrT); il.Emit(OpCodes.Mul); il.Emit(OpCodes.Add); il.Emit(OpCodes.Ldftn, md); il.Emit(OpCodes.Stind_I); }
            il.Emit(OpCodes.Ldstr, iid); il.Emit(OpCodes.Ldloc, v); il.Emit(OpCodes.Call, H(ccw, "Register"));
        });
    }

    // ---- P/Invokes that take or return COM interfaces: the original becomes a wrapper around a plain-pointer import
    void PInvoke(MethodDefinition m)
    {
        bool unicode = (m.PInvokeInfo.Attributes & PInvokeAttributes.CharSetMask) == PInvokeAttributes.CharSetUnicode;
        var pl = Params(m, false, unicode); var ret = Ret(m, false, unicode);
        if (!pl.Concat(ret == null ? Array.Empty<P>() : new[] { ret }).Any(p => p.k == K.Iface)) return;
        bool ps = (m.ImplAttributes & MethodImplAttributes.PreserveSig) != 0;
        var nat = new MethodDefinition(m.Name + "__DaisyNative", MethodAttributes.Private | MethodAttributes.Static | MethodAttributes.HideBySig | MethodAttributes.PInvokeImpl, mod.TypeSystem.Void)
        { PInvokeInfo = new PInvokeInfo(m.PInvokeInfo.Attributes, m.PInvokeInfo.EntryPoint ?? m.Name, m.PInvokeInfo.Module), ImplAttributes = MethodImplAttributes.PreserveSig };
        m.DeclaringType.Methods.Add(nat);
        m.PInvokeInfo = null; m.Attributes &= ~MethodAttributes.PInvokeImpl; m.ImplAttributes = MethodImplAttributes.IL | MethodImplAttributes.Managed;
        // a parameter keeps its "has a marshalling descriptor" flag when the descriptor goes: ilc then reads one that is not there
        foreach (var x in m.Parameters) { x.MarshalInfo = null; x.Attributes &= ~ParameterAttributes.HasFieldMarshal; }
        m.MethodReturnType.MarshalInfo = null; m.MethodReturnType.Attributes &= ~ParameterAttributes.HasFieldMarshal;
        int argBase = m.HasThis ? 1 : 0;
        EmitCaller(m, argBase, pl, ret, ps, null, (il, nret, natives) =>
        {
            nat.ReturnType = nret; foreach (var n in natives) nat.Parameters.Add(new ParameterDefinition(n));
            il.Emit(OpCodes.Call, nat);
        });
        PInvokes++;
    }

    public bool Run()
    {
        var all = Program.AllTypesOf(mod).ToList();
        // the module's own COM interfaces, and public ones it uses from other assemblies (ComTypes.IDataObject, IStream)
        var ext = mod.GetTypeReferences().Select(Res).Where(d => d != null && d.Module != mod && IsComIface(d) && (d.IsPublic || d.IsNestedPublic)).Distinct();
        foreach (var t in all.Where(IsComIface).Concat(ext))
        {
            int kind = IfaceKind(t); int baseSlot = kind == 1 ? 3 : kind == 3 ? 6 : kind == 2 ? -1 : 7;
            // an interface naming types of an assembly the program does not ship (Office's, for a plug-in that needs Office
            // installed) gets no wrappers: its methods stay as the program wrote them and fail by name if called
            try { Rcw(t, baseSlot); Ccw(t, baseSlot); Interfaces++; }
            catch (Exception e) when (e is AssemblyResolutionException || e is ResolutionException) { Why.Add($"{t.FullName}: {e.Message}"); Unsupported++; }
        }
        foreach (var t in all) foreach (var m in t.Methods.Where(m => m.HasPInvokeInfo).ToList())
            try { PInvoke(m); } catch (Exception e) when (e is AssemblyResolutionException || e is ResolutionException) { Why.Add($"{m.FullName}: {e.Message}"); }
        // the program's code: new ComClass(), casts to a COM class
        var create = H(rcw, "Create"); var createId = H(rcw, "CreateClsid"); TypeReference cobj = null;
        foreach (var t in all)
            foreach (var m in t.Methods.Where(m => m.HasBody))
            {
                var ins = m.Body.Instructions;
                for (int i = 0; i < ins.Count; i++)
                {
                    var x = ins[i];
                    if (x.OpCode == OpCodes.Newobj && x.Operand is MethodReference ctor && ctor.Parameters.Count == 0 && IsComClass(Res(ctor.DeclaringType)))
                    {
                        string clsid = GuidOf(Res(ctor.DeclaringType));
                        // a [CoClass] class names the real one
                        x.OpCode = OpCodes.Ldstr; x.Operand = clsid;   // the instruction branches land on stays first
                        m.Body.GetILProcessor().InsertAfter(x, Instruction.Create(OpCodes.Call, create)); i++; Classes++;
                    }
                    else if ((x.OpCode == OpCodes.Castclass || x.OpCode == OpCodes.Isinst) && x.Operand is TypeReference ct && IsComClass(Res(ct)))
                    { cobj ??= mod.ImportReference(rcw.Module.GetType("DAISY.Compat.ComObject")); x.Operand = cobj; }
                    // Activator.CreateInstance(Type.GetTypeFromCLSID(guid))
                    else if (x.OpCode == OpCodes.Call && x.Operand is MethodReference g && g.Name == "GetTypeFromCLSID" && g.DeclaringType.FullName == "System.Type" && g.Parameters.Count == 1
                             && i + 1 < ins.Count && ins[i + 1].Operand is MethodReference ci && ci.Name == "CreateInstance" && ci.DeclaringType.FullName == "System.Activator" && ci.Parameters.Count == 1)
                    { x.OpCode = OpCodes.Nop; x.Operand = null; ins[i + 1].OpCode = OpCodes.Call; ins[i + 1].Operand = createId; Classes++; }
                }
            }
        if (init.Count == 0 && Classes == 0 && PInvokes == 0) return false;
        if (init.Count > 0)
        {
            var modt = mod.Types.First(t => t.Name == "<Module>");
            var cctor = modt.Methods.FirstOrDefault(x => x.IsConstructor && x.IsStatic);
            var reg = new MethodDefinition("__DaisyComInit", MethodAttributes.Private | MethodAttributes.Static | MethodAttributes.HideBySig, mod.TypeSystem.Void);
            modt.Methods.Add(reg);
            var il = reg.Body.GetILProcessor();
            foreach (var a in init) a(il);
            il.Emit(OpCodes.Ret);
            ownInit = cctor != null;
            if (cctor == null)
            {
                cctor = new MethodDefinition(".cctor", MethodAttributes.Private | MethodAttributes.Static | MethodAttributes.HideBySig | MethodAttributes.SpecialName | MethodAttributes.RTSpecialName, mod.TypeSystem.Void);
                modt.Methods.Add(cctor); cctor.Body.GetILProcessor().Emit(OpCodes.Ret);
            }
            cctor.Body.GetILProcessor().InsertBefore(cctor.Body.Instructions[0], Instruction.Create(OpCodes.Call, reg));
        }
        return true;
    }
}
