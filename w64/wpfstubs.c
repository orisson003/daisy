/* The parts of WPF's native side that a Mac answers with "not here": Windows-version checks and window wrappers
   (presentationnative_cor3), UI Automation (uiautomationcore), the Text Services Framework (msctf) and the pen and
   touch driver (penimc_cor3).

   Each answer is the one Windows gives when the service is absent, so WPF takes its own fallback path instead of
   failing: no automation client listening (WPF builds no automation peers), no text services (TextServicesLoader
   reports none), no pen (StylusLogic is off by the AppContext switch daisynet sets; these exports refuse in case a
   program turns it back on). The version checks agree with what kernel32's RtlGetVersion reports: Windows 10 build
   19045, a workstation.

   UiaClientsAreListening, UiaHostProviderFromHwnd, UiaRaiseAutomationEvent, UiaRaiseAutomationPropertyChangedEvent,
   UiaReturnRawElementProvider, UiaLookupId, UiaDisconnectProvider, UiaRaiseNotificationEvent,
   UiaRaiseStructureChangedEvent and UiaGetReservedNotSupportedValue are in gap.c and gap2.c already. */
#ifndef DAISY_W32
#include <stdint.h>
#include <stddef.h>
#include "w64.h"

#define E_NOTIMPL_ 0x80004001u
#define E_FAIL_ 0x80004005u

/* ---------------------------------------------------------------- presentationnative_cor3: Windows version.
   Managed side: `static extern bool IsWindows10OrGreater()`, a 4-byte BOOL */
#define VER(n, v) W64(presentationnative_cor3, n, int32_t, void) { return v; }
VER(IsWindowsXPOrGreater, 1) VER(IsWindowsXPSP1OrGreater, 1) VER(IsWindowsXPSP2OrGreater, 1) VER(IsWindowsXPSP3OrGreater, 1)
VER(IsWindowsVistaOrGreater, 1) VER(IsWindowsVistaSP1OrGreater, 1) VER(IsWindowsVistaSP2OrGreater, 1)
VER(IsWindows7OrGreater, 1) VER(IsWindows7SP1OrGreater, 1) VER(IsWindows8OrGreater, 1) VER(IsWindows8Point1OrGreater, 1)
VER(IsWindows10OrGreater, 1) VER(IsWindows10TH1OrGreater, 1) VER(IsWindows10TH2OrGreater, 1) VER(IsWindows10RS1OrGreater, 1)
VER(IsWindows10RS2OrGreater, 1) VER(IsWindows10RS3OrGreater, 1) VER(IsWindows10RS4OrGreater, 1) VER(IsWindows10RS5OrGreater, 1)
VER(IsWindowsServer, 0)

/* ---------------------------------------------------------------- presentationnative_cor3: window wrappers.
   PresentationNative wraps these user32 calls for the UI Automation client side; each is the user32 function of the
   same name, reached through the layer's own table so whichever source defines it answers. GetWindowTextWrapper is
   declared CharSet.Auto, which is ANSI (UTF-8 here) on a Mac target, so it is GetWindowTextA; FindWindowExWrapper is
   declared CharSet.Unicode */
void *w64_native_fn(const char *, const char *);
#define U32(nm) w64_native_fn("user32.dll", nm)
#define FWD(ret, wnm, unm, n, P, A) W64(presentationnative_cor3, wnm, ret, PXU P) { \
    WINAPI64 ret (*f)P = U32(unm); if (!f) return (ret)0; return GCALL(ret, f, n, PXU A); }
#define PXU(...) __VA_ARGS__
FWD(int32_t, EnableWindowWrapper, "EnableWindow", 2, (void *h, int32_t e), (h, e))
FWD(int32_t, GetWindowLongWrapper, "GetWindowLongW", 2, (void *h, int32_t i), (h, i))
FWD(intptr_t, GetWindowLongPtrWrapper, "GetWindowLongPtrW", 2, (void *h, int32_t i), (h, i))
FWD(int32_t, SetWindowLongWrapper, "SetWindowLongW", 3, (void *h, int32_t i, int32_t v), (h, i, v))
FWD(intptr_t, SetWindowLongPtrWrapper, "SetWindowLongPtrW", 3, (void *h, int32_t i, intptr_t v), (h, i, v))
FWD(void *, GetParentWrapper, "GetParent", 1, (void *h), (h))
FWD(void *, GetWindowWrapper, "GetWindow", 2, (void *h, int32_t c), (h, c))
FWD(void *, GetAncestorWrapper, "GetAncestor", 2, (void *h, int32_t flags), (h, flags))
FWD(void *, SetFocusWrapper, "SetFocus", 1, (void *h), (h))
FWD(void *, FindWindowExWrapper, "FindWindowExW", 4, (void *p, void *after, const uint16_t *cls, const uint16_t *name), (p, after, cls, name))
FWD(int32_t, GetWindowTextWrapper, "GetWindowTextA", 3, (void *h, char *b, int32_t n), (h, b, n))
FWD(int32_t, GetWindowTextLengthWrapper, "GetWindowTextLengthW", 1, (void *h), (h))
FWD(int32_t, MapWindowPointsWrapper, "MapWindowPoints", 4, (void *from, void *to, void *pts, int32_t n), (from, to, pts, n))
FWD(int32_t, SetScrollPosWrapper, "SetScrollPos", 4, (void *h, int32_t bar, int32_t pos, int32_t redraw), (h, bar, pos, redraw))
FWD(int32_t, GetMenuBarInfoWrapper, "GetMenuBarInfo", 4, (void *h, int32_t obj, uint32_t item, void *mbi), (h, obj, item, mbi))
W64(presentationnative_cor3, GlobalDeleteAtomWrapper, uint16_t, uint16_t a) {
    WINAPI64 uint16_t (*f)(uint16_t) = w64_native_fn("kernel32.dll", "GlobalDeleteAtom"); return f ? GCALL(uint16_t, f, 1, a) : a;
}

/* ---------------------------------------------------------------- uiautomationcore: the rest, for when a client listens.
   A node, pattern or text range is never handed out, so every call that needs one fails with E_NOTIMPL and clears
   its out-parameter where it has one; HRESULT.Check turns that into an exception the caller names */
W64(uiautomationcore, UiaHasServerSideProvider, int32_t, void *h) { return 0; }
W64(uiautomationcore, UiaRaiseAsyncContentLoadedEvent, uint32_t, void *p, int32_t s, double pct) { return 0; }
W64(uiautomationcore, UiaRaiseActiveTextPositionChangedEvent, uint32_t, void *p, void *r) { return 0; }
W64(uiautomationcore, UiaGetPropertyValue, uint32_t, void *n, int32_t id, void *v) { return E_NOTIMPL_; }
W64(uiautomationcore, UiaGetPatternProvider, uint32_t, void *n, int32_t id, void **o) { if (o) *o = 0; return E_NOTIMPL_; }
W64(uiautomationcore, UiaSetFocus, uint32_t, void *n) { return E_NOTIMPL_; }
W64(uiautomationcore, UiaNodeFromHandle, uint32_t, void *h, void **o) { if (o) *o = 0; return E_NOTIMPL_; }
W64(uiautomationcore, UiaNodeFromProvider, uint32_t, void *p, void **o) { if (o) *o = 0; return E_NOTIMPL_; }
W64(uiautomationcore, UiaGetRootNode, uint32_t, void **o) { if (o) *o = 0; return E_NOTIMPL_; }
W64(uiautomationcore, UiaNodeRelease, int32_t, void *n) { return 1; }
W64(uiautomationcore, UiaPatternRelease, int32_t, void *n) { return 1; }
W64(uiautomationcore, UiaTextRangeRelease, int32_t, void *n) { return 1; }
W64(uiautomationcore, UiaRemoveEvent, uint32_t, void *e) { return E_NOTIMPL_; }
W64(uiautomationcore, UiaEventAddWindow, uint32_t, void *e, void *h) { return E_NOTIMPL_; }
W64(uiautomationcore, UiaEventRemoveWindow, uint32_t, void *e, void *h) { return E_NOTIMPL_; }
W64(uiautomationcore, UiaRegisterProviderCallback, void, void *cb) { }
/* the pattern and text-range calls all take a pattern or range handle this layer never gave out */
#define NOPAT(n) W64(uiautomationcore, n, uint32_t, void) { return E_NOTIMPL_; }
NOPAT(DockPattern_SetDockPosition) NOPAT(ExpandCollapsePattern_Collapse) NOPAT(ExpandCollapsePattern_Expand)
NOPAT(GridPattern_GetItem) NOPAT(InvokePattern_Invoke) NOPAT(ItemContainerPattern_FindItemByProperty)
NOPAT(MultipleViewPattern_SetCurrentView) NOPAT(RangeValuePattern_SetValue) NOPAT(ScrollItemPattern_ScrollIntoView)
NOPAT(ScrollPattern_Scroll) NOPAT(ScrollPattern_SetScrollPercent) NOPAT(SelectionItemPattern_AddToSelection)
NOPAT(SelectionItemPattern_RemoveFromSelection) NOPAT(SelectionItemPattern_Select) NOPAT(SynchronizedInputPattern_Cancel)
NOPAT(SynchronizedInputPattern_StartListening) NOPAT(TextPattern_RangeFromChild) NOPAT(TextPattern_RangeFromPoint)
NOPAT(TextPattern_get_DocumentRange) NOPAT(TextPattern_get_SupportedTextSelection) NOPAT(TextRange_AddToSelection)
NOPAT(TextRange_Clone) NOPAT(TextRange_Compare) NOPAT(TextRange_CompareEndpoints) NOPAT(TextRange_ExpandToEnclosingUnit)
NOPAT(TextRange_FindAttribute) NOPAT(TextRange_GetAttributeValue) NOPAT(TextRange_GetEnclosingElement) NOPAT(TextRange_Move)
NOPAT(TextRange_MoveEndpointByRange) NOPAT(TextRange_MoveEndpointByUnit) NOPAT(TextRange_RemoveFromSelection)
NOPAT(TextRange_ScrollIntoView) NOPAT(TextRange_Select) NOPAT(TogglePattern_Toggle) NOPAT(TransformPattern_Move)
NOPAT(TransformPattern_Resize) NOPAT(TransformPattern_Rotate) NOPAT(VirtualizedItemPattern_Realize) NOPAT(WindowPattern_Close)
NOPAT(WindowPattern_SetWindowVisualState) NOPAT(WindowPattern_WaitForInputIdle)

/* ---------------------------------------------------------------- msctf: no Text Services Framework */
#define NOTSF(n) W64(msctf, n, uint32_t, void **o) { if (o) *o = 0; return E_FAIL_; }
NOTSF(TF_CreateThreadMgr) NOTSF(TF_CreateInputProcessorProfiles) NOTSF(TF_CreateDisplayAttributeMgr) NOTSF(TF_CreateCategoryMgr)

/* ---------------------------------------------------------------- penimc_cor3: no pen.
   RegisterDllForSxSCOM's 0 makes PenImcRcw throw PenImcSxSRegistrationFailed: a program that re-enables stylus
   support fails by name, not later inside a pen thread */
W64(penimc_cor3, RegisterDllForSxSCOM, void *, void) { return 0; }
W64(penimc_cor3, SetDisablePenImcBoundsCheckProtection, void, int32_t v) { }
W64(penimc_cor3, CreateResetEvent, int32_t, void **h) { if (h) *h = 0; return 0; }
W64(penimc_cor3, DestroyResetEvent, int32_t, void *h) { return 0; }
W64(penimc_cor3, RaiseResetEvent, int32_t, void *h) { return 0; }
W64(penimc_cor3, GetPenEvent, int32_t, void) { return 0; }
W64(penimc_cor3, GetPenEventMultiple, int32_t, void) { return 0; }
W64(penimc_cor3, GetLastSystemEventData, int32_t, void) { return 0; }
W64(penimc_cor3, LockWispObjectFromGit, int32_t, uint32_t k) { return 0; }
W64(penimc_cor3, UnlockWispObjectFromGit, int32_t, uint32_t k) { return 0; }
/* ink serialization (ISF) compression: refused, so ink saves fail by name */
W64(penimc_cor3, IsfCompressPropertyData, uint32_t, void) { return E_NOTIMPL_; }
W64(penimc_cor3, IsfDecompressPropertyData, uint32_t, void) { return E_NOTIMPL_; }
W64(penimc_cor3, IsfCompressPacketData, uint32_t, void) { return E_NOTIMPL_; }
W64(penimc_cor3, IsfDecompressPacketData, uint32_t, void) { return E_NOTIMPL_; }
W64(penimc_cor3, IsfLoadCompressor, void *, void) { return 0; }
W64(penimc_cor3, IsfReleaseCompressor, void, void *h) { }
#endif
