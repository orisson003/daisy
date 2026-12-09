// netfix checks what it wrote the way ilc will read it (System.Reflection.Metadata): every method's signature, body,
// locals and the stand-alone signatures its calli instructions name. A broken method is named here instead of ilc's
// "Read out of bounds" with no name.
using System;
using System.Collections.Generic;
using System.Linq;
using System.Collections.Immutable;
using System.IO;
using System.Reflection.Metadata;
using System.Reflection.Metadata.Ecma335;
using System.Reflection.PortableExecutable;

sealed class NameProvider : ISignatureTypeProvider<string, object>
{
    public string GetArrayType(string e, ArrayShape s) => e + "[,]";
    public string GetByReferenceType(string e) => e + "&";
    public string GetFunctionPointerType(MethodSignature<string> s) => "fnptr";
    public string GetGenericInstantiation(string g, ImmutableArray<string> a) => g + "<>";
    public string GetGenericMethodParameter(object c, int i) => "!!" + i;
    public string GetGenericTypeParameter(object c, int i) => "!" + i;
    public string GetModifiedType(string m, string u, bool r) => u;
    public string GetPinnedType(string e) => e + " pinned";
    public string GetPointerType(string e) => e + "*";
    public string GetPrimitiveType(PrimitiveTypeCode t) => t.ToString();
    public string GetSZArrayType(string e) => e + "[]";
    public string GetTypeFromDefinition(MetadataReader r, TypeDefinitionHandle h, byte k) => r.GetString(r.GetTypeDefinition(h).Name);
    public string GetTypeFromReference(MetadataReader r, TypeReferenceHandle h, byte k) => r.GetString(r.GetTypeReference(h).Name);
    public string GetTypeFromSpecification(MetadataReader r, object c, TypeSpecificationHandle h, byte k) => r.GetTypeSpecification(h).DecodeSignature(this, c);
}

static class Verify
{
    public static int Check(string path)
    {
        using var fs = File.OpenRead(path); using var pe = new PEReader(fs);
        var md = pe.GetMetadataReader(); var np = new NameProvider(); int bad = 0;
        void Try(string what, Action f)
        {
            try { f(); }
            catch (Exception e) when (e is BadImageFormatException || e is InvalidCastException || e is ArgumentException || e is IndexOutOfRangeException)
            { if (bad++ < 20) Console.WriteLine($"netfix: BROKEN {Path.GetFileName(path)} {what}: {e.Message}"); }
        }
        foreach (var h in md.MemberReferences)
        {
            var r = md.GetMemberReference(h);
            Try("memberref " + md.GetString(r.Name), () => { if (r.GetKind() == MemberReferenceKind.Method) r.DecodeMethodSignature(np, null); else r.DecodeFieldSignature(np, null); });
        }
        for (int i = 1; i <= md.GetTableRowCount(TableIndex.TypeSpec); i++) { var h = MetadataTokens.TypeSpecificationHandle(i); Try("typespec " + i, () => md.GetTypeSpecification(h).DecodeSignature(np, null)); }
        for (int i = 1; i <= md.GetTableRowCount(TableIndex.MethodSpec); i++) { var h = MetadataTokens.MethodSpecificationHandle(i); Try("methodspec " + i, () => md.GetMethodSpecification(h).DecodeSignature(np, null)); }
        for (int i = 1; i <= md.GetTableRowCount(TableIndex.StandAloneSig); i++)
        {
            var h = MetadataTokens.StandaloneSignatureHandle(i); var ss = md.GetStandaloneSignature(h);
            Try("standalone sig " + i, () => { if (ss.GetKind() == StandaloneSignatureKind.LocalVariables) ss.DecodeLocalSignature(np, null); else ss.DecodeMethodSignature(np, null); });
        }
        foreach (var h in md.FieldDefinitions) { var f = md.GetFieldDefinition(h); Try("field " + md.GetString(f.Name), () => { f.DecodeSignature(np, null); var mi = f.GetMarshallingDescriptor(); if (!mi.IsNil) md.GetBlobBytes(mi); }); }
        foreach (var h in md.CustomAttributes)
        {
            var ca = md.GetCustomAttribute(h);
            Try("attribute on " + MetadataTokens.GetToken(ca.Parent).ToString("x8"), () =>
            {
                if (ca.Constructor.Kind == HandleKind.MemberReference) md.GetMemberReference((MemberReferenceHandle)ca.Constructor).DecodeMethodSignature(np, null);
                else md.GetMethodDefinition((MethodDefinitionHandle)ca.Constructor).DecodeSignature(np, null);
                var br = md.GetBlobReader(ca.Value); if (br.Length > 0 && br.ReadUInt16() != 1) throw new BadImageFormatException("attribute blob prolog");
            });
        }
        for (int i = 1; i <= md.GetTableRowCount(TableIndex.MethodImpl); i++)
        {
            var mi = md.GetMethodImplementation(MetadataTokens.MethodImplementationHandle(i));
            Try("methodimpl " + i, () => { foreach (var x in new[] { mi.MethodBody, mi.MethodDeclaration }) if (x.Kind == HandleKind.MemberReference) md.GetMemberReference((MemberReferenceHandle)x).DecodeMethodSignature(np, null); else md.GetMethodDefinition((MethodDefinitionHandle)x).DecodeSignature(np, null); });
        }
        foreach (var th in md.TypeDefinitions)
        {
            var td = md.GetTypeDefinition(th); string tn = md.GetString(td.Namespace) + "." + md.GetString(td.Name);
            foreach (var mh in td.GetMethods())
            {
                var m = md.GetMethodDefinition(mh); string mn = tn + "::" + md.GetString(m.Name);
                try
                {
                    m.DecodeSignature(np, null);
                    foreach (var ph in m.GetParameters())
                    {
                        var pa = md.GetParameter(ph);
                        if ((pa.Attributes & System.Reflection.ParameterAttributes.HasFieldMarshal) != 0 && pa.GetMarshallingDescriptor().IsNil) throw new BadImageFormatException("parameter " + pa.SequenceNumber + " is marked as marshalled but has no descriptor");
                    }
                    if (m.RelativeVirtualAddress == 0) continue;
                    var body = pe.GetMethodBody(m.RelativeVirtualAddress);
                    if (!body.LocalSignature.IsNil) md.GetStandaloneSignature(body.LocalSignature).DecodeLocalSignature(np, null);
                    foreach (var er in body.ExceptionRegions) { if (er.TryOffset + er.TryLength > body.Size || er.HandlerOffset + er.HandlerLength > body.Size) throw new BadImageFormatException("exception region past the body"); }
                    var il = body.GetILReader();
                    // every branch must land on an instruction: a jump into the middle of one (or past the end) is what a
                    // rewrite that drops an instruction a branch still names leaves behind, and the compiler's feature
                    // switch pass reads past its arrays on it
                    var starts = new HashSet<int>(); var targets = new List<int>();
                    while (il.RemainingBytes > 0)
                    {
                        starts.Add(il.Offset);
                        int op = il.ReadByte(); if (op == 0xFE) op = 0xFE00 | il.ReadByte();
                        switch (op)
                        {
                            case 0x29: { var h = MetadataTokens.EntityHandle(il.ReadInt32()); md.GetStandaloneSignature((StandaloneSignatureHandle)h).DecodeMethodSignature(np, null); break; }   // calli
                            case 0x45: { int n = il.ReadInt32(); int[] d = new int[n]; for (int k = 0; k < n; k++) d[k] = il.ReadInt32(); foreach (var x in d) targets.Add(il.Offset + x); break; }   // switch
                            case >= 0x2B and <= 0x37: case 0xDE: { int d = il.ReadSByte(); targets.Add(il.Offset + d); break; }
                            case >= 0x38 and <= 0x44: case 0xDD: { int d = il.ReadInt32(); targets.Add(il.Offset + d); break; }
                            default: il.Offset += OperandSize(op); break;
                        }
                    }
                    foreach (var t in targets) if (!starts.Contains(t)) throw new BadImageFormatException($"branch to IL_{t:x4}, not an instruction");
                    foreach (var er in body.ExceptionRegions)
                        foreach (var o in new[] { er.TryOffset, er.TryOffset + er.TryLength, er.HandlerOffset, er.HandlerOffset + er.HandlerLength })
                            if (o != body.Size && !starts.Contains(o)) Console.WriteLine($"netfix: note {Path.GetFileName(path)} {mn}: exception region edge IL_{o:x4} is not an instruction start (size {body.Size}, nearest {starts.Where(x => x < o).DefaultIfEmpty(0).Max():x4})");
                }
                catch (Exception e) when (e is BadImageFormatException || e is InvalidCastException || e is ArgumentException)
                { if (bad++ < 20) Console.WriteLine($"netfix: BROKEN {Path.GetFileName(path)} {mn}: {e.Message}"); }
            }
        }
        return bad;
    }

    static int OperandSize(int op)
    {
        if (op >= 0xFE00) return op switch { 0xFE09 or 0xFE0A or 0xFE0B or 0xFE0C or 0xFE0D or 0xFE0E => 2, 0xFE06 or 0xFE07 or 0xFE15 or 0xFE16 or 0xFE1C => 4, 0xFE12 or 0xFE19 => 1, _ => 0 };
        if (op == 0x0E || op == 0x0F || op == 0x10 || op == 0x11 || op == 0x12 || op == 0x13 || op == 0x1F || (op >= 0x2B && op <= 0x37) || op == 0xDE) return 1;
        if (op == 0x20 || op == 0x22 || (op >= 0x27 && op <= 0x28) || (op >= 0x38 && op <= 0x44) || op == 0x6F || op == 0x70 || op == 0x71 || op == 0x72 || op == 0x73 || op == 0x74 || op == 0x75 || op == 0x79 || (op >= 0x7B && op <= 0x81) || op == 0x8C || op == 0x8D || op == 0x8F || (op >= 0xA3 && op <= 0xA5) || op == 0xC2 || op == 0xC6 || op == 0xD0 || op == 0xDD) return 4;
        if (op == 0x21 || op == 0x23) return 8;
        return 0;
    }
}
