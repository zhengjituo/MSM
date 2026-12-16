#!/usr/bin/env python3
"""从 config/pv_map.json 生成 PyDM 界面（.ui）。

PV 面 = 现场用法（task 028，GMD∪PD 全集）：每卡一个 tab，
        · 特征表：CARD{x}CHANNEL{y}{BUNCHID,MAXVALUE,MINVALUE,HIGHVALUE,
          LOWVALUE,VPP,INTEGRATION,ABSOLUTEINTEGRATION}（8 项全集）
        · 波形区：2×2 网格，绑 CARD{x}CHANNEL{y}（重构原始帧，UCHAR）

设计原则同 gen_db.py：pv_map.json 是唯一真源，本脚本只是派生物。

踩过的坑（都记在这，别重复踩）：
    1. 宏必须用 JSON 传（KEY=value 形式下末尾空值会被 pydm 丢弃），见 run_pydm.sh
    2. 波形图绑通道用 `curves` 属性（QStringList，每项一条 JSON），不是 channel/title
    3. QGridLayout 的 <item row col> 里要直接放 <widget>，多套一层 <item> 会让行列号失效
    4. geometry 必须用 <rect>，不能拿 <size> 顶替

用法:
    python3 gen_pydm.py                    # 通道数从 pv_map.json 自动推导
    python3 gen_pydm.py --nchannels 8      # 手动指定总通道数（覆盖推导）
    python3 gen_pydm.py --ch-per-card 2    # 每卡 2 通道
"""

import argparse
import json
import os
import re
import xml.etree.ElementTree as ET
from xml.dom import minidom

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEFAULT_MAP = os.path.join(ROOT, "config", "pv_map.json")

# 特征表（8 项全集，task 028）：PV 后缀 → 显示名
FEATURES = [
    ("BUNCHID", "bunch_id"),
    ("MAXVALUE", "max"),
    ("MINVALUE", "min"),
    ("HIGHVALUE", "sum_h"),
    ("LOWVALUE", "sum_l"),
    ("VPP", "vpp"),
    ("INTEGRATION", "integration"),
    ("ABSOLUTEINTEGRATION", "abs_integration"),
]


# ───────────────────────── XML 小工具 ─────────────────────────
def prop(widget, name, tag, value):
    # PyQt5 uic 对自定义控件的非标属性生成 set<Name>() 调用（PyDMLabel 无
    # setChannel → AttributeError）；stdset="0" 走 setProperty，pydm 的
    # channel 是 @Property(str) 真 Q_PROPERTY，setProperty 会触发 Python setter。
    # （PySide2 uic 对未知属性本就生成 setProperty，两种绑定下都成立。）
    # 例外：PyDMWaveformPlot.curves 有真实的 setCurves（官方为 .ui 加载设计），
    # 必须走默认路径，不能加 stdset="0"。
    attrs = {"name": name}
    if name == "channel":
        attrs["stdset"] = "0"
    p = ET.SubElement(widget, "property", attrs)
    ET.SubElement(p, tag).text = str(value)
    return p


def prop_rect(widget, name, x, y, w, h):
    p = ET.SubElement(widget, "property", {"name": name})
    r = ET.SubElement(p, "rect")
    for tag, val in (("x", x), ("y", y), ("width", w), ("height", h)):
        ET.SubElement(r, tag).text = str(val)
    return p


def make_widget(cls, name, **props):
    w = ET.Element("widget", {"class": cls, "name": name})
    for k, (tag, v) in props.items():
        prop(w, k, tag, v)
    return w


def add_to_layout(layout, cls, name, **props):
    item = ET.SubElement(layout, "item")
    w = make_widget(cls, name, **props)
    item.append(w)
    return w


def add_to_grid(grid, row, col, cls, name, **props):
    """<item row col> 里直接放 <widget>，不能多套一层 <item>。"""
    item = ET.SubElement(grid, "item", {"row": str(row), "column": str(col)})
    w = make_widget(cls, name, **props)
    item.append(w)
    return w


def chan_pv(prefix, card_no, ch_no, suffix=""):
    return "ca://%sCARD%dCHANNEL%d%s" % (prefix, card_no, ch_no, suffix)


# ───────────────────────── 单卡页面 ─────────────────────────
def build_card_page(tabs, card_no, channels, pv_prefix):
    page = ET.SubElement(tabs, "widget",
                          {"class": "QWidget", "name": f"tabCard{card_no}"})
    attr = ET.SubElement(page, "attribute", {"name": "title"})
    if len(channels) == 1:
        title = f"Card {card_no} (CH{channels[0]})"
    else:
        title = f"Card {card_no} (CH{channels[0]}\u2013CH{channels[-1]})"
    ET.SubElement(attr, "string").text = title

    vbox = ET.SubElement(page, "layout",
                         {"class": "QVBoxLayout", "name": f"cardLayout{card_no}"})

    # ── 特征表（8 项全集）──
    ft_item = ET.SubElement(vbox, "item")
    ft = ET.SubElement(ft_item, "widget",
                       {"class": "QWidget", "name": f"featPanel{card_no}"})
    ftv = ET.SubElement(ft, "layout",
                        {"class": "QVBoxLayout", "name": f"featOuter{card_no}"})

    grid_item = ET.SubElement(ftv, "item")
    tg = ET.SubElement(grid_item, "layout",
                       {"class": "QGridLayout", "name": f"featGrid{card_no}"})

    add_to_grid(tg, 0, 0, "QLabel", f"hdr_feat_name_{card_no}",
                text=("string", "field"))
    for c, ch in enumerate(channels, start=1):
        add_to_grid(tg, 0, c, "QLabel", f"hdr_feat_ch{ch}", text=("string", f"CH{ch}"))
    for r, (suff, label) in enumerate(FEATURES, start=1):
        add_to_grid(tg, r, 0, "QLabel", f"lbl_name_{label}_{card_no}",
                    text=("string", label))
        for c, ch in enumerate(channels, start=1):
            address = chan_pv(pv_prefix, card_no, ch, suff)
            add_to_grid(tg, r, c, "PyDMLabel",
                        f"lbl_ch{ch}_{label}",
                        channel=("cstring", address))

    # ── 波形区：2×2 ──
    wv_item = ET.SubElement(vbox, "item")
    wv = ET.SubElement(wv_item, "widget",
                       {"class": "QWidget", "name": f"wavePanel{card_no}"})
    wg = ET.SubElement(wv, "layout",
                       {"class": "QGridLayout", "name": f"waveGrid{card_no}"})

    for i, ch in enumerate(channels):
        row, col = divmod(i, 2)
        item = ET.SubElement(wg, "item", {"row": str(row), "column": str(col)})
        plot = make_widget("PyDMWaveformPlot", f"waveView_ch{ch}")
        prop(plot, "title", "string", f"Waveform CH{ch}")
        p = ET.SubElement(plot, "property", {"name": "minimumSize"})
        s = ET.SubElement(p, "size")
        ET.SubElement(s, "width").text = "0"
        ET.SubElement(s, "height").text = "190"
        curve = json.dumps({
            "y_channel": chan_pv(pv_prefix, card_no, ch),
            "x_channel": None,
            "name": f"CH{ch}",
            "plot_style": "Line",
        })
        pl = ET.SubElement(plot, "property", {"name": "curves"})
        sl = ET.SubElement(pl, "stringlist")
        ET.SubElement(sl, "string").text = curve
        item.append(plot)


# ───────────────────────── 构建 ─────────────────────────
def derive_layout(cfg, config_path=None):
    """推导 (总通道数, 每卡通道数)：
    优先读实际配置（pending 存在用 pending，否则 initial）：数 1073 卡的通道；
    读不到再退回 pv_map.site 的全集（cards×channels_per_card）。"""
    cpc = int(cfg.get("site", {}).get("channels_per_card", 4))
    if config_path:
        try:
            with open(config_path, encoding="utf-8") as f:
                cc = json.load(f)
            seen = {}
            for key, card in cc.get("DaqParameter", {}).get("Cards", {}).items():
                chs = card.get("Channels")
                if not isinstance(chs, dict):
                    continue
                idx = int(card.get("CardIndex", 0))
                seen[idx] = max(seen.get(idx, 0), len(chs))
            if seen:
                cards = max(seen)
                cpc2 = max(seen.values())
                return cards * cpc2, cpc2
        except (OSError, ValueError, KeyError):
            pass
    site = cfg.get("site", {})
    cards = int(site.get("cards", 4))
    return cards * cpc, cpc


def build(cfg, nch, ch_per_card=4, pv_prefix="${P}"):
    ui = ET.Element("ui", version="4.0")
    ET.SubElement(ui, "class").text = "MSMDaqDisplay"
    top = ET.SubElement(ui, "widget",
                        {"class": "QWidget", "name": "MSMDaqDisplay"})
    prop_rect(top, "geometry", 0, 0, 1100, 900)
    prop(top, "windowTitle", "string", "MSM DAQ")

    vbox = ET.SubElement(top, "layout",
                         {"class": "QVBoxLayout", "name": "rootLayout"})

    # ── 多卡 tab ──
    tab_item = ET.SubElement(vbox, "item")
    tabs = ET.SubElement(tab_item, "widget",
                         {"class": "QTabWidget", "name": "cardTabs"})
    prop(tabs, "currentIndex", "number", 0)

    for i in range(0, nch, ch_per_card):
        channels = list(range(i + 1, min(i + ch_per_card, nch) + 1))
        build_card_page(tabs, i // ch_per_card + 1, channels, pv_prefix)

    # ── customwidgets ──
    cws = ET.SubElement(ui, "customwidgets")
    for cls, ext, header in (
        ("PyDMLabel", "QLabel", "pydm.widgets.label"),
        ("PyDMWaveformPlot", "QWidget", "pydm.widgets.waveformplot"),
    ):
        cw = ET.SubElement(cws, "customwidget")
        ET.SubElement(cw, "class").text = cls
        ET.SubElement(cw, "extends").text = ext
        ET.SubElement(cw, "header").text = header

    ET.SubElement(ui, "resources")
    ET.SubElement(ui, "connections")
    return ui


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-m", "--map", default=DEFAULT_MAP)
    ap.add_argument("-o", "--out", default=os.path.join(HERE, "msm_daq.ui"))
    ap.add_argument("--nchannels", type=int, default=None,
                    help="总通道数；缺省从 pv_map.json 自动推导")
    ap.add_argument("--ch-per-card", type=int, default=None,
                    help="每个 tab 容纳多少通道（缺省取实际配置/pv_map）")
    ap.add_argument("--config", default=None,
                    help="实际配置文件（缺省 app_pending_config.json，否则 initial）")
    args = ap.parse_args()

    with open(args.map, encoding="utf-8") as f:
        cfg = json.load(f)

    if args.config is None:
        for cand in (os.path.join(ROOT, "config", "app_pending_config.json"),
                     os.path.join(ROOT, "config", "app_initial_config.json")):
            if os.path.exists(cand):
                args.config = cand
                break
    nch, cpc = derive_layout(cfg, args.config)
    if args.ch_per_card is not None:
        cpc = args.ch_per_card
    if args.nchannels is not None:
        nch = args.nchannels
    if cpc < 1:
        raise SystemExit("--ch-per-card 必须 >= 1")
    if not nch or nch < 1:
        raise SystemExit("pv_map.json 推不出通道数，请用 --nchannels 指定")
    args.nchannels = nch

    ui = build(cfg, args.nchannels, cpc)

    raw = ET.tostring(ui, encoding="utf-8")
    pretty = minidom.parseString(raw).toprettyxml(indent="  ", encoding="utf-8")
    with open(args.out, "wb") as f:
        f.write(pretty)
    ntab = (args.nchannels + cpc - 1) // cpc
    print(f"[gen_pydm] wrote {args.out} "
          f"({args.nchannels} ch, {ntab} tab(s), {cpc} ch/card)")


if __name__ == "__main__":
    main()
