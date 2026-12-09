"""gschema.py <schemas folder> [out]: GSettings schemas (*.gschema.xml) -> gschemas.compiled, what Debian's postinst makes
with glib-compile-schemas, written here so converting a GTK program needs no GLib tool on the Mac and runs no lifted one.

The file is a GVDB table (GLib's gvdb-format.h): a 24-byte header ("GVariant", version 0, options 0, the root table's
start and end), then hash tables of 24-byte items (hash, parent, key start, key size, type, value start and end; no bloom
filter; an item's bucket is its full key's hash modulo the bucket count, items sorted by bucket) and the values they
point at: 'v' a serialised GVariant of type v (8-aligned), 'H' a nested table, 'L' a list of item numbers. The root maps
each schema id to its table, each a child of the root's item "" (its 'L' lists the schemas). A schema's table holds ".path", ".gettext-domain", ".extends", ".list-of" (strings) and
one item per key, each a child of the item "" (whose 'L' lists them, which is how GSettings lists keys); a key's value is
the tuple GLib's compiler writes: the default, then (y-tagged) the enum ('e'), flags ('f') or choices ('c') table and
the range ('r'). A child schema is the key "<name>/" holding the child's id. The enum, flags and choice tables are
GLib's strinfo: per entry a 32-bit value, then 0xff, the string, a nul, zero padding and 0xff, a multiple of 4 bytes and
at least 8. Defaults are GVariant text (true, 5, 'text', ['a', 'b'], (1, 2), uint32 5, @as [] ...).

Refused by name (a schema then needs GLib's own tool): localised defaults (l10n), aliases, <override>. """
import os
import re
import struct
import sys
import xml.etree.ElementTree as ET

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ostree import gv_build   # noqa: E402  (GVariant normal form, the inverse of gv_parse)


class Bad(Exception):
    pass


# ---------------------------------------------------------------- GVariant text (the subset schemas use)
def parse_text(t, s):
    """GVariant text s as a value of type t (for gv_build): booleans, integers, doubles, strings, arrays, tuples,
    maybes, with type annotations (@as [], uint32 5)"""
    p = _P(s)
    v = p.value(t)
    p.ws()
    if p.i != len(p.s): raise Bad(f'GVariant text {s!r}: trailing {p.s[p.i:]!r}')
    return v


class _P:
    WORDS = {'byte': 'y', 'int16': 'n', 'uint16': 'q', 'int32': 'i', 'uint32': 'u', 'int64': 'x', 'uint64': 't',
             'handle': 'h', 'double': 'd', 'boolean': 'b', 'string': 's', 'objectpath': 'o', 'signature': 'g'}

    def __init__(self, s): self.s, self.i = s, 0

    def ws(self):
        while self.i < len(self.s) and self.s[self.i].isspace(): self.i += 1

    def peek(self): self.ws(); return self.s[self.i] if self.i < len(self.s) else ''

    def take(self, c):
        if self.peek() != c: raise Bad(f'GVariant text {self.s!r}: {c!r} expected at {self.i}')
        self.i += 1

    def value(self, t):
        self.ws()
        if self.s.startswith('@', self.i):               # @as []: the type is said, and must be ours
            m = re.compile(r'@(\S+)').match(self.s, self.i); self.i = m.end()
            if m.group(1) != t: raise Bad(f'GVariant text {self.s!r}: @{m.group(1)} where {t} is the key type')
        m = re.compile(r'([a-z0-9]+)\s+').match(self.s, self.i)
        if m and m.group(1) in self.WORDS:
            if self.WORDS[m.group(1)] != t: raise Bad(f'GVariant text {self.s!r}: {m.group(1)} where {t} is the key type')
            self.i = m.end()
        c = t[0]
        if c == 'b':
            for w, v in (('true', True), ('false', False)):
                if self.s.startswith(w, self.i): self.i += len(w); return v
            raise Bad(f'GVariant text {self.s!r}: a boolean expected')
        if c in 'ynqiuxth':
            m = re.compile(r'[-+]?(0x[0-9a-fA-F]+|0[0-7]*|[1-9][0-9]*)').match(self.s, self.i)
            if not m: raise Bad(f'GVariant text {self.s!r}: an integer expected')
            self.i = m.end(); return int(m.group(0), 0)
        if c == 'd':
            m = re.compile(r'[-+]?(inf|nan|[0-9]*\.?[0-9]+([eE][-+]?[0-9]+)?)').match(self.s, self.i)
            if not m: raise Bad(f'GVariant text {self.s!r}: a number expected')
            self.i = m.end(); return float(m.group(0))
        if c in 'sog':
            q = self.s[self.i]
            if q not in '\'"': raise Bad(f'GVariant text {self.s!r}: a string expected')
            self.i += 1; out = []
            while self.i < len(self.s) and self.s[self.i] != q:
                ch = self.s[self.i]
                if ch == '\\':
                    self.i += 1; e = self.s[self.i]
                    if e == 'u': out.append(chr(int(self.s[self.i + 1:self.i + 5], 16))); self.i += 4
                    elif e == 'U': out.append(chr(int(self.s[self.i + 1:self.i + 9], 16))); self.i += 8
                    else: out.append({'n': '\n', 't': '\t', 'r': '\r', 'a': '\a', 'b': '\b', 'f': '\f', 'v': '\v'}.get(e, e))
                else: out.append(ch)
                self.i += 1
            self.take(q); return ''.join(out)
        if c == 'a':
            et = t[1:]
            if et.startswith('{'): raise Bad(f'GVariant text {self.s!r}: dictionaries are not read here')
            self.take('['); out = []
            while self.peek() != ']':
                out.append(self.value(et))
                if self.peek() == ',': self.i += 1
            self.take(']'); return out
        if c == '(':
            ms = _members(t[1:-1]); self.take('('); out = []
            for k, m in enumerate(ms):
                out.append(self.value(m))
                if k + 1 < len(ms) or self.peek() == ',': self.take(',')
            self.take(')'); return tuple(out)
        raise Bad(f'GVariant text {self.s!r}: type {t} is not read here')


def _members(sig):
    out, k = [], 0
    while k < len(sig):
        j = k
        while sig[j] in 'am': j += 1
        if sig[j] in '({':
            d, j2 = 0, j
            while True:
                d += sig[j2] in '({'; d -= sig[j2] in ')}'; j2 += 1
                if d == 0: break
            out.append(sig[k:j2]); k = j2
        else: out.append(sig[k:j + 1]); k = j + 1
    return out


# ---------------------------------------------------------------- strinfo (gio/strinfo.c)
def strinfo(items):
    """[(string, value)] -> the 'au' bytes GSettings reads enum, flags and choice tables from"""
    b = bytearray()
    for st, v in items:
        e = st.encode()
        f = b'\xff' + e + b'\x00'
        f += b'\x00' * ((-(len(f) + 1)) % 4)
        if len(f) + 1 < 8: f += b'\x00' * 4
        b += struct.pack('<I', v) + f + b'\xff'
    return bytes(b)


# ---------------------------------------------------------------- the schemas
def read_schemas(folder):
    """{schema id: {'.path': .., '.gettext-domain': .., keys: {name: (type, value tuple items)}, children}} from every
    *.gschema.xml in folder"""
    enums, schemas, docs = {}, {}, []
    for fn in sorted(os.listdir(folder)):
        if not fn.endswith('.gschema.xml'): continue
        raw = open(os.path.join(folder, fn), 'rb').read()
        if b'<!ENTITY' in raw or b'<!DOCTYPE' in raw: raise Bad(f'{fn}: a document type or entity (schemas have none)')
        docs.append((fn, ET.fromstring(raw)))
    for fn, root in docs:
        for e in root:
            if e.tag in ('enum', 'flags'):
                enums[e.get('id')] = (e.tag, [(v.get('nick'), int(v.get('value'), 0)) for v in e.findall('value')])
    for fn, root in docs:
        dom = root.get('gettext-domain')
        for s in root.findall('schema'):
            sid = s.get('id'); out = {'meta': {}, 'keys': {}, 'children': {}}
            for a, k in (('path', '.path'), ('gettext-domain', '.gettext-domain'), ('extends', '.extends'), ('list-of', '.list-of')):
                v = s.get(a) or (dom if a == 'gettext-domain' else None)
                if v: out['meta'][k] = v
            if s.find('override') is not None: raise Bad(f'{fn}: {sid}: <override> is not read here')
            for c in s.findall('child'): out['children'][c.get('name') + '/'] = c.get('schema')
            for k in s.findall('key'):
                name = k.get('name'); d = k.find('default')
                if d is None: raise Bad(f'{fn}: {sid}.{name}: no default')
                if d.get('l10n'): raise Bad(f'{fn}: {sid}.{name}: a localised default is not read here')
                if k.find('aliases') is not None: raise Bad(f'{fn}: {sid}.{name}: aliases are not read here')
                extra = []
                if k.get('enum') or k.get('flags'):
                    kind = 'enum' if k.get('enum') else 'flags'
                    t = 's' if kind == 'enum' else 'as'
                    ek, vals = enums[k.get(kind)]
                    extra.append(('e' if kind == 'enum' else 'f', strinfo(vals)))
                else:
                    t = k.get('type')
                    ch = k.find('choices')
                    if ch is not None: extra.append(('c', strinfo([(c.get('value'), 0) for c in ch.findall('choice')])))
                rg = k.find('range')
                if rg is not None: extra.append(('r', (parse_text(t, rg.get('min')), parse_text(t, rg.get('max')))))
                out['keys'][name] = (t, parse_text(t, d.text or ''), extra)
            schemas[sid] = out
    return schemas


def _key_value(t, default, extra):
    """a key's tuple as GLib's compiler serialises it: the default, then each (y-tagged) piece; wrapped as type v"""
    types, vals = [t], [default]
    for tag, piece in extra:
        if tag == 'r': types.append(f'(y({t}{t}))'); vals.append((ord('r'), piece))
        else: types.append('(yau)'); vals.append((ord(tag), list(struct.unpack(f'<{len(piece) // 4}I', piece))))
    tt = '(' + ''.join(types) + ')'
    return gv_build('v', (tt, tuple(vals)))


# ---------------------------------------------------------------- GVDB
def _hash(key):
    h = 5381
    for c in key.encode():
        h = (h * 33 + (c - 256 if c >= 128 else c)) & 0xffffffff
    return h


class _File:
    def __init__(self): self.b = bytearray(24)

    def add(self, data, align):
        self.b += b'\0' * ((-len(self.b)) % align); s = len(self.b); self.b += data; return s, len(self.b)


def _table(f, entries):
    """entries: [(full key, parent full key or None, type, payload)] (payload: v bytes, a nested entries list, or None for
    an 'L' list filled from the children) -> (start, end) of the hash table written into f"""
    nb = max(1, len(entries))
    order = sorted(range(len(entries)), key=lambda k: (_hash(entries[k][0]) % nb, k))
    index = {entries[k][0]: i for i, k in enumerate(order)}
    children = {}
    for k in order:
        key, parent = entries[k][0], entries[k][1]
        if parent is not None: children.setdefault(parent, []).append(index[key])
    ptrs = []
    for k in order:
        key, parent, typ, payload = entries[k]
        if typ == 'v': ptrs.append(f.add(payload, 8))
        elif typ == 'H': ptrs.append(_table(f, payload))
        else: ptrs.append(f.add(struct.pack(f'<{len(children.get(key, []))}I', *children.get(key, [])), 4))
    keys = []
    for k in order:
        key, parent = entries[k][0], entries[k][1]
        own = key[len(parent):] if parent is not None else key
        keys.append(f.add(own.encode(), 1) if own else (0, 0))
    buckets = [0] * nb
    for i in range(nb - 1, -1, -1):
        first = next((j for j, k in enumerate(order) if _hash(entries[k][0]) % nb == i), None)
        buckets[i] = first if first is not None else (buckets[i + 1] if i + 1 < nb else len(order))
    hdr = struct.pack('<II', 5 << 27, nb) + struct.pack(f'<{nb}I', *buckets)      # bloom shift 5, no bloom words: as GLib
    items = b''
    for j, k in enumerate(order):
        key, parent, typ, _ = entries[k]
        ks, ke = keys[j]
        items += struct.pack('<IIIHccII', _hash(key), index[parent] if parent is not None else 0xffffffff, ks, ke - ks,
                             typ.encode(), b'\0', *ptrs[j])
    return f.add(hdr + items, 4)


def compile_schemas(folder):
    """the gschemas.compiled bytes for the *.gschema.xml in folder"""
    schemas = read_schemas(folder)
    root = [('', None, 'L', None)]        # the root lists its schemas as GLib's does (gvdb_table_list (root, ""))
    for sid in sorted(schemas):
        s = schemas[sid]; es = []
        for k, v in sorted(s['meta'].items()): es.append((k, None, 'v', gv_build('v', ('s', v))))
        if s['keys'] or s['children']:
            es.append(('', None, 'L', None))
            for name, (t, default, extra) in sorted(s['keys'].items()): es.append((name, '', 'v', _key_value(t, default, extra)))
            for name, child in sorted(s['children'].items()): es.append((name, '', 'v', gv_build('v', ('s', child))))
        root.append((sid, '', 'H', es))
    f = _File()
    start, end = _table(f, root)
    f.b[0:24] = b'GVariant' + struct.pack('<IIII', 0, 0, start, end)
    return bytes(f.b)


def main(a):
    folder = a[0]; out = a[1] if len(a) > 1 else os.path.join(folder, 'gschemas.compiled')
    b = compile_schemas(folder)
    open(out + '.tmp', 'wb').write(b); os.replace(out + '.tmp', out)
    print(f'gschema: {out} ({len(b)} bytes)')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
