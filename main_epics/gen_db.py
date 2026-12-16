#!/usr/bin/env python3
"""从 config/pv_map.json 生成 EPICS 数据库文件。

用法:
    python3 gen_db.py                      # 输出 msm_pvs.db（保留 $(P) 宏）
    python3 gen_db.py --hardcode           # 前缀固化（适合单装置部署）
    python3 gen_db.py -o /tmp/x.db

设计原则:
    - pv_map.json 是唯一真源，本脚本是派生物，不要手改输出文件。
    - PV 面 = 现场用法（GMD∪PD 全集，task 028）：整面 waveform + SCAN=Passive，
      record 类型（FTVL/NELM）逐键照两版厂商 ZkcxIOC.db。
    - site 段展开：static / card(x) / channel(x,y)；config 段展开：
      CARDCONFIG/CARDCONFIGCHANGE + 37 键 × 通道。
"""

import argparse
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEFAULT_MAP = os.path.join(ROOT, "config", "pv_map.json")
DEFAULT_PREFIX_CFG = os.path.join(ROOT, "config", "pre.cfg")


def load_prefix_cfg(path):
    """读取 KEY=VALUE 形式的前缀配置。"""
    env = {}
    if not os.path.exists(path):
        return env
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            if line.startswith("export "):
                line = line[len("export "):].strip()
            if "=" in line:
                k, v = line.split("=", 1)
                env[k.strip()] = v.strip().strip('"').strip("'")
    return env


def expand(name, prefix_env, hardcode):
    """把 ${P} 宏展开（或保留为 EPICS 的 $(P)）。"""
    out = name
    if hardcode:
        out = out.replace("${P}", prefix_env.get("P", ""))
    out = out.replace("${P}", "$(P)").replace("${I}", "$(I)")
    return out


def sanitize_record_name(pv):
    """EPICS record 名不能含空白或引号。"""
    if not re.fullmatch(r"[\w:\.\-\$\(\)\{\}]+", pv):
        sys.stderr.write(f"[warn] PV name has unusual chars: {pv}\n")
    return pv


def gen_waveform(pv, nelm, ftype="ULONG"):
    return "\n".join([
        f'record(waveform, "{sanitize_record_name(pv)}") {{',
        '    field(DTYP, "Soft Channel")',
        f'    field(NELM, "{nelm}")',
        f'    field(FTVL, "{ftype}")',
        '    field(SCAN, "Passive")',
        '}',
        '',
    ])


def gen_bo(pv, znam="Idle", onam="Go"):
    """bo 记录（现场 EXTINFO：False/True，同 GMD 厂商 db）。"""
    return "\n".join([
        f'record(bo, "{sanitize_record_name(pv)}") {{',
        '    field(DESC, "Use external runID proposalID info")',
        '    field(DTYP, "Soft Channel")',
        f'    field(ZNAM, "{znam}")',
        f'    field(ONAM, "{onam}")',
        '    field(SCAN, "Passive")',
        '}',
        '',
    ])


def _expand_channel_pat(pat, x=None, y=None):
    out = pat
    if x is not None:
        out = out.replace("{x}", str(x))
    if y is not None:
        out = out.replace("{y}", str(y))
    return out


def gen_site(site, prefix_env, hardcode, seen, chunks):
    """展开 site 段（现场 PV 面，同厂商 ZkcxIOC.db）：static / card(x) / channel(x,y) / extinfo。"""
    cards = site.get("cards", 4)
    cpc = site.get("channels_per_card", 4)
    wave_nelm = site.get("wave_nelm", 1048576)
    chunks.append("# ---- site: 现场 PV 面（GMD∪PD 全集，同厂商 ZkcxIOC.db）----")
    n = 0

    def add(pv, ftype, nelm=1):
        nonlocal n
        e = expand(pv, prefix_env, hardcode)
        if e in seen:
            sys.stderr.write(f"[warn] duplicate PV: {e}\n")
            return
        seen.add(e)
        chunks.append(gen_waveform(e, nelm, ftype))
        n += 1

    def add_bo(pv, znam="False", onam="True"):
        nonlocal n
        e = expand(pv, prefix_env, hardcode)
        if e in seen:
            return
        seen.add(e)
        chunks.append(gen_bo(e, znam, onam))
        n += 1

    for it in site.get("static", []):
        add(it["pv"], it.get("ftvl", "LONG"), it.get("nelm", 1))
    for it in site.get("extinfo", []):
        add_bo(it["pv"], it.get("znam", "False"), it.get("onam", "True"))
    for x in range(1, cards + 1):
        for it in site.get("card", []):
            add(_expand_channel_pat(it["pv"], x=x), it.get("ftvl", "LONG"),
                it.get("nelm", 1))
    for x in range(1, cards + 1):
        for y in range(1, cpc + 1):
            for it in site.get("channel", []):
                nelm = it.get("nelm", 1)
                if nelm == "wave_nelm":
                    nelm = wave_nelm
                add(_expand_channel_pat(it["pv"], x=x, y=y),
                    it.get("ftvl", "DOUBLE"), nelm)
    return n


def gen_config(cfgsec, prefix_env, hardcode, seen, chunks):
    """展开 config 段（CARDCONFIG 协议 + 37 键 × 通道）。"""
    proto = cfgsec.get("protocol", {})
    cards = cfgsec.get("cards", 4)
    cpc = cfgsec.get("channels_per_card", 4)
    chunks.append("# ---- config: CARDCONFIG 协议 + 逐通道配置 PV（37 键全集）----")
    n = 0

    def add(pv, ftype, nelm=1):
        nonlocal n
        e = expand(pv, prefix_env, hardcode)
        if e in seen:
            sys.stderr.write(f"[warn] duplicate PV: {e}\n")
            return
        seen.add(e)
        chunks.append(gen_waveform(e, nelm, ftype))
        n += 1

    add(proto.get("cardconfig", "${P}CARDCONFIG"), "CHAR", 100000)
    add(proto.get("cardconfigchange", "${P}CARDCONFIGCHANGE"), "LONG", 1)
    for x in range(1, cards + 1):
        for y in range(1, cpc + 1):
            for it in cfgsec.get("keys", []):
                if it.get("no_db"):
                    continue   # 该键的 PV 已由 site 段建（如 DOWNSAMPLE 降采样比例）
                add(f"${{P}}CARD{x}CHANNEL{y}{it['key']}",
                    it.get("ftvl", "LONG"), it.get("nelm", 1))
    return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-m", "--map", default=DEFAULT_MAP)
    ap.add_argument("-o", "--out", default=os.path.join(HERE, "msm_pvs.db"))
    ap.add_argument("--prefix-cfg", default=DEFAULT_PREFIX_CFG)
    ap.add_argument("--hardcode", action="store_true",
                    help="把 P 前缀固化进 PV 名（单装置部署）")
    args = ap.parse_args()

    with open(args.map, encoding="utf-8") as f:
        cfg = json.load(f)

    prefix_env = load_prefix_cfg(args.prefix_cfg)
    if args.hardcode and not prefix_env:
        sys.stderr.write(f"[warn] prefix cfg not found: {args.prefix_cfg}\n")

    chunks = [
        "# ============================================================",
        "# msm_pvs.db —— 由 gen_db.py 从 pv_map.json 生成，请勿手改",
        f"# source: {os.path.relpath(args.map, ROOT)}",
        "# 加载方式:",
        '#   softIoc -m "P=BE-FEL1-HSS:ADC-1:" -d msm_pvs.db',
        "# ============================================================",
        "",
    ]

    seen = set()
    count = 0
    site = cfg.get("site")
    if site:
        count += gen_site(site, prefix_env, args.hardcode, seen, chunks)
    cfgsec = cfg.get("config")
    if cfgsec:
        count += gen_config(cfgsec, prefix_env, args.hardcode, seen, chunks)

    chunks.append(f"# total records: {count}")
    text = "\n".join(chunks)
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(text)

    print(f"[gen_db] wrote {args.out} ({count} records)")
    if not args.hardcode:
        print('[gen_db] PV names keep $(P) macro; load with -m "P=.."')


if __name__ == "__main__":
    main()
