#!/usr/bin/env python3
"""mktorrent.py <file> <out.torrent> [piece length]: a single-file BitTorrent metainfo for a local file, made here (no
third-party download): its name, length and SHA-1 pieces, a tracker no one answers (127.0.0.1:1). tests/mac64 opens it
in a rewritten BitTorrent client and reads back the name and size the client parsed.
Prints the info hash (hex) and the length."""
import hashlib, os, sys


def benc(v):
    if isinstance(v, int): return b'i%de' % v
    if isinstance(v, bytes): return b'%d:' % len(v) + v
    if isinstance(v, str): return benc(v.encode())
    if isinstance(v, list): return b'l' + b''.join(benc(x) for x in v) + b'e'
    if isinstance(v, dict): return b'd' + b''.join(benc(k) + benc(v[k]) for k in sorted(v, key=lambda k: k.encode() if isinstance(k, str) else k)) + b'e'
    raise TypeError(type(v))


def main(a):
    if len(a) < 2: print(__doc__); return 2
    data = open(a[0], 'rb').read(); pl = int(a[2]) if len(a) > 2 else 16384
    pieces = b''.join(hashlib.sha1(data[k:k + pl]).digest() for k in range(0, len(data), pl))
    info = {'name': os.path.basename(a[0]), 'length': len(data), 'piece length': pl, 'pieces': pieces}
    t = {'announce': 'http://127.0.0.1:1/announce', 'created by': 'DAISY tests', 'creation date': 1765238400, 'info': info}
    open(a[1], 'wb').write(benc(t))
    print(hashlib.sha1(benc(info)).hexdigest(), len(data))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
