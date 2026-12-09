#!/usr/bin/env python3
"""a64thunks.py <source.c|.m> <out> [clang flags...]: the arm64 entry points of one 64-bit runtime source file.

A lifted 64-bit program calls our functions with the Windows x64 convention, which arm64 does not have. For every
WINAPI64 function DEFINED in the file (the W64() natives, COM methods, window procedures of ours) this writes a thunk
that reads the arguments by position from the program's registers and stack and calls the function with the arm64
convention, so the compiler does every type conversion itself. The output file includes the source, so the thunks see
its static functions; it is compiled in place of the source.

The definitions are found in the preprocessed file (clang -E with -DA64_GEN, where WINAPI64 becomes a marker token):
a marker at file scope, then a name, a parameter list, and an opening brace. Prototypes, typedefs and casts that use
WINAPI64 have no brace after their parameter list and are skipped. A definition this cannot read is reported by name,
never guessed at."""
import os
import re
import subprocess
import sys

TOK = re.compile(r'''\s+|//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|[A-Za-z_]\w*|\d[\w.]*|\.\.\.|->|[^\s]''', re.S)
STORAGE = {'static', 'inline', '__inline', '__inline__', 'extern', '__a64__'}


def tokens(text):
    out = []
    for line in text.split('\n'):
        if line.startswith('#'):
            continue                    # line markers from the preprocessor
        out += [t for t in TOK.findall(line) if t.strip() and not t.startswith(('//', '/*'))]
    return out


def strip_attrs(ts):
    """drop __attribute__((...)) groups"""
    out, i = [], 0
    while i < len(ts):
        if ts[i] in ('__attribute__', '__attribute'):
            depth, i = 0, i + 1
            while i < len(ts):
                if ts[i] == '(': depth += 1
                elif ts[i] == ')':
                    depth -= 1
                    if depth == 0: i += 1; break
                i += 1
            continue
        out.append(ts[i]); i += 1
    return out


def split_params(ts):
    out, cur, depth = [], [], 0
    for t in ts:
        if t in '([{': depth += 1
        elif t in ')]}': depth -= 1
        if t == ',' and depth == 0:
            out.append(cur); cur = []
        else:
            cur.append(t)
    if cur: out.append(cur)
    return out


def ident(t):
    return re.fullmatch(r'[A-Za-z_]\w*', t) is not None


def param(ts):
    """(local declaration, name) of one parameter, or None if it cannot be read"""
    # the marker inside a parameter (a callback type) is written back as WINAPI64, so the type matches the source's
    ts = ['WINAPI64' if t == '__a64__' else t for t in strip_attrs(ts)]
    if '(' in ts:                       # a function pointer: the name follows the first "(*" (or "(**")
        for k in range(len(ts) - 2):
            if ts[k] == '(' and ts[k + 1] == '*':
                j = k + 2
                while j < len(ts) and ts[j] in ('*', 'const', 'volatile', 'restrict', '__restrict'): j += 1
                if j < len(ts) and ident(ts[j]): return ' '.join(ts), ts[j]
        return None
    if ts and ts[-1] == ']':            # an array parameter is a pointer
        k = ts.index('[')
        if not ident(ts[k - 1]): return None
        ts = ts[:k - 1] + ['*', ts[k - 1]]
    if not ts or not ident(ts[-1]) or len(ts) < 2: return None
    name = ts[-1]
    # a local must be assignable: drop the qualifiers that apply to the parameter itself
    if '*' not in ts:
        ts = [t for t in ts if t not in ('const', 'volatile')]
    else:
        last = len(ts) - 1 - ts[::-1].index('*')
        ts = ts[:last + 1] + [t for t in ts[last + 1:] if t not in ('const', 'volatile', 'restrict', '__restrict')]
    return ' '.join(ts), name


def definitions(ts):
    """(name, return type tokens, parameter token lists, variadic) of each marked definition at file scope"""
    out, depth, start = [], 0, 0
    i = 0
    while i < len(ts):
        t = ts[i]
        if t == '{': depth += 1
        elif t == '}':
            depth -= 1
            if depth == 0: start = i + 1
        elif t == ';' and depth == 0: start = i + 1
        elif t == '__a64__' and depth == 0:
            # the declaration: from its start to the first "(" that follows an identifier and is not "(*"
            j, pdepth = i + 1, 0
            while j < len(ts) and ts[j] not in (';', '{', '='):
                if ts[j] == '(' and pdepth == 0 and ident(ts[j - 1]) and ts[j - 1] not in ('__attribute__', '__typeof__', 'typeof') \
                        and j + 1 < len(ts) and ts[j + 1] != '*':
                    break
                if ts[j] == '(': pdepth += 1
                elif ts[j] == ')': pdepth -= 1
                j += 1
            if j < len(ts) and ts[j] == '(':
                k, d = j, 0
                while k < len(ts):
                    if ts[k] == '(': d += 1
                    elif ts[k] == ')':
                        d -= 1
                        if d == 0: break
                    k += 1
                after = strip_attrs(ts[k + 1:k + 40])
                if after and after[0] == '{':
                    name = ts[j - 1]
                    ret = [x for x in strip_attrs(ts[start:j - 1]) if x not in STORAGE]
                    if 'typedef' not in ret:
                        ps = split_params(ts[j + 1:k])
                        var = bool(ps) and ps[-1] == ['...']
                        if var: ps = ps[:-1]
                        if ps == [['void']]: ps = []
                        out.append((name, ret, ps, var))
        i += 1
    return out


def fnptr(ts, name):
    """a parameter that is a pointer to a function (not a pointer to one, or an array of them): "( * name ) ("""
    ts = [t for t in strip_attrs(ts) if t not in ('const', 'volatile', 'restrict', '__restrict')]
    for k in range(len(ts) - 4):
        if ts[k:k + 5] == ['(', '*', name, ')', '(']:
            return True
    return False


def fpmask(ts, name):
    """bit k set: argument k of the function pointer parameter name is float or double (passed by value)"""
    ts = [t for t in strip_attrs(ts) if t not in ('const', 'volatile', 'restrict', '__restrict')]
    for k in range(len(ts) - 4):
        if ts[k:k + 5] == ['(', '*', name, ')', '(']:
            args, cur, depth = [], [], 0
            for t in ts[k + 5:]:
                if t == '(': depth += 1
                elif t == ')':
                    if depth == 0: break
                    depth -= 1
                if t == ',' and depth == 0: args.append(cur); cur = []
                else: cur.append(t)
            args.append(cur)
            m = 0
            for j, a in enumerate(args[:8]):
                if ('double' in a or 'float' in a) and '*' not in a and '(' not in a: m |= 1 << j
            return m
    return 0


def thunk(name, ret, ps, var):
    rt = ' '.join(ret)
    # the thunk's own names cannot be a parameter's or a macro of the file's: a64c_, a64h_, a64r_
    body = [f'static void a64t_{name}(cpu_t *a64c_) {{']
    void = rt in ('void', '')
    h = '0' if void else f'A64_HIDDEN_RET({rt})'
    body.append(f'    enum {{ a64h_ = {h} }}; (void)a64c_;')
    names = []
    for k, p in enumerate(ps):
        d = param(p)
        if d is None:
            return None, f'{name}: parameter {k} ({" ".join(p)}) cannot be read'
        decl, nm = d
        names.append(nm)
        body.append(f'    {decl}; a64_in(&{nm}, sizeof {nm}, A64_REAL({nm}), {k} + a64h_, a64c_);')
        if fnptr(p, nm):
            # the program's function pointer becomes a native entry point, so our code calls it without a fault;
            # the mask says which of its arguments are floating point (arm64 passes those in d registers)
            body.append(f'    {nm} = (__typeof__({nm}))a64_cbm((void *){nm}, {fpmask(p, nm)});')
    if var:
        body.append(f'    a64_va = a64_va_at(a64c_, {len(ps)} + a64h_);')
    call = f'{name}({", ".join(names)})'
    if void:
        body.append(f'    {call};')
    else:
        body.append(f'    __typeof__({rt}) a64r_ = {call}; a64_out(&a64r_, sizeof a64r_, A64_REAL(a64r_), a64h_, a64c_);')
    body.append('}')
    reg = (f'__attribute__((used, section("__DATA,a64thk"))) static const a64_thunk a64r_{name} = '
           f'{{(void *){name}, a64t_{name}, "{name}"}};')
    return '\n'.join(body) + '\n' + reg + '\n', None


INV_HEAD = '''
#ifndef A64_HIDDEN_RET
#define A64_HIDDEN_RET(T) ((__builtin_classify_type(*(__typeof__(T) *)0) == 12 || __builtin_classify_type(*(__typeof__(T) *)0) == 13) && \\
                           sizeof(T) != 1 && sizeof(T) != 2 && sizeof(T) != 4 && sizeof(T) != 8)
#endif
static inline void a64_arg(void *v, size_t n, uint64_t s) { if (n <= 8) memcpy(v, &s, n); else memcpy(v, (void *)(uintptr_t)s, n); }
'''


def invoker(name, ret, ps, var):
    """the 32-bit window layer's entry (runtime/w32glue.m w32_invoke): the arguments already widened to 16 slots,
    in the Windows x64 order (a structure return's address first)"""
    if var or len(ps) > 16:
        return None, f'{name}: {"variadic" if var else "more than 16 parameters"}, left to the generic call'
    rt = ' '.join(ret)
    void = rt in ('void', '')
    h = '0' if void else f'A64_HIDDEN_RET({rt})'
    body = [f'static uint64_t a64v_{name}(const uint64_t *a64x_) {{', f'    enum {{ a64h_ = {h} }};']
    names = []
    for k, p in enumerate(ps):
        d = param(p)
        if d is None:
            return None, f'{name}: parameter {k} ({" ".join(p)}) cannot be read'
        decl, nm = d
        names.append(nm)
        body.append(f'    {decl}; a64_arg(&{nm}, sizeof {nm}, a64x_[{k} + a64h_]);')
    call = f'{name}({", ".join(names)})'
    if void:
        body.append(f'    {call}; return 0;')
    else:
        body += [f'    __typeof__({rt}) a64r_ = {call};',
                 '    if (a64h_) { memcpy((void *)(uintptr_t)a64x_[0], &a64r_, sizeof a64r_); return a64x_[0]; }',
                 '    uint64_t a64o_ = 0; memcpy(&a64o_, &a64r_, sizeof a64r_ < 8 ? sizeof a64r_ : 8); return a64o_;']
    body.append('}')
    reg = (f'__attribute__((used, section("__DATA,a64inv"))) static const struct {{ void *fn; uint64_t (*inv)(const uint64_t *); }} '
           f'a64q_{name} = {{(void *){name}, a64v_{name}}};')
    return '\n'.join(body) + '\n' + reg + '\n', None


def main():
    inv = '--invokers' in sys.argv
    args = [a for a in sys.argv[1:] if a != '--invokers']
    src, out, flags = args[0], args[1], args[2:]
    cmd = ['clang', '-E', '-DA64_GEN']
    if '-target' not in flags:
        cmd += ['-target', 'arm64-apple-macos13']
    pp = subprocess.run(cmd + flags + [src],
                        capture_output=True, text=True, errors='replace')
    if pp.returncode:
        sys.exit(f'{src}: preprocessing failed:\n' + '\n'.join(pp.stderr.splitlines()[:8]))
    defs = definitions(tokens(pp.stdout))
    seen, parts, bad = set(), [], []
    for d in defs:
        if d[0] in seen: continue
        seen.add(d[0])
        t, err = (invoker if inv else thunk)(*d)
        if err: bad.append(err)
        else: parts.append(t)
    with open(out + '.tmp', 'w') as f:
        f.write(f'/* generated by tools/a64thunks.py from {os.path.basename(src)} - do not edit */\n')
        # thunks sit beside their source; invokers are written into a build folder and name the source by its path
        f.write(f'#include "{os.path.abspath(src) if inv else os.path.basename(src)}"\n' + (INV_HEAD if inv else ''))
        f.writelines(parts)
    os.replace(out + '.tmp', out)
    print(f'{os.path.basename(src)}: {len(parts)} {"invokers" if inv else "thunks"}' + (f', {len(bad)} not made' if bad else ''))
    for b in bad:
        print('  NOT MADE', b)
    # an invoker not made leaves that function on the generic call, which is what it had before; a thunk not made
    # leaves a function the program cannot call, so that stops the build
    return 1 if bad and not inv else 0


if __name__ == '__main__':
    sys.exit(main())
