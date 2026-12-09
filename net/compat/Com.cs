using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace DAISY.Compat
{
    // COM for compiled programs. .NET's built-in COM interop (runtime-made wrappers in both directions) is not part of
    // a program compiled ahead of time. netfix (net/fix/Com.cs) writes, at build time, the code the runtime would have
    // made: for every COM interface a program declares ([ComImport, Guid]) a caller half (an implementation of the
    // interface that calls the COM object's vtable, used through IDynamicInterfaceCastable) and a callee half (a
    // vtable of native entry points that call the managed object). These are the runtime parts they stand on.

    // Managed objects seen from native code: {vtable, handle}. One identity object per managed object answers
    // IUnknown; each other interface is a tear-off with the vtable netfix registered for its IID.
    public static unsafe class ComCcw
    {
        const int E_NOINTERFACE = unchecked((int)0x80004002), E_NOTIMPL = unchecked((int)0x80004001), Stubs = 256;
        internal static readonly Guid IUnknown = new Guid("00000000-0000-0000-C000-000000000046");
        static readonly ConcurrentDictionary<object, IntPtr> Live = new ConcurrentDictionary<object, IntPtr>(ReferenceEqualityComparer.Instance);
        static readonly ConcurrentDictionary<(IntPtr, Guid), IntPtr> Tear = new ConcurrentDictionary<(IntPtr, Guid), IntPtr>();
        static readonly ConcurrentDictionary<Guid, IntPtr> Vtables = new ConcurrentDictionary<Guid, IntPtr>();
        static IntPtr* s_unk;
        static readonly object Lock = new object();
        internal static IntPtr QIFn => (IntPtr)(delegate* unmanaged<IntPtr, Guid*, IntPtr*, int>)&QueryInterface;

        struct Box { public IntPtr Vtbl; public IntPtr Handle; public int Refs; public IntPtr Identity; public Guid Iid; }

        static IntPtr* UnkVtbl() { if (s_unk == null) s_unk = (IntPtr*)NewVtbl(Stubs, 3); return s_unk; }

        // a vtable: IUnknown's three, then E_NOTIMPL in every slot netfix does not fill (IDispatch's four included)
        public static IntPtr NewVtbl(int slots, int fixedSlots)
        {
            var v = (IntPtr*)NativeMemory.AllocZeroed((nuint)(Math.Max(slots, 3) * sizeof(IntPtr)));
            v[0] = QIFn;
            v[1] = (IntPtr)(delegate* unmanaged<IntPtr, uint>)&AddRef;
            v[2] = (IntPtr)(delegate* unmanaged<IntPtr, uint>)&Release;
            for (int i = 3; i < slots; i++) v[i] = (IntPtr)(delegate* unmanaged<IntPtr, int>)&NotImpl;
            return (IntPtr)v;
        }

        public static void Register(string iid, IntPtr vtbl) => Vtables[new Guid(iid)] = vtbl;

        public static IntPtr For(object o)
        {
            if (o == null) return IntPtr.Zero;
            if (o is ComObject co) { Marshal.AddRef(co.Unk); return co.Unk; }
            lock (Lock)
            {
                if (Live.TryGetValue(o, out var p)) { Ref(p); return p; }
                var b = (Box*)NativeMemory.AllocZeroed((nuint)sizeof(Box));
                b->Vtbl = (IntPtr)UnkVtbl(); b->Handle = GCHandle.ToIntPtr(GCHandle.Alloc(o)); b->Refs = 1; b->Identity = (IntPtr)b; b->Iid = IUnknown;
                Live[o] = (IntPtr)b;
                return (IntPtr)b;
            }
        }

        // the interface pointer for iid, +1 reference; zero when the object does not implement it
        public static IntPtr For(object o, Guid iid)
        {
            if (o == null) return IntPtr.Zero;
            if (o is ComObject co) return co.Get(iid, addRef: true);
            var id = For(o); IntPtr r = Query(id, iid); Release0(id); return r;
        }

        static IntPtr Query(IntPtr self, Guid iid)
        {
            var b = (Box*)self; var id = (Box*)b->Identity;
            if (iid == IUnknown) { Ref((IntPtr)id); return (IntPtr)id; }
            if (b->Iid == iid) { Ref(self); return self; }
            var o = GCHandle.FromIntPtr(id->Handle).Target;
            if (o == null || !Implements(o, iid)) return IntPtr.Zero;
            lock (Lock)
            {
                if (Tear.TryGetValue(((IntPtr)id, iid), out var t)) { Ref(t); return t; }
                var n = (Box*)NativeMemory.AllocZeroed((nuint)sizeof(Box));
                n->Vtbl = Vtables.TryGetValue(iid, out var v) ? v : (IntPtr)UnkVtbl(); n->Handle = GCHandle.ToIntPtr(GCHandle.Alloc(o)); n->Refs = 1; n->Identity = (IntPtr)id; n->Iid = iid;
                Ref((IntPtr)id); Tear[((IntPtr)id, iid)] = (IntPtr)n;
                return (IntPtr)n;
            }
        }

        public static bool Implements(object o, Guid iid)
        {
            if (iid == IUnknown) return true;
            foreach (var t in o.GetType().GetInterfaces())
                if (t.IsImport && t.GUID == iid) return true;
            return false;
        }

        // the managed object behind a pointer netfix's callee half receives
        public static object Target(IntPtr self) => GCHandle.FromIntPtr(((Box*)self)->Handle).Target;

        public static int HResult(Exception e) => e.HResult != 0 ? e.HResult : unchecked((int)0x80004005);

        [UnmanagedCallersOnly]
        static int QueryInterface(IntPtr self, Guid* iid, IntPtr* ppv)
        {
            if (ppv == null) return unchecked((int)0x80004003);
            *ppv = Query(self, *iid);
            return *ppv == IntPtr.Zero ? E_NOINTERFACE : 0;
        }

        [UnmanagedCallersOnly] static uint AddRef(IntPtr self) => (uint)System.Threading.Interlocked.Increment(ref ((Box*)self)->Refs);
        [UnmanagedCallersOnly] static uint Release(IntPtr self) => Release0(self);

        static uint Release0(IntPtr self)
        {
            var b = (Box*)self; int n = System.Threading.Interlocked.Decrement(ref b->Refs);
            if (n == 0)
                lock (Lock)
                {
                    var h = GCHandle.FromIntPtr(b->Handle);
                    if (b->Identity == self) { if (h.Target != null) Live.TryRemove(h.Target, out _); }
                    else { Tear.TryRemove((b->Identity, b->Iid), out _); Release0(b->Identity); }
                    h.Free(); NativeMemory.Free(b);
                }
            return (uint)n;
        }

        [UnmanagedCallersOnly] static int NotImpl(IntPtr self) => E_NOTIMPL;

        static void Ref(IntPtr p) => System.Threading.Interlocked.Increment(ref ((Box*)p)->Refs);
    }

    // A native COM object seen from managed code. Casts to the program's COM interfaces go through
    // IDynamicInterfaceCastable to netfix's caller half for that interface, which calls the vtable.
    public sealed unsafe class ComObject : IDynamicInterfaceCastable
    {
        internal IntPtr Unk;
        readonly ConcurrentDictionary<Guid, IntPtr> _qi = new ConcurrentDictionary<Guid, IntPtr>();
        internal ComObject(IntPtr unk) { Unk = unk; }
        ~ComObject() { Free(); }
        internal void Free()
        {
            foreach (var p in _qi.Values) if (p != IntPtr.Zero) Marshal.Release(p);
            _qi.Clear();
            if (Unk != IntPtr.Zero) { ComRcw.Forget(Unk); Marshal.Release(Unk); Unk = IntPtr.Zero; }
        }

        internal IntPtr Get(Guid iid, bool addRef)
        {
            if (Unk == IntPtr.Zero) throw new InvalidComObjectException("COM object that has been separated from its underlying RCW cannot be used.");
            if (!_qi.TryGetValue(iid, out var p))
            {
                var q = ComRcw.QI(Unk, iid);
                p = _qi.GetOrAdd(iid, q);
                if (p != q && q != IntPtr.Zero) Marshal.Release(q);
            }
            if (p != IntPtr.Zero && addRef) Marshal.AddRef(p);
            return p;
        }

        bool IDynamicInterfaceCastable.IsInterfaceImplemented(RuntimeTypeHandle h, bool throwIfNotImplemented)
        {
            bool known = ComRcw.Impl.TryGetValue(h, out var e);
            if (known && Get(e.Iid, false) != IntPtr.Zero) return true;
            if (throwIfNotImplemented) throw new InvalidCastException("No such interface supported (" + (known ? e.Iid.ToString("B") : Type.GetTypeFromHandle(h)?.FullName) + ")");
            return false;
        }

        RuntimeTypeHandle IDynamicInterfaceCastable.GetInterfaceImplementation(RuntimeTypeHandle h) => ComRcw.Impl[h].Impl;
    }

    public static unsafe class ComRcw
    {
        internal static readonly ConcurrentDictionary<RuntimeTypeHandle, (Guid Iid, RuntimeTypeHandle Impl)> Impl = new ConcurrentDictionary<RuntimeTypeHandle, (Guid, RuntimeTypeHandle)>();
        static readonly ConcurrentDictionary<IntPtr, WeakReference<ComObject>> Wrappers = new ConcurrentDictionary<IntPtr, WeakReference<ComObject>>();

        [DllImport("ole32.dll")] static extern int CoCreateInstance(Guid* clsid, IntPtr outer, uint ctx, Guid* iid, IntPtr* ppv);

        // netfix's module initializer: interface -> its caller half
        public static void Register(RuntimeTypeHandle iface, RuntimeTypeHandle impl, string iid) => Impl[iface] = (new Guid(iid), impl);

        internal static IntPtr QI(IntPtr p, Guid iid)
        {
            IntPtr o = IntPtr.Zero;
            int hr = ((delegate* unmanaged<IntPtr, Guid*, IntPtr*, int>)(*(IntPtr**)p)[0])(p, &iid, &o);
            return hr < 0 ? IntPtr.Zero : o;
        }

        // new ComClass(): the program's [ComImport, Guid] class
        public static object Create(string clsid) => CreateClsid(new Guid(clsid));
        public static object CreateClsid(Guid clsid)
        {
            Guid unk = ComCcw.IUnknown; IntPtr p = IntPtr.Zero;
            int hr = CoCreateInstance(&clsid, IntPtr.Zero, 1 | 4 | 16, &unk, &p);   // in-process, local server, remote
            if (hr < 0 || p == IntPtr.Zero)
                throw new COMException($"Retrieving the COM class factory for component with CLSID {clsid:B} failed due to the following error: {hr:x8}.", hr);
            return Own(p);
        }

        // a pointer handed to the program with its reference (an out parameter, a return value)
        public static object Own(IntPtr p)
        {
            if (p == IntPtr.Zero) return null;
            if ((*(IntPtr**)p)[0] == ComCcw.QIFn) { var m = ComCcw.Target(p); Marshal.Release(p); return m; }   // a managed object handed out and back
            IntPtr unk = QI(p, ComCcw.IUnknown); if (unk == IntPtr.Zero) { unk = p; Marshal.AddRef(unk); }
            Marshal.Release(p);
            if (Wrappers.TryGetValue(unk, out var w) && w.TryGetTarget(out var o)) { Marshal.Release(unk); return o; }
            o = new ComObject(unk); Wrappers[unk] = new WeakReference<ComObject>(o);
            return o;
        }

        // a pointer the program only borrows (Marshal.GetObjectForIUnknown, an in parameter of a callback)
        public static object Borrow(IntPtr p) { if (p == IntPtr.Zero) return null; Marshal.AddRef(p); return Own(p); }

        internal static void Forget(IntPtr unk) => Wrappers.TryRemove(unk, out _);

        // the interface pointer for this call (no reference added: the wrapper holds it)
        public static IntPtr Ptr(object self, string iid)
        {
            if (self is ComObject co) { var p = co.Get(new Guid(iid), false); if (p == IntPtr.Zero) throw new InvalidCastException("No such interface supported (" + iid + ")"); return p; }
            throw new InvalidCastException("not a COM object");
        }

        // an object passed to native code, +1 reference (released after the call)
        public static IntPtr ToNative(object o, string iid) => o == null ? IntPtr.Zero : ComCcw.For(o, new Guid(iid));
        public static void Rel(IntPtr p) { if (p != IntPtr.Zero) Marshal.Release(p); }

        public static void Check(int hr) { if (hr < 0) throw Marshal.GetExceptionForHR(hr) ?? new COMException(null, hr); }

        // strings: 0 BSTR, 1 LPWStr (CoTaskMem), 2 LPStr (CoTaskMem)
        public static IntPtr StrIn(string s, int kind) => s == null ? IntPtr.Zero : kind == 0 ? Marshal.StringToBSTR(s) : kind == 1 ? Marshal.StringToCoTaskMemUni(s) : Marshal.StringToCoTaskMemAnsi(s);
        public static string StrOut(IntPtr p, int kind) => p == IntPtr.Zero ? null : kind == 0 ? Marshal.PtrToStringBSTR(p) : kind == 1 ? Marshal.PtrToStringUni(p) : Marshal.PtrToStringAnsi(p);
        public static void StrFree(IntPtr p, int kind) { if (p == IntPtr.Zero) return; if (kind == 0) Marshal.FreeBSTR(p); else Marshal.FreeCoTaskMem(p); }
        public static IntPtr SbIn(StringBuilder b)
        {
            if (b == null) return IntPtr.Zero;
            int cap = Math.Max(b.Capacity, b.Length) + 1; var p = Marshal.AllocCoTaskMem(cap * 2); var s = b.ToString();
            fixed (char* c = s) Buffer.MemoryCopy(c, (void*)p, cap * 2, s.Length * 2);
            ((char*)p)[s.Length] = '\0'; return p;
        }
        public static void SbOut(StringBuilder b, IntPtr p) { if (b == null || p == IntPtr.Zero) return; b.Clear(); b.Append(Marshal.PtrToStringUni(p)); Marshal.FreeCoTaskMem(p); }
        public static IntPtr Pin(object a, out IntPtr handle)
        {
            if (a == null) { handle = IntPtr.Zero; return IntPtr.Zero; }
            var h = GCHandle.Alloc(a, GCHandleType.Pinned); handle = GCHandle.ToIntPtr(h); return ((Array)a).Length == 0 ? IntPtr.Zero : h.AddrOfPinnedObject();
        }
        public static void Unpin(IntPtr handle) { if (handle != IntPtr.Zero) GCHandle.FromIntPtr(handle).Free(); }
        public static Exception Unsupported(string what) => new NotSupportedException("DAISY: a COM call with " + what + " is not supported");

        public static int Release(object o) { if (o is ComObject co) { co.Free(); GC.SuppressFinalize(co); } return 0; }
        public static bool IsComObject(object o) => o is ComObject;
    }
}
