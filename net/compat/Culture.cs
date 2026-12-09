using System.Globalization;
using DAISY.Compat;

namespace System
{
    // Windows 10 and later answer a well-formed language tag they hold no data for with a made-up culture that carries
    // the tag (LOCALE_CUSTOM_UNSPECIFIED, its native name naming the tag); the Mac's ICU refuses a private-use tag such
    // as "de-x-franconia" and .NET throws CultureNotFoundException. Greenshot ships language files named that way and
    // relies on the Windows answer: a native name that contains the tag tells it to read the name from the file.
    [Redirect("System.Globalization.CultureInfo", Always = true)]
    public static class CultureInfoCompat
    {
        // only this member: netfix matches a redirect by name and parameter count, and GetCultureInfo(string) would
        // also catch GetCultureInfo(int). Not inlined: a stack trace through it then names this frame, which is how a
        // run shows the redirect took (inlined, the caller seemed to call .NET's own method).
        // Windows answers every well-formed tag: one it has data for with that culture, any other with a culture that
        // carries the tag. The answer is found without throwing: a program's catch-all around this call (Greenshot's
        // ScanFiles) hides nothing then, and a trace of thrown exceptions stays quiet.
        [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
        public static CultureInfo GetCultureInfoByIetfLanguageTag(string name)
        {
            if (!WellFormed(name)) return CultureInfo.GetCultureInfoByIetfLanguageTag(name);   // throws, as on Windows
            var known = Known();
            if (known.TryGetValue(name, out var exact)) return CultureInfo.GetCultureInfo(exact);
            // the longest known prefix, one subtag off at a time ("de-x-franconia" -> "de"); none: the invariant culture's
            string b = name;
            while (b.Length > 0 && !known.ContainsKey(b)) { int k = b.LastIndexOf('-'); b = k > 0 ? b.Substring(0, k) : ""; }
            return new TaggedCulture(name, b.Length > 0 ? known[b] : "");
        }

        // a language, then subtags of letters and digits; up to 16 each, not BCP 47's 8: Windows takes Greenshot's
        // "de-x-franconia" (a 9-letter private-use subtag), and .NET there gave plain "de", which hid the file's own name
        static readonly System.Text.RegularExpressions.Regex Tag = new(@"^[A-Za-z]{1,8}(-[A-Za-z0-9]{1,16})*\z");   // \z: .NET's $ also takes a name ending in a newline
        static bool WellFormed(string name) => !string.IsNullOrEmpty(name) && Tag.IsMatch(name);

        static System.Collections.Generic.Dictionary<string, string> known;
        static System.Collections.Generic.Dictionary<string, string> Known()
        {
            var d = known;
            if (d != null) return d;
            d = new System.Collections.Generic.Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            foreach (var c in CultureInfo.GetCultures(CultureTypes.AllCultures))
                if (c.Name.Length > 0) { d[c.Name] = c.Name; if (c.IetfLanguageTag.Length > 0) d.TryAdd(c.IetfLanguageTag, c.Name); }
            return known = d;
        }
    }

    sealed class TaggedCulture : CultureInfo
    {
        readonly string _tag;
        public TaggedCulture(string tag, string known) : base(known, false) { _tag = tag; }
        public override string Name => _tag;
        public override int LCID => 0x1000;   // LOCALE_CUSTOM_UNSPECIFIED
        public override string NativeName => base.NativeName + " (" + _tag + ")";
        public override string EnglishName => base.EnglishName + " (" + _tag + ")";
        public override string DisplayName => base.DisplayName + " (" + _tag + ")";
    }
}
