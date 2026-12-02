#!/usr/bin/env python3
"""
DX7 アルゴリズム集合(fmAlgoSchema="v21")のオフライン検証。

    python3 test_presets/verify_dx7.py <RdhRender のパス>

ヘッドレスレンダラーだけを使い、32 アルゴリズムすべてについて次を確かめる:

  1. 表      : コンパイル済みの表(--dump-dx7)が、下の REFERENCE と一致する
  2. キャリア: オペレーター 1 個だけを鳴らしたとき、音が出るのはキャリアのときだけ
  3. 変調経路: 変調オペレーターを足して音が変わるのは、鳴っている経路へ接続があるときだけ
  4. フィードバック: フィードバック量が効くのは、表が示すオペレーターだけ
  5. 健全性  : 全オペレーター最大レベル + 最大フィードバックで NaN/Inf が出ず、無音でもない
  6. 集合切替: 発音中に従来集合のプリセットへ切り替え、離鍵後に DX7 集合へ戻しても、
               OP5 / OP6 が鳴り残らない。プリセットの再読込なしで集合だけを切り替えた
               場合(--event)も、両方向で鳴り残らない

REFERENCE はエンジンの表とは別に、公開されている DX7 互換実装 2 つ(Dexed / hexter)の
アルゴリズム定義を突き合わせて書き起こしたもの。"m>t" は「OPm が OPt を変調する」。
アルゴリズム 4 と 6 は実機では複数オペレーターにまたがるフィードバックループだが、
このエンジンはループ最上段(OP6)の自己フィードバックで近似する。

判定は「レンダー結果のバイト一致/不一致」で行う(同じ入力は必ず同じ出力になる)。
標準ライブラリのみで動く。
"""
import hashlib
import os
import subprocess
import sys
import tempfile
import wave

from generate import DEFAULTS, TEST_BASE, fmt

# 番号: (変調の接続, キャリア, フィードバックを受けるオペレーター)
REFERENCE = {
     1: ("6>5 5>4 4>3 2>1", "13", 6),
     2: ("6>5 5>4 4>3 2>1", "13", 2),
     3: ("6>5 5>4 3>2 2>1", "14", 6),
     4: ("6>5 5>4 3>2 2>1", "14", 6),
     5: ("6>5 4>3 2>1", "135", 6),
     6: ("6>5 4>3 2>1", "135", 6),
     7: ("6>5 5>3 4>3 2>1", "13", 6),
     8: ("6>5 5>3 4>3 2>1", "13", 4),
     9: ("6>5 5>3 4>3 2>1", "13", 2),
    10: ("6>4 5>4 3>2 2>1", "14", 3),
    11: ("6>4 5>4 3>2 2>1", "14", 6),
    12: ("6>3 5>3 4>3 2>1", "13", 2),
    13: ("6>3 5>3 4>3 2>1", "13", 6),
    14: ("6>4 5>4 4>3 2>1", "13", 6),
    15: ("6>4 5>4 4>3 2>1", "13", 2),
    16: ("6>5 4>3 5>1 3>1 2>1", "1", 6),
    17: ("6>5 4>3 5>1 3>1 2>1", "1", 2),
    18: ("6>5 5>4 4>1 3>1 2>1", "1", 3),
    19: ("6>5 6>4 3>2 2>1", "145", 6),
    20: ("6>4 5>4 3>2 3>1", "124", 3),
    21: ("6>5 6>4 3>2 3>1", "1245", 3),
    22: ("6>5 6>4 6>3 2>1", "1345", 6),
    23: ("6>5 6>4 3>2", "1245", 6),
    24: ("6>5 6>4 6>3", "12345", 6),
    25: ("6>5 6>4", "12345", 6),
    26: ("6>4 5>4 3>2", "124", 6),
    27: ("6>4 5>4 3>2", "124", 3),
    28: ("5>4 4>3 2>1", "136", 5),
    29: ("6>5 4>3", "1235", 6),
    30: ("5>4 4>3", "1236", 5),
    31: ("6>5", "12345", 6),
    32: ("", "123456", 6),
}

OPS = range(1, 7)
RATIOS = {1: 1.0, 2: 2.0, 3: 3.0, 4: 1.5, 5: 4.0, 6: 2.5}   # すべて異なる = 取り違えが音に出る


def reference(n):
    edges, carriers, fb = REFERENCE[n]
    return ({tuple(int(x) for x in e.split(">")) for e in edges.split()},
            {int(c) for c in carriers}, fb)


class Renderer:
    def __init__(self, binary, workdir):
        self.binary, self.workdir, self.cache, self.count = binary, workdir, {}, 0
        self.failed = []   # 描画に失敗した条件。1 件でもあれば全体を FAIL にする

    def dump_table(self):
        out = subprocess.run([self.binary, "--dump-dx7"], check=True,
                             capture_output=True, text=True).stdout
        table = {}
        for line in out.splitlines():
            head, n, edges, carriers, fb = line.split(" ")
            assert head == "DX7", line
            table[int(n)] = (
                {tuple(int(x) for x in e.split(">")) for e in edges.split("=")[1].split(",") if e},
                {int(c) for c in carriers.split("=")[1].split(",") if c},
                int(fb.split("=")[1]))
        return table

    def render(self, algo, on, level=0.8, feedback=0.0):
        """algo(1–32)で、on に含まれるオペレーターだけ level、他は 0 にして描画。
        戻り値は (終了コード, WAV の MD5)。同じ条件は 1 度しか描画しない。"""
        key = (algo, frozenset(on), level, feedback)
        if key not in self.cache:
            params = dict(DEFAULTS)
            params.update(TEST_BASE)
            params.update({"fm_enable": 1, "fm_output_level": 0.8,
                           "fm_algorithm": algo - 1, "fm_feedback": feedback})
            for op in OPS:
                params[f"fm_op{op}_level"] = level if op in on else 0.0
                params[f"fm_op{op}_ratio"] = RATIOS[op]
                params[f"fm_op{op}_sustain"] = 1.0
                params[f"fm_op{op}_decay"] = 0.5
            xml = ['<?xml version="1.0" encoding="UTF-8"?>', "",
                   '<Parameters rdh_version="2.0" fmAlgoSchema="v21">']
            xml += [f'  <PARAM id="{k}" value="{fmt(v)}"/>' for k, v in params.items()]
            xml.append("</Parameters>")
            preset = os.path.join(self.workdir, "case.rdhs")
            wav = os.path.join(self.workdir, "case.wav")
            with open(preset, "w", encoding="utf-8") as f:
                f.write("\n".join(xml) + "\n")
            r = subprocess.run([self.binary, preset, wav, "--secs", "0.15"],
                               capture_output=True, text=True)
            digest = None
            if r.returncode == 0:
                with open(wav, "rb") as f:
                    digest = hashlib.md5(f.read()).hexdigest()
            else:
                self.failed.append(f"algo {algo}: ON={sorted(on)} level={level} feedback={feedback} "
                                   f"の描画が失敗(終了コード {r.returncode}・2 は NaN/Inf)")
            self.cache[key] = (r.returncode, digest)
            self.count += 1
        return self.cache[key]


def tail_peak(binary, workdir, main_preset, mid_preset):
    """main を発音中に mid へ切り替え、離鍵後に main へ戻したときの、末尾 15% のピーク(24bit 整数)。"""
    wav = os.path.join(workdir, "switch.wav")
    subprocess.run([binary, main_preset, wav, "--secs", "4", "--poly", "3", "--midload", mid_preset],
                   check=True, capture_output=True)
    with wave.open(wav, "rb") as w:
        frames, width = w.getnframes(), w.getsampwidth() * w.getnchannels()
        raw = w.readframes(frames)[int(frames * 0.85) * width:]
    return max((abs(int.from_bytes(raw[i:i + 3], "little", signed=True)) for i in range(0, len(raw), 3)), default=0)


def tail_peak_events(binary, workdir, preset_path, events):
    """集合だけを途中で切り替えたとき(--event・再読込なし)の、末尾 15% のピーク(24bit 整数)。"""
    wav = os.path.join(workdir, "switch_event.wav")
    cmd = [binary, preset_path, wav, "--secs", "4", "--poly", "3", "--block", "64"]
    for frac, value in events:
        cmd += ["--event", str(frac), "fmAlgoSchema", value]
    subprocess.run(cmd, check=True, capture_output=True)
    with wave.open(wav, "rb") as w:
        frames, width = w.getnframes(), w.getsampwidth() * w.getnchannels()
        raw = w.readframes(frames)[int(frames * 0.85) * width:]
    return max((abs(int.from_bytes(raw[i:i + 3], "little", signed=True)) for i in range(0, len(raw), 3)), default=0)


def path_to_carrier(op, edges, carriers):
    """op から(接続をたどって)キャリアへ至る経路上のオペレーター集合。op 自身を含む。"""
    path = {op}
    while op not in carriers:
        op = min(t for m, t in edges if m == op)
        path.add(op)
    return path


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    failures = []

    def check(ok, message):
        if not ok:
            failures.append(message)

    with tempfile.TemporaryDirectory() as workdir:
        r = Renderer(sys.argv[1], workdir)

        table = r.dump_table()
        check(sorted(table) == sorted(REFERENCE), "表の件数が 32 ではない")
        for n in sorted(REFERENCE):
            check(table.get(n) == reference(n), f"algo {n}: 表が REFERENCE と違う: {table.get(n)}")

        for n in sorted(REFERENCE):
            edges, carriers, fb_op = reference(n)
            silent = r.render(n, set())

            for op in OPS:
                alone = r.render(n, {op})
                check((alone != silent) == (op in carriers),
                      f"algo {n}: OP{op} 単独で{'音が出ない' if op in carriers else '音が出る'}")

            for m in OPS:
                if m in carriers:
                    continue
                for target in range(1, m):
                    chain = path_to_carrier(target, edges, carriers)
                    if m in chain:
                        continue
                    connected = any(src == m and dst in chain for src, dst in edges)
                    changed = r.render(n, chain | {m}) != r.render(n, chain)
                    check(changed == connected,
                          f"algo {n}: OP{m} を {sorted(chain)} に足したとき"
                          f"{'音が変わらない' if connected else '音が変わる'}")

            fb_chain = path_to_carrier(fb_op, edges, carriers)
            check(r.render(n, fb_chain, feedback=0.8) != r.render(n, fb_chain),
                  f"algo {n}: OP{fb_op} にフィードバックが効かない")
            others = set(OPS) - {fb_op}
            check(r.render(n, others, feedback=0.8) == r.render(n, others),
                  f"algo {n}: OP{fb_op} 以外にフィードバックが効いている")

            check(r.render(n, set(OPS), level=1.0, feedback=1.0) != silent,
                  f"algo {n}: 最大設定で FM の音が出ない")

        here = os.path.dirname(os.path.abspath(__file__))
        dx7_preset = os.path.join(here, "test-dx7-algo32-additive.rdhs")
        legacy_preset = os.path.join(here, "test-4op-algo3-additive.rdhs")
        for main, mid in ((dx7_preset, legacy_preset), (legacy_preset, dx7_preset)):
            peak = tail_peak(sys.argv[1], workdir, main, mid)
            check(peak == 0, f"集合切替: {os.path.basename(main)} ⇄ {os.path.basename(mid)} の後に音が残る(ピーク {peak})")
        # 集合だけを切り替え(押鍵中に一方へ、離鍵後に元へ)。離鍵は全長の 60%。
        for preset_path, there, back in ((dx7_preset, "-", "v21"), (legacy_preset, "v21", "-")):
            peak = tail_peak_events(sys.argv[1], workdir, preset_path, [(0.3, there), (0.7, back)])
            check(peak == 0, f"集合切替(--event): {os.path.basename(preset_path)} の後に音が残る(ピーク {peak})")

        failures.extend(r.failed)
        print(f"renders: {r.count}")

    for message in failures:
        print("FAIL", message)
    print("RESULT:", "PASS (32 algorithms)" if not failures else f"FAIL ({len(failures)})")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
