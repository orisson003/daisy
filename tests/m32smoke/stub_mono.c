/* stub_mono.c -> mono-2.0-bdwgc.dll: not Mono, only its name. The 32-bit runtime turns on the real thread stop a
   collector needs when a module of this name is loaded (runtime/k32_core.c real_suspend); thr32 imports it for that. */
__declspec(dllexport) int mono_stub_present(void) { return 1; }
