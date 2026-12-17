#!/usr/bin/env python3
"""
Parse Redmi A5's /odm/firmware/wifi_board_config.ini into the exact 5044-byte
`struct merl_wifi_conf_t` binary expected by SC2355 CMD_DOWNLOAD_INI (0x4c).

Usage: mk-wcn-ini.py <wifi_board_config.ini> <out_wcn_ini.bin>
"""
import re
import struct
import sys

def parse_nums(s):
    out = []
    for tok in re.split(r"[,\s]+", s.strip()):
        if not tok:
            continue
        out.append(int(tok, 0))
    return out

def pack_i8(buf, off, vals, n):
    for i in range(min(len(vals), n)):
        buf[off + i] = vals[i] & 0xff

def pack_u16(buf, off, vals, n):
    for i in range(min(len(vals), n)):
        struct.pack_into("<H", buf, off + i * 2, vals[i] & 0xffff)

def pack_u32(buf, off, vals, n):
    for i in range(min(len(vals), n)):
        struct.pack_into("<I", buf, off + i * 4, vals[i] & 0xffffffff)

def main():
    ini_path, out_path = sys.argv[1], sys.argv[2]
    kv = {}
    cur_key = None
    for raw in open(ini_path, "r", encoding="utf-8", errors="ignore"):
        line = raw.strip()
        if not line or line.startswith("#") or line.startswith(";") or line.startswith("["):
            cur_key = None
            continue
        if "=" in line:
            k, v = line.split("=", 1)
            cur_key = k.strip()
            kv[cur_key] = v.strip()
        elif cur_key:
            kv[cur_key] += " " + line

    buf = bytearray(5044)

    # +0: version (4B)
    struct.pack_into("<HH", buf, 0,
        parse_nums(kv.get("Major", "3"))[0],
        parse_nums(kv.get("Minor", "0"))[0])
    # +4: board_config (4B)
    struct.pack_into("<HBB", buf, 4,
        parse_nums(kv.get("Calibration_Bypass", "0"))[0],
        parse_nums(kv.get("2G_Chain_Mask", "2"))[0],
        parse_nums(kv.get("5G_Chain_Mask", "2"))[0])
    # +8: board_config_tpc (40B)
    pack_i8(buf, 8,  parse_nums(kv.get("DPD_LUT_idx", "")), 8)
    pack_u16(buf, 16, parse_nums(kv.get("TPC_Goal_Chain0", "")), 8)
    pack_u16(buf, 32, parse_nums(kv.get("TPC_Goal_Chain1", "")), 8)
    # +48: tpc_lut (64B: 8x4B 2G + 8x4B 5G)
    for i in range(8):
        pack_i8(buf, 48 + i * 4, parse_nums(kv.get(f"2G_LUT_{i}", "")), 4)
        pack_i8(buf, 80 + i * 4, parse_nums(kv.get(f"5G_LUT_{i}", "")), 4)
    # +112: board_conf_freq_comp (80B)
    pack_i8(buf, 112, parse_nums(kv.get("2G_Channel_Chain0", "")), 14)
    pack_i8(buf, 126, parse_nums(kv.get("2G_Channel_Chain1", "")), 14)
    pack_i8(buf, 140, parse_nums(kv.get("5G_Channel_Chain0", "")), 25)
    pack_i8(buf, 165, parse_nums(kv.get("5G_Channel_Chain1", "")), 25)
    # +192: merl_power_20m_t (77B)
    pack_i8(buf, 192, parse_nums(kv.get("11b_Power", "")), 4)
    pack_i8(buf, 196, parse_nums(kv.get("11g_Power", "")), 8)
    pack_i8(buf, 204, parse_nums(kv.get("11a_Power", "")), 8)
    pack_i8(buf, 212, parse_nums(kv.get("11n_2G_Power", "")), 17)
    pack_i8(buf, 229, parse_nums(kv.get("11n_5G_Power", "")), 17)
    pack_i8(buf, 246, parse_nums(kv.get("11ac_Power", "")), 20)
    # +269: merl_power_backoff_t (11B)
    for idx, name in enumerate([
        "Green_WIFI_offset", "HT40_2G_Power_offset", "HT40_5G_Power_offset",
        "VHT40_Power_offset", "VHT80_Power_offset", "SAR_Power_offset",
        "Mean_Power_offset", "APC_mode", "MAGIC_word"
    ]):
        v = parse_nums(kv.get(name, "0"))
        if v:
            buf[269 + idx] = v[0] & 0xff
    # +280: reg_domain (8B)
    pack_u32(buf, 280, parse_nums(kv.get("reg_domain1", "1")), 1)
    pack_u32(buf, 284, parse_nums(kv.get("reg_domain2", "2")), 1)
    # +288: band_edge_power_offset (68B)
    pack_i8(buf, 288, parse_nums(kv.get("BW20M", "")), 39)
    pack_i8(buf, 327, parse_nums(kv.get("BW40M", "")), 21)
    pack_i8(buf, 348, parse_nums(kv.get("BW80M", "")), 6)

    # +356: tx_scale (1248B = 39 channels * 16B * 2 chains)
    ch_list = list(range(1, 15)) + [36,40,44,48,52,56,60,64,100,104,108,112,116,120,124,128,132,136,140,144,149,153,157,161,165]
    for ci, ch in enumerate(ch_list):
        pack_i8(buf, 356 + ci * 16, parse_nums(kv.get(f"Chain0_{ch}", "")), 16)
        pack_i8(buf, 356 + 624 + ci * 16, parse_nums(kv.get(f"Chain1_{ch}", "")), 16)
    # +1604: merl_misc_t (10B, padded to 12B)
    for idx, name in enumerate([
        "DFS_switch", "power_save_switch", "rssi_report_diff", "Ex_FEM_En",
        "TX_En_Ctrl", "LNA_En_Ctrl", "SW_En_Ctrl", "LNA_Gain",
        "LNA_Bypass_Gain", "Ex_FEM_PDET"
    ]):
        v = parse_nums(kv.get(name, "0"))
        if v:
            buf[1604 + idx] = v[0] & 0xff
    # +1616: debug_reg (128B: 16x u32 addr + 16x u32 val)
    pack_u32(buf, 1616, parse_nums(kv.get("address", "")), 16)
    pack_u32(buf, 1680, parse_nums(kv.get("value", "")), 16)
    # +1744: coex_config (84B = 21x u32)
    coex_keys = [
        "bt_performance_cfg0", "bt_performance_cfg1", "wifi_performance_cfg0", "wifi_performance_cfg2",
        "strategy_cfg0", "strategy_cfg1", "strategy_cfg2", "compatibility_cfg0", "compatibility_cfg1",
        "ant_cfg0", "ant_cfg1", "isolation_cfg0", "isolation_cfg1",
        "reserved_cfg0", "reserved_cfg1", "reserved_cfg2", "reserved_cfg3",
        "reserved_cfg4", "reserved_cfg5", "reserved_cfg6", "reserved_cfg7"
    ]
    for idx, name in enumerate(coex_keys):
        v = parse_nums(kv.get(name, "0"))
        if v:
            struct.pack_into("<I", buf, 1744 + idx * 4, v[0] & 0xffffffff)
    # +1828 (0x724): merl_rf_config_t (u32 rf_data_len + u8 rf_data[1500])
    rf = parse_nums(kv.get("rf_config", ""))
    struct.pack_into("<I", buf, 1828, len(rf))
    pack_i8(buf, 1832, rf, 1500)
    # +3332 (0xd04): wifi_param (3B)
    for idx, name in enumerate(["roaming_trigger", "roaming_delta", "roaming_5g_prefer"]):
        v = parse_nums(kv.get(name, "0"))
        if v:
            buf[3332 + idx] = v[0] & 0xff

    open(out_path, "wb").write(buf)
    print(f"Wrote {out_path}: {len(buf)} bytes (rf_len={len(rf)})")

if __name__ == "__main__":
    main()
