#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成增量更新清单 update.txt 与差分补丁（*.exepatch）。

在发布流水线里跑：把最近几个已发布版本的 exe 下到 prev 目录，
用 zstd 前缀字典做二进制差分，只把补丁（通常几十 KB）与清单挂到当前 Release。

用法：
  python gen_update_feed.py --tag v1.5.2 \
      --exe dist/Ra3Copilot-v1.5.2-win-x86.exe --prev-dir prev --out dist

依赖：pip install zstandard
"""
import argparse
import hashlib
import os
import re
import sys

import zstandard as zstd

COMPRESS_LEVEL = 19
WINDOW_LOG = 24          # 覆盖整个 exe 作字典（当前约 2.4 MB）
MAX_DELTAS = 5
MAX_RATIO = 0.75         # 补丁超过新 exe 的 75% 就不值得发，回退完整包


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def make_patch(old_bytes, new_bytes):
    dict_data = zstd.ZstdCompressionDict(old_bytes)
    params = zstd.ZstdCompressionParameters.from_level(
        COMPRESS_LEVEL, window_log=WINDOW_LOG, enable_ldm=1)
    return zstd.ZstdCompressor(compression_params=params, dict_data=dict_data).compress(new_bytes)


def prev_version(path):
    m = re.search(r"Ra3Copilot-(v\d[\w.\-]*)-win-x86\.exe$", os.path.basename(path))
    if m:
        return m.group(1).lstrip("v")
    return os.path.splitext(os.path.basename(path))[0]


def ver_key(v):
    parts = []
    for p in v.split("."):
        parts.append(int(p) if p.isdigit() else 0)
    return parts


def main():
    ap = argparse.ArgumentParser(description="生成 Ra3-Copilot 增量更新清单与补丁")
    ap.add_argument("--tag", required=True, help="当前版本 tag，如 v1.5.2")
    ap.add_argument("--exe", required=True, help="本次发布的 win-x86.exe")
    ap.add_argument("--prev-dir", default="", help="已发布旧版 exe 所在目录（可空）")
    ap.add_argument("--out", required=True, help="输出目录（与发布产物同目录）")
    args = ap.parse_args()

    tag = args.tag if args.tag.startswith("v") else "v" + args.tag
    version = tag.lstrip("v")
    os.makedirs(args.out, exist_ok=True)

    with open(args.exe, "rb") as f:
        new_bytes = f.read()
    exe_name = os.path.basename(args.exe)
    exe_sha = hashlib.sha256(new_bytes).hexdigest()

    prev_files = []
    if args.prev_dir and os.path.isdir(args.prev_dir):
        for name in sorted(os.listdir(args.prev_dir)):
            if not name.lower().endswith(".exe"):
                continue
            p = os.path.join(args.prev_dir, name)
            if os.path.isfile(p):
                prev_files.append((prev_version(p), p))
    prev_files.sort(key=lambda x: ver_key(x[0]))

    deltas = []
    seen = set()
    for pv, p in prev_files:
        if pv == version:
            continue
        sha = sha256_file(p)
        if sha == exe_sha or sha in seen:
            continue
        seen.add(sha)
        with open(p, "rb") as f:
            old_bytes = f.read()
        patch = make_patch(old_bytes, new_bytes)
        if len(patch) > len(new_bytes) * MAX_RATIO:
            print("跳过 %s：补丁 %d 字节超过上限" % (pv, len(patch)))
            continue
        patch_name = "Ra3Copilot-%s-from-%s.exepatch" % (tag, pv)
        patch_path = os.path.join(args.out, patch_name)
        with open(patch_path, "wb") as f:
            f.write(patch)
        deltas.append({
            "from_version": pv,
            "from_sha256": sha,
            "patch": patch_name,
            "patch_size": len(patch),
            "patch_sha256": hashlib.sha256(patch).hexdigest(),
        })
        print("补丁 %s → %s：%d 字节（%.1f%% of exe）" % (pv, version, len(patch), 100.0 * len(patch) / len(new_bytes)))

    # 只保留最近几个来源版本（从新到旧）
    deltas.sort(key=lambda d: ver_key(d["from_version"]), reverse=True)
    deltas = deltas[:MAX_DELTAS]

    lines = [
        "# Ra3-Copilot update manifest",
        "version=" + version,
        "tag=" + tag,
        "exe_name=" + exe_name,
        "exe_size=%d" % len(new_bytes),
        "exe_sha256=" + exe_sha,
    ]
    for i, d in enumerate(deltas):
        base = "delta.%d." % i
        lines += [
            base + "from_version=" + d["from_version"],
            base + "from_sha256=" + d["from_sha256"],
            base + "patch=" + d["patch"],
            base + "patch_size=%d" % d["patch_size"],
            base + "patch_sha256=" + d["patch_sha256"],
        ]
    manifest = "\n".join(lines) + "\n"
    with open(os.path.join(args.out, "update.txt"), "w", encoding="ascii", newline="\n") as f:
        f.write(manifest)
    print("update.txt：%s（%d 个补丁）" % (version, len(deltas)))


if __name__ == "__main__":
    sys.exit(main())
