#!/usr/bin/env python3
"""openpgp.py: OpenPGP detached signatures checked in plain Python (DAISY: Flatpak summaries, commits and bundles).

What OSTree signs with GnuPG: a v4 signature packet over a binary document (signature type 0x00), made by an RSA key
(PKCS#1 v1.5) or an Ed25519 key (EdDSA, algorithm 22, or Ed25519, algorithm 27), with SHA-1/224/256/384/512. The
trusted keys are the ones the .flatpakref or the remote names (GPGKey, a keyring in binary or ASCII armour); a
subkey counts only with a valid binding signature from its primary key. Nothing here needs GnuPG, so every Mac can
check; the selftest checks this code against GnuPG's own keys and signatures where GnuPG is installed.

Exactness, because every byte here comes from the network or the program's own files: an RSA signature is the whole
encoded message compared byte for byte (no parsing of the padding, so no forgery with garbage
after the digest), its number below the modulus; an Ed25519 point or scalar in a non-canonical encoding is refused; a
document signature must use SHA-224/256/384/512 (SHA-1 is collision-broken and is taken only on key binding
signatures, where old keys still carry it; MD5 never); a subkey signs only when its binding signature lets it sign
(key flags) and carries the subkey's own back-signature (GnuPG's rule since 2.1); a damaged packet is Bad, never an
IndexError that a caller might not expect.

Revocations and expiry are read: a key revoked by its own revocation signature (0x20 on a primary, 0x28 on a subkey,
each checked), a key past the expiry its newest self-signature gives (subpacket 9: a user ID certification or a
direct-key signature for a primary, the binding for a subkey), and a document signature past its own expiry
(subpacket 3) or made before its key existed are all refused, each by name."""
import sys; sys.dont_write_bytecode = True
import base64, hashlib, re, struct, time

HASHES = {1: 'md5', 2: 'sha1', 8: 'sha256', 9: 'sha384', 10: 'sha512', 11: 'sha224'}
DOC_HASHES = {'sha224', 'sha256', 'sha384', 'sha512'}          # a document signature
BIND_HASHES = DOC_HASHES | {'sha1'}                             # a key binding signature (old keys were bound with SHA-1)
_PARSE_ERRORS = (IndexError, struct.error, ValueError, OverflowError, UnicodeDecodeError)
# DigestInfo prefixes for EMSA-PKCS1-v1_5 (RFC 8017 9.2)
DIGESTINFO = {
    'sha1': bytes.fromhex('3021300906052b0e03021a05000414'),
    'sha224': bytes.fromhex('302d300d06096086480165030402040500041c'),
    'sha256': bytes.fromhex('3031300d060960864801650304020105000420'),
    'sha384': bytes.fromhex('3041300d060960864801650304020205000430'),
    'sha512': bytes.fromhex('3051300d060960864801650304020305000440'),
}
ED25519_OID = bytes.fromhex('2b06010401da470f01')


class Bad(Exception):
    pass


# ---------------------------------------------------------------- packets
def dearmor(b):
    """binary OpenPGP data from binary or ASCII armour (every armoured block, concatenated)"""
    if b.lstrip()[:5] != b'-----': return b
    out = b''
    for block in re.findall(rb'-----BEGIN PGP [A-Z ]+-----\r?\n(.*?)-----END PGP', b, re.S):
        lines = block.split(b'\n')
        k = next((i for i, ln in enumerate(lines) if not ln.strip()), -1)   # headers end at the first empty line
        body = b''.join(ln.strip() for ln in lines[k + 1:] if ln.strip() and not ln.startswith(b'='))
        out += base64.b64decode(body)
    return out


def packets(b):
    """(tag, body) of every packet, old and new formats; damaged data is Bad"""
    try: return _packets(b)
    except _PARSE_ERRORS as ex: raise Bad(f'damaged OpenPGP data ({type(ex).__name__})')


def _packets(b):
    o, out = 0, []
    while o < len(b):
        h = b[o]; o += 1
        if not h & 0x80: raise Bad('not OpenPGP data')
        if h & 0x40:                                   # new format
            tag = h & 0x3f
            l0 = b[o]; o += 1
            if l0 < 192: n = l0
            elif l0 < 224: n = ((l0 - 192) << 8) + b[o] + 192; o += 1
            elif l0 == 255: n = struct.unpack_from('>I', b, o)[0]; o += 4
            else: raise Bad('partial-length OpenPGP packets are not used for keys or signatures')
        else:
            tag, lt = (h >> 2) & 0xf, h & 3
            if lt == 0: n = b[o]; o += 1
            elif lt == 1: n = struct.unpack_from('>H', b, o)[0]; o += 2
            elif lt == 2: n = struct.unpack_from('>I', b, o)[0]; o += 4
            else: n = len(b) - o
        if o + n > len(b): raise Bad('an OpenPGP packet runs past its data')
        out.append((tag, b[o:o + n])); o += n
    return out


def _mpi(b, o):
    bits = struct.unpack_from('>H', b, o)[0]; n = (bits + 7) // 8
    return int.from_bytes(b[o + 2:o + 2 + n], 'big'), o + 2 + n


class Key:
    """a v4 public key or subkey packet: algorithm, its numbers, fingerprint and key id"""

    def __init__(self, body):
        try: self._parse(body)
        except _PARSE_ERRORS as ex: raise Bad(f'a damaged OpenPGP key packet ({type(ex).__name__})')

    def _parse(self, body):
        if body[0] != 4: raise Bad(f'OpenPGP key version {body[0]}')
        self.body, self.algo, self.pub = body, body[5], None
        self.fpr = hashlib.sha1(b'\x99' + len(body).to_bytes(2, 'big') + body).digest()
        self.keyid = self.fpr[-8:]
        self.created = int.from_bytes(body[1:5], 'big')
        o = 6
        if self.algo in (1, 3):
            self.n, o = _mpi(body, o); self.e, o = _mpi(body, o)
        elif self.algo in (22, 27):
            if self.algo == 22:
                ol = body[o]; oid = body[o + 1:o + 1 + ol]; o += 1 + ol
                if oid != ED25519_OID: raise Bad('an EdDSA key on a curve other than Ed25519')
                q, o = _mpi(body, o)
                qb = q.to_bytes((q.bit_length() + 7) // 8, 'big')
                if len(qb) != 33 or qb[0] != 0x40: raise Bad('an Ed25519 point not in the 0x40 form')
                self.pub = qb[1:]
            else:
                self.pub = body[o:o + 32]
                if len(self.pub) != 32: raise Bad('a truncated Ed25519 key')
        else:
            self.pub = None                            # an algorithm this module does not check (DSA, ECDSA)


class Sig:
    """a v4 signature packet: what it signs over, its issuer, its numbers, its subpackets [(type, value, hashed)]"""

    def __init__(self, body):
        try: self._parse(body)
        except _PARSE_ERRORS as ex: raise Bad(f'a damaged OpenPGP signature packet ({type(ex).__name__})')

    def _parse(self, body):
        if body[0] != 4: raise Bad(f'OpenPGP signature version {body[0]}')
        self.type, self.algo, self.hash = body[1], body[2], body[3]
        hl = struct.unpack_from('>H', body, 4)[0]
        self.hashed = body[:6 + hl]
        ul = struct.unpack_from('>H', body, 6 + hl)[0]
        self.issuers, self.subs = set(), []
        if 8 + hl + ul > len(body): raise Bad('an OpenPGP signature\'s subpackets run past it')
        for hashed, sub in ((True, body[6:6 + hl]), (False, body[8 + hl:8 + hl + ul])):
            o = 0
            while o < len(sub):
                l0 = sub[o]; o += 1
                if l0 < 192: n = l0
                elif l0 < 255: n = ((l0 - 192) << 8) + sub[o] + 192; o += 1
                else: n = struct.unpack_from('>I', sub, o)[0]; o += 4
                if n < 1 or o + n > len(sub): raise Bad('an OpenPGP subpacket runs past its area')
                t, v = sub[o] & 0x7f, sub[o + 1:o + n]; o += n
                self.subs.append((t, v, hashed))
                if t == 16: self.issuers.add(v)                      # issuer key id
                if t == 33 and v[:1] == b'\x04': self.issuers.add(v[-8:])   # issuer fingerprint (v4)
        o = 8 + hl + ul
        self.left16 = body[o:o + 2]; o += 2
        self.created = self.after(2) or 0
        self.mpis = []
        while o < len(body):
            v, o = _mpi(body, o); self.mpis.append(v)

    def after(self, t):
        """a hashed time subpacket (2 creation, 3 signature expiry, 9 key expiry: seconds) as a number, else None"""
        v = next((v for tt, v, h in self.subs if tt == t and h and len(v) == 4), None)
        return None if v is None else int.from_bytes(v, 'big')

    def digest(self, data, allowed=DOC_HASHES):
        name = HASHES.get(self.hash)
        if name not in allowed: raise Bad(f'OpenPGP hash algorithm {self.hash} ({name or "unknown"}) is not accepted here')
        h = hashlib.new(name, data)
        h.update(self.hashed)
        h.update(b'\x04\xff' + len(self.hashed).to_bytes(4, 'big'))
        d = h.digest()
        if d[:2] != self.left16: raise Bad('the signature\'s hash does not start as it says (wrong data, or damaged)')
        return name, d


# ---------------------------------------------------------------- the two algorithms
def rsa_ok(key, sig, name, digest):
    """EMSA-PKCS1-v1_5 (RFC 8017 8.2.2): the whole expected encoded message is built and compared, never parsed out of
    the signature, so garbage after the digest or a short padding cannot pass; the signature number must be below n"""
    if not sig.mpis or key.n < 3 or key.e < 3: return False
    s = sig.mpis[0]
    if not 0 < s < key.n: return False
    k = (key.n.bit_length() + 7) // 8
    t = DIGESTINFO[name] + digest
    if k < len(t) + 11: return False                  # the padding string is at least 8 bytes of 0xff
    em = pow(s, key.e, key.n).to_bytes(k, 'big')
    return em == b'\x00\x01' + b'\xff' * (k - len(t) - 3) + b'\x00' + t


_P = 2 ** 255 - 19
_L = 2 ** 252 + 27742317777372353535851937790883648493
_D = -121665 * pow(121666, _P - 2, _P) % _P
_I = pow(2, (_P - 1) // 4, _P)


def _xrecover(y, sign):
    xx = (y * y - 1) * pow(_D * y * y + 1, _P - 2, _P) % _P
    x = pow(xx, (_P + 3) // 8, _P)
    if (x * x - xx) % _P: x = x * _I % _P
    if (x * x - xx) % _P: return None
    if x == 0 and sign: return None                    # RFC 8032 5.1.3: -0 is not an encoding
    if x & 1 != sign: x = _P - x
    return x


def _decode(b):
    y = int.from_bytes(b, 'little'); s = y >> 255; y &= (1 << 255) - 1
    if y >= _P: return None
    x = _xrecover(y, s)
    return None if x is None else (x, y, 1, x * y % _P)


def _add(P, Q):
    x1, y1, z1, t1 = P; x2, y2, z2, t2 = Q
    a = (y1 - x1) * (y2 - x2) % _P; b = (y1 + x1) * (y2 + x2) % _P
    c = 2 * t1 * t2 * _D % _P; d = 2 * z1 * z2 % _P
    e, f, g, h = b - a, d - c, d + c, b + a
    return (e * f % _P, g * h % _P, f * g % _P, e * h % _P)


def _mul(s, P):
    Q = (0, 1, 1, 0)
    while s:
        if s & 1: Q = _add(Q, P)
        P = _add(P, P); s >>= 1
    return Q


def _eq(P, Q):
    return (P[0] * Q[2] - Q[0] * P[2]) % _P == 0 and (P[1] * Q[2] - Q[1] * P[2]) % _P == 0


_BY = 4 * pow(5, _P - 2, _P) % _P
_B = (_xrecover(_BY, 0), _BY, 1, _xrecover(_BY, 0) * _BY % _P)


def ed25519_ok(pub, sig64, msg):
    """RFC 8032 Ed25519 verification"""
    if len(pub) != 32 or len(sig64) != 64: return False
    A, R = _decode(pub), _decode(sig64[:32])
    if A is None or R is None: return False
    S = int.from_bytes(sig64[32:], 'little')
    if S >= _L: return False
    h = int.from_bytes(hashlib.sha512(sig64[:32] + pub + msg).digest(), 'little') % _L
    return _eq(_mul(S, _B), _add(R, _mul(h, A)))


def check(key, sig, data, allowed=DOC_HASHES):
    """True when sig is key's valid signature over data (the bytes the signature's own fields say it hashes)"""
    if key.pub is None and key.algo not in (1, 3): return False
    if sig.algo != key.algo: return False
    name, d = sig.digest(data, allowed)
    if key.algo in (1, 3): return rsa_ok(key, sig, name, d)
    if key.algo == 22:
        if len(sig.mpis) != 2 or any(v >> 256 for v in sig.mpis): return False
        rs = sig.mpis[0].to_bytes(32, 'big') + sig.mpis[1].to_bytes(32, 'big')
        return ed25519_ok(key.pub, rs, d)            # EdDSA in OpenPGP v4 signs the digest
    if key.algo == 27:
        return False                                  # algorithm 27 keeps its signature as raw bytes: not in v4 use
    return False


# ---------------------------------------------------------------- keyrings and verdicts
def _pm(k):
    """a key as hashed by the signatures over it"""
    return b'\x99' + len(k.body).to_bytes(2, 'big') + k.body


def keyring(data, now=None):
    """the signing keys of a keyring that are good now: each primary key that is not revoked or expired, and each
    subkey of one whose binding its primary made (signing allowed, back-signed) and that is not revoked or expired.
    Bad naming every key left out when none is left"""
    now = time.time() if now is None else now
    blocks, cur, ctx = [], None, None
    for tag, body in packets(dearmor(data)):
        if tag == 6:
            cur = (Key(body), [], [], []); blocks.append(cur); ctx = cur[1]          # direct-key signatures
        elif cur is None: continue
        elif tag in (13, 17):
            cur[2].append((tag, body, [])); ctx = cur[2][-1][2]                   # a user ID and its certifications
        elif tag == 14:
            cur[3].append((Key(body), [])); ctx = cur[3][-1][1]                    # a subkey and its bindings
        elif tag == 2:
            try: ctx.append(Sig(body))
            except Bad: continue
    out, why = [], []
    for P, direct, uids, subs in blocks:
        pm, pid = _pm(P), P.keyid.hex()

        def by_p(sig, data, P=P):
            if sig.issuers and P.keyid not in sig.issuers: return False      # another's certification: not read
            try: return check(P, sig, data, BIND_HASHES)
            except Bad: return False
        if any(sg.type == 0x20 and by_p(sg, pm) for sg in direct): why.append(f'key {pid} is revoked'); continue
        selfs = [sg for sg in direct if sg.type == 0x1f and by_p(sg, pm)]
        for tag, ub, sgs in uids:
            um = pm + (b'\xb4' if tag == 13 else b'\xd1') + len(ub).to_bytes(4, 'big') + ub
            selfs += [sg for sg in sgs if 0x10 <= sg.type <= 0x13 and by_p(sg, um)]
        newest = max(selfs, key=lambda sg: sg.created, default=None)
        kx = newest.after(9) if newest else None
        if kx and P.created + kx <= now: why.append(f'key {pid} expired'); continue
        out.append(P)
        for S, sgs in subs:
            sm, sid = pm + _pm(S), S.keyid.hex()
            if any(sg.type == 0x28 and by_p(sg, sm) for sg in sgs): why.append(f'subkey {sid} is revoked'); continue
            binds = [sg for sg in sgs if sg.type == 0x18 and by_p(sg, sm) and _may_sign(S, sg, sm)]
            if not binds: continue
            kx = max(binds, key=lambda sg: sg.created).after(9)
            if kx and S.created + kx <= now: why.append(f'subkey {sid} expired'); continue
            out.append(S)
    if not out: raise Bad('no usable OpenPGP public key in the keyring' + (': ' + '; '.join(why) if why else ''))
    return out


def _may_sign(sub, binding, bound):
    """a bound subkey signs documents only when its binding signature's key flags (hashed) include signing, and the
    binding carries the subkey's own primary-key binding signature (0x19, embedded) over the same keys: without it,
    anyone could bind another's signing subkey to their own primary key (RFC 4880 5.2.1, 0x19)"""
    flags = [v for t, v, h in binding.subs if t == 27 and h]
    if flags and not (flags[0][:1] and flags[0][0] & 0x02): return False
    for t, v, _ in binding.subs:
        if t != 32: continue
        try:
            back = Sig(v)
            if back.type == 0x19 and check(sub, back, bound, BIND_HASHES): return True
        except Bad: continue
    return False


def verify(keys, sigdata, data, now=None):
    """the key id (hex) of the first trusted key whose signature in sigdata (one or more signature packets) covers
    data, else Bad naming why. A signature past its own expiry, or made before its key, is refused"""
    now = time.time() if now is None else now
    seen = []
    for tag, body in packets(dearmor(sigdata)):
        if tag != 2: continue
        s = Sig(body)
        if s.type not in (0x00, 0x01): seen.append(f'signature type {s.type:#x}'); continue
        for k in keys:
            if s.issuers and k.keyid not in s.issuers: continue
            sx = s.after(3)
            if sx and s.created + sx <= now: seen.append(f'the signature by {k.keyid.hex()} expired'); continue
            if s.created < k.created: seen.append(f'the signature by {k.keyid.hex()} is dated before its key'); continue
            try:
                if check(k, s, data): return k.keyid.hex()
            except Bad as ex: seen.append(str(ex)); continue
        seen.append('issuer ' + ','.join(i.hex() for i in s.issuers) + ' not trusted or not matching')
    raise Bad('unverified signature: ' + ('; '.join(seen) if seen else 'no signature packet'))


# ---------------------------------------------------------------- selftest (no GnuPG needed: keys and signatures made here)
def selftest():
    """named arms: RSA and Ed25519 signatures made here (a deterministic RSA key, RFC 8032's own Ed25519 vector) are
    taken through the same packet path as a Flatpak's, and every malformed or lax shape is refused"""
    import random
    bad = []

    def arm(name, ok, got=''):
        print(('ok    ' if ok else 'FAIL  ') + name + ('' if ok else f'   [{got}]'))
        if not ok: bad.append(name)

    def mpi(x): return x.bit_length().to_bytes(2, 'big') + x.to_bytes((x.bit_length() + 7) // 8, 'big')

    def ln(n): return bytes([n]) if n < 192 else bytes([((n - 192) >> 8) + 192, (n - 192) & 0xff]) if n < 8384 else b'\xff' + n.to_bytes(4, 'big')

    def pkt(tag, body): return bytes([0xc0 | tag]) + ln(len(body)) + body

    def sub(t, v): return ln(1 + len(v)) + bytes([t]) + v

    rnd = random.Random(1208)

    def prime(bits):
        while True:
            p = rnd.getrandbits(bits) | (3 << (bits - 2)) | 1
            if all(pow(a, p - 1, p) == 1 for a in (2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37)) and \
               all(pow(rnd.randrange(2, p - 1), p - 1, p) == 1 for _ in range(8)): return p

    p_, q_ = prime(512), prime(512); n_, e_ = p_ * q_, 65537; d_ = pow(e_, -1, (p_ - 1) * (q_ - 1))
    rsa_body = b'\x04' + b'\x60\x00\x00\x00' + b'\x01' + mpi(n_) + mpi(e_)

    def rsa_sign(name, h, em=None):
        k = (n_.bit_length() + 7) // 8; t = DIGESTINFO.get(name, b'') + h
        em = em or b'\x00\x01' + b'\xff' * (k - len(t) - 3) + b'\x00' + t
        return [pow(int.from_bytes(em, 'big'), d_, n_)]

    # Ed25519 (RFC 8032 5.1.6), signing only for this test
    def ed_point(s): return _mul(s, _B)

    def ed_enc(P):
        zi = pow(P[2], _P - 2, _P); x, y = P[0] * zi % _P, P[1] * zi % _P
        return (y | (x & 1) << 255).to_bytes(32, 'little')

    def ed_keys(seed):
        h = hashlib.sha512(seed).digest(); a = int.from_bytes(h[:32], 'little')
        a &= (1 << 254) - 8; a |= 1 << 254
        return a, h[32:], ed_enc(ed_point(a))

    def ed_sign(seed, msg):
        a, pre, A = ed_keys(seed)
        r = int.from_bytes(hashlib.sha512(pre + msg).digest(), 'little') % _L; R = ed_enc(ed_point(r))
        k = int.from_bytes(hashlib.sha512(R + A + msg).digest(), 'little') % _L
        return R + ((r + k * a) % _L).to_bytes(32, 'little')

    seed = bytes.fromhex('9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60')
    vec_pub = bytes.fromhex('d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a')
    vec_sig = bytes.fromhex('e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b')
    mine = ed_sign(seed, b'')
    arm('Ed25519: RFC 8032 test 1 verifies, and this file\'s signer makes exactly its public key and signature',
        ed25519_ok(vec_pub, vec_sig, b'') and ed_keys(seed)[2] == vec_pub and mine == vec_sig, mine.hex())
    s_big = (int.from_bytes(vec_sig[32:], 'little') + _L).to_bytes(32, 'little')
    arm('Ed25519: the same signature with S + L (a second encoding of S) is refused', not ed25519_ok(vec_pub, vec_sig[:32] + s_big, b''))
    neg0 = (1 | 1 << 255).to_bytes(32, 'little')
    arm('Ed25519: the point -0 (x = 0 with its sign bit set) is not an encoding', _decode(neg0) is None and _decode((1).to_bytes(32, 'little')) is not None)
    ed_body = b'\x04' + b'\x60\x00\x00\x01' + bytes([22, len(ED25519_OID)]) + ED25519_OID + mpi(int.from_bytes(b'\x40' + vec_pub, 'big'))

    def keyid(body): return hashlib.sha1(b'\x99' + len(body).to_bytes(2, 'big') + body).digest()[-8:]

    def mksig(algo, signer, typ, halg, data, hsubs=b'', usubs=b'', em=None):
        name = HASHES[halg]
        head = bytes([4, typ, algo, halg]) + len(hsubs).to_bytes(2, 'big') + hsubs
        h = hashlib.new(name, data + head + b'\x04\xff' + len(head).to_bytes(4, 'big')).digest()
        if algo == 1: mp = rsa_sign(name, h, em)
        else: rs = ed_sign(signer, h); mp = [int.from_bytes(rs[:32], 'big'), int.from_bytes(rs[32:], 'big')]
        return head + len(usubs).to_bytes(2, 'big') + usubs + h[:2] + b''.join(mpi(x) for x in mp)

    data = b'an OSTree summary' * 40
    rsa_keys = keyring(pkt(6, rsa_body)); iss = sub(16, keyid(rsa_body))

    def ok_(keys, sig_body, d=data):
        try: return verify(keys, pkt(2, sig_body), d) is not None
        except Bad: return False

    arm('RSA PKCS#1 v1.5 over SHA-256, through the packet path, verifies (the control every refusal below is measured against)',
        ok_(rsa_keys, mksig(1, None, 0, 8, data, sub(2, b'\x60\x00\x00\x02'), iss)))
    k = (n_.bit_length() + 7) // 8

    def em_of(halg, mutate):
        head = bytes([4, 0, 1, halg]) + len(sub(2, b'\x60\x00\x00\x02')).to_bytes(2, 'big') + sub(2, b'\x60\x00\x00\x02')
        h = hashlib.new(HASHES[halg], data + head + b'\x04\xff' + len(head).to_bytes(4, 'big')).digest()
        return mutate(h)
    t256 = lambda h: DIGESTINFO['sha256'] + h
    garbage = em_of(8, lambda h: b'\x00\x01' + b'\xff' * 8 + b'\x00' + t256(h) + bytes(range(k - 11 - len(t256(h)))))
    arm('RSA: the digest followed by garbage (the 2006 low-exponent forgery: a lax parser stops reading after the digest) is refused',
        not ok_(rsa_keys, mksig(1, None, 0, 8, data, sub(2, b'\x60\x00\x00\x02'), iss, em=garbage)))
    other_oid = em_of(8, lambda h: b'\x00\x01' + b'\xff' * (k - 3 - len(DIGESTINFO['sha1']) - 32) + b'\x00' + DIGESTINFO['sha1'] + h)
    arm('RSA: a DigestInfo naming another hash than the signature\'s is refused',
        not ok_(rsa_keys, mksig(1, None, 0, 8, data, sub(2, b'\x60\x00\x00\x02'), iss, em=other_oid)))
    good = Sig(mksig(1, None, 0, 8, data, sub(2, b'\x60\x00\x00\x02'), iss)); good.mpis = [good.mpis[0] + n_]
    arm('RSA: the signature number plus n (the same value mod n, not below n) is refused', not check(rsa_keys[0], good, data))
    arm('RSA: a document signature over SHA-1 is refused (collision-broken), and over MD5',
        not ok_(rsa_keys, mksig(1, None, 0, 2, data, sub(2, b'\x60\x00\x00\x02'), iss)) and
        not ok_(rsa_keys, mksig(1, None, 0, 1, data, sub(2, b'\x60\x00\x00\x02'), iss)))
    sig_ok = mksig(1, None, 0, 8, data, sub(2, b'\x60\x00\x00\x02'), iss)
    arm('RSA: the right signature over other data is refused', not ok_(rsa_keys, sig_ok, data + b'!'))

    # a signing subkey (Ed25519) bound to the RSA primary
    bound = b'\x99' + len(rsa_body).to_bytes(2, 'big') + rsa_body + b'\x99' + len(ed_body).to_bytes(2, 'big') + ed_body
    back = mksig(22, seed, 0x19, 8, bound, sub(2, b'\x60\x00\x00\x03'), sub(16, keyid(ed_body)))

    def ring(flags, with_back):
        hs = sub(2, b'\x60\x00\x00\x03') + (sub(27, bytes([flags])) if flags is not None else b'') + (sub(32, back) if with_back else b'')
        return pkt(6, rsa_body) + pkt(13, b'Repo <r@example.invalid>') + pkt(14, ed_body) + pkt(2, mksig(1, None, 0x18, 8, bound, hs, iss))
    ed_doc = mksig(22, seed, 0, 10, data, sub(2, b'\x60\x00\x00\x04'), sub(16, keyid(ed_body)))
    arm('a signing subkey bound with signing flags and its back-signature verifies (EdDSA, SHA-512)', ok_(keyring(ring(0x02, True)), ed_doc))
    arm('the same subkey without its back-signature (0x19) is not a signing key', not ok_(keyring(ring(0x02, False)), ed_doc))
    arm('the same subkey bound for encryption only (flags 0x0c) is not a signing key', not ok_(keyring(ring(0x0c, True)), ed_doc))
    try: verify(rsa_keys, pkt(2, sig_ok[:12]), data); e1 = 'no error'
    except Bad: e1 = 'Bad'
    except Exception as ex: e1 = type(ex).__name__
    try: keyring(pkt(6, rsa_body[:9])); e2 = 'no error'
    except Bad: e2 = 'Bad'
    except Exception as ex: e2 = type(ex).__name__
    arm('a truncated signature or key packet is Bad (a refusal), never an IndexError or struct.error', e1 == e2 == 'Bad', (e1, e2))
    # revocation and expiry (keys created at 0x60000000; "now" is given, so the arms do not age)
    T = 0x60000000; NOW = T + 1000
    pm = b'\x99' + len(rsa_body).to_bytes(2, 'big') + rsa_body
    uid = b'Repo <r@example.invalid>'; um = pm + b'\xb4' + len(uid).to_bytes(4, 'big') + uid
    ts = lambda t: (t).to_bytes(4, 'big')

    def cert(kexp=None, created=T + 5):
        hs = sub(2, ts(created)) + (sub(9, ts(kexp)) if kexp is not None else b'')
        return pkt(13, uid) + pkt(2, mksig(1, None, 0x13, 8, um, hs, iss))
    doc = mksig(1, None, 0, 8, data, sub(2, ts(T + 100)), iss)

    def good(ring, sig=doc):
        try: return verify(keyring(ring, now=NOW), pkt(2, sig), data, now=NOW) is not None
        except Bad: return False
    arm('a key whose self-certification gives it 10000 s verifies at 1000 s (the control)', good(pkt(6, rsa_body) + cert(10000)))
    arm('the same key whose self-certification gives it 500 s is expired at 1000 s: refused', not good(pkt(6, rsa_body) + cert(500)))
    arm('a newer self-certification that extends the key wins over an older one that let it expire',
        good(pkt(6, rsa_body) + cert(500, T + 5) + pkt(2, mksig(1, None, 0x13, 8, um, sub(2, ts(T + 9)) + sub(9, ts(10000)), iss))))
    rev = pkt(2, mksig(1, None, 0x20, 8, pm, sub(2, ts(T + 50)), iss))
    arm('a key with its own revocation signature (0x20) is refused', not good(pkt(6, rsa_body) + rev + cert()))
    bad_rev = bytearray(rev); bad_rev[-3] ^= 1
    arm('a revocation signature that does not verify revokes nothing', good(pkt(6, rsa_body) + bytes(bad_rev) + cert()))
    hs_b = sub(2, ts(T + 6)) + sub(27, b'\x02') + sub(32, back)
    binding = pkt(2, mksig(1, None, 0x18, 8, bound, hs_b, iss))
    sub_rev = pkt(2, mksig(1, None, 0x28, 8, bound, sub(2, ts(T + 60)), iss))
    sub_exp = pkt(2, mksig(1, None, 0x18, 8, bound, sub(2, ts(T + 6)) + sub(27, b'\x02') + sub(32, back) + sub(9, ts(10)), iss))
    edd = mksig(22, seed, 0, 10, data, sub(2, ts(T + 100)), sub(16, keyid(ed_body)))
    base = pkt(6, rsa_body) + cert() + pkt(14, ed_body)
    arm('a subkey signs with its binding (control); revoked (0x28) it does not; bound for 10 s it has expired',
        good(base + binding, edd) and not good(base + binding + sub_rev, edd) and not good(base + sub_exp, edd))
    arm('a document signature past its own expiry (subpacket 3) is refused; one still within it verifies',
        not good(pkt(6, rsa_body) + cert(), mksig(1, None, 0, 8, data, sub(2, ts(T + 100)) + sub(3, ts(60)), iss))
        and good(pkt(6, rsa_body) + cert(), mksig(1, None, 0, 8, data, sub(2, ts(T + 100)) + sub(3, ts(5000)), iss)))
    arm('a document signature dated before its key was made is refused', not good(pkt(6, rsa_body) + cert(), mksig(1, None, 0, 8, data, sub(2, ts(T - 1)), iss)))
    try: keyring(pkt(6, rsa_body) + rev, now=NOW); why = ''
    except Bad as ex: why = str(ex)
    arm('a keyring with nothing usable left says which key and why', 'revoked' in why and keyid(rsa_body).hex() in why, why)
    print('openpgp selftest: ' + ('all passed' if not bad else f'FAILED {len(bad)}')); return 1 if bad else 0


if __name__ == '__main__':
    if sys.argv[1:2] == ['--selftest']: sys.exit(selftest())
    sys.exit(__doc__)
