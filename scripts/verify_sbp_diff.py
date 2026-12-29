import argparse
import pathlib
import struct

BASE = 0x90000000
FEAT_TBL_VA = 0x91B83C70
DATA_TBL_VA = 0x91B83A70


def read_cstr(rom: bytes, va: int) -> str:
    off = va - BASE
    return rom[off:rom.index(b"\x00", off)].decode("ascii", errors="replace")


def main():
    ap = argparse.ArgumentParser(description="Bit-by-bit diff between baseline and current AT+ESBP? hex strings")
    ap.add_argument("--rom", default="unpacked/md1rom.bin", help="Path to md1rom.bin")
    ap.add_argument("--base-feat", required=True, help="Baseline 156B feature hex string")
    ap.add_argument("--base-data", required=True, help="Baseline 128B data hex string")
    ap.add_argument("--new-feat", required=True, help="New 156B feature hex string")
    ap.add_argument("--new-data", required=True, help="New 128B data hex string")
    args = ap.parse_args()

    rom = pathlib.Path(args.rom).read_bytes()
    feat_names = [read_cstr(rom, struct.unpack_from("<I", rom, (FEAT_TBL_VA - BASE) + i * 4)[0]) for i in range(0x4DF)]
    data_names = [read_cstr(rom, struct.unpack_from("<I", rom, (DATA_TBL_VA - BASE) + i * 4)[0]) for i in range(0x80)]

    base_feat = bytes.fromhex(args.base_feat)
    base_data = bytes.fromhex(args.base_data)
    new_feat = bytes.fromhex(args.new_feat)
    new_data = bytes.fromhex(args.new_data)
    assert len(new_feat) == len(base_feat) and len(new_data) == len(base_data)

    print("=== FEATURE BIT DIFFS ===")
    f_cnt = 0
    for i in range(len(base_feat)):
        diff = base_feat[i] ^ new_feat[i]
        if diff:
            for b in range(8):
                if diff & (1 << b):
                    fid = i * 8 + b
                    old = (base_feat[i] >> b) & 1
                    new = (new_feat[i] >> b) & 1
                    nm = feat_names[fid] if fid < len(feat_names) else "?"
                    print(f"  F[{fid:4d}] ({i:3d}:{b}) {old} -> {new}  {nm}")
                    f_cnt += 1
    print(f"Total feature bit changes: {f_cnt}")

    print("\n=== DATA BYTE DIFFS ===")
    d_cnt = 0
    for i in range(len(base_data)):
        if base_data[i] != new_data[i]:
            nm = data_names[i] if i < len(data_names) else "?"
            print(f"  D[{i:3d}] 0x{base_data[i]:02x}({base_data[i]}) -> 0x{new_data[i]:02x}({new_data[i]})  {nm}")
            d_cnt += 1
    print(f"Total data byte changes: {d_cnt}")


if __name__ == "__main__":
    main()
