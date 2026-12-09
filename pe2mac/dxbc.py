"""Build tool: rewrite one Direct3D 10/11 shader (DXBC, shader models 4-5) as Metal source plus a binding list. Never part of a built app.
  dxbc.py <in.dxbc> <out.metal> <function name>      also writes <out>.json (what binds where)
  dxbc.py --list <in.dxbc>                           instruction names, for checking against the disassembly
Values are kept as raw 32-bit words (uint4), as in the original; anything not handled stops the build with its name."""
import struct, sys, json
OPS = '''add and break breakc call callc case continue continuec cut default deriv_rtx deriv_rty discard div dp2 dp3 dp4 else emit emit_then_cut endif endloop
endswitch eq exp frc ftoi ftou ge iadd if ieq ige ilt imad imax imin imul ine ineg ishl ishr itof label ld ld_ms log loop lt mad min max customdata mov movc mul ne
nop not or resinfo ret retc round_ne round_ni round_pi round_z rsq sample sample_c sample_c_lz sample_l sample_d sample_b sqrt switch sincos udiv ult uge umul umad umax
umin ushr utof xor dcl_resource dcl_constantbuffer dcl_sampler dcl_indexRange dcl_outputtopology dcl_inputprimitive dcl_maxout dcl_input dcl_input_sgv dcl_input_siv
dcl_input_ps dcl_input_ps_sgv dcl_input_ps_siv dcl_output dcl_output_sgv dcl_output_siv dcl_temps dcl_indexableTemp dcl_globalFlags reserved0 lod gather4 samplepos
sampleinfo reserved1 hs_decls hs_control_point_phase hs_fork_phase hs_join_phase emit_stream cut_stream emit_then_cut_stream interface_call bufinfo deriv_rtx_coarse
deriv_rtx_fine deriv_rty_coarse deriv_rty_fine gather4_c gather4_po gather4_po_c rcp f32tof16 f16tof32 uaddc usubb countbits firstbit_hi firstbit_lo firstbit_shi ubfe
ibfe bfi bfrev swapc dcl_stream dcl_function_body dcl_function_table dcl_interface dcl_input_control_point_count dcl_output_control_point_count dcl_tessellator_domain
dcl_tessellator_partitioning dcl_tessellator_output_primitive dcl_hs_max_tessfactor dcl_hs_fork_phase_instance_count dcl_hs_join_phase_instance_count dcl_thread_group
dcl_uav_typed dcl_uav_raw dcl_uav_structured dcl_tgsm_raw dcl_tgsm_structured dcl_resource_raw dcl_resource_structured ld_uav_typed store_uav_typed ld_raw store_raw
ld_structured store_structured atomic_and atomic_or atomic_xor atomic_cmp_store atomic_iadd atomic_imax atomic_imin atomic_umax atomic_umin imm_atomic_alloc
imm_atomic_consume imm_atomic_iadd imm_atomic_and imm_atomic_or imm_atomic_xor imm_atomic_exch imm_atomic_cmp_exch imm_atomic_imax imm_atomic_imin imm_atomic_umax
imm_atomic_umin sync'''.split()
TEMP, INPUT, OUTPUT, XTEMP, IMM, IMM64, SAMP, RES, CB, ICB, LABEL, PRIMID, ODEPTH, NULL = range(14)
OMASK, UAV, TGSM, TID, GID, TIG, ICOV, TIGF, ODGE, ODLE = 15, 30, 31, 32, 33, 34, 35, 36, 38, 39
class Bad(Exception): pass
class Opnd: pass
class Ins: pass

class Shader:
    def __init__(s, b):
        if b[:4] != b'DXBC': raise Bad('not DXBC')
        n = struct.unpack_from('<I', b, 28)[0]; s.isgn = s.osgn = []; code = None
        for o in struct.unpack_from('<%dI' % n, b, 32):
            t, z = b[o:o+4], struct.unpack_from('<I', b, o + 4)[0]; d = b[o+8:o+8+z]
            if t in (b'SHDR', b'SHEX'): code = d
            elif t == b'ISGN': s.isgn = s.sig(d, 24)
            elif t in (b'OSGN', b'OSG5'): s.osgn = s.sig(d, 28 if t == b'OSG5' else 24)
            elif t == b'DXIL': raise Bad('shader model 6 (DXIL)')
        if code is None: raise Bad('no code')
        s.w = struct.unpack('<%dI' % (len(code) // 4), code); s.ver = s.w[0]; s.kind = {0: 'ps', 1: 'vs', 2: 'gs', 3: 'hs', 4: 'ds', 5: 'cs'}[s.ver >> 16]
        s.ins = []; i, end = 2, s.w[1]
        while i < end:
            t = s.w[i]; x = Ins(); x.tok = t; x.op = t & 0x7ff
            if x.op >= len(OPS): raise Bad(f'opcode {x.op}')
            x.name = OPS[x.op]; x.data = None; x.ops = []; x.off = (0, 0, 0); x.sat = t >> 13 & 1; x.ext = {}
            if x.op == 53: L = s.w[i+1]; x.data = s.w[i+2:i+L]; s.ins.append(x); i += L; continue
            L = t >> 24 & 0x7f; p = i + 1; e = t
            while e >> 31:
                e = s.w[p]; p += 1; k = e & 63; x.ext[k] = e
                if k == 1: x.off = tuple((v ^ 8) - 8 for v in (e >> 9 & 15, e >> 13 & 15, e >> 17 & 15))
            x.p = p; x.end = i + L; x.raw = s.w[p:i+L]
            if not x.name.startswith('dcl_') or x.name in ('dcl_resource', 'dcl_constantbuffer', 'dcl_sampler', 'dcl_uav_typed', 'dcl_uav_raw', 'dcl_uav_structured', 'dcl_resource_raw', 'dcl_resource_structured', 'dcl_tgsm_raw', 'dcl_tgsm_structured') or x.name.startswith(('dcl_input', 'dcl_output')) and x.name not in ('dcl_outputtopology', 'dcl_inputprimitive', 'dcl_input_control_point_count', 'dcl_output_control_point_count'):
                lim = x.end if not x.name.startswith('dcl_') else p + 1
                while p < lim: o, p = s.opnd(p); x.ops.append(o)
            x.rest = s.w[p:x.end]; s.ins.append(x); i += L
    def sig(s, d, stride):
        n = struct.unpack_from('<I', d, 0)[0]; out = []
        for k in range(n):
            q = 8 + stride * k + (4 if stride == 28 else 0); no, si, sv, ct, rg, mk = struct.unpack_from('<6I', d, q)
            out.append(dict(name=d[no:d.index(0, no)].decode(), idx=si, sv=sv, type=ct, reg=rg, mask=mk & 15, used=mk >> 8 & 15))
        return out
    def opnd(s, p):
        t = s.w[p]; p += 1; o = Opnd(); o.nc = t & 3; o.sel = t >> 2 & 3; o.type = t >> 12 & 0xff; o.dim = t >> 20 & 3; o.mod = 0; o.idx = []; e = t
        sw = t >> 4 & 0xff; o.mask = sw & 15 if o.nc == 2 and o.sel == 0 else (1 if o.nc == 1 else 15)
        o.swz = [sw >> 2*k & 3 for k in range(4)] if o.sel == 1 else ([sw & 3] * 4 if o.sel == 2 else [0, 1, 2, 3])
        if o.nc == 1: o.swz = [0] * 4
        while e >> 31:
            e = s.w[p]; p += 1
            if e & 63 == 1: o.mod = e >> 6 & 0xff
        if o.type == IMM:
            k = 4 if o.nc == 2 else 1; o.val = list(s.w[p:p+k]); p += k
            if k == 1: o.val *= 4
        if o.type == IMM64: raise Bad('double precision')
        for k in range(o.dim):
            r = t >> (22 + 3*k) & 7; imm = 0; rel = None
            if r in (0, 3): imm = s.w[p]; p += 1
            if r in (2, 3): rel, p = s.opnd(p)
            if r in (1, 4): raise Bad('64-bit index')
            o.idx.append((imm, rel))
        return o, p

C = 'xyzw'
def bits(m): return [k for k in range(4) if m >> k & 1]
def ty(b, n): return b if n == 1 else f'{b}{n}'
TEX = {2: ('texture2d', 1, 0), 3: ('texture2d', 2, 0), 4: ('texture2d_ms', 2, 0), 5: ('texture3d', 3, 0), 6: ('texturecube', 3, 0), 7: ('texture2d_array', 1, 1), 8: ('texture2d_array', 2, 1), 9: ('texture2d_ms_array', 2, 1), 10: ('texturecube_array', 3, 1)}
HELP = '''#include <metal_stdlib>
using namespace metal;
template<typename T> static inline T d_sat(T x) { return fmin(fmax(x, T(0)), T(1)); }
static inline int d_ftoi1(float x) { return isnan(x) ? 0 : x <= -2147483648.0f ? int(0x80000000) : x >= 2147483648.0f ? 0x7fffffff : int(x); }
static inline uint d_ftou1(float x) { return !(x > 0) ? 0u : x >= 4294967296.0f ? 0xffffffffu : uint(x); }
static inline uint d_ftoi(float x) { return as_type<uint>(d_ftoi1(x)); }
static inline uint2 d_ftoi(float2 x) { return uint2(d_ftoi(x.x), d_ftoi(x.y)); }
static inline uint3 d_ftoi(float3 x) { return uint3(d_ftoi(x.x), d_ftoi(x.y), d_ftoi(x.z)); }
static inline uint4 d_ftoi(float4 x) { return uint4(d_ftoi(x.xy), d_ftoi(x.zw)); }
static inline uint d_ftou(float x) { return d_ftou1(x); }
static inline uint2 d_ftou(float2 x) { return uint2(d_ftou1(x.x), d_ftou1(x.y)); }
static inline uint3 d_ftou(float3 x) { return uint3(d_ftou1(x.x), d_ftou1(x.y), d_ftou1(x.z)); }
static inline uint4 d_ftou(float4 x) { return uint4(d_ftou(x.xy), d_ftou(x.zw)); }
static inline uint d_div(uint a, uint b) { return b ? a / b : ~0u; }
static inline uint d_mod(uint a, uint b) { return b ? a % b : ~0u; }
static inline uint d_fbh(uint x) { return x ? clz(x) : ~0u; }
static inline uint d_fbl(uint x) { return x ? ctz(x) : ~0u; }
static inline uint d_fbs(uint x) { return d_fbh(int(x) < 0 ? ~x : x); }
static inline uint d_ubfe(uint w, uint o, uint v) { w &= 31; o &= 31; return w == 0 ? 0 : w + o < 32 ? (v << (32 - w - o)) >> (32 - w) : v >> o; }
static inline uint d_ibfe(uint w, uint o, uint v) { w &= 31; o &= 31; return w == 0 ? 0 : w + o < 32 ? uint(int(v << (32 - w - o)) >> (32 - w)) : uint(int(v) >> o); }
static inline uint d_bfi(uint w, uint o, uint a, uint b) { w &= 31; o &= 31; uint m = ((1u << w) - 1) << o; return ((a << o) & m) | (b & ~m); }
static inline float d_f16(uint x) { return as_type<half2>(x & 0xffff).x; }
static inline uint d_t16(float x) { return as_type<uint>(half2(half(x), 0)); }
'''
class Gen:
    def __init__(g, sh, fname):
        g.s = sh; g.f = fname; g.out = []; g.ind = 1; g.bind = dict(kind=sh.kind, cb=[], srv=[], uav=[], samp=[], attr=[], targets=[], flags=[]); g.nbuf = 0
        g.tex = {}; g.uav = {}; g.cbs = {}; g.tg = {}; g.smp = {}; g.tmp = 0; g.lit = []; g.xt = {}; g.ps = {}; g.thread = None; g.icb = None; g.sysin = {}; g.n = 0; g.compat = set(); g.need = set()
    def w(g, t): g.out.append('    ' * g.ind + t)
    def buf(g): g.nbuf += 1; return g.nbuf - 1
    def index(g, ix):
        imm, rel = ix
        if rel is None: return str(imm)
        e = g.src(rel, [0], 'uint'); return f'({e} + {imm})' if imm else e
    def base(g, o):
        t = o.type
        if t == TEMP: return f'r{o.idx[0][0]}'
        if t == INPUT: return f'v[{g.index(o.idx[-1])}]'
        if t == OUTPUT: return f'o[{g.index(o.idx[0])}]'
        if t == XTEMP: return f'x{o.idx[0][0]}[{g.index(o.idx[1])}]'
        if t == CB: return f'cb{o.idx[0][0]}[{g.index(o.idx[1])}]'
        if t == ICB: return f'icb[{g.index(o.idx[0])}]'
        n = {TID: 'vTid', GID: 'vGid', TIG: 'vTig', TIGF: 'vTigf', ODEPTH: 'oDepth', ODGE: 'oDepth', ODLE: 'oDepth', OMASK: 'oMask', ICOV: 'vCov', PRIMID: 'vPrim'}.get(t)
        if n: g.need.add(n); return n
        raise Bad(f'operand type {t}')
    def src(g, o, comps, T):
        """components `comps` of the operand as type T (float, uint, int)"""
        n = len(comps)
        if o.type == IMM:
            v = [o.val[c] if o.nc == 2 else o.val[0] for c in comps]; e = f'{ty("uint", n)}({", ".join("%#xu" % x for x in v)})'
        else:
            b = g.base(o); sw = ''.join(C[o.swz[c]] for c in comps); e = f'{b}.{sw}'
        if T != 'uint': e = f'as_type<{ty(T, n)}>({e})'
        if o.mod & 2: e = f'fabs({e})' if T == 'float' else f'abs({e})'
        if o.mod & 1: e = f'(-{e})' if T != 'uint' else f'as_type<{ty("uint", n)}>(-as_type<{ty("int", n)}>({e}))'
        return e
    def put(g, o, e, T, sat=0):
        """write expression e (as wide as the destination mask) of type T"""
        if o.type == NULL: return
        c = bits(o.mask); n = len(c)
        if sat: e = f'd_sat({e})'
        if T != 'uint': e = f'as_type<{ty("uint", n)}>({e})'
        b = g.base(o)
        if o.type in (ODEPTH, ODGE, ODLE): g.w(f'oDepth = as_type<float>({e});'); return
        if o.type == OMASK: g.w(f'oMask = {e};'); return
        g.w(f'{b}.{"".join(C[k] for k in c)} = {e};')
    def cond(g, x): return f'{g.src(x.ops[0], [0], "uint")} {"!=" if x.tok >> 18 & 1 else "=="} 0'
    def sig_for(g, sig, reg): return [e for e in sig if e['reg'] == reg]
    # ---- resources
    def res(g, o): return g.tex[o.idx[0][0]]
    def coord(g, o, t, T='float'):
        nm, nc, arr = TEX[t['dim']]
        if t['dim'] in (2, 7): u = f'float2({g.src(o, [0], "float")}, 0.5f)'
        else: u = g.src(o, list(range(nc)), 'float')
        if arr: u += f', uint(max(rint({g.src(o, [nc], "float")}), 0.0f))'
        return u
    def offs(g, x, t):
        if not any(x.off): return ''
        if t['dim'] in (3, 8): return f', int2({x.off[0]}, {x.off[1]})'
        if t['dim'] in (2, 7): return f', int2({x.off[0]}, 0)'
        if t['dim'] == 5: return f', int3{x.off}'
        raise Bad('offset on this texture kind')
    def texres(g, d, o, e, t):
        """assign a fetched texel through the resource swizzle"""
        if d.type == NULL: return
        c = bits(d.mask); T = t['T']
        if t.get('depth'): e = f'float4({e})'
        g.w(f'{{ {T}4 q = {e}; {g.base(d)}.{"".join(C[k] for k in c)} = as_type<{ty("uint", len(c))}>(q.{"".join(C[o.swz[k]] for k in c)}); }}' if T != 'uint' else f'{{ uint4 q = {e}; {g.base(d)}.{"".join(C[k] for k in c)} = q.{"".join(C[o.swz[k]] for k in c)}; }}')
    def rawptr(g, o):
        if o.type == UAV: return g.uav[o.idx[0][0]]
        if o.type == TGSM: return g.tg[o.idx[0][0]]
        return g.tex[o.idx[0][0]]
    def word(g, r, a, b=None):
        """word index expression for raw (byte address a) or structured (element a, byte offset b) memory"""
        return f'(({a}) >> 2)' if b is None else f'(({a}) * {r["stride"] // 4}u + (({b}) >> 2))'
    def itype(g, T): return 'float' if T == 'float' else T
    def simple(g, x):
        nm, o, d = x.name, x.ops, x.ops[0] if x.ops else None
        F = {'add': '{0} + {1}', 'div': '{0} / {1}', 'mul': '{0} * {1}', 'mad': '{0} * {1} + {2}', 'min': 'fmin({0}, {1})', 'max': 'fmax({0}, {1})', 'frc': 'fract({0})', 'exp': 'exp2({0})', 'log': 'log2({0})', 'sqrt': 'sqrt({0})', 'rsq': 'rsqrt({0})', 'rcp': '(1.0f / {0})',
             'round_ne': 'rint({0})', 'round_ni': 'floor({0})', 'round_pi': 'ceil({0})', 'round_z': 'trunc({0})', 'deriv_rtx': 'dfdx({0})', 'deriv_rty': 'dfdy({0})', 'deriv_rtx_coarse': 'dfdx({0})', 'deriv_rty_coarse': 'dfdy({0})', 'deriv_rtx_fine': 'dfdx({0})', 'deriv_rty_fine': 'dfdy({0})'}
        U = {'and': '{0} & {1}', 'or': '{0} | {1}', 'xor': '{0} ^ {1}', 'not': '~{0}', 'iadd': '{0} + {1}', 'imad': '{0} * {1} + {2}', 'umad': '{0} * {1} + {2}', 'ishl': '{0} << ({1} & 31u)', 'ushr': '{0} >> ({1} & 31u)', 'umax': 'max({0}, {1})', 'umin': 'min({0}, {1})', 'ineg': '(0u - {0})', 'countbits': 'popcount({0})', 'bfrev': 'reverse_bits({0})'}
        I = {'imax': 'max({0}, {1})', 'imin': 'min({0}, {1})'}
        CF = {'eq': '==', 'ge': '>=', 'lt': '<', 'ne': '!='}; CI = {'ieq': '==', 'ige': '>=', 'ilt': '<', 'ine': '!='}; CU = {'ult': '<', 'uge': '>='}
        S1 = {'firstbit_hi': 'd_fbh', 'firstbit_lo': 'd_fbl', 'firstbit_shi': 'd_fbs', 'f32tof16': 'd_t16', 'f16tof32': 'd_f16', 'ubfe': 'd_ubfe', 'ibfe': 'd_ibfe', 'bfi': 'd_bfi'}
        if not d or nm not in F and nm not in U and nm not in I and nm not in CF and nm not in CI and nm not in CU and nm not in S1 and nm not in ('mov', 'movc', 'itof', 'utof', 'ftoi', 'ftou', 'ishr', 'dp2', 'dp3', 'dp4'): return False
        c = bits(d.mask) if d.type != NULL else [0]; n = len(c); a = lambda T: [g.src(q, c, T) for q in o[1:]]
        if nm in F: g.put(d, F[nm].format(*a('float')), 'float', x.sat)
        elif nm in U: g.put(d, U[nm].format(*a('uint')), 'uint')
        elif nm in I: g.put(d, I[nm].format(*a('int')), 'int')
        elif nm in CF or nm in CI or nm in CU:
            T, op = ('float', CF[nm]) if nm in CF else ('int', CI[nm]) if nm in CI else ('uint', CU[nm]); q = a(T)
            g.put(d, f'select({ty("uint", n)}(0u), {ty("uint", n)}(~0u), {q[0]} {op} {q[1]})', 'uint')
        elif nm in S1:
            A = ['float' if nm == 'f32tof16' else 'uint'] * 4; rows = [f'{S1[nm]}({", ".join(g.src(q, [k], A[0]) for q in o[1:])})' for k in c]; T = 'float' if nm == 'f16tof32' else 'uint'
            g.put(d, f'{ty(T, n)}({", ".join(rows)})', T)
        elif nm == 'mov':
            fl = x.sat or o[1].mod; g.put(d, g.src(o[1], c, 'float' if fl else 'uint'), 'float' if fl else 'uint', x.sat)
        elif nm == 'movc':
            fl = x.sat or o[2].mod or o[3].mod; T = 'float' if fl else 'uint'
            g.put(d, f'select({g.src(o[3], c, T)}, {g.src(o[2], c, T)}, {g.src(o[1], c, "uint")} != {ty("uint", n)}(0u))', T, x.sat)
        elif nm in ('itof', 'utof'): g.put(d, f'{ty("float", n)}({g.src(o[1], c, "int" if nm == "itof" else "uint")})', 'float', x.sat)
        elif nm in ('ftoi', 'ftou'): g.put(d, f'd_{nm}({g.src(o[1], c, "float")})', 'uint')
        elif nm == 'ishr': g.put(d, f'{g.src(o[1], c, "int")} >> as_type<{ty("int", n)}>({g.src(o[2], c, "uint")} & 31u)', 'int')
        else:
            k = int(nm[2]); e = f'dot({g.src(o[1], list(range(k)), "float")}, {g.src(o[2], list(range(k)), "float")})'
            g.put(d, f'{ty("float", n)}({e})', 'float', x.sat)
        return True
    def body(g, x, epi):
        nm, o = x.name, x.ops
        if g.simple(x): return
        c = bits(o[0].mask) if o else []
        if nm in ('nop', 'sync') and nm == 'nop': return
        if nm == 'if': g.w(f'if ({g.cond(x)}) {{'); g.ind += 1
        elif nm == 'else': g.ind -= 1; g.w('} else {'); g.ind += 1
        elif nm == 'endswitch':
            if g.sw.pop(): g.w('}')
            g.ind -= 1; g.w('}')
        elif nm in ('endif', 'endloop'): g.ind -= 1; g.w('}')
        elif nm == 'loop': g.w('while (true) {'); g.ind += 1
        elif nm == 'break': g.w('break;')
        elif nm == 'breakc': g.w(f'if ({g.cond(x)}) break;')
        elif nm == 'continue': g.w('continue;')
        elif nm == 'continuec': g.w(f'if ({g.cond(x)}) continue;')
        elif nm == 'switch': g.w(f'switch ({g.src(o[0], [0], "uint")}) {{'); g.ind += 1; g.sw = getattr(g, 'sw', []); g.sw.append(0)
        elif nm in ('case', 'default'):   # each case has its own braces: Metal does not allow jumps past a variable
            if g.sw[-1]: g.w('}')
            g.sw[-1] = 1; g.w((f'case {o[0].val[0]:#x}u:' if nm == 'case' else 'default:') + ' {')
        elif nm == 'ret': g.w('{ ' + epi + ' }')
        elif nm == 'retc': g.w(f'if ({g.cond(x)}) {{ {epi} }}')
        elif nm == 'discard': g.w(f'if ({g.cond(x)}) discard_fragment();')
        elif nm == 'sincos':
            for d, f in ((o[0], 'sin'), (o[1], 'cos')):
                if d.type != NULL: g.w(f'{ty("float", len(bits(d.mask)))} {f}{g.tmp} = {f}({g.src(o[2], bits(d.mask), "float")});')
            for d, f in ((o[0], 'sin'), (o[1], 'cos')):
                if d.type != NULL: g.put(d, f'{f}{g.tmp}', 'float', x.sat)
            g.tmp += 1
        elif nm in ('udiv', 'imul', 'umul', 'uaddc', 'usubb', 'swapc'):
            k = g.tmp; g.tmp += 1; res = []
            for j in (0, 1):
                d = o[j]
                if d.type == NULL: continue
                q = bits(d.mask); n = len(q); s = lambda i, T: g.src(o[i], q, T)
                if nm == 'udiv': e = f'{ty("uint", n)}({", ".join(("d_div" if j == 0 else "d_mod") + f"({g.src(o[2], [z], chr(117) + chr(105) + chr(110) + chr(116))}, {g.src(o[3], [z], chr(117) + chr(105) + chr(110) + chr(116))})" for z in q)})'
                elif nm in ('imul', 'umul'):
                    T = 'int' if nm == 'imul' else 'uint'; e = f'mulhi({s(2, T)}, {s(3, T)})' if j == 0 else f'{s(2, "uint")} * {s(3, "uint")}'
                    if j == 0 and T == 'int': e = f'as_type<{ty("uint", n)}>({e})'
                elif nm == 'uaddc': e = f'{s(2, "uint")} + {s(3, "uint")}' if j == 0 else f'select({ty("uint", n)}(0u), {ty("uint", n)}(1u), {s(2, "uint")} + {s(3, "uint")} < {s(2, "uint")})'
                elif nm == 'usubb': e = f'{s(2, "uint")} - {s(3, "uint")}' if j == 0 else f'select({ty("uint", n)}(0u), {ty("uint", n)}(1u), {s(2, "uint")} < {s(3, "uint")})'
                else: e = f'select({s(4 - j, "uint")}, {s(3 + j, "uint")}, {s(2, "uint")} != 0u)' if False else (f'select({s(3, "uint")}, {s(4, "uint")}, {s(2, "uint")} != {ty("uint", n)}(0u))' if j == 0 else f'select({s(4, "uint")}, {s(3, "uint")}, {s(2, "uint")} != {ty("uint", n)}(0u))')
                g.w(f'{ty("uint", n)} p{k}_{j} = {e};'); res.append((d, f'p{k}_{j}'))
            for d, e in res: g.put(d, e, 'uint')
        elif nm.startswith('sample') and nm not in ('samplepos', 'sampleinfo'):
            t = g.res(o[2]); sm = f's{o[3].idx[0][0]}'; u = g.coord(o[1], t); of = g.offs(x, t); grad = {5: 'gradient3d', 6: 'gradientcube', 10: 'gradientcube'}.get(t['dim'], 'gradient2d')
            if nm == 'sample': e = f'{t["n"]}.sample({sm}, {u}{of})' if g.s.kind == 'ps' else f'{t["n"]}.sample({sm}, {u}, level(0){of})'
            elif nm == 'sample_l': e = f'{t["n"]}.sample({sm}, {u}, level({g.src(o[4], [0], "float")}){of})'
            elif nm == 'sample_b': e = f'{t["n"]}.sample({sm}, {u}, bias({g.src(o[4], [0], "float")}){of})'
            elif nm == 'sample_d':
                k = [0] if t['dim'] in (2, 7) else list(range(TEX[t['dim']][1])); z = [g.src(q, k, 'float') for q in o[4:6]]
                if len(k) == 1: z = [f'float2({q}, 0.0f)' for q in z]
                e = f'{t["n"]}.sample({sm}, {u}, {grad}({z[0]}, {z[1]}){of})'
            else:
                r = g.src(o[4], [0], 'float'); lv = ', level(0)' if nm == 'sample_c_lz' or g.s.kind != 'ps' else ''; e = f'{t["n"]}.sample_compare({sm}, {u}, {r}{lv}{of})'
            g.texres(o[0], o[2], e, t)
        elif nm in ('gather4', 'gather4_c', 'gather4_po', 'gather4_po_c'):
            po = '_po' in nm; t = g.res(o[3] if po else o[2]); so = o[4] if po else o[3]; sm = f's{so.idx[0][0]}'; u = g.coord(o[1], t)
            of = f', {g.src(o[2], [0, 1], "int")}' if po else (g.offs(x, t) or ('' if t['dim'] in (6, 10) else ', int2(0)'))
            if nm.endswith('_c'): e = f'{t["n"]}.gather_compare({sm}, {u}, {g.src(o[-1], [0], "float")}{of})'
            else: e = f'{t["n"]}.gather({sm}, {u}{of}' + ('' if t.get('depth') else f', component::{C[so.swz[0]]}') + ')'
            tt = dict(t); tt['depth'] = 0; g.texres(o[0], o[3] if po else o[2], e, tt)
        elif nm in ('ld', 'ld_ms'):
            t = g.res(o[2])
            if t['dim'] == 1: e = f'{t["n"]}.read({g.src(o[1], [0], "uint")})'
            else:
                tn, nc, arr = TEX[t['dim']]; q = g.src(o[1], list(range(nc)), 'uint')
                if any(x.off): q = f'({q} + {ty("uint", nc)}({ty("int", nc)}({", ".join(str(v) for v in x.off[:nc])})))'
                if t['dim'] in (2, 7): q = f'uint2({q}, 0u)'
                if arr: q += f', {g.src(o[1], [nc], "uint")}'
                e = f'{t["n"]}.read({q}, {g.src(o[3], [0], "uint") if nm == "ld_ms" else g.src(o[1], [3], "uint")})'
            g.texres(o[0], o[2], e, t)
        elif nm == 'ld_uav_typed':
            t = g.uav[o[2].idx[0][0]]
            if t.get('typed'): g.texres(o[0], o[2], f'{t["T"]}4({t["n"]}[{g.src(o[1], [0], "uint")}], 0, 0, 1)', t)
            else: g.texres(o[0], o[2], f'{t["n"]}.read({g.uavc(o[1], t)})', t)
        elif nm == 'store_uav_typed':
            t = g.uav[o[0].idx[0][0]]
            if t.get('typed'): g.w(f'{t["n"]}[{g.src(o[1], [0], "uint")}] = {g.src(o[2], [0], "uint")};')
            else: g.w(f'{t["n"]}.write({g.src(o[2], [0, 1, 2, 3], t["T"])}, {g.uavc(o[1], t)});')
        elif nm in ('ld_raw', 'ld_structured'):
            st = nm == 'ld_structured'; ro = o[3 if st else 2]; r = g.rawptr(ro); k = g.tmp; g.tmp += 1
            g.w(f'uint a{k} = {g.word(r, g.src(o[1], [0], "uint"), g.src(o[2], [0], "uint") if st else None)};')
            rn = r["n"]; parts = ", ".join(f"{rn}[a{k} + {ro.swz[z]}u]" for z in c)   # (no nested quotes: Python 3.9)
            g.put(o[0], f'{ty("uint", len(c))}({parts})', 'uint')
        elif nm in ('store_raw', 'store_structured'):
            st = nm == 'store_structured'; r = g.rawptr(o[0]); k = g.tmp; g.tmp += 1
            g.w(f'uint a{k} = {g.word(r, g.src(o[1], [0], "uint"), g.src(o[2], [0], "uint") if st else None)};')
            for j, z in enumerate(c): g.w(f'{r["n"]}[a{k} + {j}u] = {g.src(o[-1], [z], "uint")};')
        elif 'atomic_' in nm:
            imm = nm.startswith('imm_'); q = o[1:] if imm else o; r = g.rawptr(q[0]); op = nm.split('atomic_')[1]
            if op in ('alloc', 'consume'): raise Bad('append/consume counters')
            if 'T' in r and 'stride' not in r:
                if op == 'cmp_store': raise Bad('compare-store on an image')
                f = {'iadd': 'fetch_add', 'and': 'fetch_and', 'or': 'fetch_or', 'xor': 'fetch_xor', 'umax': 'fetch_max', 'umin': 'fetch_min', 'imax': 'fetch_max', 'imin': 'fetch_min', 'exch': 'exchange'}.get(op); T = r['T']
                if T == 'float': raise Bad('atomics on float images')
                cc = g.uavc(q[1], r); g.w('{')
                if f: g.w(f'  {T} q = {r["n"]}.atomic_{f}({cc}, {T}4({g.src(q[2], [0], T)})).x;')
                else: g.w(f'  {T}4 e_ = {T}4({g.src(q[2], [0], T)}); {T} c_ = e_.x; while (!{r["n"]}.atomic_compare_exchange_weak({cc}, &e_, {T}4({g.src(q[3], [0], T)})) && e_.x == c_) {{}} {T} q = e_.x;')
                if imm: g.put(o[0], 'q' if T == 'uint' else 'as_type<uint>(q)', 'uint')
                g.w('}'); return
            a = g.src(q[1], [0], 'uint') if r.get('typed') else g.word(r, g.src(q[1], [0], 'uint'), g.src(q[1], [1], 'uint') if r.get('stride') else None); sp = 'threadgroup' if q[0].type == TGSM else 'device'
            f = {'iadd': 'add', 'and': 'and', 'or': 'or', 'xor': 'xor', 'umax': 'max', 'umin': 'min', 'imax': 'max', 'imin': 'min'}.get(op); T = 'int' if op in ('imax', 'imin') else 'uint'
            pt = f'({sp} atomic_{T}*)&{r["n"]}[{a}]'; g.w('{')
            if f: g.w(f'  {T} q = atomic_fetch_{f}_explicit({pt}, {g.src(q[2], [0], T)}, memory_order_relaxed);')
            elif op == 'exch': g.w(f'  uint q = atomic_exchange_explicit({pt}, {g.src(q[2], [0], "uint")}, memory_order_relaxed);')
            else: g.w(f'  uint q = {g.src(q[2], [0], "uint")}, c = q; while (!atomic_compare_exchange_weak_explicit({pt}, &q, {g.src(q[3], [0], "uint")}, memory_order_relaxed, memory_order_relaxed) && q == c) {{}}')
            if imm: g.put(o[0], 'uint(q)' if T == 'uint' else 'as_type<uint>(q)', 'uint')
            g.w('}')
        elif nm == 'sync':
            fl = x.tok >> 11 & 15; m = [f for b_, f in ((2, 'mem_flags::mem_threadgroup'), (4, 'mem_flags::mem_device'), (8, 'mem_flags::mem_device')) if fl & b_]; m = ' | '.join(dict.fromkeys(m)) or 'mem_flags::mem_none'
            if any(u.get('T') for u in g.uav.values()): m += ' | mem_flags::mem_texture'
            if g.s.kind == 'cs': g.w(f'threadgroup_barrier({m});' if fl & 1 else f'atomic_thread_fence({m}, memory_order_seq_cst);')
        elif nm == 'resinfo':
            ro = o[2]; t = g.uav[ro.idx[0][0]] if ro.type == UAV else g.res(ro); tn, nc, arr = TEX[t['dim']]; mode = x.tok >> 11 & 3; lv = '' if ro.type == UAV or t['dim'] in (4, 9) else g.src(o[1], [0], 'uint')
            h = [f'{t["n"]}.get_width({lv})'] + ([f'{t["n"]}.get_height({lv})'] if t['dim'] not in (2, 7) else []) + ([f'{t["n"]}.get_depth({lv})'] if t['dim'] == 5 else []) + ([f'{t["n"]}.get_array_size()'] if arr else [])
            mips = '1u' if ro.type == UAV or t['dim'] in (4, 9) else f'{t["n"]}.get_num_mip_levels()'; h = (h + ['0u'] * 3)[:3] + [mips]; e = [h[ro.swz[k]] for k in c]; idx = [ro.swz[k] for k in c]
            if mode == 2: g.put(o[0], f'{ty("uint", len(c))}({", ".join(e)})', 'uint')
            else: g.put(o[0], f'{ty("float", len(c))}({", ".join(("1.0f / float(" if mode == 1 and i < 3 else "float(") + q + ")" for i, q in zip(idx, e))})', 'float')
        elif nm == 'lod':
            t = g.res(o[2]); u = g.src(o[1], list(range(TEX[t['dim']][1])), 'float'); sm = f's{o[3].idx[0][0]}'; h = [f'{t["n"]}.calculate_clamped_lod({sm}, {u})', f'{t["n"]}.calculate_unclamped_lod({sm}, {u})', '0.0f', '0.0f']
            g.put(o[0], f'{ty("float", len(c))}({", ".join(h[o[2].swz[k]] for k in c)})', 'float')
        elif nm == 'bufinfo':
            r = g.rawptr(o[1]); g.need.add('lens')
            if r.get('dim') == 1: e = f'{r["n"]}.get_width()'
            else: e = f'lens[{r["slot"]}]' + (f' / {r["stride"]}u' if r.get('stride') else '')
            g.put(o[0], f'{ty("uint", len(c))}({e})', 'uint')
        elif nm == 'sampleinfo': raise Bad('sampleinfo')
        else: raise Bad(nm)
    def uavc(g, o, t):
        if t['dim'] == 1: return g.src(o, [0], 'uint')
        tn, nc, arr = TEX[t['dim']]; q = g.src(o, list(range(nc)), 'uint')
        if t['dim'] in (2, 7): q = f'uint2({q}, 0u)'
        return q + (f', {g.src(o, [nc], "uint")}' if arr else '')
    def run(g):
        s = g.s
        if s.kind in ('gs', 'hs', 'ds'): raise Bad({'gs': 'geometry', 'hs': 'hull', 'ds': 'domain'}[s.kind] + ' shader')
        cmp_t = {x.ops[3 if '_po' in x.name else 2].idx[0][0] for x in s.ins if x.name.startswith(('sample_c', 'gather4_c', 'gather4_po_c'))}
        args, temps, siv, interp = [], 0, {}, {}
        for x in s.ins:
            nm = x.name
            if nm == 'customdata':
                if x.tok >> 11 == 3: g.icb = x.data
                continue
            if not nm.startswith('dcl_'): continue
            rt = lambda v: {3: 'int', 4: 'uint'}.get(v & 15, 'float')
            if nm == 'dcl_constantbuffer':
                k, n = x.ops[0].idx[0][0], x.ops[0].idx[1][0]; b = g.buf(); args.append(f'constant uint4 *cb{k} [[buffer({b})]]'); g.bind['cb'].append([k, b, n])
            elif nm == 'dcl_sampler': k = x.ops[0].idx[0][0]; args.append(f'sampler s{k} [[sampler({len(g.bind["samp"])})]]'); g.bind['samp'].append([k, len(g.bind['samp']), (x.tok >> 11 & 15) == 1])
            elif nm == 'dcl_resource':
                k = x.ops[0].idx[0][0]; dim = x.tok >> 11 & 31; T = rt(x.rest[0]); ti = len([q for q in g.bind['srv'] + g.bind['uav'] if q[2] == 'tex']); n = f't{k}'
                if dim == 1: args.append(f'texture_buffer<{T}> {n} [[texture({ti})]]')
                else:
                    tn = TEX[dim][0]; dep = k in cmp_t and T == 'float'; tn2 = tn.replace('texture', 'depth') if dep else tn; args.append(f'{tn2}<{T}{", access::read" if "_ms" in tn else ""}> {n} [[texture({ti})]]')
                g.tex[k] = dict(n=n, dim=dim, T=T, depth=dim != 1 and k in cmp_t); g.bind['srv'].append([k, ti, 'tex', dim, T, bool(g.tex[k]['depth'])])
            elif nm in ('dcl_resource_raw', 'dcl_resource_structured'):
                k = x.ops[0].idx[0][0]; b = g.buf(); st = x.rest[0] if nm.endswith('structured') else 0; args.append(f'device const uint *t{k} [[buffer({b})]]'); g.tex[k] = dict(n=f't{k}', stride=st, slot=b); g.bind['srv'].append([k, b, 'buf', st, 'uint', False])
            elif nm == 'dcl_uav_typed':
                k = x.ops[0].idx[0][0]; dim = x.tok >> 11 & 31; T = rt(x.rest[0]); ti = len([q for q in g.bind['srv'] + g.bind['uav'] if q[2] == 'tex']); n = f'u{k}'
                rd = any(y.name in ('ld_uav_typed',) and y.ops[2].idx[0][0] == k for y in s.ins); acc = 'access::read_write' if rd else 'access::write'
                at = [y for y in s.ins if 'atomic_' in y.name and any(z.type == UAV and z.idx[0][0] == k for z in y.ops[:2])]
                if at and dim == 1: b = g.buf(); args.append(f'device uint *{n} [[buffer({b})]]'); g.uav[k] = dict(n=n, stride=4, slot=b, typed=1, T=T); g.bind['uav'].append([k, b, 'buf', 4, 'uint', True]); continue
                if at: acc = 'access::read_write'; rd = True
                args.append(f'{"texture_buffer" if dim == 1 else TEX[dim][0]}<{T}, {acc}> {n} [[texture({ti})]]'); g.uav[k] = dict(n=n, dim=dim, T=T); g.bind['uav'].append([k, ti, 'tex', dim, T, rd])
            elif nm in ('dcl_uav_raw', 'dcl_uav_structured'):
                k = x.ops[0].idx[0][0]; b = g.buf(); st = x.rest[0] if nm.endswith('structured') else 0; args.append(f'device uint *u{k} [[buffer({b})]]'); g.uav[k] = dict(n=f'u{k}', stride=st, slot=b); g.bind['uav'].append([k, b, 'buf', st, 'uint', True])
            elif nm == 'dcl_tgsm_structured': k = x.ops[0].idx[0][0]; g.tg[k] = dict(n=f'g{k}', stride=x.rest[0], words=x.rest[0] * x.rest[1] // 4)
            elif nm == 'dcl_tgsm_raw': k = x.ops[0].idx[0][0]; g.tg[k] = dict(n=f'g{k}', stride=0, words=x.rest[0] // 4)
            elif nm == 'dcl_temps': temps = x.raw[0]
            elif nm == 'dcl_indexableTemp': g.xt[x.raw[0]] = x.raw[1]
            elif nm == 'dcl_thread_group': g.thread = x.raw[:3]
            elif nm.startswith('dcl_input_ps') and x.ops[0].type == INPUT:
                interp[x.ops[0].idx[0][0]] = x.tok >> 11 & 15
        # ---- interface
        pre, epi, sin, sout = [], [], [], []; kind = s.kind; svn = lambda e: e['name'].upper()
        regs = sorted({e['reg'] for e in s.isgn if e['reg'] < 64}); nv = max(regs, default=0) + 1; onr = max([e['reg'] for e in s.osgn if e['reg'] < 64], default=0) + 1
        lo = lambda e: bits(e['mask'])
        if kind == 'vs':
            for e in s.isgn:
                sw = ''.join(C[k] for k in lo(e))
                if svn(e) == 'SV_VERTEXID': args += ['uint vid [[vertex_id]]', 'uint bvx [[base_vertex]]']; pre.append(f'v[{e["reg"]}].{sw} = vid - bvx;')
                elif svn(e) == 'SV_INSTANCEID': args += ['uint iid [[instance_id]]', 'uint bin [[base_instance]]']; pre.append(f'v[{e["reg"]}].{sw} = iid - bin;')
                elif e['sv'] and svn(e) != 'SV_POSITION': raise Bad('vertex input ' + e['name'])
                else:
                    T = {1: 'uint', 2: 'int'}.get(e['type'], 'float'); sin.append(f'{T}4 a{e["reg"]} [[attribute({e["reg"]})]];'); pre.append(f'v[{e["reg"]}] = as_type<uint4>(in.a{e["reg"]});'); g.bind['attr'].append([e['name'], e['idx'], e['reg'], T])
        if kind == 'ps':
            done = set()
            for e in s.isgn:
                r, n = e['reg'], svn(e); sw = ''.join(C[k] for k in lo(e))
                if n == 'SV_POSITION': args.append('float4 fpos [[position]]') if 'pos' not in done else 0; done.add('pos'); pre.append(f'v[{r}] = as_type<uint4>(float4(fpos.xyz, 1.0f / fpos.w));')
                elif n == 'SV_ISFRONTFACE': args.append('bool ff [[front_facing]]'); pre.append(f'v[{r}].{sw} = ff ? ~0u : 0u;')
                elif n == 'SV_PRIMITIVEID': args.append('uint pid [[primitive_id]]'); pre.append(f'v[{r}].{sw} = pid;')
                elif n == 'SV_SAMPLEINDEX': args.append('uint sid [[sample_id]]'); pre.append(f'v[{r}].{sw} = sid;')
                elif n in ('SV_RENDERTARGETARRAYINDEX', 'SV_VIEWPORTARRAYINDEX'): args.append(f'uint rta{r} [[{"render_target_array_index" if "TARGET" in n else "viewport_array_index"}]]'); pre.append(f'v[{r}].{sw} = rta{r};')
                elif n.startswith('SV_CLIPDISTANCE') or n.startswith('SV_CULLDISTANCE'): raise Bad('clip distance read in a pixel shader')
                elif r not in done:
                    done.add(r); isint = e['type'] in (1, 2); q = {1: 'flat', 3: 'centroid_perspective', 4: 'center_no_perspective', 5: 'centroid_no_perspective', 6: 'sample_perspective', 7: 'sample_no_perspective'}.get(interp.get(r), '')
                    if isint: q = 'flat'
                    sin.append(f'{"uint4" if isint else "float4"} a{r} [[user(r{r}){", " + q if q else ""}]];'); pre.append(f'v[{r}] = {"in.a%d" % r if isint else "as_type<uint4>(in.a%d)" % r};')
        if kind in ('vs', 'ps'):
            done = set(); nclip = 0
            for e in s.osgn:
                r, n = e['reg'], svn(e)
                if kind == 'vs':
                    if n == 'SV_POSITION': sout.append('float4 pos [[position]];'); epi.append(f'ret.pos = as_type<float4>(o[{r}]);')
                    elif n == 'SV_CLIPDISTANCE':
                        for k in lo(e): epi.append(f'ret.clip[{nclip}] = as_type<float>(o[{r}].{C[k]});'); nclip += 1
                    elif n == 'SV_CULLDISTANCE': raise Bad('cull distance')
                    elif n == 'SV_RENDERTARGETARRAYINDEX': sout.append('uint layer [[render_target_array_index]];'); epi.append(f'ret.layer = o[{r}].{C[lo(e)[0]]};')
                    elif n == 'SV_VIEWPORTARRAYINDEX': sout.append('uint vpi [[viewport_array_index]];'); epi.append(f'ret.vpi = o[{r}].{C[lo(e)[0]]};')
                    elif r not in done:
                        done.add(r); isint = e['type'] in (1, 2); sout.append(f'{"uint4" if isint else "float4"} a{r} [[user(r{r})]];'); epi.append(f'ret.a{r} = {"o[%d]" % r if isint else "as_type<float4>(o[%d])" % r};')
                else:
                    if n == 'SV_TARGET': T = {1: 'uint', 2: 'int'}.get(e['type'], 'float'); sout.append(f'{T}4 c{e["idx"]} [[color({e["idx"]})]];'); epi.append(f'ret.c{e["idx"]} = ' + (f'o[{r}];' if T == 'uint' else f'as_type<{T}4>(o[{r}]);')); g.bind['targets'].append([e['idx'], T])
                    elif n in ('SV_DEPTH', 'SV_DEPTHGREATEREQUAL', 'SV_DEPTHLESSEQUAL'): sout.append(f'float d [[depth({dict(SV_DEPTH="any", SV_DEPTHGREATEREQUAL="greater", SV_DEPTHLESSEQUAL="less")[n]})]];'); epi.append('ret.d = oDepth;'); g.bind['flags'].append('depth')
                    elif n == 'SV_COVERAGE': sout.append('uint m [[sample_mask]];'); epi.append('ret.m = oMask;')
                    else: raise Bad('pixel output ' + e['name'])
            if nclip: sout.append(f'float clip [[clip_distance]] [{nclip}];'); g.bind['flags'].append('clip')
        E = ' '.join(epi) + ' return ret;' if sout else 'return;'
        for x in s.ins:
            if x.name == 'customdata' or x.name.startswith('dcl_'): continue
            g.body(x, E)
        # ---- assemble
        for n, a in (('vTid', 'uint3 vTid_ [[thread_position_in_grid]]'), ('vGid', 'uint3 vGid_ [[threadgroup_position_in_grid]]'), ('vTig', 'uint3 vTig_ [[thread_position_in_threadgroup]]'), ('vTigf', 'uint vTigf_ [[thread_index_in_threadgroup]]'), ('vCov', 'uint vCov_ [[sample_mask]]'), ('vPrim', 'uint vPrim_ [[primitive_id]]')):
            if n in g.need: args.append(a); pre.append(f'uint4 {n} = uint4({n}_{", 0, 0, 0" if a.startswith("uint ") else ", 0"});')
        if 'lens' in g.need: b = g.buf(); args.append(f'constant uint *lens [[buffer({b})]]'); g.bind['lens'] = b
        T = HELP
        if g.icb: T += f'constant uint4 icb[{len(g.icb) // 4}] = {{' + ', '.join('uint4(%#xu, %#xu, %#xu, %#xu)' % tuple(g.icb[k:k+4]) for k in range(0, len(g.icb), 4)) + '};\n'
        if sin: T += 'struct In { ' + ' '.join(sin) + ' };\n'; args.insert(0, 'In in [[stage_in]]')
        if sout: T += 'struct Out { ' + ' '.join(dict.fromkeys(sout)) + ' };\n'
        for k, t in g.tg.items(): pre_ = None; args.append(f'threadgroup uint *{t["n"]} [[threadgroup({list(g.tg).index(k)})]]')
        g.bind['tgsm'] = [t['words'] * 4 for t in g.tg.values()]; g.bind['threads'] = list(g.thread or []); g.bind['nbuf'] = g.nbuf; g.bind['lens'] = g.bind.get('lens', -1)
        early = any(x.name == 'dcl_globalFlags' and x.tok >> 13 & 1 for x in s.ins)
        head = {'vs': 'vertex ', 'ps': ('[[early_fragment_tests]] ' if early else '') + 'fragment ', 'cs': 'kernel '}[kind] + ('Out' if sout else 'void')
        T += f'{head} {g.f}({", ".join(dict.fromkeys(args))}) {{\n'
        if sout: T += '    Out ret = {};\n'
        if regs: T += f'    uint4 v[{nv}] = {{}};\n'
        if sout: T += f'    uint4 o[{onr}] = {{}}; float oDepth = 0; uint oMask = ~0u; (void)oDepth; (void)oMask;\n'
        for k in range(temps): T += f'    uint4 r{k} = 0;\n'
        for k, n in g.xt.items(): T += f'    uint4 x{k}[{n}] = {{}};\n'
        T += ''.join(f'    {q}\n' for q in pre) + '\n'.join(g.out) + '\n}\n'
        return T

def rewrite(b, name, layer=None):
    s = Shader(b)
    if layer:   # the vertex shader's own output that names the slice becomes the slice
        for e in s.osgn:
            if e['reg'] == layer[0] and e['mask'] >> layer[1] & 1: e['name'] = 'SV_RenderTargetArrayIndex'; e['sv'] = 4
    g = Gen(s, name); t = g.run(); return t, g.bind
def slice_gs(s):
    """a geometry shader that hands on each of its three vertices unchanged and names the slice from one of their values:
    (what it needs from the vertex shader, register, component) or None"""
    src = None; seen = set(); n = 0
    lay = [e for e in s.osgn if e['name'].upper() == 'SV_RENDERTARGETARRAYINDEX']
    if len(lay) != 1: return None
    for x in s.ins:
        if x.name.startswith('dcl_') or x.name == 'ret': continue
        if x.name in ('emit_stream', 'emit', 'cut', 'cut_stream', 'emit_then_cut', 'emit_then_cut_stream'): n += x.name.startswith('emit'); continue
        if x.name != 'mov' or x.ops[0].type != 2 or x.ops[1].type != INPUT: return None
        o, i = x.ops; r = o.idx[0][0]; v, ir = i.idx[0][0], i.idx[1][0]
        if v is None or ir is None or i.idx[0][1] is not None: return None
        if r == lay[0]['reg'] and o.mask & lay[0]['mask']:
            c = bits(o.mask)[0]; k = (ir, i.swz[c])
            if src not in (None, k) : return None
            src = k
        elif v != n or ir != r or any(i.swz[c] != c for c in bits(o.mask)): return None
    if n != 3 or not src: return None
    return s.isgn, src[0], src[1]
if __name__ == '__main__':
    if sys.argv[1] == '--list':
        for x in Shader(open(sys.argv[2], 'rb').read()).ins: print(x.name)
    else:
        t, b = rewrite(open(sys.argv[1], 'rb').read(), sys.argv[3]); open(sys.argv[2], 'w').write(t); json.dump(b, open(sys.argv[2] + '.json', 'w'))
