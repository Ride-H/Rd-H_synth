#!/usr/bin/env python3
"""
発音中にパラメーターを 1 つ急に変えても、ホストが再生の準備（prepareToPlay）をやり直しても、クリックが出ないことを検証する。

    python3 test_presets/verify_param_click.py <RdhRender のパス>

レンダラーの --event（ブロックの頭でパラメーターを 1 つだけ変える）を使い、float32 の生出力で次を確かめる。
標準ライブラリのみで動く。

  1. サイン波の和音（ノート 33〜45、55〜110 Hz）を鳴らしたまま、サステイン（1.0→0・リリース中に 1.0→0）・カットオフ
     （20000→300）・レゾナンス（0.707→10、カットオフ 2000）・OSC 2 の有効・ユニゾン（1→4）・音量（0.7→0）を変える。
     フィルターエンベロープを使う音色でも、カットオフ（2000→500）と、エンベロープの量を 0 にする変更を確かめる。
     FM だけの音（1 音にサイン 1 本）の出力レベル・オペレーターのレベル・サステイン・フィードバック・変調のレベル、
     Mod Matrix でベロシティやモジュレーションホイールがカットオフ・レゾナンス・音量・オペレーターのレベルを動かす音の、
     スロットの量・音量・ホイールの変更も同じ。
     変更の 5 ms 前から 150 ms 後までの出力を 1〜8 kHz に帯域制限（2 次バターワースの帯域通過を前後に掛ける）し、
     最大が -60 dBFS 以下であること。変更の時点の入力の値で過渡の大きさが変わるので、ノートの開始を 2 通りずらす。
  2. サステインを変えたとき、補正が終わった後（変更の 100 ms 後から）の出力が、最初から新しい値で描いた出力と
     サンプルまで一致すること（値が新しい値に落ち着くこと）。
  3. 和音が鳴っている間に、同じサンプルレートで prepareToPlay を 3 ブロック続けて呼び直した出力が、呼び直さない出力と
     サンプルまで一致すること: フィルターエンベロープがサステインで止まっているとき、ベロシティがカットオフを動かしているとき、
     音量・サステイン・カットオフを変えた次のブロックから、プリセットを切り替えるフェードの途中、別のブロック長での呼び直し。
     （ボイスごとのフィルターの係数はノートの開始から 64 サンプルごとに計算し直すので、ノートの開始をブロックの頭からずらす。）
  4. ノイズのレベル・直接出力・エンベロープのサステインを急に変えたとき、同じノイズを変えずに描いた出力との比（ゲイン）が
     1 サンプルで動く量が、変化の全体の 2% 以下であること（ノイズは帯域では判定できない）。
"""
import array
import math
import os
import re
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
SR = 44100
BLOCK = 64
CHORD = [33, 35, 36, 38, 40, 41, 43, 45]
# scipy.signal.butter(2, [1000, 8000], 'bandpass', fs=44100, output='sos'), computed once
SOS = [(0.1434934668551738, 0.2869869337103476, 0.1434934668551738, -0.6409311658571, 0.3077913683340451),
       (1.0, -2.0, 1.0, -1.8053559445629206, 0.82755592038548)]
BASE = {"waveType": 0, "waveType2": 0, "waveType3": 0, "osc2Enable": 0, "osc3Enable": 0, "unisonVoices": 1, "unisonDetune": 20.0,
        "attack": 0.005, "decay": 0.05, "sustain": 1.0, "release": 0.5, "filterCutoff": 20000.0, "filterResonance": 0.707,
        "fm_enable": 0, "noise_enable": 0, "volume": 0.7, "pitchEnvAmount": 0.0, "filter_env_amount": 0.0}
FENV = {"filterCutoff": 2000.0, "filter_env_amount": 0.5, "filter_env_sustain": 0.6, "filter_env_decay": 0.2}
FM = {"sustain": 0.0, "decay": 0.001, "attack": 0.001, "fm_enable": 1, "fm_algorithm": 0, "fm_output_level": 0.5, "fm_feedback": 0.0,
      "fm_op1_level": 0.7, "fm_op1_sustain": 1.0, "fm_op1_attack": 0.005, "fm_op1_decay": 0.01, "fm_op2_level": 0.0, "fm_op2_ratio": 1.0,
      "fm_op2_sustain": 1.0, "fm_op2_attack": 0.005, "fm_op2_decay": 0.01}
# One operator that feeds itself.
LOOP = dict(FM, fm_algorithm=3, fm_op1_level=0.0, fm_op4_level=0.7, fm_op4_ratio=1.0, fm_op4_sustain=1.0, fm_op4_attack=0.005, fm_op4_decay=0.01)
NOISE = {"sustain": 0.0, "decay": 0.001, "attack": 0.001, "noise_enable": 1, "noise_type": 0, "noise_level": 0.8, "noise_filter_send": 0.0,
         "noise_direct_out": 1.0, "noise_eg_attack": 0.005, "noise_eg_decay": 0.01, "noise_eg_sustain": 1.0}
SECS = 0.7
CHANGE = (int(0.3 * SR) // BLOCK) * BLOCK
WHEEL = "the mod wheel to 127"   # in place of the parameter changes


def slot(source, dest, amount, **more):
    """A Mod Matrix slot. Sources: 2 velocity, 4 mod wheel; destinations: 1 cutoff, 2 resonance, 4 volume, 5 the level of operator 1."""
    return dict(more, mod_slot0_enable=1, mod_slot0_source=source, mod_slot0_dest=dest, mod_slot0_amount=amount, mod_slot0_curve=0)


def write_preset(path, overrides):
    with open(os.path.join(HERE, "test-white.rdhs"), encoding="utf-8") as f:
        xml = f.read()
    for pid, value in overrides.items():
        pat = r'<PARAM id="%s" value="[^"]*"/>' % pid
        new = '<PARAM id="%s" value="%s"/>' % (pid, value)
        xml = re.sub(pat, new, xml) if re.search(pat, xml) else xml.replace("</Parameters>", "  %s\n</Parameters>" % new)
    with open(path, "w", encoding="utf-8") as f:
        f.write(xml)


def render(r, work, overrides, events, offset, note_off, extra=()):
    preset = os.path.join(work, "p.rdhs")
    write_preset(preset, dict(BASE, **overrides))
    raw = os.path.join(work, "out.f32")
    total = int(SECS * SR)
    on = int(offset * SR)
    cmd = [r, preset, os.devnull, "--secs", str(SECS), "--sr", str(SR), "--block", str(BLOCK), "--raw-f32", raw]
    for k in CHORD:
        cmd += ["--midi2", "@%d" % on, "1", "noteon", str(k), "100", "--midi2", "@%d" % note_off, "1", "noteoff", str(k), "0"]
    if events is WHEEL:
        cmd += ["--midi2", "@%d" % CHANGE, "1", "cc", "1", "127"]
    else:
        for pid, value in events:
            cmd += ["--event", "%.9f" % ((CHANGE + 0.5) / total), pid, str(value)]
    cmd += extra
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        print("  renderer failed: " + p.stderr.strip()[-300:], flush=True)
    data = array.array("f")
    if p.returncode == 0 and os.path.exists(raw):
        with open(raw, "rb") as f:
            data.frombytes(f.read())
    if os.path.exists(raw):
        os.remove(raw)
    return list(data[0::2]), p.returncode


def biquad(x, s):
    b0, b1, b2, a1, a2 = s
    y, x1, x2, y1, y2 = [], 0.0, 0.0, 0.0, 0.0
    for v in x:
        o = b0 * v + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
        x2, x1, y2, y1 = x1, v, y1, o
        y.append(o)
    return y


def band(x):
    for s in SOS:
        x = biquad(x, s)
    x = x[::-1]
    for s in SOS:
        x = biquad(x, s)
    return x[::-1]


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    r = sys.argv[1]
    fails = []

    def check(ok, msg):
        print(("  ok   " if ok else "  FAIL ") + msg, flush=True)
        if not ok:
            fails.append(msg)

    held = int(0.6 * SR)
    with tempfile.TemporaryDirectory(prefix="verify_param_click_") as work:
        print("== 1. one parameter changed while the chord sounds (click band peak, limit -60 dBFS)")
        cases = (("sustain 1.0 -> 0", {}, [("sustain", 0.0)], held),
                 ("sustain 1.0 -> 0 in the release", {}, [("sustain", 0.0)], int(0.25 * SR)),
                 ("cutoff 20000 -> 300", {}, [("filterCutoff", 300.0)], held),
                 ("resonance 0.707 -> 10 (cutoff 2000)", {"filterCutoff": 2000.0}, [("filterResonance", 10.0)], held),
                 ("OSC 2 on", {}, [("osc2Enable", 1)], held),
                 ("unison 1 -> 4", {}, [("unisonVoices", 4)], held),
                 ("volume 0.7 -> 0", {}, [("volume", 0.0)], held),
                 ("filter envelope on: cutoff 2000 -> 500", FENV, [("filterCutoff", 500.0)], held),
                 ("filter envelope amount 0.5 -> 0", FENV, [("filter_env_amount", 0.0)], held),
                 ("FM output level 0.5 -> 0", FM, [("fm_output_level", 0.0)], held),
                 ("FM operator 1: level 0.7 -> 0", FM, [("fm_op1_level", 0.0)], held),
                 ("FM operator 1: sustain 1 -> 0.2", FM, [("fm_op1_sustain", 0.2)], held),
                 ("FM operator 2, the modulator: level 0 -> 0.1", FM, [("fm_op2_level", 0.1)], held),
                 ("FM feedback 0 -> 0.1", LOOP, [("fm_feedback", 0.1)], held),
                 ("velocity on the cutoff: amount 0.5 -> -0.5", slot(2, 1, 0.5, filterCutoff=2000.0), [("mod_slot0_amount", -0.5)], held),
                 ("velocity on the resonance: amount 0.5 -> -0.5", slot(2, 2, 0.5, filterCutoff=2000.0), [("mod_slot0_amount", -0.5)], held),
                 ("velocity on the volume: volume 0.7 -> 0", slot(2, 4, -0.3), [("volume", 0.0)], held),
                 ("mod wheel 0 -> 127 on the cutoff", slot(4, 1, 0.5, filterCutoff=2000.0), WHEEL, held),
                 ("mod wheel 0 -> 127 on the resonance", slot(4, 2, 0.5, filterCutoff=2000.0), WHEEL, held),
                 ("mod wheel 0 -> 127 on the volume", slot(4, 4, -0.8), WHEEL, held),
                 ("mod wheel 0 -> 127 on the level of operator 1", slot(4, 5, 0.4, **dict(FM, fm_op1_level=0.4)), WHEEL, held))
        a, b = CHANGE - int(0.1 * SR), CHANGE + int(0.25 * SR)
        w0, w1 = int(0.095 * SR), int(0.095 * SR) + int(0.155 * SR)
        for name, base, events, note_off in cases:
            worst, ok = 0.0, True
            for offset in (0.0, 0.0094):
                x, code = render(r, work, base, events, offset, note_off)
                ok = ok and code == 0 and len(x) == int(SECS * SR) and all(math.isfinite(v) for v in x)
                if not ok:
                    break
                worst = max(worst, max(abs(v) for v in band(x[a:b])[w0:w1]))
            level = 20 * math.log10(worst + 1e-15) if ok else float("inf")
            check(ok and level <= -60.0, "%s: %.1f dBFS" % (name, level))

        print("== 2. the sustain settles on the new value (same samples as the new value from the start)")
        x1, c1 = render(r, work, {}, [("sustain", 0.5)], 0.0, held)
        x0, c0 = render(r, work, {"sustain": 0.5}, [], 0.0, held)
        start = CHANGE + int(0.1 * SR)
        check(c0 == 0 and c1 == 0 and len(x1) == len(x0) and x1[start:held] == x0[start:held],
              "sustain 1.0 -> 0.5: identical from 100 ms after the change")

        print("== 3. prepareToPlay called again while the chord sounds (same samples as without the calls)")
        other = os.path.join(work, "other.rdhs")
        write_preset(other, dict(BASE, filterCutoff=1500.0, volume=0.6))
        shut = {"filterCutoff": 500.0, "filter_env_amount": -1.0, "filter_env_sustain": 1.0, "filter_env_decay": 0.05}
        velocity = {"filterCutoff": 500.0, "mod_slot0_source": 2, "mod_slot0_dest": 1, "mod_slot0_amount": -0.5, "mod_slot0_enable": 1}
        load = (int(0.3 * int(SECS * SR)) + BLOCK - 1) // BLOCK * BLOCK   # the block in which --midload loads
        cases = (("filter envelope at its sustain, amount -1", shut, [], [], CHANGE, "-"),
                 ("velocity on the cutoff", velocity, [], [], CHANGE, "-"),
                 ("after volume 0.7 -> 0.1", {}, [("volume", 0.1)], [], CHANGE + BLOCK, "-"),
                 ("after sustain 1.0 -> 0.2", {}, [("sustain", 0.2)], [], CHANGE + BLOCK, "-"),
                 ("after cutoff 200 -> 3000", {"filterCutoff": 200.0}, [("filterCutoff", 3000.0)], [], CHANGE + BLOCK, "-"),
                 ("in the fade of a preset switch", {}, [], ["--midload", other], load + 2 * BLOCK, "-"),
                 ("for blocks of 1024 samples, filter envelope at its sustain", shut, [], [], CHANGE, "%d:1024" % SR))
        for name, base, events, extra, at, value in cases:
            again = list(extra)
            for k in range(3):
                again += ["--event", "%.9f" % ((at + k * BLOCK + 0.5) / int(SECS * SR)), "reprepare", value]
            x1, c1 = render(r, work, base, events, 0.0094, held, again)
            x0, c0 = render(r, work, base, events, 0.0094, held, extra)
            ok = c0 == 0 and c1 == 0 and len(x0) == len(x1) == int(SECS * SR) and max(abs(v) for v in x0[at:held]) > 1e-3
            diff = max(abs(p - q) for p, q in zip(x0, x1)) if ok else float("inf")
            check(ok and diff == 0.0, "%s: largest difference %.2g" % (name, diff))

        print("== 4. a noise setting changed while a note sounds (largest step of the gain within one sample, limit 2 % of the change)")
        seed = ["--noise-seed", "1"]
        full, c0 = render(r, work, NOISE, [], 0.0, held, seed)
        for name, pid, value in (("level 0.8 -> 0.1", "noise_level", 0.1), ("direct output 1 -> 0", "noise_direct_out", 0.0),
                                 ("sustain 1 -> 0.2", "noise_eg_sustain", 0.2)):
            x, c1 = render(r, work, NOISE, [(pid, value)], 0.0, held, seed)
            ok = c0 == 0 and c1 == 0 and len(x) == len(full) == int(SECS * SR)
            part = range(CHANGE - 64, CHANGE + int(0.1 * SR))
            large = 0.02 * max(abs(full[i]) for i in part) if ok else 0.0
            gain = [(i, x[i] / full[i]) for i in part if abs(full[i]) > large] if ok else []
            whole = abs(gain[0][1] - gain[-1][1]) if gain else 0.0
            step = max(abs(q[1] - p[1]) / (q[0] - p[0]) for p, q in zip(gain, gain[1:])) / whole if whole > 0.1 else float("inf")
            check(step <= 0.02, "noise %s: the largest step is %.3f of the change" % (name, step))

    print("RESULT:", "PASS" if not fails else "FAIL (%d)" % len(fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
