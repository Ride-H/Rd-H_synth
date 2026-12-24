#!/usr/bin/env python3
"""
DX7 アルゴリズム集合(fmAlgoSchema="v21")のオフライン検証。

    python3 test_presets/verify_dx7.py <RdhRender のパス>

ヘッドレスレンダラーだけを使い、32 アルゴリズムすべてについて次を確かめる:

  1. 表      : コンパイル済みの表(--dump-dx7)が、下の REFERENCE と一致する
  2. キャリア: オペレーター 1 個だけを鳴らしたとき、音が出るのはキャリアのときだけ
  3. 変調経路: 変調オペレーターを足して音が変わるのは、鳴っている経路へ接続があるときだけ
  4. フィードバック: アルゴリズムのフィードバック量(FM Feedback)が効くのは、表が示す
               オペレーターを通してだけ
  5. 健全性  : 全オペレーター最大レベル + 最大フィードバック(各オペレーターの Feedback も
               最大)で NaN/Inf が出ず、無音でもない
  6. 集合切替: 発音中に従来集合のプリセットへ切り替え、離鍵後に DX7 集合へ戻しても、
               OP5 / OP6 が鳴り残らない。プリセットの再読込なしで集合だけを切り替えた
               場合(--event)も、両方向で鳴り残らない
  7. ループ  : アルゴリズム 4・6 では、ループの出口(OP4 / OP5・キャリア)のレベルを
               1.5 倍にしても FM の出力は 1.5 倍にならない(出口の出力がフィードバックで
               入口 OP6 に戻るため)。接続が同じで自己フィードバックのアルゴリズム 3・5 は
               1.5 倍になる
  8. 対比較  : 接続が同じアルゴリズム 3 と 4、5 と 6 は、フィードバック量 0 で同じ音、
               0 より大きいと違う音になる
  9. 折り返し: 比がすべて 1 の変調を 2〜4 段重ねた高い音(ノート 69・81・93)で、倍音でない
               成分が音全体の -60 dB 以下(オーバーサンプリングしたレートの中での折り返しが
               小さいレベルで見る)。3 段と 3 枝では、間引きが単純な平均だと -30〜-10 dB になる

REFERENCE はエンジンの表とは別に、公開されている DX7 互換実装 2 つ(Dexed / hexter)の
アルゴリズム定義を突き合わせて書き起こしたもの。"m>t" は「OPm が OPt を変調する」。
アルゴリズム 4 と 6 は複数オペレーターにまたがるフィードバックループで、出口の
オペレーターの出力が入口の OP6 に戻る(hexter と Dexed の Mark I エンジンと同じ)。

判定は 6・7・9 を除き「レンダー結果のバイト一致/不一致」で行う(同じ入力は必ず同じ出力になる)。
標準ライブラリのみで動く。
"""
import array
import hashlib
import math
import os
import subprocess
import sys
import tempfile
import wave

from generate import DEFAULTS, TEST_BASE, fmt

# 番号: (変調の接続, キャリア, フィードバックを受けるオペレーター)
# 出口(出力をフィードバックとして戻すオペレーター)は LOOP_SOURCE に無ければ受ける側と同じ。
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

LOOP_SOURCE = {4: 4, 6: 5}   # アルゴリズム 4: OP4 → OP6、6: OP5 → OP6

OPS = range(1, 7)
RATIOS = {1: 1.0, 2: 2.0, 3: 3.0, 4: 1.5, 5: 4.0, 6: 2.5}   # すべて異なる = 取り違えが音に出る


def reference(n):
    edges, carriers, fb = REFERENCE[n]
    return ({tuple(int(x) for x in e.split(">")) for e in edges.split()},
            {int(c) for c in carriers}, fb, LOOP_SOURCE.get(n, fb))


class Renderer:
    def __init__(self, binary, workdir):
        self.binary, self.workdir, self.cache, self.count = binary, workdir, {}, 0
        self.failed = []   # 描画に失敗した条件。1 件でもあれば全体を FAIL にする

    def dump_table(self):
        out = subprocess.run([self.binary, "--dump-dx7"], check=True,
                             capture_output=True, text=True).stdout
        table = {}
        for line in out.splitlines():
            fields = dict(tok.split("=", 1) for tok in line.split(" ")[2:])
            head, n = line.split(" ")[:2]
            assert head == "DX7", line
            table[int(n)] = (
                {tuple(int(x) for x in e.split(">")) for e in fields["edges"].split(",") if e},
                {int(c) for c in fields["carriers"].split(",") if c},
                int(fields["fb"]),
                int(fields.get("src", fields["fb"])))
        return table

    def write_preset(self, algo, levels, feedback, self_fb, fm_on=True):
        params = dict(DEFAULTS)
        params.update(TEST_BASE)
        params.update({"fm_enable": 1 if fm_on else 0, "fm_output_level": 0.8,
                       "fm_algorithm": algo - 1, "fm_feedback": feedback})
        for op in OPS:
            params[f"fm_op{op}_level"] = levels.get(op, 0.0)
            params[f"fm_op{op}_ratio"] = RATIOS[op]
            params[f"fm_op{op}_sustain"] = 1.0
            params[f"fm_op{op}_decay"] = 0.5
            params[f"fm_op{op}_feedback"] = self_fb
        xml = ['<?xml version="1.0" encoding="UTF-8"?>', "",
               '<Parameters rdh_version="2.0" fmAlgoSchema="v21">']
        xml += [f'  <PARAM id="{k}" value="{fmt(v)}"/>' for k, v in params.items()]
        xml.append("</Parameters>")
        preset = os.path.join(self.workdir, "case.rdhs")
        with open(preset, "w", encoding="utf-8") as f:
            f.write("\n".join(xml) + "\n")
        return preset

    def render_raw(self, algo, levels, feedback):
        """FM の差分信号(FM 有効 − 無効。OSC の音を除く)を float32 のまま返す。"""
        out = []
        for fm_on in (True, False):
            preset = self.write_preset(algo, levels, feedback, 0.0, fm_on)
            raw = os.path.join(self.workdir, "case.f32")
            r = subprocess.run([self.binary, preset, "/dev/null", "--secs", "0.25", "--raw-f32", raw],
                               capture_output=True, text=True)
            self.count += 1
            if r.returncode != 0:
                self.failed.append(f"algo {algo}: levels={levels} の描画が失敗(終了コード {r.returncode})")
                return None
            x = array.array("f")
            with open(raw, "rb") as f:
                x.frombytes(f.read())
            if sys.byteorder != "little":
                x.byteswap()
            out.append(list(x[0::2]))
        return [a - b for a, b in zip(out[0], out[1])]

    def render(self, algo, on, level=0.8, feedback=0.0, self_fb=0.0):
        """algo(1–32)で、on に含まれるオペレーターだけ level、他は 0 にして描画。
        self_fb は全オペレーターの Feedback。戻り値は (終了コード, WAV の MD5)。
        同じ条件は 1 度しか描画しない。"""
        key = (algo, frozenset(on), level, feedback, self_fb)
        if key not in self.cache:
            preset = self.write_preset(algo, {op: level for op in on}, feedback, self_fb)
            wav = os.path.join(self.workdir, "case.wav")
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


def folded(r, algo, levels, note):
    """The part of the FM's sound that is no harmonic, in dB of the whole: every ratio is 1, so all the harmonics are multiples of the
    note. 2205 samples at 44.1 kHz hold a whole number of periods of the notes 69, 81 and 93: the harmonics are bins of their own."""
    n, at = 2205, 13230
    preset = r.write_preset(algo, levels, 0.0, 0.0)
    with open(preset, encoding="utf-8") as f:
        text = f.read()
    for key, value in [("sustain", 0.0), ("decay", 0.001), ("attack", 0.001)] + [(f"fm_op{op}_ratio", 1.0) for op in OPS]:   # no oscillator
        head, tail = text.split(f'<PARAM id="{key}" value="', 1)
        text = head + f'<PARAM id="{key}" value="{fmt(value)}' + tail[tail.index('"'):]
    with open(preset, "w", encoding="utf-8") as f:
        f.write(text)
    raw = os.path.join(r.workdir, "case.f32")
    done = subprocess.run([r.binary, preset, "/dev/null", "--note", str(note), "--secs", "0.6", "--raw-f32", raw], capture_output=True, text=True)
    r.count += 1
    if done.returncode != 0:
        r.failed.append(f"algo {algo}: levels={levels} の描画が失敗(終了コード {done.returncode})")
        return None
    x = array.array("f")
    with open(raw, "rb") as f:
        x.frombytes(f.read())
    if sys.byteorder != "little":
        x.byteswap()
    x = x[0::2][at:at + n]
    whole = sum(v * v for v in x) / n
    if whole < 1e-6:
        return None
    periods, wave_ = round(440.0 * 2 ** ((note - 69) / 12) * n / 44100), [2 * math.pi * i / n for i in range(n)]
    harmonics = 0.0
    for k in range(0, n // 2 + 1, periods):
        c = sum(v * math.cos(wave_[i * k % n]) for i, v in enumerate(x)) / n
        s = sum(v * math.sin(wave_[i * k % n]) for i, v in enumerate(x)) / n
        harmonics += (c * c + s * s) * (2 if k else 1)
    return 10 * math.log10(max((whole - harmonics) / whole, 1e-15))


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
            edges, carriers, fb_op, _src = reference(n)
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

            check(r.render(n, set(OPS), level=1.0, feedback=1.0, self_fb=1.0) != silent,
                  f"algo {n}: 最大設定で FM の音が出ない")

        # 7. ループ: 出口のキャリアのレベルを 0.4 → 0.6 にしたときの、FM 出力の 1.5 倍からのずれ。
        #    ループの外の OP はレベル 0。ずれ = ‖D(0.6) − 1.5·D(0.4)‖ / ‖1.5·D(0.4)‖(5 ms 以降)。
        lo = int(0.005 * 44100)
        for algo, loop_ops, exit_op, is_loop in ((4, (4, 5, 6), 4, True), (3, (4, 5, 6), 4, False),
                                                 (6, (5, 6), 5, True), (5, (5, 6), 5, False)):
            base = {op: 0.5 for op in loop_ops}
            d4 = r.render_raw(algo, {**base, exit_op: 0.4}, 0.2)
            d6 = r.render_raw(algo, {**base, exit_op: 0.6}, 0.2)
            if d4 is None or d6 is None:
                continue
            num = sum((b - 1.5 * a) ** 2 for a, b in zip(d4[lo:], d6[lo:]))
            den = sum((1.5 * a) ** 2 for a in d4[lo:])
            if den / max(1, len(d4) - lo) < 1e-8:     # RMS < 1e-4: nothing to compare
                check(False, f"algo {algo}: FM の出力が無音で比例性を判定できない")
                continue
            dev = (num / den) ** 0.5
            if is_loop:
                check(dev >= 1e-3, f"algo {algo}: 出口 OP{exit_op} のレベルが入口に戻っていない(ずれ {dev:.2e})")
            else:
                check(dev <= 1e-5, f"algo {algo}: 自己フィードバックなのに比例しない(ずれ {dev:.2e})")

        # 8. 対比較: 接続が同じ 3/4、5/6 は、量 0 で一致し、量 > 0 で違う。
        for a, b in ((3, 4), (5, 6)):
            check(r.render(a, set(OPS), feedback=0.0) == r.render(b, set(OPS), feedback=0.0),
                  f"algo {a} と {b}: フィードバック量 0 で音が違う")
            check(r.render(a, set(OPS), feedback=0.3) != r.render(b, set(OPS), feedback=0.3),
                  f"algo {a} と {b}: フィードバック量 0.3 で音が同じ(ループになっていない)")

        # 9. 折り返し: アルゴリズム 1 の OP3 ← 4 ← 5 ← 6 と、16 の 3 枝 → OP1。
        for name, algo, levels in (("2 段・レベル 1", 1, {3: 1.0, 4: 1.0}), ("3 段・レベル 0.85", 1, {3: 0.85, 4: 0.85, 5: 0.85}),
                                   ("4 段・レベル 0.35", 1, {3: 0.35, 4: 0.35, 5: 0.35, 6: 0.35}), ("3 枝・レベル 0.6", 16, {op: 0.6 for op in OPS})):
            for note in (69, 81, 93):
                off = folded(r, algo, levels, note)
                check(off is not None and off <= -60.0, f"折り返し: {name}・ノート {note}: 倍音でない成分が " + ("測れない" if off is None else f"{off:.1f} dB"))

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
