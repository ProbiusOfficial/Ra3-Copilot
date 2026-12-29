#!/usr/bin/env python3
"""战役神州协议运行时摸底探针（纯内存、只读，零游戏文件修改）。

用途：
  进入任意战役对局并注入 ra3copilot.dll 后运行本脚本，
  逐条查询 SpecialPowerTemplate 容器（storeHash=0x81D85EFA）与授予对象
  [[tpl+8]+0x134]，输出神州协议在当前战役地图里的真实可用性矩阵：
    - OK         : 模板存在且有授予对象（纯内存可授予，后续只需解决 UI/释放入口）
    - NO_GRANT   : 模板存在但 [[tpl+8]+0x134]==0（引擎 PLAYER_GRANT_SPECIAL_POWER 会静默跳过）
    - MISSING    : 模板未加载进当前战役资产流（需要检查资产挂载）

用法：
  python3 ra3-copilot/tools/probe_campaign_celestial.py
  python3 ra3-copilot/tools/probe_campaign_celestial.py --all   # 含非神州协议
"""
import argparse
import os
import re
import struct
import sys
import urllib.parse
import urllib.request

BASE = "http://127.0.0.1:17832"
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
HDR = os.path.join(ROOT, "ra3-copilot", "src", "protocols_corona.h")

sys.path.insert(0, os.path.join(ROOT, "unit-codes", "tools"))
from sage_hash import sage_hash  # noqa: E402

STORE_KEY = 0x81D85EFA
RVA_TPL_LOOKUP = 0x000A6BE0  # 0x4A6BE0 - 0x400000 (零售基线)


def get(path):
    with urllib.request.urlopen(BASE + path, timeout=6) as r:
        return r.read().decode("utf-8", "replace")


def post(path):
    req = urllib.request.Request(BASE + path, method="POST")
    with urllib.request.urlopen(req, timeout=6) as r:
        return r.read().decode("utf-8", "replace")


def read_u32(addr):
    if addr < 0x10000:
        return 0
    txt = get(f"/read?addr=0x{addr:08X}&n=16")
    for line in txt.splitlines():
        m = re.match(r"^[0-9A-F]{8}: ((?:[0-9A-F]{2} ){4})", line)
        if m:
            return struct.unpack("<I", bytes.fromhex(m.group(1)))[0]
    return 0


def lookup_template(name):
    h = sage_hash(name.lower())
    resp = post(
        f"/call?rva=0x{RVA_TPL_LOOKUP:X}&cc=cdecl"
        f"&a0=0x{STORE_KEY:X}&a1=0x{h:X}&a2=0"
    )
    m = re.search(r"ret=([0-9A-Fa-f]{1,8})", resp)
    tpl = int(m.group(1), 16) if m else 0
    grant_obj = 0
    if tpl >= 0x10000:
        inner = read_u32(tpl + 8)
        if inner >= 0x10000:
            grant_obj = read_u32(inner + 0x134)
    return h, tpl, grant_obj


def load_powers(include_all):
    with open(HDR, "r", encoding="utf-8") as f:
        text = f.read()
    # 匹配 protocols_corona.h 中的 kProtoPowers / kProtoPicks 条目
    names = sorted(set(re.findall(r'"(SpecialPower_[A-Za-z0-9_]+)"', text)))
    if include_all:
        return names
    return [
        n for n in names
        if ("Celestial" in n or "LuckyUnitCrate" in n or "Panta" in n)
    ]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--all", action="store_true", help="扫描全部 SpecialPower_*（默认只扫神州与抽卡）")
    args = ap.parse_args()

    try:
        ping = get("/ping").strip()
    except Exception as e:
        print(f"无法连接 {BASE}/ping：{e}（请先启动游戏进入战役并注入 DLL）")
        return 1
    print(f"/ping -> {ping}")

    powers = load_powers(args.all)
    ok_list, nogrant_list, miss_list = [], [], []
    for name in powers:
        h, tpl, gobj = lookup_template(name)
        if tpl == 0:
            miss_list.append((name, h))
        elif gobj == 0:
            nogrant_list.append((name, h, tpl))
        else:
            ok_list.append((name, h, tpl, gobj))

    print(f"\n=== 战役 SpecialPowerTemplate 摸底（共 {len(powers)} 条）===")
    print(f"  [OK]       模板存在且可授予 : {len(ok_list)}")
    print(f"  [NO_GRANT] 模板存在但无对象 : {len(nogrant_list)}")
    print(f"  [MISSING]  当前战役未加载   : {len(miss_list)}")

    if ok_list:
        print("\n--- [OK] 可授予（纯内存路径 A/B/C 可直接打通）---")
        for name, h, tpl, gobj in ok_list:
            print(f"  {name:48s} hash={h:08X} tpl={tpl:08X} grant={gobj:08X}")
    if nogrant_list:
        print("\n--- [NO_GRANT] 模板在容器但 [[tpl+8]+0x134]==0 ---")
        for name, h, tpl in nogrant_list:
            print(f"  {name:48s} hash={h:08X} tpl={tpl:08X}")
    if miss_list:
        print("\n--- [MISSING] 战役资产流中不存在 ---")
        for name, h in miss_list:
            print(f"  {name:48s} hash={h:08X}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
