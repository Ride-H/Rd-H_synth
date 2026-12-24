#!/usr/bin/env python3
"""
発音中にプリセットを切り替えてもクリックが出ないこと、発音していないときの切替が今までどおりであることを検証する。

    python3 test_presets/verify_preset_switch.py <RdhRender のパス>

レンダラーの --midload（発音中に 30% の位置でプリセットを読み込む）を使い、float32 の生出力で次を確かめる。
標準ライブラリのみで動く。

  1. サイン波の和音（ノート 33〜45、55〜110 Hz、切替の前の 100 ms のピーク約 0.6 FS）を鳴らしたまま、サステイン・カットオフ・
     OSC 2 の有効・ユニゾンを変えたプリセットに切り替える。切替の 5 ms 前から 60 ms 後までの出力を
     1〜8 kHz に帯域制限（2 次バターワースの帯域通過を前後に掛ける）し、最大が -60 dBFS 以下であること。
     切替の前のピークが 0.3〜0.95 FS で、切替の 60〜120 ms 後に音が戻っていること（無音のままの壊れ方を
     見逃さないため）。
  2. 発音していないときに同じプリセットを読み込み、すぐ次のノートを弾く。読み込まない場合と全く同じ出力に
     なること（無音のときは音量を下げずに即座に切り替える）。
  3. ノコギリ波を 1 音鳴らしたまま、フィルターの設定が大きく違うプリセットに切り替える。切替から 0.25 秒のピークが、
     切替の前のピークと、新しいプリセットだけで同じ音を弾いた描画のピークの、大きいほうの 2 倍（+6 dB）以下であること。
     （以前のビルドは +17.8〜+40.8 dB。最大は +19.5 dBFS。）
  4. 低いカットオフの音が終わり、フィルターの響きだけが残っている間にプリセットを読み込み、3 ms 後に次のノートを弾く。次の
     ノートは新しいプリセットだけで弾いた音と、響きは読み込まないときの響きと、どちらも -80 dBFS まで同じであること。
     （以前のビルドは、FM の比と LFO の Retrig を前のプリセットから取ることがあった。）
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
BLOCK = 64   # short blocks: the 10 ms fade spans several blocks
CHORD = [33, 35, 36, 38, 40, 41, 43, 45]
# scipy.signal.butter(2, [1000, 8000], 'bandpass', fs=44100, output='sos'), computed once
SOS = [(0.1434934668551738, 0.2869869337103476, 0.1434934668551738, -0.6409311658571, 0.3077913683340451),
       (1.0, -2.0, 1.0, -1.8053559445629206, 0.82755592038548)]
BASE = {"waveType": 0, "waveType2": 0, "waveType3": 0, "osc2Enable": 0, "osc3Enable": 0, "unisonVoices": 1, "unisonDetune": 0.0,
        "attack": 0.005, "decay": 0.05, "sustain": 1.0, "release": 0.2, "filterCutoff": 20000.0, "filterResonance": 0.707,
        "fm_enable": 0, "noise_enable": 0, "volume": 0.9, "pitchEnvAmount": 0.0}


def write_preset(path, overrides):
    with open(os.path.join(HERE, "test-white.rdhs"), encoding="utf-8") as f:
        xml = f.read()
    for pid, value in overrides.items():
        pat = r'<PARAM id="%s" value="[^"]*"/>' % pid
        new = '<PARAM id="%s" value="%s"/>' % (pid, value)
        xml = re.sub(pat, new, xml) if re.search(pat, xml) else xml.replace("</Parameters>", "  %s\n</Parameters>" % new)
    with open(path, "w", encoding="utf-8") as f:
        f.write(xml)


def render(r, work, preset, events, midload=None):
    raw = os.path.join(work, "out.f32")
    cmd = [r, preset, os.devnull, "--secs", "1", "--sr", str(SR), "--block", str(BLOCK), "--raw-f32", raw] + events
    if midload:
        cmd += ["--midload", midload]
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

    with tempfile.TemporaryDirectory(prefix="verify_preset_switch_") as work:
        a = os.path.join(work, "a.rdhs")
        write_preset(a, BASE)
        held = []
        for n in CHORD:
            held += ["--midi2", "@0", "1", "noteon", str(n), "100", "--midi2", "@39690", "1", "noteoff", str(n), "0"]
        # --midload loads at the first block from 30% (13230; block 64 -> 13248) and reloads at 80%
        load = -(-int(0.3 * SR) // BLOCK) * BLOCK
        start, end = load - int(0.005 * SR), load + int(0.060 * SR)

        print("== 1. switching while the chord sounds (click band peak, limit -60 dBFS)")
        for name, change in (("sustain 1.0 -> 0.5", {"sustain": 0.5}), ("cutoff 20000 -> 300", {"filterCutoff": 300.0}),
                             ("OSC 2 on (sine)", {"osc2Enable": 1}), ("unison 1 -> 4", {"unisonVoices": 4, "unisonDetune": 20.0})):
            b = os.path.join(work, "b.rdhs")
            write_preset(b, dict(BASE, **change))
            x, code = render(r, work, a, held, b)
            ok = code == 0 and len(x) == SR and all(math.isfinite(v) for v in x)
            peak = max(abs(v) for v in band(x)[start:end]) if ok else float("inf")
            level = 20 * math.log10(peak + 1e-15) if ok else float("inf")
            before = max(abs(v) for v in x[load - 4410:load]) if ok else 0.0
            after = max(abs(v) for v in x[load + int(0.060 * SR):load + int(0.120 * SR)]) if ok else 0.0
            check(ok and level <= -60.0 and 0.3 <= before <= 0.95 and after > 0.1 * before,
                  "%s: %.1f dBFS (peak before %.2f FS, after %.2f FS)" % (name, level, before, after))

        print("== 2. loading while silent switches at once (same output as without the load)")
        silent = ["--midi2", "@0", "1", "noteon", "45", "100", "--midi2", "@2205", "1", "noteoff", "45", "0",
                  "--midi2", "@%d" % (load + 64), "1", "noteon", "45", "100", "--midi2", "@17640", "1", "noteoff", "45", "0"]
        x1, c1 = render(r, work, a, silent, a)
        x0, c0 = render(r, work, a, silent)
        heard = max(abs(v) for v in x0[load:]) if x0 else 0.0
        check(c0 == 0 and c1 == 0 and x1 == x0 and heard > 0.05,
              "a note right after a silent load starts as without the load (peak %.2f FS)" % heard)

        print("== 3. a switch to other filter settings under a held note gives no loud sound (limit +6 dB)")

        def slot(source, amount, cutoff, q=0.707):
            return {"mod_slot0_enable": 1, "mod_slot0_source": source, "mod_slot0_dest": 1, "mod_slot0_curve": 0, "mod_slot0_amount": amount,
                    "lfo1_wave": 0, "lfo1_rate": 5.0, "lfo1_depth": 1.0, "filterCutoff": cutoff, "filterResonance": q}

        def env(amount, cutoff, q=0.707):
            return {"filter_env_amount": amount, "filter_env_attack": 0.005, "filter_env_decay": 0.1, "filter_env_sustain": 1.0,
                    "filterCutoff": cutoff, "filterResonance": q}

        key = ["--midi2", "@50", "1", "noteon", "60", "100"]
        for name, old, new in (("filter envelope +1 at 100 Hz -> -1 at 50 Hz", env(1.0, 100), env(-1.0, 50, 10.0)),
                               ("nothing on the filter, 20 kHz -> the wheel, 60 Hz", {}, slot(4, 0.5, 60, 8.0)),
                               ("LFO at 4 kHz -> filter envelope -0.5 at 200 Hz", slot(0, 0.5, 4000), env(-0.5, 200, 5.0)),
                               ("the wheel at 8 kHz -> the wheel at 100 Hz", slot(4, -1.0, 8000), slot(4, 1.0, 100, 5.0))):
            b = os.path.join(work, "b.rdhs")
            write_preset(a, dict(BASE, waveType=1, volume=0.5, **old))
            write_preset(b, dict(BASE, waveType=1, volume=0.5, **new))
            (x, cx), (y, cy) = render(r, work, a, key, b), render(r, work, b, key)
            ok = cx == 0 and cy == 0 and len(x) == SR and len(y) == SR and all(math.isfinite(v) for v in x + y)
            before, alone, after = (max(abs(v) for v in s) for s in (x[:load], y, x[load:load + SR // 4])) if ok else (0.0, 0.0, 1e9)
            check(ok and before > 0.05 and after <= 2.0 * max(before, alone),
                  "%s: peak %.3f FS (before %.3f, the new preset by itself %.3f)" % (name, after, before, alone))

        print("== 4. a preset loaded while only the last note's filter still rings: the next note is the new preset's, the ringing goes on")
        low = dict(BASE, waveType=2, release=0.004, filterCutoff=120.0, filterResonance=8.0, volume=0.5, lfo1_rate=3.0, lfo1_depth=1.0,
                   mod_slot0_enable=1, mod_slot0_source=0, mod_slot0_dest=3, mod_slot0_curve=0, mod_slot0_amount=0.01)
        fm = {"fm_enable": 1, "fm_algorithm": 0, "fm_output_level": 0.5, "fm_op1_level": 0.7, "fm_op1_ratio": 3.0, "fm_op1_sustain": 1.0,
              "fm_op2_level": 0.3, "fm_op2_ratio": 2.0, "fm_op2_sustain": 1.0}
        lfo = {"lfo1_rate": 1.5, "lfo1_depth": 1.0, "lfo1_retrig": 1, "mod_slot0_enable": 1, "mod_slot0_source": 0, "mod_slot0_dest": 3,
               "mod_slot0_curve": 0, "mod_slot0_amount": 0.25}
        load = -(-int(0.3 * SR) // BLOCK) * BLOCK
        first = ["--midi2", "@160", "1", "noteon", "45", "110", "--midi2", "@%d" % (load - 700), "1", "noteoff", "45", "0"]
        second = ["--midi2", "@%d" % (load + 132), "1", "noteon", "76", "100", "--midi2", "@%d" % (load + 8000), "1", "noteoff", "76", "0"]
        level = lambda v: 20 * math.log10(max(max(abs(s) for s in v), 1e-15))   # noqa: E731
        write_preset(a, low)
        for name, new in (("FM of other ratios", fm), ("an LFO with Retrig on the pitch", lfo), ("a louder one", {"volume": 1.0}), ("a quieter one", {"volume": 0.05})):
            b = os.path.join(work, "b.rdhs")
            write_preset(b, dict(BASE, **{"volume": 0.5, **new}))
            runs = [render(r, work, *job) for job in ((a, first + second, b), (a, first, b), (b, second), (a, first))]
            ok = all(c == 0 and len(v) == SR and all(math.isfinite(s) for s in v) for v, c in runs)
            both, ring, note, alone = (v[load:load + SR // 4] for v, _ in runs)      # up to the note-off's end: --midload loads again at 80 %
            check(ok and level(alone) > -45 and level(note) > -50 and level([p - q - s for p, q, s in zip(both, ring, note)]) <= -80
                  and level([p - q for p, q in zip(ring, alone)]) <= -80,
                  "%s: the note differs by %.1f dBFS, the ringing (%.1f dBFS) by %.1f" % (name, level([p - q - s for p, q, s in zip(both, ring, note)]), level(alone), level([p - q for p, q in zip(ring, alone)])))

    print("RESULT:", "PASS" if not fails else "FAIL (%d)" % len(fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
