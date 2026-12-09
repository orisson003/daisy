// The WinForms clipboard without built-in COM. WinForms puts data on the clipboard through OleSetClipboard with a COM
// IDataObject, which a compiled program cannot marshal (MarshalDirectiveException: KeePass could not copy a password).
// Here text and images go through user32's own clipboard functions (DAISY's are the Mac pasteboard: text as text, an
// image as PNG and TIFF, so any Mac program can paste what this one copied and the other way round); other data stays
// in this process, as it would be read back by the same program.
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using DAISY.Compat;

namespace System.Windows.Forms
{
    [Redirect("System.Windows.Forms.Clipboard", Always = true)]
    public static class ClipboardCompat
    {
        const uint CF_UNICODETEXT = 13;
        [DllImport("user32.dll")] static extern bool OpenClipboard(IntPtr w);
        [DllImport("user32.dll")] static extern bool CloseClipboard();
        [DllImport("user32.dll")] static extern bool EmptyClipboard();
        [DllImport("user32.dll")] static extern IntPtr SetClipboardData(uint f, IntPtr h);
        [DllImport("user32.dll")] static extern IntPtr GetClipboardData(uint f);
        [DllImport("user32.dll")] static extern bool IsClipboardFormatAvailable(uint f);
        [DllImport("kernel32.dll")] static extern IntPtr GlobalAlloc(uint fl, UIntPtr n);
        [DllImport("kernel32.dll")] static extern IntPtr GlobalLock(IntPtr h);
        [DllImport("kernel32.dll")] static extern bool GlobalUnlock(IntPtr h);
        [DllImport("kernel32.dll")] static extern UIntPtr GlobalSize(IntPtr h);
        [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern uint RegisterClipboardFormatW(string name);
        const string PngFormat = "PNG";   // the registered format Greenshot, Office and browsers use for PNG bytes
        static readonly Dictionary<string, object> s_local = new Dictionary<string, object>();
        static bool IsText(string f) => f == DataFormats.UnicodeText || f == DataFormats.Text || f == DataFormats.StringFormat || f == DataFormats.OemText;

        static void PutText(string s) => Put(s, null);
        // the text and the image's PNG bytes, together in one clipboard generation (either may be null)
        static void Put(string s, byte[] png)
        {
            if (!OpenClipboard(IntPtr.Zero)) throw new ExternalException("Requested Clipboard operation did not succeed.");
            try
            {
                EmptyClipboard();
                if (s != null)
                {
                    IntPtr h = GlobalAlloc(2, (UIntPtr)(uint)((s.Length + 1) * 2)), p = GlobalLock(h);
                    Marshal.Copy(s.ToCharArray(), 0, p, s.Length); Marshal.WriteInt16(p, s.Length * 2, 0); GlobalUnlock(h);
                    SetClipboardData(CF_UNICODETEXT, h);
                }
                if (png != null && png.Length > 0)
                {
                    IntPtr h = GlobalAlloc(2, (UIntPtr)(uint)png.Length), p = GlobalLock(h);
                    Marshal.Copy(png, 0, p, png.Length); GlobalUnlock(h);
                    SetClipboardData(RegisterClipboardFormatW(PngFormat), h);
                }
            }
            finally { CloseClipboard(); }
        }
        // PNG bytes of whatever image the data holds: a "PNG" stream or bytes as the program wrote them, else an Image
        // (DataFormats.Bitmap, System.Drawing.Bitmap) encoded here
        static byte[] PngOf(object v)
        {
            switch (v)
            {
                case byte[] b: return b;
                case System.IO.MemoryStream ms: return ms.ToArray();
                case System.IO.Stream st: { var o = new System.IO.MemoryStream(); long at = st.CanSeek ? st.Position : 0; if (st.CanSeek) st.Position = 0; st.CopyTo(o); if (st.CanSeek) st.Position = at; return o.ToArray(); }
                case System.Drawing.Image im: { var o = new System.IO.MemoryStream(); im.Save(o, System.Drawing.Imaging.ImageFormat.Png); return o.ToArray(); }
            }
            return null;
        }
        static byte[] TakePng()
        {
            uint f = RegisterClipboardFormatW(PngFormat);
            if (!IsClipboardFormatAvailable(f) || !OpenClipboard(IntPtr.Zero)) return null;
            try
            {
                IntPtr h = GetClipboardData(f); if (h == IntPtr.Zero) return null;
                int n = (int)(ulong)GlobalSize(h); IntPtr p = GlobalLock(h); if (p == IntPtr.Zero || n <= 0) return null;
                try { var b = new byte[n]; Marshal.Copy(p, b, 0, n); return b; } finally { GlobalUnlock(h); }
            }
            finally { CloseClipboard(); }
        }
        static System.Drawing.Image ImageOf(byte[] png) => png == null ? null : new System.Drawing.Bitmap(new System.IO.MemoryStream(png));
        static string TakeText()
        {
            if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(IntPtr.Zero)) return null;
            try { IntPtr h = GetClipboardData(CF_UNICODETEXT); if (h == IntPtr.Zero) return null; IntPtr p = GlobalLock(h); try { return Marshal.PtrToStringUni(p); } finally { GlobalUnlock(h); } }
            finally { CloseClipboard(); }
        }

        public static void SetText(string text) { if (string.IsNullOrEmpty(text)) throw new ArgumentNullException(nameof(text)); s_local.Clear(); PutText(text); }
        public static void SetText(string text, TextDataFormat format) => SetText(text);
        public static string GetText() => TakeText() ?? "";
        public static string GetText(TextDataFormat format) => GetText();
        public static bool ContainsText() => IsClipboardFormatAvailable(CF_UNICODETEXT);
        public static bool ContainsText(TextDataFormat format) => ContainsText();
        public static void Clear() { s_local.Clear(); PutText(null); }

        public static void SetDataObject(object data) => SetDataObject(data, false);
        public static void SetDataObject(object data, bool copy) => SetDataObject(data, copy, 10, 100);
        public static void SetDataObject(object data, bool copy, int retryTimes, int retryDelay)
        {
            if (data == null) throw new ArgumentNullException(nameof(data));
            s_local.Clear(); string text = data as string;
            byte[] png = null;
            if (data is IDataObject d)
            {
                foreach (var f in d.GetFormats()) { var v = d.GetData(f); if (v != null) s_local[f] = v; }
                text = (d.GetData(DataFormats.UnicodeText) ?? d.GetData(DataFormats.Text)) as string;
                foreach (var f in new[] { PngFormat, DataFormats.Bitmap, typeof(System.Drawing.Bitmap).FullName })
                    if (png == null && s_local.TryGetValue(f, out var v)) png = PngOf(v);
            }
            else if (data is System.Drawing.Image im) { s_local[DataFormats.Bitmap] = im; png = PngOf(im); }
            else if (text == null) s_local[data.GetType().FullName] = data;
            Put(text, png);
        }
        public static void SetImage(System.Drawing.Image image) { if (image == null) throw new ArgumentNullException(nameof(image)); s_local.Clear(); s_local[DataFormats.Bitmap] = image; Put(null, PngOf(image)); }
        static bool HasLocalImage() => s_local.ContainsKey(DataFormats.Bitmap) || s_local.ContainsKey(PngFormat) || s_local.ContainsKey(typeof(System.Drawing.Bitmap).FullName);
        public static bool ContainsImage() => HasLocalImage() || IsClipboardFormatAvailable(RegisterClipboardFormatW(PngFormat));
        public static System.Drawing.Image GetImage()
        {
            if (s_local.TryGetValue(DataFormats.Bitmap, out var b) && b is System.Drawing.Image li) return li;
            if (s_local.TryGetValue(typeof(System.Drawing.Bitmap).FullName, out var b2) && b2 is System.Drawing.Image li2) return li2;
            if (s_local.TryGetValue(PngFormat, out var p) && PngOf(p) is byte[] lp) return ImageOf(lp);
            return ImageOf(TakePng());
        }
        public static IDataObject GetDataObject()
        {
            var o = new DataObject();
            foreach (var kv in s_local) o.SetData(kv.Key, kv.Value);
            var t = TakeText(); if (t != null) o.SetData(DataFormats.UnicodeText, t);
            // an image another Mac program copied: offered as the program's own clipboard would offer it, a "PNG" stream
            // and a Bitmap
            if (!HasLocalImage() && TakePng() is byte[] png) { o.SetData(PngFormat, false, new System.IO.MemoryStream(png)); o.SetData(DataFormats.Bitmap, ImageOf(png)); }
            return o;
        }
        public static bool ContainsData(string format) => IsText(format) ? ContainsText() : s_local.ContainsKey(format) || ((format == PngFormat || format == DataFormats.Bitmap) && ContainsImage());
        public static object GetData(string format)
        {
            if (IsText(format)) return TakeText();
            if (s_local.TryGetValue(format, out var v)) return v;
            if (format == PngFormat && TakePng() is byte[] png) return new System.IO.MemoryStream(png);
            if (format == DataFormats.Bitmap) return GetImage();
            return null;
        }
        public static void SetData(string format, object data) { if (IsText(format) && data is string s) PutText(s); else s_local[format] = data; }
    }
}
