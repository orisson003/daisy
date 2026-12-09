#!/bin/sh
# tests/linux/build.sh <work folder>: Linux x86-64 programs with no C library, built with clang and ld.lld, turned into
# Mac programs with tools/elf2mac.py, run, and checked (exit status 42, last line "done", no line with BAD):
#   hello   static, fixed-address and static-pie: system calls, brk, mmap, fs:, files, XDG
#   thread  static-pie: clone and clone3 threads with their own TLS, a futex join, lock xadd, fork + wait4
#   xstate  static-pie: fxsave/fxrstor and xsave/xrstor layouts and round trips (glibc's lazy resolver uses them)
#   fscalls static-pie: what GLib/GIO/GTK ask beyond hello (statx, statfs, ftruncate, fchmod, utimensat, renameat2,
#           flock, xattrs, eventfd2, epoll, memfd_create, getresuid, getcpu; inotify and close_range refused quietly)
#   sig     static-pie: SIGSEGV retry (a used and a dead load), SIGFPE skip, kill/tgkill, sigprocmask, sigaltstack, alarm, rt_sigreturn
#   dyn     a dynamic PIE with two shared libraries, linked at build time (versions, init order, TLS, ifunc)
#   hello32 i386, static fixed-address and static-pie: the 32-bit lifter and the i386 layer (int 0x80, gs:, mmap2, stat64)
#   glibc   Debian's hello, C, C++, dlopen, SDL2, SDL2+GL, ALSA/PulseAudio, Vulkan, Xlib, GLX and XCB programs, with Debian's ld.so, libc, libm, libstdc++ and libgcc_s lifted
#           (DAISY_DEBROOT: an unpacked Debian root; without it the section reports UNKNOWN, not PASS)
# plus negative controls: a check that cannot fail proves nothing.
# Needs: clang, ld.lld, a Python with capstone (DAISY_PY). Small: tiny compiles and tiny lifts, one at a time.
set -e
W="${1:?work folder}"; D="$(cd "$(dirname "$0")/../.." && pwd)"; PY="${DAISY_PY:-python3}"
mkdir -p "$W"; W="$(cd "$W" && pwd)"
bash "$D/tools/preflight.sh" "$D" "$W" capstone $( [ -z "${DAISY_PREBUILT:-}" ] && echo lld ) || exit 1   # an absolute, fresh work folder (logs stay in it), bash, disk, capstone; lld unless DAISY_PREBUILT
# DAISY_PREBUILT=1: the Linux programs were compiled on another Mac into this same work folder (an Intel Mac has no
# ld.lld): every compile line is skipped and the rest runs as it is. Builds are for this Mac's processor.
mk() { [ -n "$DAISY_PREBUILT" ] || "$@"; }
HA=x86_64; [ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] && HA=arm64
if [ -z "$DAISY_PREBUILT" ]; then LLD="$(command -v ld.lld)" || { echo "NEED ld.lld"; exit 2; }; fi
CF="-target x86_64-unknown-linux-gnu -O2 -ffreestanding -fno-stack-protector -fno-builtin -nostdlib -fno-asynchronous-unwind-tables"
want="done"; rc=0

run() {   # run <name> <mac program> [args]: the common check
    k="$1"; exe="$2"; shift 2
    set +e; "$exe" "$@" > "$W/out-$k.txt"; st=$?; set -e
    cat "$W/out-$k.txt"; echo "exit $st"
    if [ "$st" != 42 ] || [ "$(tail -1 "$W/out-$k.txt")" != "$want" ] || grep -q BAD "$W/out-$k.txt"; then echo "FAIL $k"; rc=1; else echo "PASS $k"; fi
}

mk clang $CF -fno-pic -c "$D/tests/linux/hello.c" -o "$W/hello-exec.o"
mk "$LLD" -static -o "$W/hello-exec" "$W/hello-exec.o"
for t in hello thread sig xstate fscalls; do
    mk clang $CF -fPIE -c "$D/tests/linux/$t.c" -o "$W/$t-pie.o"
    mk "$LLD" -static -pie --no-dynamic-linker -o "$W/$t-pie" "$W/$t-pie.o"
done
for k in hello-exec hello-pie thread-pie sig-pie xstate-pie fscalls-pie; do
    "$PY" -I -B "$D/tools/elf2mac.py" identify "$W/$k"; echo
    "$PY" -I -B "$D/tools/elf2mac.py" build "$W/$k" "$W/mac-$k" --name "$k" --arch "$HA"
    if [ "$k" = sig-pie ]; then run "$k" "$W/mac-$k/$k"; else run "$k" "$W/mac-$k/$k" first-arg; fi   # sig: an argument = its negative control
done

# negative control for the signal test: the same fault, from a load whose value is never read, with no handler must end the program by SIGSEGV (139)
set +e; "$W/mac-sig-pie/sig-pie" no-handler > "$W/out-sig-neg.txt" 2>&1; st=$?; set -e
if [ "$st" = 139 ] && ! grep -q BAD "$W/out-sig-neg.txt"; then echo "PASS negative control (a fault with no handler kills: exit 139)"
else cat "$W/out-sig-neg.txt"; echo "FAIL negative control (exit $st)"; rc=1; fi

# the build-time linker: the libraries sit in a package folder, as an unpacked .deb would hold them
P="$W/dyn/pkg"; S="$D/tests/linux/dyn"; mkdir -p "$P/usr/lib" "$P/usr/bin"
mk clang $CF -fPIC -c "$S/libb.c" -o "$W/dyn/libb.o"
mk "$LLD" -shared -soname libb.so --version-script "$S/libb.map" -o "$P/usr/lib/libb.so" "$W/dyn/libb.o"
mk clang $CF -fPIC -c "$S/liba.c" -o "$W/dyn/liba.o"
mk "$LLD" -shared -soname liba.so -o "$P/usr/lib/liba.so" "$W/dyn/liba.o" -L"$P/usr/lib" -lb
mk clang $CF -fPIE -c "$S/main.c" -o "$W/dyn/main.o"
# __tls_get_addr is ld.so's; the Linux layer answers it, so the program is linked as if ld.so were there
mk "$LLD" -pie --allow-shlib-undefined --dynamic-linker /lib64/ld-linux-x86-64.so.2 -o "$P/usr/bin/dyntest" "$W/dyn/main.o" -L"$P/usr/lib" -la -lb
"$PY" -I -B "$D/tools/elf2mac.py" identify "$P/usr/bin/dyntest"; echo
"$PY" -I -B "$D/tools/elf2mac.py" build "$P/usr/bin/dyntest" "$W/mac-dyn" --name dyntest --root "$P" --arch "$HA"
run dyn "$W/mac-dyn/dyntest"
# negative control: without libb.so in the package the link must stop and name it
mkdir -p "$W/dyn/nolib/usr/lib" "$W/dyn/nolib/usr/bin"; cp "$P/usr/lib/liba.so" "$W/dyn/nolib/usr/lib/"; cp "$P/usr/bin/dyntest" "$W/dyn/nolib/usr/bin/"
set +e; "$PY" -I -B "$D/tools/elf2mac.py" build "$W/dyn/nolib/usr/bin/dyntest" "$W/mac-nolib" --root "$W/dyn/nolib" --arch "$HA" > "$W/out-nolib.txt" 2>&1; st=$?; set -e
if [ "$st" != 0 ] && grep -q "libb.so (for liba.so)" "$W/out-nolib.txt"; then echo "PASS negative control (a missing library is named: $(tail -1 "$W/out-nolib.txt"))"
else cat "$W/out-nolib.txt"; echo "FAIL negative control (missing library, exit $st)"; rc=1; fi

# glibc (docs/LINUX.md 2a): Debian's own ld.so, libc, libm, libstdc++ and libgcc_s lifted with the program; ld.so
# maps, relocates (lazily, as on Linux) and starts everything at run time. Needs an unpacked Debian root (libc6,
# libstdc++6, libgcc-s1, hello, libsdl2-2.0-0; libc6-dev, libstdc++-14-dev, libgcc-14-dev, linux-libc-dev, libsdl2-dev
# for the compiles) named by DAISY_DEBROOT, given to elf2mac as the userland kit (--kit). Each kit library is lifted
# once into the lift cache (DAISY_LIFT_CACHE, here a folder of the work folder unless set): the first build lifts libc
# whole (a few minutes), every later one reuses it - the second build's time is printed.
G="${DAISY_DEBROOT:-}"
if [ -z "$G" ] || [ ! -e "$G/usr/lib/x86_64-linux-gnu/libc.so.6" ]; then
    echo "UNKNOWN glibc: no Debian root (set DAISY_DEBROOT to an unpacked libc6/libstdc++6/hello root)"
else
    export DAISY_LIFT_CACHE="${DAISY_LIFT_CACHE:-$W/liftcache}"
    GP="$W/glibc/pkg"; mkdir -p "$GP/usr/bin" "$GP/usr/lib" "$W/glibc/sdl/usr/bin" "$W/glibc/empty"
    GF="-target x86_64-linux-gnu --sysroot=$G -fuse-ld=lld -O1"
    mk clang $GF -pthread "$D/tests/linux/glibc/cprog.c" -o "$GP/usr/bin/cprog"
    mk clang++ $GF -pthread "$D/tests/linux/glibc/cxxprog.cpp" -o "$GP/usr/bin/cxxprog"
    mk clang $GF -fPIC -shared "$D/tests/linux/glibc/plug.c" -o "$GP/usr/lib/libplug.so"
    mk clang $GF "$D/tests/linux/glibc/dlprog.c" -o "$GP/usr/bin/dlprog"
    mk clang $GF -I"$G/usr/include/SDL2" -D_REENTRANT "$D/tests/linux/glibc/sdlprog.c" -lSDL2 -o "$W/glibc/sdl/usr/bin/sdlprog"
    mk clang $GF -I"$G/usr/include/SDL2" -D_REENTRANT "$D/tests/linux/glibc/sdlgl.c" -lSDL2 -lGL -lEGL -o "$W/glibc/sdl/usr/bin/sdlgl"
    mkdir -p "$W/glibc/au/usr/bin"
    mk clang $GF "$D/tests/linux/glibc/audioprog.c" -lasound -lpulse-simple -lpulse -lm -o "$W/glibc/au/usr/bin/audioprog"
    mk clang $GF "$D/tests/linux/glibc/vkprog.c" -lvulkan -o "$W/glibc/au/usr/bin/vkprog"
    mkdir -p "$W/glibc/x/usr/bin"
    mk clang $GF "$D/tests/linux/glibc/xlibprog.c" -lX11 -lXext -o "$W/glibc/x/usr/bin/xlibprog"
    mk clang $GF "$D/tests/linux/glibc/glxprog.c" -lX11 -lGL -o "$W/glibc/x/usr/bin/glxprog"
    mk clang $GF "$D/tests/linux/glibc/xcbprog.c" -lxcb -o "$W/glibc/x/usr/bin/xcbprog"
    gbuild() {   # gbuild <name> <elf> <package root>: one build with the kit, its wall time in seconds in $secs
        t0=$(date +%s)
        "$PY" -I -B "$D/tools/elf2mac.py" build "$2" "$W/mac-glibc-$1" --name "$1" --root "$3" --kit "$G" --arch "$HA" > "$W/build-glibc-$1.txt" 2>&1 || { tail -5 "$W/build-glibc-$1.txt"; echo "FAIL glibc $1 build"; rc=1; }
        secs=$(( $(date +%s) - t0 )); grep -E "cache|dlopen:|bridged:" "$W/build-glibc-$1.txt" || true
    }
    # the C program first: it lifts libc and ld.so into the cache
    gbuild cprog "$GP/usr/bin/cprog" "$GP"; first=$secs
    run glibc-cprog "$W/mac-glibc-cprog/cprog" first-arg
    # lazy binding, as Debian's programs are linked: ld.so says "(lazy)" and resolves each PLT slot on its first call
    # through its fxsave resolver; the negative control: with LD_BIND_NOW it must not say so
    set +e; lz=$(LD_DEBUG=reloc "$W/mac-glibc-cprog/cprog" 2>&1 >/dev/null | grep -c "cprog (lazy)"); nz=$(LD_BIND_NOW=1 LD_DEBUG=reloc "$W/mac-glibc-cprog/cprog" 2>&1 >/dev/null | grep -c "(lazy)"); set -e
    if [ "$lz" -ge 1 ] && [ "$nz" = 0 ]; then echo "PASS glibc lazy binding (and LD_BIND_NOW turns it off: negative control)"; else echo "FAIL glibc lazy binding ($lz, $nz)"; rc=1; fi
    # Debian's hello 2.10 as shipped, built second: libc and ld.so come from the cache
    gbuild hello "$G/usr/bin/hello" "$G"
    echo "second glibc build: $secs s (the first, which lifted libc and ld.so: $first s)"
    if grep -q "libc.so.6: lifted code from the cache" "$W/build-glibc-hello.txt"; then echo "PASS lift cache (libc reused)"; else echo "FAIL lift cache"; rc=1; fi
    H="$W/mac-glibc-hello/hello"
    set +e; out=$("$H" 2>&1); st=$?; set -e
    echo "$out"; echo "exit $st"
    if [ "$st" = 0 ] && [ "$out" = "Hello, world!" ]; then echo "PASS glibc hello"; else echo "FAIL glibc hello"; rc=1; fi
    # this build's own text, read from its code: the format "%s (%s) %s" gets an empty VERSION (the string it is given
    # is the NUL that ends another one), then puts(""), and the year is the immediate 0x7e9
    printf '%s\n' "hello (GNU Hello) " "" "Copyright (C) 2025 Free Software Foundation, Inc." \
        "License GPLv3+: GNU GPL version 3 or later <http://gnu.org/licenses/gpl.html>" \
        "This is free software: you are free to change and redistribute it." \
        "There is NO WARRANTY, to the extent permitted by law." > "$W/want-version.txt"
    set +e; "$H" --version > "$W/out-version.txt" 2>&1; st=$?; set -e
    cat "$W/out-version.txt"; echo "exit $st"
    if [ "$st" = 0 ] && cmp -s "$W/out-version.txt" "$W/want-version.txt"; then echo "PASS glibc hello --version"; else echo "FAIL glibc hello --version"; rc=1; fi
    # negative control for the layer: a library outside the build set cannot be mapped (no lifted code for it), so ld.so
    # must report it missing and go on, as Linux does for a missing LD_PRELOAD
    set +e; LD_PRELOAD=libnotinbuild.so.1 "$H" > "$W/out-preload.txt" 2>&1; st=$?; set -e
    if [ "$st" = 0 ] && grep -q "libnotinbuild.so.1' from LD_PRELOAD cannot be preloaded" "$W/out-preload.txt" && grep -qx "Hello, world!" "$W/out-preload.txt"
    then echo "PASS negative control (a library outside the build set is missing to ld.so)"; else cat "$W/out-preload.txt"; echo "FAIL negative control (preload, exit $st)"; rc=1; fi
    # dlopen of a plugin the program names only in its strings (the program also asks for one that is not there)
    gbuild dlprog "$GP/usr/bin/dlprog" "$GP"
    run glibc-dlprog "$W/mac-glibc-dlprog/dlprog" first-arg
    # C++: iostream, std::thread, an exception (libstdc++, libm, libgcc_s lifted into the cache the first time)
    gbuild cxxprog "$GP/usr/bin/cxxprog" "$GP"
    run glibc-cxxprog "$W/mac-glibc-cxxprog/cxxprog" first-arg
    # SDL2 against Debian's libsdl2-dev, answered by the Mac's SDL2 (the FNA kit's, or $DAISY_SDL2, or Homebrew's):
    # renderer pixels, float arguments, an event watch, SDL_Log/SDL_SetError formatted by the program's vsnprintf,
    # the audio callback on SDL's audio thread and a timer on its timer thread (muted)
    export DAISY_AUDIO_MUTE=1
    gbuild sdlprog "$W/glibc/sdl/usr/bin/sdlprog" "$W/glibc/sdl"
    run glibc-sdlprog "$W/mac-glibc-sdlprog/sdlprog"
    # a variadic call (SDL_sscanf) goes to the program's own sscanf with its arguments as they are
    set +e; "$W/mac-glibc-sdlprog/sdlprog" scanf > "$W/out-sdlvar.txt" 2>&1; st=$?; set -e
    if [ "$st" = 42 ] && grep -qx "scanf ok" "$W/out-sdlvar.txt"; then echo "PASS glibc SDL_sscanf (variadic) carried to the program's sscanf"
    else cat "$W/out-sdlvar.txt"; echo "FAIL SDL_sscanf (exit $st)"; rc=1; fi
    # a 16-byte structure by value, as an argument and as a result (SDL_JoystickGUID)
    set +e; "$W/mac-glibc-sdlprog/sdlprog" guid > "$W/out-sdlguid.txt" 2>&1; st=$?; set -e
    if [ "$st" = 42 ] && grep -qx "guid ok" "$W/out-sdlguid.txt"; then echo "PASS glibc SDL_JoystickGUID by value (in and out)"
    else cat "$W/out-sdlguid.txt"; echo "FAIL SDL_JoystickGUID by value (exit $st)"; rc=1; fi
    # negative control: a Mac library without the function (DAISY_SDL2 aimed at libz): the program stops and names it
    set +e; DAISY_SDL2=/usr/lib/libz.dylib "$W/mac-glibc-sdlprog/sdlprog" > "$W/out-sdlneg.txt" 2>&1; st=$?; set -e
    if [ "$st" = 79 ] && grep -q "has no SDL_" "$W/out-sdlneg.txt"; then echo "PASS negative control (a function the Mac library lacks is named)"
    else cat "$W/out-sdlneg.txt"; echo "FAIL negative control (missing Mac function, exit $st)"; rc=1; fi
    # SDL2 + OpenGL: Apple's OpenGL through the stub tables SDL_GL_GetProcAddress, glXGetProcAddressARB and
    # eglGetProcAddress hand out; a triangle in a framebuffer object, read back with glReadPixels
    gbuild sdlgl "$W/glibc/sdl/usr/bin/sdlgl" "$W/glibc/sdl"
    run glibc-sdlgl "$W/mac-glibc-sdlgl/sdlgl"
    # ALSA and PulseAudio (simple API) on AudioQueue: every frame written is played (the queue's own count)
    gbuild audioprog "$W/glibc/au/usr/bin/audioprog" "$W/glibc/au"
    DAISY_AUDIO_LOG=1 run glibc-audioprog "$W/mac-glibc-audioprog/audioprog"
    set +e; DAISY_AUDIO_LOG=1 "$W/mac-glibc-audioprog/audioprog" > /dev/null 2> "$W/out-audiolog.txt"; set -e
    cat "$W/out-audiolog.txt"
    if grep -q "alsa closed: 48000 Hz, 2 channels, 16-bit, frames written 24000, played 24000, .* queue seen running 1" "$W/out-audiolog.txt" \
       && grep -q "pulse closed: 44100 Hz, 1 channels, 32-bit float, frames written 11025, played 11025, .* queue seen running 1" "$W/out-audiolog.txt" \
       && ! grep -q "version information" "$W/out-audiolog.txt"
    then echo "PASS audio queue state (every frame written was played, both streams)"; else echo "FAIL audio queue state"; rc=1; fi
    # Vulkan: MoltenVK when the Mac has one; without one the program is told (VK_ERROR_INITIALIZATION_FAILED, NULL)
    gbuild vkprog "$W/glibc/au/usr/bin/vkprog" "$W/glibc/au"
    run glibc-vkprog "$W/mac-glibc-vkprog/vkprog"
    # X11 on AppKit (the layer's own Xlib, GLX and XCB), windows kept hidden: drawing, text, Expose, a key through
    # ConnectionNumber and poll(), XGetImage, MIT-SHM; GLX on Apple's OpenGL with glReadPixels and the swapped frame
    export DAISY_X11_HIDDEN=1
    for k in xlibprog glxprog xcbprog; do
        gbuild "$k" "$W/glibc/x/usr/bin/$k" "$W/glibc/x"
        run "glibc-$k" "$W/mac-glibc-$k/$k"
    done
    # negative control: an Xlib function the layer does not have stops the program and names it
    set +e; "$W/mac-glibc-xlibprog/xlibprog" unimplemented > "$W/out-xunimpl.txt" 2>&1; st=$?; set -e
    if [ "$st" = 79 ] && grep -q "the Mac's x11 has no XkbGetKeyboard" "$W/out-xunimpl.txt"; then echo "PASS negative control (an X11 function not carried is named)"
    else cat "$W/out-xunimpl.txt"; echo "FAIL negative control (X11, exit $st)"; rc=1; fi
    # negative control: with no libc.so.6 in the package or the kit the link must stop and name it
    set +e; "$PY" -I -B "$D/tools/elf2mac.py" build "$GP/usr/bin/cprog" "$W/mac-glibc-nolibc" --root "$W/glibc/empty" --arch "$HA" > "$W/out-nolibc.txt" 2>&1; st=$?; set -e
    if [ "$st" != 0 ] && grep -q "libc.so.6 (for cprog)" "$W/out-nolibc.txt"; then echo "PASS negative control (no libc.so.6 is named: $(tail -1 "$W/out-nolibc.txt"))"
    else cat "$W/out-nolibc.txt"; echo "FAIL negative control (no libc, exit $st)"; rc=1; fi
fi

# i386 (docs/LINUX.md 8b): the 32-bit lifter and the i386 layer. hello32 fixed-address (an absolute jump table) and
# static-pie (R_386_RELATIVE it applies itself, a GOT-relative jump table): int 0x80, brk, mmap2, set_thread_area and
# gs:, clock_gettime64, x87/SSE, openat/fstat64/_llseek/read, -ENOENT, XDG
CF32="-target i386-unknown-linux-gnu -O2 -ffreestanding -fno-stack-protector -fno-builtin -nostdlib"
mk clang $CF32 -fno-pic -c "$D/tests/linux/hello32.c" -o "$W/hello32-exec.o"
mk "$LLD" -static -o "$W/hello32-exec" "$W/hello32-exec.o"
mk clang $CF32 -fPIE -c "$D/tests/linux/hello32.c" -o "$W/hello32-pie.o"
mk "$LLD" -static -pie --no-dynamic-linker -o "$W/hello32-pie" "$W/hello32-pie.o"
for k in hello32-exec hello32-pie; do
    "$PY" -I -B "$D/tools/elf2mac.py" identify "$W/$k"; echo
    "$PY" -I -B "$D/tools/elf2mac.py" build "$W/$k" "$W/mac-$k" --name "$k" --arch "$HA" || { echo "FAIL $k build"; rc=1; continue; }
    run "$k" "$W/mac-$k/$k" first-arg
done
# negative control: an i386 program linked above the window's ceiling is refused by name, not built
printf 'int x;\nvoid _start(void){for(;;);}\n' > "$W/high32.c"
mk clang $CF32 -fno-pic -c "$W/high32.c" -o "$W/high32.o"
mk "$LLD" -static -Ttext=0xf8000000 -o "$W/high32" "$W/high32.o"
set +e; "$PY" -I -B "$D/tools/elf2mac.py" build "$W/high32" "$W/mac-high32" --arch "$HA" > "$W/out-high32.txt" 2>&1; st=$?; set -e
if [ "$st" != 0 ] && grep -q "outside the 32-bit window" "$W/out-high32.txt"; then echo "PASS negative control (an i386 program above the window is named)"
else cat "$W/out-high32.txt"; echo "FAIL negative control (i386 window, exit $st)"; rc=1; fi
# i386 glibc: Debian's i386 ld.so and libc lifted with a C program. Needs DAISY_DEBROOT32: an unpacked Debian i386 root
# with libc6:i386 and libc6-dev:i386 (crt files, headers) - without it the section reports UNKNOWN, not PASS
G32="${DAISY_DEBROOT32:-}"
if [ -z "$G32" ] || [ ! -e "$G32/usr/lib/i386-linux-gnu/libc.so.6" ]; then
    echo "UNKNOWN glibc i386: no Debian i386 root (set DAISY_DEBROOT32)"
else
    export DAISY_LIFT_CACHE="${DAISY_LIFT_CACHE:-$W/liftcache}"
    P32="$W/glibc32/pkg"; mkdir -p "$P32/usr/bin"
    mk clang -target i386-linux-gnu --sysroot="$G32" -fuse-ld=lld -O1 -pthread "$D/tests/linux/glibc/cprog.c" -o "$P32/usr/bin/cprog32"
    "$PY" -I -B "$D/tools/elf2mac.py" build "$P32/usr/bin/cprog32" "$W/mac-glibc-cprog32" --name cprog32 --root "$P32" --kit "$G32" --arch "$HA" > "$W/build-glibc-cprog32.txt" 2>&1 \
        || { tail -5 "$W/build-glibc-cprog32.txt"; echo "FAIL glibc i386 cprog build"; rc=1; }
    run glibc-cprog32 "$W/mac-glibc-cprog32/cprog32" first-arg
fi

# negative control: a check that cannot fail proves nothing - the same comparison on a changed line must fail
printf 'hello\nBAD\ndone\n' > "$W/out-neg.txt"; grep -q BAD "$W/out-neg.txt" && echo "PASS negative control (a BAD line is caught)" || { echo "FAIL negative control"; rc=1; }
exit $rc
