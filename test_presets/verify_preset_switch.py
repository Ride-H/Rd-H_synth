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

    print("RESULT:", "PASS" if not fails else "FAIL (%d)" % len(fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
