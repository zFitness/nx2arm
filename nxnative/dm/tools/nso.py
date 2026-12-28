import struct
import sys
import lz4.block

try:
    import zbic
except ImportError:
    zbic = None


def decompress_segment(raw, sz, compressed, is_zbic=False):
    if not compressed:
        return raw
    if is_zbic or raw[:4] == b'ZBIC':
        if zbic is None:
            raise RuntimeError("zbic package is required to decompress ZBIC NSO segments (pip install zbic)")
        out = zbic.decompress(bytes(raw))
        if len(out) != sz:
            raise ValueError(f"ZBIC decompressed size mismatch: got {len(out)}, expected {sz}")
        return out
    return lz4.block.decompress(raw, uncompressed_size=sz)


def main():
    d = open(sys.argv[1], 'rb').read()
    flags = struct.unpack_from('<I', d, 0xc)[0]
    segs = [struct.unpack_from('<III', d, 0x10 + i * 0x10) for i in range(3)]
    bss = struct.unpack_from('<I', d, 0x3c)[0]
    csz = struct.unpack_from('<III', d, 0x60)
    end = segs[2][1] + segs[2][2]
    img = bytearray(end + bss)
    for i, (fo, mo, sz) in enumerate(segs):
        raw = d[fo:fo + csz[i]]
        raw = decompress_segment(raw, sz, bool(flags >> i & 1), bool(flags & 0x80))
        img[mo:mo + sz] = raw
    open(sys.argv[2], 'wb').write(img)
    print([hex(x) for s in segs for x in s], hex(bss), 'moduleid', d[0x40:0x60].hex())


if __name__ == '__main__':
    main()
