# mkrsrc.py <file>: give <file> a classic resource fork with TEXT 128 and TEXT 129 named "hello"
import struct, sys
res = [(b'TEXT', 128, None, b'resource fork text one'), (b'TEXT', 129, b'hello', b'second, by name')]
data = b''; offs = []
for t, i, n, d in res: offs.append(len(data)); data += struct.pack('>I', len(d)) + d
names = b''; noff = []
for t, i, n, d in res:
    if n: noff.append(len(names)); names += bytes([len(n)]) + n
    else: noff.append(0xffff)
ntypes = 1; typelist = struct.pack('>H', ntypes - 1) + b'TEXT' + struct.pack('>HH', len(res) - 1, 2 + 8 * ntypes)
refs = b''.join(struct.pack('>hHB3sI', i, noff[k], 0, offs[k].to_bytes(3, 'big'), 0) for k, (t, i, n, d) in enumerate(res))
maph = 28; tl_off = maph; nl_off = maph + len(typelist) + len(refs)
mapb = b'\0' * 16 + b'\0' * 4 + b'\0\0' + b'\0\0' + struct.pack('>HH', tl_off, nl_off) + typelist + refs + names
data_off = 256; map_off = data_off + len(data)
fork = struct.pack('>IIII', data_off, map_off, len(data), len(mapb)) + b'\0' * (256 - 16) + data + mapb
open(sys.argv[1] + '/..namedfork/rsrc', 'wb').write(fork)
