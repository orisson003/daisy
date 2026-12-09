using System;
using System.Globalization;
namespace GsLike {
    public static class Language {
        // Greenshot.Base.Core.Language.ScanFiles' shape: the lookup inside a catch-all, in a library of the program's
        public static string ScanFiles(string ietf) {
            try { var c = CultureInfo.GetCultureInfoByIetfLanguageTag(ietf); return c.Name + " | " + c.NativeName + (c.NativeName.IndexOf(ietf, StringComparison.InvariantCultureIgnoreCase) >= 0 ? " | details" : ""); }
            catch (Exception e) { return "caught " + e.GetType().Name; }
        }
    }
}
