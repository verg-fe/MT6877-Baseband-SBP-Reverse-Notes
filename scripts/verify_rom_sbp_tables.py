import argparse
import pathlib
import struct
import xml.etree.ElementTree as ET

BASE = 0x90000000
FEAT_TBL_VA = 0x91B83C70
DATA_TBL_VA = 0x91B83A70
FEAT_COUNT = 0x4DF
DATA_COUNT = 0x80


def read_cstr(rom: bytes, va: int):
    off = va - BASE
    if off < 0 or off >= len(rom):
        return None
    end = rom.index(b"\x00", off)
    return rom[off:end].decode("ascii", errors="replace")


def main():
    ap = argparse.ArgumentParser(description="Verify ROM SBP feature/data tables against mddb_meta_odb.xml")
    ap.add_argument("--rom", default="unpacked/md1rom.bin", help="Path to md1rom.bin")
    ap.add_argument("--xml", default="unpacked/mddb_meta_odb.xml", help="Path to mddb_meta_odb.xml")
    ap.add_argument("--feat-hex", default="", help="Optional baseline feature hex string from AT+ESBP?")
    ap.add_argument("--data-hex", default="", help="Optional baseline data hex string from AT+ESBP?")
    args = ap.parse_args()

    rom = pathlib.Path(args.rom).read_bytes()
    feat_names = {
        i: read_cstr(rom, struct.unpack_from("<I", rom, (FEAT_TBL_VA - BASE) + i * 4)[0])
        for i in range(FEAT_COUNT)
    }
    data_names = {
        i: read_cstr(rom, struct.unpack_from("<I", rom, (DATA_TBL_VA - BASE) + i * 4)[0])
        for i in range(DATA_COUNT)
    }

    base_feat = bytes.fromhex(args.feat_hex) if args.feat_hex else None
    base_data = bytes.fromhex(args.data_hex) if args.data_hex else None

    xml_desc = {}
    root = ET.parse(pathlib.Path(args.xml)).getroot()
    for st in root.iter("Struct"):
        if st.attrib.get("name") in (
            "nvram_ef_sbp_modem_config_struct",
            "nvram_ef_sbp_modem_data_config_struct",
        ):
            for bd in st.iter("NVRAM_Bit_Data"):
                nm = bd.attrib.get("name", "")
                vals = [(v.attrib.get("value"), v.attrib.get("description")) for v in bd.iter("Bit_Data_Value")]
                xml_desc[nm] = (bd.attrib.get("description", ""), vals)

    targets_feat = [
        "SBP_LTE_MDT",
        "SBP_LBS_CP_BLACK_NILR",
        "SBP_LBS_CP_PLMN_BLACK_LIST",
        "SBP_LBS_OTDOA_ADDITIONAL_NBR_CELL_INFO",
        "SBP_LBS_OTDOA_CS_FOR_RSTD",
        "SBP_LBS_OTDOA_INTER_FREQ_MEAS",
        "SBP_LBS_RESPONSE_EARLY_FIX",
        "SBP_LBS_LPP_R13_ECID_TDD_RXTX_TIME_DIFF_FEATURE",
        "SBP_LBS_LPP_ACK_REQUESTED_FOR_UL_MSG",
        "SBP_ENABLE_IRAT_RSTD",
        "SBP_GNSS_CAPABILITY_REPORT_GLONASS",
        "SBP_GNSS_CAPABILITY_REPORT_BDS",
        "SBP_GNSS_CAPABILITY_REPORT_GALILEO",
        "SBP_GNSS_CAPABILITY_REPORT_GPS_DUAL_FREQ",
        "SBP_GNSS_MD_TIME_SYNC_WCDMA",
        "SBP_GNSS_MD_TIME_SYNC_LTE",
        "SBP_GNSS_MD_TIME_SYNC_NR",
        "SBP_GNSS_MD_TIME_SYNC_LTE_SIB",
    ]
    targets_data = [
        "SBP_MDT_UI_LOCATION_OFF_STORE_REPORT_MODE",
        "SBP_MDT_UI_LOCATION_OFF_GPS_REPORT_MODE",
        "SBP_POS_MODE_CAPABILITY_SWITCH",
        "SBP_POS_MODE_NR_CAPABILITY_SWITCH",
    ]

    print(f"feat_tbl_va=0x{FEAT_TBL_VA:08x}, data_tbl_va=0x{DATA_TBL_VA:08x}")
    rev_feat = {v: k for k, v in feat_names.items()}
    print("\n=== ROM FEATURE TABLE CHECK ===")
    for t in targets_feat:
        idx = rev_feat.get(t)
        if idx is None:
            print(f"  MISSING {t}")
            continue
        cur = f" cur={(base_feat[idx >> 3] >> (idx & 7)) & 1}" if base_feat else ""
        d, vals = xml_desc.get(t, ("", []))
        print(f"  id={idx:4d} ({idx >> 3:3d}:{idx & 7}){cur} | {t}")
        if d.strip():
            print(f"      desc={d.strip()}")
        if vals:
            print(f"      vals={vals}")

    rev_data = {v: k for k, v in data_names.items()}
    print("\n=== ROM DATA TABLE CHECK ===")
    for t in targets_data:
        idx = rev_data.get(t)
        if idx is None:
            print(f"  MISSING {t}")
            continue
        cur = f" cur={base_data[idx]} (0x{base_data[idx]:02x})" if base_data else ""
        d, vals = xml_desc.get(t, ("", []))
        print(f"  id={idx:3d}{cur} | {t}")
        if d.strip():
            print(f"      desc={d.strip()}")
        if vals:
            print(f"      vals={vals}")


if __name__ == "__main__":
    main()
