#!/usr/bin/env python3
"""security_check.py [--selftest]: the calls DAISY must never carry out, checked in the source.

A converted program could be malware (docs/SECURITY.md). Whatever it does stays inside its own process: DAISY's
Windows layers give it no way to write into another process, start a thread in one, load a driver or install a
service, and the Linux layer has no ptrace, cross-process memory, kernel modules or eBPF. A missing Windows function
answers 0 (failure) and a Linux system call with no case answers -ENOSYS, so the boundary holds as long as nobody
adds one of these. This fails if a definition appears.
"""
import os, re, sys

H = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WINDOWS = ['CreateRemoteThread', 'CreateRemoteThreadEx', 'WriteProcessMemory', 'VirtualAllocEx', 'VirtualAllocEx2',
           'VirtualProtectEx', 'VirtualFreeEx', 'MapViewOfFile2', 'NtWriteVirtualMemory', 'NtCreateThreadEx',
           'RtlCreateUserThread', 'NtQueueApcThread', 'NtLoadDriver', 'ZwLoadDriver', 'CreateServiceA', 'CreateServiceW',
           'StartServiceA', 'StartServiceW', 'NtSetInformationProcess', 'DebugActiveProcess', 'SetWindowsHookExGlobal']
LINUX = {101: 'ptrace', 310: 'process_vm_readv', 311: 'process_vm_writev', 175: 'init_module', 313: 'finit_module',
         176: 'delete_module', 246: 'kexec_load', 320: 'kexec_file_load', 321: 'bpf', 298: 'perf_event_open'}
WIN_DIRS = ('w64', 'runtime', 'm32')
# a definition in DAISY's macro styles: W64(dll, Name, ...), K(Name, ...), U(Name, ...), NATIVE(dll, Name, n),
# RET/FAIL/NO(dll, Name, ...) answer a value, which is still an implementation of the name
DEF = r'\b(?:W64|W64ADDR|W64ALIAS|NATIVE|RET|FAIL|NO|FWD)\(\s*\w+\s*,\s*{n}\s*,|\b(?:K|U)\(\s*{n}\s*,'


def scan(root):
    bad = []
    for d in WIN_DIRS:
        p = os.path.join(root, d)
        if not os.path.isdir(p): continue
        for f in sorted(os.listdir(p)):
            if not f.endswith(('.c', '.m', '.h', '.s')): continue
            t = open(os.path.join(p, f), encoding='latin-1').read()
            for n in WINDOWS:
                for m in re.finditer(DEF.format(n=re.escape(n)), t):
                    # a body that only fails (an error code, then 0) keeps the boundary: DebugActiveProcess answers
                    # access denied that way
                    body = re.match(r'[^{;]*\)\s*(\{[^{}]*\})', t[m.end():])
                    if body and re.fullmatch(r'\{\s*(err|set_last_error|seterr)\(\d+\);\s*return (0|FALSE|NULL);\s*\}', body.group(1)): continue
                    bad.append(f'{d}/{f}: defines {n}')
    sysc = os.path.join(root, 'linux', 'lx_sys.c')
    if os.path.exists(sysc):
        t = open(sysc, encoding='latin-1').read()
        for nr, n in LINUX.items():
            if re.search(rf'\bcase\s+{nr}\s*:', t) or re.search(rf'\bLX_SYS_{n}\b|\bSYS_{n}\b', t): bad.append(f'linux/lx_sys.c: handles {n} ({nr})')
    return bad


def selftest():
    import shutil, tempfile
    t = tempfile.mkdtemp(prefix='seccheck.'); ok = True
    try:
        os.makedirs(os.path.join(t, 'w64')); os.makedirs(os.path.join(t, 'linux'))
        open(os.path.join(t, 'w64', 'a.c'), 'w').write('K(OpenProcess, void *, uint32_t a) { return 0; }\nK(DebugActiveProcess, int, uint32_t p) { err(5); return 0; }\n')
        open(os.path.join(t, 'linux', 'lx_sys.c'), 'w').write('switch (n) { case 0: break; }\n')
        r = scan(t); print(('ok    ' if not r else 'FAIL  ') + f'a clean tree passes   [{r}]'); ok &= not r
        open(os.path.join(t, 'w64', 'b.c'), 'w').write('K(WriteProcessMemory, int, void *p) { return 1; }\nW64(kernel32, CreateRemoteThread, void *, void *p) { return 0; }\n')
        open(os.path.join(t, 'linux', 'lx_sys.c'), 'w').write('switch (n) { case 101: return ptrace_it(); }\n')
        r = scan(t); want = {'w64/b.c: defines WriteProcessMemory', 'w64/b.c: defines CreateRemoteThread', 'linux/lx_sys.c: handles ptrace (101)'}
        print(('ok    ' if set(r) == want else 'FAIL  ') + f'planted definitions are each caught   [{r}]'); ok &= set(r) == want
    finally: shutil.rmtree(t, ignore_errors=True)
    print('security_check selftest: ' + ('all passed' if ok else 'FAILED')); return 0 if ok else 1


if __name__ == '__main__':
    if sys.argv[1:2] == ['--selftest']: sys.exit(selftest())
    b = scan(H)
    for x in b: print('security_check: ' + x)
    print(f'security_check: {len(WINDOWS)} Windows calls and {len(LINUX)} Linux system calls checked, {len(b)} carried out')
    sys.exit(1 if b else 0)
