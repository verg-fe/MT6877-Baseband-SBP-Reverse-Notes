import argparse
import lzma
import os
import struct


def get_parts(f):
    d = {}
    off = 0
    f.seek(0, 2)
    fsize = f.tell()
    while off + 512 <= fsize:
        f.seek(off)
        hdr = f.read(512)
        if struct.unpack_from("<I", hdr, 0)[0] != 0x58881688:
            break
        dsz = struct.unpack_from("<I", hdr, 4)[0]
        name = hdr[8:40].split(b"\x00", 1)[0].decode(errors="replace")
        em = struct.unpack_from("<I", hdr, 48)[0]
        hsz = struct.unpack_from("<I", hdr, 52)[0] if em == 0x58891689 else 512
        aln = (struct.unpack_from("<I", hdr, 68)[0] or 16) if em == 0x58891689 else 16
        d[name] = (off + hsz, dsz)
        off = off + hsz + ((dsz + aln - 1) // aln) * aln
    return d


def main():
    ap = argparse.ArgumentParser(description="Unpack md1rom and md1_dbginfo symbols from MediaTek md1img")
    ap.add_argument("--img", default="md1img_a.img", help="Path to md1img image")
    ap.add_argument("--out", default="unpacked", help="Output directory")
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    with open(args.img, "rb") as f:
        parts = get_parts(f)
        ro, rsz = parts["md1rom"]
        f.seek(ro)
        rom = f.read(rsz)
        rom_path = os.path.join(args.out, "md1rom.bin")
        with open(rom_path, "wb") as wf:
            wf.write(rom)
        print(f"Wrote {rom_path} ({len(rom)} bytes)")

        do, dsz = parts["md1_dbginfo"]
        f.seek(do)
        dec = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE).decompress(
            f.read(dsz), max_length=64 * 1024 * 1024
        )
        dbg_path = os.path.join(args.out, "md1_dbginfo.bin")
        with open(dbg_path, "wb") as wf:
            wf.write(dec)

    idx0 = dec.find(b"INT_Vectors")
    pos = idx0 - 8
    syms = []
    while pos < len(dec) - 16:
        a0, a1 = struct.unpack_from("<II", dec, pos)
        nul = dec.find(b"\x00", pos + 8, pos + 1024)
        if nul < 0:
            break
        name_b = dec[pos + 8:nul]
        if not name_b or not all(32 <= b < 127 for b in name_b):
            break
        syms.append([a0, a1, name_b.decode()])
        pos = nul + 1

    sym_path = os.path.join(args.out, "md1_syms_exact.tsv")
    with open(sym_path, "w", encoding="utf-8") as wf:
        for a0, a1, name in syms:
            wf.write(f"0x{a0:08x}\t0x{a1:08x}\t{name}\n")
    print(f"Wrote {sym_path} ({len(syms)} symbols)")


if __name__ == "__main__":
    main()
