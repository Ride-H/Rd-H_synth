#!/usr/bin/env python3
"""
generate.py の DEFAULTS がプラグインの全パラメーターと既定値に一致するか、
全パラメーターに AU のバージョンヒント(1 以上)が付いているかを確かめる。

    python3 test_presets/verify_params.py <RdhRender のパス>

テストプリセットは全パラメーターを書き出す前提(欠けた ID は読み込み時に前の値が
残るため)。プラグインにパラメーターを追加したら DEFAULTS も更新すること。
"""
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from generate import DEFAULTS  # noqa: E402


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = subprocess.run([sys.argv[1], "--list-params"], check=True,
                         capture_output=True, text=True).stdout
    plugin, hints = {}, {}
    for line in out.splitlines():
        if line.startswith("DEFAULT "):
            fields = line[len("DEFAULT "):].split()
            pid, val = fields[0].split("=", 1)
            plugin[pid] = float(val)
            hints[pid] = int(fields[1].split("=", 1)[1]) if len(fields) > 1 else 0

    failures = []
    for pid in sorted(set(plugin) - set(DEFAULTS)):
        failures.append(f"DEFAULTS に無い: {pid}")
    for pid in sorted(set(DEFAULTS) - set(plugin)):
        failures.append(f"プラグインに無い: {pid}")
    for pid in sorted(set(plugin) & set(DEFAULTS)):
        want, got = float(DEFAULTS[pid]), plugin[pid]
        # Quantised ranges store e.g. 0 as ~5e-8; compare with a small tolerance.
        if abs(want - got) > 1e-5 * max(1.0, abs(want)):
            failures.append(f"既定値が違う: {pid} DEFAULTS={want} plugin={got}")

    # Logic / GarageBand index AU parameters by (version hint, ID hash): a
    # parameter without a hint would shift the others when added or removed.
    for pid in sorted(p for p, h in hints.items() if h < 1):
        failures.append(f"AU バージョンヒントが無い: {pid}")

    print(f"plugin params: {len(plugin)}  DEFAULTS: {len(DEFAULTS)}")
    for f in failures:
        print("FAIL", f)
    print("RESULT:", "PASS" if not failures else f"FAIL ({len(failures)})")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
