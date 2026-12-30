#!/usr/bin/env python3
"""Read-only comparison of s6's loaded NVIDIA driver and BaM P2P imports."""
import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import sys


def output(*cmd):
    return subprocess.check_output(cmd, text=True, env=dict(os.environ, LC_ALL="C")).strip()


def versions(text):
    result = {}
    for line in text.splitlines():
        fields = line.split()
        if len(fields) >= 2 and re.fullmatch(r"0x[0-9a-fA-F]+", fields[0]):
            result[fields[1]] = int(fields[0], 16)
    return result


def driver():
    module = Path(output("modinfo", "-n", "nvidia")).resolve(strict=True)
    note = Path("/sys/module/nvidia/notes/.note.gnu.build-id").read_bytes()
    n, size, kind = struct.unpack_from("<III", note)
    start = 12 + ((n + 3) & ~3)
    expected = note[start:start+size].hex()
    found = re.search(r"Build ID:\s*([0-9a-fA-F]+)", output("readelf", "-n", module))
    if not (kind == 3 and size and found and found[1].lower() == expected):
        raise RuntimeError("磁盘 nvidia.ko 与运行驱动的 Build ID 无法匹配，请先核对驱动。")
    print(f"nvidia.ko={module} Build ID={expected}")
    exports = versions(output("modprobe", "--show-exports", module))
    imports = versions(output("modprobe", "--show-modversions", module))
    if "module_layout" not in imports:
        raise RuntimeError("无法读取 NVIDIA 模块的 module_layout 版本。")
    exports["module_layout"] = imports["module_layout"]
    return exports


def compare(provider, data, table):
    names = {"nvidia_p2p_dma_map_pages", "nvidia_p2p_dma_unmap_pages"}
    if not table:
        names.add("module_layout")
        names.update(name for name in data if name.startswith("nvidia_p2p_"))
    failed = []
    for name in sorted(names):
        actual = data.get(name)
        ref = provider.get(name)
        def fmt(x):
            return "missing" if x is None else f"0x{x:08x}"
        ok = ref is not None and ref == actual
        print(f"{name} driver={fmt(ref)} candidate={fmt(actual)} {'OK' if ok else 'MISMATCH'}")
        if not ok:
            failed.append(name)
    if failed:
        raise RuntimeError("符号版本不匹配，停止。请在 SwarmIO 根目录运行 sudo bash s6-149/libnvm.sh --rebuild-symvers")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    mode = cli.add_mutually_exclusive_group(required=True)
    mode.add_argument("--symvers", type=Path)
    mode.add_argument("--ko", type=Path)
    args = cli.parse_args()
    provider = driver()
    if args.symvers:
        compare(provider, versions(args.symvers.read_text()), True)
    else:
        module = args.ko.resolve(strict=True)
        compare(provider, versions(output("modprobe", "--show-modversions", module)), False)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, struct.error, subprocess.CalledProcessError) as err:
        sys.exit(f"ABI 检查失败，{err}")
