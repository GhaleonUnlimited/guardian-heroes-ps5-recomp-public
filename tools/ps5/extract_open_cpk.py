#!/usr/bin/env python3
"""Extracts OPEN.CPK (the Saturn opening movie) from YOUR OWN Guardian Heroes Saturn disc image.

    python3 tools/ps5/extract_open_cpk.py "Guardian Heroes (USA) (Track 01).bin" intro.cpk

Give it the first (data) track: a raw .bin (2352 bytes per sector) or a cooked .iso (2048). A .cue is not needed.
The output is the disc's own file: copy it to /data/gh/intro.cpk on the PS5. Never share it.
"""
import sys, struct

SYNC = bytes([0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0])


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    f = open(sys.argv[1], 'rb')
    head = f.read(16)
    f.seek(0)
    if head[:12] == SYNC:
        ss, off = 2352, (24 if head[15] == 2 else 16)   # mode 2 raw sectors carry an 8-byte subheader
    else:
        ss, off = 2048, 0

    def sector(n, count=1):
        out = bytearray()
        for i in range(count):
            f.seek((n + i) * ss + off)
            out += f.read(2048)
        return bytes(out)

    pvd = sector(16)
    if pvd[1:6] != b'CD001':
        sys.exit('No ISO 9660 volume found. Use the first data track (Track 01).')
    root_lba, root_len = struct.unpack('<I', pvd[158:162])[0], struct.unpack('<I', pvd[166:170])[0]

    def entries(lba, length):
        data = sector(lba, (length + 2047) // 2048)
        p = 0
        while p < len(data):
            n = data[p]
            if n == 0:
                p = (p // 2048 + 1) * 2048
                continue
            rec = data[p:p + n]
            name = rec[33:33 + rec[32]].decode('ascii', 'replace').split(';')[0]
            yield name, struct.unpack('<I', rec[2:6])[0], struct.unpack('<I', rec[10:14])[0], bool(rec[25] & 2)
            p += n

    for name, lba, size, is_dir in entries(root_lba, root_len):
        if name.upper() == 'OPEN.CPK' and not is_dir:
            with open(sys.argv[2], 'wb') as out:
                left, cur = size, lba
                while left > 0:
                    k = min(left, 2048 * 512)
                    out.write(sector(cur, (k + 2047) // 2048)[:k])
                    cur += (k + 2047) // 2048
                    left -= k
            print('wrote', sys.argv[2], size, 'bytes')
            return
    sys.exit('OPEN.CPK not found in the disc root.')


main()
