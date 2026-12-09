// LinkCheck: every reference the compiler will follow, resolved once, before the compiler runs.
//
// The ahead-of-time compiler stops at the first type, method, field or assembly it cannot find, so a program with
// many gaps took one full compile per gap. This reads the final set (each rewritten assembly, else the one shipped)
// and resolves every assembly, type, method and field reference in it, the way the compiler will, and writes the
// whole list in one pass.
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;

static class LinkCheck
{
    public static int Run(Dictionary<string, string> paths, string outd, IEnumerable<string> mine, string report)
    {
        var final = new Dictionary<string, string>(paths, StringComparer.OrdinalIgnoreCase);
        foreach (var f in Directory.GetFiles(outd, "*.dll").Concat(Directory.GetFiles(outd, "*.exe")))
            final[Path.GetFileNameWithoutExtension(f)] = f;
        using var res = new Resolver(final);
        var gaps = new SortedDictionary<string, SortedSet<string>>();   // what is missing -> who names it
        void Gap(string what, string who) { if (!gaps.TryGetValue(what, out var s)) gaps[what] = s = new SortedSet<string>(); s.Add(who); }
        foreach (var m in mine)
        {
            var name = Path.GetFileNameWithoutExtension(m);
            var ad = res.Load(name);
            if (ad == null) continue;
            var mod = ad.MainModule;
            // an assembly reference only matters if a type still names it (the compiler loads assemblies on demand)
            var named = new HashSet<string>(mod.GetTypeReferences().Select(t => t.Scope?.Name ?? ""), StringComparer.OrdinalIgnoreCase);
            foreach (var ar in mod.AssemblyReferences)
                if (named.Contains(ar.Name) && res.Load(ar.Name) == null) Gap($"assembly {ar.Name}", name);
            foreach (var tr in mod.GetTypeReferences())
                if (Try(() => tr.Resolve()) == null) Gap($"type [{tr.Scope?.Name}]{tr.FullName}", name);
            foreach (var mr in mod.GetMemberReferences())
            {
                if (mr.DeclaringType is ArrayType) continue;   // Get/Set/Address of an array: the runtime makes them
                IMemberDefinition d = mr switch { MethodReference x => Try(() => x.Resolve()), FieldReference x => Try(() => x.Resolve()), _ => null };
                if (d == null) Gap($"{(mr is FieldReference ? "field" : "method")} [{mr.DeclaringType.Scope?.Name}]{mr.FullName}", name);
            }
        }
        using (var w = new StreamWriter(report))
            foreach (var (what, who) in gaps) w.WriteLine($"{what}    <- {string.Join(", ", who)}");
        var kinds = gaps.Keys.GroupBy(k => k.Split(' ')[0]).Select(g => $"{g.Count()} {g.Key}");
        Console.WriteLine($"netfix: linkcheck {gaps.Count} references that do not resolve ({string.Join(", ", kinds)}) -> {report}");
        foreach (var what in gaps.Keys.Take(15)) Console.WriteLine($"netfix: linkcheck gap {what}");
        return gaps.Count;
    }

    static T Try<T>(Func<T> f) where T : class
    {
        try { return f(); } catch (Exception e) when (e is AssemblyResolutionException || e is ResolutionException || e is InvalidOperationException) { return null; }
    }
}
