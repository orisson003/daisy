// The Framework's classic menus (Menu, MenuItem, MainMenu, ContextMenu), dropped from WinForms after .NET Framework.
// They are Win32 menus, as they were: each Menu owns an HMENU from DAISY's Windows layer, a main menu goes on its form
// with SetMenu (the Mac menu bar), a context menu opens with TrackPopupMenuEx. Form.Menu, Control.ContextMenu and
// NotifyIcon.ContextMenu are kept here per object; a NativeWindow on the window delivers WM_COMMAND, WM_INITMENUPOPUP
// (Popup, so a program can check and enable items just before they show) and WM_CONTEXTMENU, and a message filter
// gives menu shortcuts (Ctrl+S ...) to the active form's menu before the focused control sees the key.
using System.Collections;
using System.Collections.Generic;
using System.ComponentModel;
using System.Drawing;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using DAISY.Compat;

namespace System.Windows.Forms
{
    public enum MenuMerge { Add = 0, Replace = 1, MergeItems = 2, Remove = 3 }

    static class MenuApi
    {
        public const uint MF_GRAYED = 1, MF_CHECKED = 8, MF_POPUP = 0x10, MF_MENUBARBREAK = 0x20, MF_MENUBREAK = 0x40,
            MF_SEPARATOR = 0x800, MF_BYPOSITION = 0x400, TPM_RIGHTBUTTON = 2, TPM_RETURNCMD = 0x100;
        [DllImport("user32.dll")] public static extern IntPtr CreateMenu();
        [DllImport("user32.dll")] public static extern IntPtr CreatePopupMenu();
        [DllImport("user32.dll")] public static extern bool DestroyMenu(IntPtr h);
        [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern bool AppendMenuW(IntPtr h, uint f, IntPtr id, string s);
        [DllImport("user32.dll")] public static extern bool RemoveMenu(IntPtr h, uint pos, uint f);
        [DllImport("user32.dll")] public static extern int GetMenuItemCount(IntPtr h);
        [DllImport("user32.dll")] public static extern bool SetMenu(IntPtr w, IntPtr m);
        [DllImport("user32.dll")] public static extern bool DrawMenuBar(IntPtr w);
        [DllImport("user32.dll")] public static extern bool SetMenuDefaultItem(IntPtr h, uint item, uint byPos);
        [DllImport("user32.dll")] public static extern int TrackPopupMenuEx(IntPtr h, uint f, int x, int y, IntPtr w, IntPtr p);
    }

    [ToolboxItemFilter("System.Windows.Forms")]
    [ListBindable(false)]
    public abstract class Menu : Component
    {
        public const int FindHandle = 0;
        public const int FindShortcut = 1;
        internal readonly List<MenuItem> items = new List<MenuItem>();
        internal IntPtr handle;
        MenuItemCollection _coll;

        protected Menu(MenuItem[] items) { if (items != null) MenuItems.AddRange(items); }

        internal virtual bool IsBar => false;
        internal virtual IntPtr CreateHandle() => MenuApi.CreatePopupMenu();
        public IntPtr Handle { get { if (handle == IntPtr.Zero) { handle = CreateHandle(); Sync(); } return handle; } }
        public virtual bool IsParent => items.Count > 0;
        public MenuItem MdiListItem
        {
            get
            {
                foreach (var i in items) { if (i.MdiList) return i; var m = i.MdiListItem; if (m != null) return m; }
                return null;
            }
        }
        public string Name { get; set; }
        [Bindable(true)] public object Tag { get; set; }
        public MenuItemCollection MenuItems => _coll ??= new MenuItemCollection(this);

        // The HMENU is refilled in place: a menu the Mac is showing keeps its handle (WM_INITMENUPOPUP refills it then)
        internal void Sync()
        {
            if (handle == IntPtr.Zero) return;
            for (int n = MenuApi.GetMenuItemCount(handle); n > 0; n--) MenuApi.RemoveMenu(handle, 0, MenuApi.MF_BYPOSITION);
            int pos = 0, def = -1;
            foreach (var i in items)
            {
                if (!i.Visible) continue;
                if (i.Text == "-") { MenuApi.AppendMenuW(handle, MenuApi.MF_SEPARATOR, IntPtr.Zero, null); pos++; continue; }
                uint f = i.Flags;
                if (i.IsParent) { IntPtr h = i.Handle; i.Sync(); MenuApi.AppendMenuW(handle, f | MenuApi.MF_POPUP, h, i.Caption); }
                else MenuApi.AppendMenuW(handle, f, (IntPtr)i.id, i.Caption);
                if (i.DefaultItem) def = pos;
                pos++;
            }
            if (def >= 0) MenuApi.SetMenuDefaultItem(handle, (uint)def, 1);
        }

        internal virtual void Changed() { if (handle != IntPtr.Zero) Sync(); }

        public MenuItem FindMenuItem(int type, IntPtr value)
        {
            foreach (var i in items)
            {
                if (type == FindHandle ? i.handle == value : (IntPtr)(int)i.Shortcut == value) return i;
                var r = i.FindMenuItem(type, value); if (r != null) return r;
            }
            return null;
        }

        public ContextMenu GetContextMenu() { Menu m = this; while (m is MenuItem mi && mi.parent != null) m = mi.parent; return m as ContextMenu; }
        public MainMenu GetMainMenu() { Menu m = this; while (m is MenuItem mi && mi.parent != null) m = mi.parent; return m as MainMenu; }

        protected internal virtual bool ProcessCmdKey(ref Message msg, Keys keyData)
        {
            var i = FindMenuItem(FindShortcut, (IntPtr)(int)keyData);
            if (i == null || !i.Enabled) return false;
            for (Menu p = i.parent; p is MenuItem pm; p = pm.parent) if (!pm.Enabled) return false;
            i.PerformClick(); return true;
        }

        protected internal void CloneMenu(Menu menuSrc)
        {
            if (menuSrc == null) throw new ArgumentNullException(nameof(menuSrc));
            MenuItems.Clear();
            foreach (var i in menuSrc.items) MenuItems.Add(i.CloneMenu());
        }

        public virtual void MergeMenu(Menu menuSrc)
        {
            if (menuSrc == null) throw new ArgumentNullException(nameof(menuSrc));
            if (menuSrc == this) throw new ArgumentException("A menu cannot be merged with itself.", nameof(menuSrc));
            foreach (var src in menuSrc.items)
            {
                if (src.MergeType == MenuMerge.Remove) continue;
                MenuItem same = null;
                foreach (var i in items) if (i.MergeOrder == src.MergeOrder && i.Text == src.Text) { same = i; break; }
                if (same != null && src.MergeType == MenuMerge.Replace) { int k = items.IndexOf(same); MenuItems.RemoveAt(k); MenuItems.Add(k, src.CloneMenu()); continue; }
                if (same != null && src.MergeType == MenuMerge.MergeItems) { same.MergeMenu(src); continue; }
                int at = items.Count;
                for (int k = 0; k < items.Count; k++) if (items[k].MergeOrder > src.MergeOrder) { at = k; break; }
                MenuItems.Add(at, src.CloneMenu());
            }
        }

        protected override void Dispose(bool disposing)
        {
            if (disposing)
            {
                foreach (var i in items.ToArray()) i.Dispose();
                items.Clear();
                if (handle != IntPtr.Zero && !(this is MenuItem mi && mi.parent != null)) MenuApi.DestroyMenu(handle);
                handle = IntPtr.Zero;
            }
            base.Dispose(disposing);
        }

        public override string ToString() => base.ToString() + ", Items.Count: " + items.Count;

        [ListBindable(false)]
        public class MenuItemCollection : IList
        {
            readonly Menu _owner;
            public MenuItemCollection(Menu owner) { _owner = owner; }
            public virtual MenuItem this[int index] => _owner.items[index];
            public virtual MenuItem this[string key] { get { int i = IndexOfKey(key); return i >= 0 ? _owner.items[i] : null; } }
            object IList.this[int index] { get => this[index]; set => throw new NotSupportedException(); }
            public int Count => _owner.items.Count;
            public bool IsReadOnly => false;
            bool IList.IsFixedSize => false;
            object ICollection.SyncRoot => this;
            bool ICollection.IsSynchronized => false;

            public virtual MenuItem Add(string caption) { var m = new MenuItem(caption); Add(m); return m; }
            public virtual MenuItem Add(string caption, EventHandler onClick) { var m = new MenuItem(caption, onClick); Add(m); return m; }
            public virtual MenuItem Add(string caption, MenuItem[] items) { var m = new MenuItem(caption, items); Add(m); return m; }
            public virtual int Add(MenuItem item) => Add(_owner.items.Count, item);
            public virtual int Add(int index, MenuItem item)
            {
                if (item == null) throw new ArgumentNullException(nameof(item));
                for (Menu p = _owner; p is MenuItem pm; p = pm.parent) if (p == item) throw new ArgumentException("A menu item cannot be added to itself.");
                if (item.parent != null) { if (item.parent == _owner && item.Index < index) index--; item.parent.MenuItems.Remove(item); }
                if (index < 0 || index > _owner.items.Count) throw new ArgumentOutOfRangeException(nameof(index));
                _owner.items.Insert(index, item); item.parent = _owner; _owner.Changed(); return index;
            }
            public virtual void AddRange(MenuItem[] items) { if (items == null) throw new ArgumentNullException(nameof(items)); foreach (var i in items) Add(i); }
            int IList.Add(object value) => Add((MenuItem)value);
            public bool Contains(MenuItem value) => _owner.items.Contains(value);
            bool IList.Contains(object value) => value is MenuItem m && Contains(m);
            public virtual bool ContainsKey(string key) => IndexOfKey(key) >= 0;
            public MenuItem[] Find(string key, bool searchAllChildren)
            {
                var r = new List<MenuItem>(); void Walk(Menu m) { foreach (var i in m.items) { if (string.Equals(i.Name, key, StringComparison.OrdinalIgnoreCase)) r.Add(i); if (searchAllChildren) Walk(i); } }
                Walk(_owner); return r.ToArray();
            }
            public int IndexOf(MenuItem value) => _owner.items.IndexOf(value);
            int IList.IndexOf(object value) => value is MenuItem m ? IndexOf(m) : -1;
            public virtual int IndexOfKey(string key)
            {
                if (string.IsNullOrEmpty(key)) return -1;
                for (int i = 0; i < _owner.items.Count; i++) if (string.Equals(_owner.items[i].Name, key, StringComparison.OrdinalIgnoreCase)) return i;
                return -1;
            }
            void IList.Insert(int index, object value) => Add(index, (MenuItem)value);
            public virtual void Clear() { foreach (var i in _owner.items) i.parent = null; _owner.items.Clear(); _owner.Changed(); }
            public void CopyTo(Array dest, int index) => ((ICollection)_owner.items).CopyTo(dest, index);
            public IEnumerator GetEnumerator() => _owner.items.ToArray().GetEnumerator();
            public virtual void RemoveAt(int index) { var i = _owner.items[index]; _owner.items.RemoveAt(index); i.parent = null; _owner.Changed(); }
            public virtual void RemoveByKey(string key) { int i = IndexOfKey(key); if (i >= 0) RemoveAt(i); }
            public virtual void Remove(MenuItem item) { int i = _owner.items.IndexOf(item); if (i >= 0) RemoveAt(i); }
            void IList.Remove(object value) { if (value is MenuItem m) Remove(m); }
        }
    }

    [ToolboxItem(false)]
    [DesignTimeVisible(false)]
    [DefaultEvent(nameof(Click))]
    [DefaultProperty(nameof(Text))]
    public class MenuItem : Menu
    {
        static int s_next = 0x100;   // WM_COMMAND ids; below 0x100 is left to the program's own dialogs
        static readonly Dictionary<int, WeakReference<MenuItem>> s_byId = new Dictionary<int, WeakReference<MenuItem>>();
        internal readonly int id;
        internal Menu parent;
        string _text = "";
        Shortcut _shortcut = Shortcut.None;
        bool _showShortcut = true, _checked, _radio, _enabled = true, _visible = true, _default, _ownerDraw, _barBreak, _break, _mdiList;
        MenuMerge _mergeType = MenuMerge.Add; int _mergeOrder;

        public MenuItem() : this(MenuMerge.Add, 0, Shortcut.None, null, null, null, null, null) { }
        public MenuItem(string text) : this(MenuMerge.Add, 0, Shortcut.None, text, null, null, null, null) { }
        public MenuItem(string text, EventHandler onClick) : this(MenuMerge.Add, 0, Shortcut.None, text, onClick, null, null, null) { }
        public MenuItem(string text, EventHandler onClick, Shortcut shortcut) : this(MenuMerge.Add, 0, shortcut, text, onClick, null, null, null) { }
        public MenuItem(string text, MenuItem[] items) : this(MenuMerge.Add, 0, Shortcut.None, text, null, null, null, items) { }
        public MenuItem(MenuMerge mergeType, int mergeOrder, Shortcut shortcut, string text, EventHandler onClick, EventHandler onPopup, EventHandler onSelect, MenuItem[] items) : base(items)
        {
            lock (s_byId) { id = s_next++; if (s_next > 0xffff) s_next = 0x100; s_byId[id] = new WeakReference<MenuItem>(this); }
            _mergeType = mergeType; _mergeOrder = mergeOrder; _shortcut = shortcut; _text = text ?? "";
            if (onClick != null) Click += onClick;
            if (onPopup != null) Popup += onPopup;
            if (onSelect != null) Select += onSelect;
        }

        internal static MenuItem ById(int id) { lock (s_byId) return s_byId.TryGetValue(id, out var w) && w.TryGetTarget(out var m) ? m : null; }

        public event EventHandler Click;
        public event EventHandler Popup;
        public event EventHandler Select;
        public event DrawItemEventHandler DrawItem;
        public event MeasureItemEventHandler MeasureItem;

        void Set<T>(ref T f, T v) { if (!EqualityComparer<T>.Default.Equals(f, v)) { f = v; parent?.Changed(); } }
        [Localizable(true)] public string Text { get => _text; set => Set(ref _text, value ?? ""); }
        [Localizable(true)] public Shortcut Shortcut { get => _shortcut; set => Set(ref _shortcut, value); }
        [DefaultValue(true), Localizable(true)] public bool ShowShortcut { get => _showShortcut; set => Set(ref _showShortcut, value); }
        [DefaultValue(false)] public bool Checked { get => _checked; set => Set(ref _checked, value); }
        [DefaultValue(false)] public bool RadioCheck { get => _radio; set => Set(ref _radio, value); }
        [DefaultValue(true), Localizable(true)] public bool Enabled { get => _enabled; set => Set(ref _enabled, value); }
        [DefaultValue(true), Localizable(true)] public bool Visible { get => _visible; set => Set(ref _visible, value); }
        [DefaultValue(false)] public bool DefaultItem { get => _default; set => Set(ref _default, value); }
        [DefaultValue(false)] public bool OwnerDraw { get => _ownerDraw; set => Set(ref _ownerDraw, value); }
        [DefaultValue(false)] public bool BarBreak { get => _barBreak; set => Set(ref _barBreak, value); }
        [DefaultValue(false)] public bool Break { get => _break; set => Set(ref _break, value); }
        [DefaultValue(false)] public bool MdiList { get => _mdiList; set => Set(ref _mdiList, value); }
        [DefaultValue(MenuMerge.Add)] public MenuMerge MergeType { get => _mergeType; set => _mergeType = value; }
        [DefaultValue(0)] public int MergeOrder { get => _mergeOrder; set => _mergeOrder = value; }
        [Browsable(false)] public Menu Parent => parent;
        [Browsable(false)] public override bool IsParent => base.IsParent;
        [Browsable(false)] public int MenuID => id;
        [Browsable(false)]
        public int Index
        {
            get => parent?.items.IndexOf(this) ?? -1;
            set { if (parent != null && value != Index) { var p = parent; p.MenuItems.Remove(this); p.MenuItems.Add(Math.Min(value, p.items.Count), this); } }
        }
        [Browsable(false)]
        public char Mnemonic
        {
            get { int k = _text.IndexOf('&'); while (k >= 0 && k + 1 < _text.Length && _text[k + 1] == '&') k = _text.IndexOf('&', k + 2); return k >= 0 && k + 1 < _text.Length ? char.ToUpper(_text[k + 1]) : '\0'; }
        }

        internal uint Flags => (_enabled ? 0 : MenuApi.MF_GRAYED) | (_checked ? MenuApi.MF_CHECKED : 0) | (_barBreak ? MenuApi.MF_MENUBARBREAK : 0) | (_break ? MenuApi.MF_MENUBREAK : 0);
        internal string Caption => _showShortcut && _shortcut != Shortcut.None ? _text + "\t" + TypeDescriptor.GetConverter(typeof(Keys)).ConvertToString((Keys)(int)_shortcut) : _text;

        protected virtual void OnClick(EventArgs e) => Click?.Invoke(this, e);
        protected virtual void OnPopup(EventArgs e) => Popup?.Invoke(this, e);
        protected virtual void OnSelect(EventArgs e) => Select?.Invoke(this, e);
        protected virtual void OnInitMenuPopup(EventArgs e) => OnPopup(e);
        protected virtual void OnDrawItem(DrawItemEventArgs e) => DrawItem?.Invoke(this, e);
        protected virtual void OnMeasureItem(MeasureItemEventArgs e) => MeasureItem?.Invoke(this, e);
        internal void RaisePopup() => OnInitMenuPopup(EventArgs.Empty);
        public void PerformClick() => OnClick(EventArgs.Empty);
        public virtual void PerformSelect() => OnSelect(EventArgs.Empty);

        public virtual MenuItem CloneMenu() { var m = new MenuItem(); m.CloneMenu(this); return m; }
        protected void CloneMenu(MenuItem itemSrc)
        {
            base.CloneMenu(itemSrc);
            _text = itemSrc._text; _shortcut = itemSrc._shortcut; _showShortcut = itemSrc._showShortcut; _checked = itemSrc._checked;
            _radio = itemSrc._radio; _enabled = itemSrc._enabled; _visible = itemSrc._visible; _default = itemSrc._default;
            _ownerDraw = itemSrc._ownerDraw; _barBreak = itemSrc._barBreak; _break = itemSrc._break; _mdiList = itemSrc._mdiList;
            _mergeType = itemSrc._mergeType; _mergeOrder = itemSrc._mergeOrder; Name = itemSrc.Name; Tag = itemSrc.Tag;
            Click += itemSrc.Click; Popup += itemSrc.Popup; Select += itemSrc.Select; DrawItem += itemSrc.DrawItem; MeasureItem += itemSrc.MeasureItem;
        }
        public virtual MenuItem MergeMenu() { var m = CloneMenu(); return m; }
        public void MergeMenu(MenuItem itemSrc) => base.MergeMenu(itemSrc);

        protected override void Dispose(bool disposing)
        {
            if (disposing) { parent?.MenuItems.Remove(this); lock (s_byId) s_byId.Remove(id); }
            base.Dispose(disposing);
        }
        public override string ToString() => base.ToString() + ", Text: " + _text;
    }

    [ToolboxItemFilter("System.Windows.Forms.MainMenu")]
    public class MainMenu : Menu
    {
        internal Form form;
        public MainMenu() : base(null) { }
        public MainMenu(IContainer container) : this() { container?.Add(this); }
        public MainMenu(MenuItem[] items) : base(items) { }
        internal override bool IsBar => true;
        internal override IntPtr CreateHandle() => MenuApi.CreateMenu();
        public event EventHandler Collapse;
        protected internal virtual void OnCollapse(EventArgs e) => Collapse?.Invoke(this, e);
        [Localizable(true), AmbientValue(RightToLeft.Inherit)] public virtual RightToLeft RightToLeft { get; set; } = RightToLeft.Inherit;
        public Form GetForm() => form;
        internal override void Changed() { base.Changed(); if (form != null && form.IsHandleCreated) MenuApi.DrawMenuBar(form.Handle); }
        public virtual MainMenu CloneMenu() { var m = new MainMenu(); m.CloneMenu(this); return m; }
        public override string ToString() => base.ToString() + (form != null ? ", GetForm: " + form : "");
        protected override void Dispose(bool disposing) { if (disposing && form != null) FormCompat.set_Menu(form, null); base.Dispose(disposing); }
    }

    [DefaultEvent(nameof(Popup))]
    public class ContextMenu : Menu
    {
        public ContextMenu() : base(null) { }
        public ContextMenu(MenuItem[] menuItems) : base(menuItems) { }
        public ContextMenu(IContainer container) : this() { container?.Add(this); }
        public event EventHandler Popup;
        public event EventHandler Collapse;
        [Browsable(false)] public Control SourceControl { get; private set; }
        [Localizable(true), DefaultValue(RightToLeft.No)] public virtual RightToLeft RightToLeft { get; set; } = RightToLeft.No;
        protected internal virtual void OnPopup(EventArgs e) => Popup?.Invoke(this, e);
        protected internal virtual void OnCollapse(EventArgs e) => Collapse?.Invoke(this, e);
        public void Show(Control control, Point pos) => Show(control, pos, LeftRightAlignment.Right);
        public void Show(Control control, Point pos, LeftRightAlignment alignment)
        {
            if (control == null) throw new ArgumentNullException(nameof(control));
            Point s = control.PointToScreen(pos);
            ShowAt(control, control.Handle, s.X, s.Y);
        }
        // TPM_RETURNCMD: the item comes back directly, so the window need not route a WM_COMMAND for it
        internal void ShowAt(Control source, IntPtr owner, int x, int y)
        {
            SourceControl = source;
            OnPopup(EventArgs.Empty);
            IntPtr h = Handle; Sync();
            int r = MenuApi.TrackPopupMenuEx(h, MenuApi.TPM_RIGHTBUTTON | MenuApi.TPM_RETURNCMD, x, y, owner, IntPtr.Zero);
            OnCollapse(EventArgs.Empty);
            if (r != 0) MenuItem.ById(r)?.PerformClick();
        }
        protected internal virtual bool ProcessCmdKey(ref Message msg, Keys keyData, Control control) { SourceControl = control; return ProcessCmdKey(ref msg, keyData); }
    }

    // Per window: the menus a Framework program gave it, and the window hook that serves them
    sealed class MenuHost : NativeWindow, IMessageFilter
    {
        static readonly ConditionalWeakTable<Control, MenuHost> s_hosts = new ConditionalWeakTable<Control, MenuHost>();
        static bool s_filter;
        readonly Control _c;
        internal MainMenu main;
        internal ContextMenu context;

        MenuHost(Control c)
        {
            _c = c;
            c.HandleCreated += (s, e) => Attach();
            c.HandleDestroyed += (s, e) => ReleaseHandle();
            if (c.IsHandleCreated) Attach();
            if (!s_filter) { s_filter = true; Application.AddMessageFilter(this); }
        }
        internal static MenuHost For(Control c) => s_hosts.GetValue(c, k => new MenuHost(k));
        internal static MenuHost Find(Control c) => c != null && s_hosts.TryGetValue(c, out var h) ? h : null;

        void Attach()
        {
            if (Handle != IntPtr.Zero) ReleaseHandle();
            AssignHandle(_c.Handle);
            if (main != null) { MenuApi.SetMenu(_c.Handle, main.Handle); main.Sync(); MenuApi.DrawMenuBar(_c.Handle); }
        }
        internal void SetMain(MainMenu m)
        {
            main = m;
            if (_c.IsHandleCreated) { MenuApi.SetMenu(_c.Handle, m?.Handle ?? IntPtr.Zero); m?.Sync(); MenuApi.DrawMenuBar(_c.Handle); }
        }

        static Menu ByHandle(Menu m, IntPtr h) { if (m == null) return null; if (m.handle == h) return m; foreach (var i in m.items) { var r = ByHandle(i, h); if (r != null) return r; } return null; }

        protected override void WndProc(ref Message m)
        {
            switch (m.Msg)
            {
                case 0x111:   // WM_COMMAND from a menu: HIWORD 0, no control
                    if (((long)m.WParam >> 16 & 0xffff) == 0 && m.LParam == IntPtr.Zero)
                    {
                        var i = MenuItem.ById((int)((long)m.WParam & 0xffff));
                        if (i != null) { i.PerformClick(); return; }
                    }
                    break;
                case 0x117:   // WM_INITMENUPOPUP: Popup, then the menu is refilled with what the handler set
                    {
                        var t = ByHandle(main, m.WParam) ?? ByHandle(context, m.WParam);
                        if (t is MenuItem mi) mi.RaisePopup();
                        t?.Sync();
                        break;
                    }
                case 0x11f:   // WM_MENUSELECT
                    {
                        var i = MenuItem.ById((int)((long)m.WParam & 0xffff));
                        i?.PerformSelect();
                        break;
                    }
                case 0x7b:    // WM_CONTEXTMENU: a ContextMenuStrip, if the program set one, is WinForms' own
                    if (context != null && _c.ContextMenuStrip == null)
                    {
                        long lp = (long)m.LParam; int x = (short)(lp & 0xffff), y = (short)(lp >> 16 & 0xffff);
                        if (lp == -1) { var p = _c.PointToScreen(new Point(_c.Width / 2, _c.Height / 2)); x = p.X; y = p.Y; }
                        context.ShowAt(_c, _c.Handle, x, y);
                        return;
                    }
                    break;
            }
            base.WndProc(ref m);
        }

        // menu shortcuts: the focused control's ContextMenu, then its form's main menu, as Control.ProcessCmdKey did
        public bool PreFilterMessage(ref Message m)
        {
            if (m.Msg != 0x100 && m.Msg != 0x104) return false;   // WM_KEYDOWN, WM_SYSKEYDOWN
            Keys k = (Keys)(int)((long)m.WParam & 0xffff) | Control.ModifierKeys;
            for (Control c = Control.FromChildHandle(m.HWnd); c != null; c = c.Parent)
            {
                var h = Find(c);
                if (h?.context != null && h.context.ProcessCmdKey(ref m, k, c)) return true;
                if (h?.main != null && h.main.ProcessCmdKey(ref m, k)) return true;
            }
            return false;
        }
    }

    [Redirect("System.Windows.Forms.Form")]
    public static class FormCompat
    {
        public static MainMenu get_Menu(Form f) => MenuHost.Find(f)?.main;
        public static void set_Menu(Form f, MainMenu m)
        {
            var h = MenuHost.For(f);
            if (h.main == m) return;
            if (h.main != null) h.main.form = null;
            if (m?.form != null && m.form != f) set_Menu(m.form, null);
            if (m != null) m.form = f;
            h.SetMain(m);
        }
        public static MainMenu get_MergedMenu(Form f) => get_Menu(f);
    }

    [Redirect("System.Windows.Forms.Control")]
    public static class ControlCompat
    {
        public static ContextMenu get_ContextMenu(Control c) => MenuHost.Find(c)?.context;
        public static void set_ContextMenu(Control c, ContextMenu m) => MenuHost.For(c).context = m;
    }

    // a tray icon's menu: NotifyIcon has no window of its own here, so the menu opens on a right click at the cursor
    [Redirect("System.Windows.Forms.NotifyIcon")]
    public static class NotifyIconCompat
    {
        static readonly ConditionalWeakTable<NotifyIcon, ContextMenu> s_menus = new ConditionalWeakTable<NotifyIcon, ContextMenu>();
        public static ContextMenu get_ContextMenu(NotifyIcon n) => s_menus.TryGetValue(n, out var m) ? m : null;
        public static void set_ContextMenu(NotifyIcon n, ContextMenu m)
        {
            bool first = !s_menus.TryGetValue(n, out _);
            s_menus.AddOrUpdate(n, m);
            if (first) n.MouseUp += (s, e) =>
            {
                if (e.Button != MouseButtons.Right || !s_menus.TryGetValue(n, out var cm) || cm == null) return;
                var owner = Form.ActiveForm ?? (Application.OpenForms.Count > 0 ? Application.OpenForms[0] : null);
                if (owner != null) { var p = Cursor.Position; cm.ShowAt(null, owner.Handle, p.X, p.Y); }
            };
        }
    }
}
