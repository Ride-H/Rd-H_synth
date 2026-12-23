#!/usr/bin/env python3
"""
オシレーターや FM のオペレーターの周波数がサンプルレートを超える極端な設定や、低いサンプルレートでも、出力が有界で、
音が崩れないことを検証する。

    python3 test_presets/verify_osc_range.py <RdhRender のパス>

Mod Matrix の Pitch +24 半音・ピッチ EG +24 半音・ユニゾンのデチューンを重ね、高いノートで OSC の 1 サンプルの位相の
増分が 1 を超える設定を描画し、float32 の生出力で次を確かめる。標準ライブラリのみで動く。

  1. ノコギリ波と三角波（位相に比例する波形）で、全サンプルが有限で、ピークが 0.5 FS 以下
     （44.1 kHz でノート 103・120・127、192 kHz でノート 127。OSC 3 つ × ユニゾン 4・デチューン 50 セント）
  2. 周波数がサンプルレートを超えた音は、折り返した周波数で鳴る
     （ノート 127・行列 +24・サイン波・44.1 kHz: 増分 1.13776、44100 × 0.13776 ≒ 6075 Hz）
  3. サンプルレートの半分より高いカットオフ（20000 Hz・Q 0.707、起動した直後の値）のまま 11.025〜38 kHz で鳴らしても、
     全サンプルが有限で、ピークが 44.1 kHz の ±1 dB 以内（ノート 45・サイン波）
  4. FM のオペレーターの 1 サンプルの位相の増分が 1 を超える音（折り返したサイン波）を長く保持しても崩れない:
     鳴らしてから 1 秒と 9 秒の 0.1 秒で、最もよく合うサイン波を引いた残りが -80 dB 以下
     （増分 1.04〜2.03 の 4 通り。うち 1 つは 6 オペレーターの組。増分が 1 未満の比率 4・ノート 113 は対照）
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


def write_preset(path, overrides, schema=None):
    with open(os.path.join(HERE, "test-white.rdhs"), encoding="utf-8") as f:
        xml = f.read()
    for pid, value in overrides.items():
        pat = r'<PARAM id="%s" value="[^"]*"/>' % pid
        new = '<PARAM id="%s" value="%s"/>' % (pid, value)
        xml = re.sub(pat, new, xml) if re.search(pat, xml) else xml.replace("</Parameters>", "  %s\n</Parameters>" % new)
    if schema:      # the FM algorithm's set
        xml = re.sub(r"<Parameters ", '<Parameters fmAlgoSchema="%s" ' % schema, xml, count=1)
    with open(path, "w", encoding="utf-8") as f:
        f.write(xml)


def render(r, work, preset, sr, secs, note):
    raw = os.path.join(work, "out.f32")
    hold = int(0.75 * secs * sr)
    p = subprocess.run([r, preset, os.devnull, "--secs", str(secs), "--sr", str(sr), "--raw-f32", raw,
                        "--midi2", "@0", "1", "cc", "1", "127", "--midi2", "@0", "1", "noteon", str(note), "100",
                        "--midi2", "@%d" % hold, "1", "noteoff", str(note), "0"], capture_output=True, text=True)
    data = array.array("f")
    if p.returncode == 0 and os.path.exists(raw):
        with open(raw, "rb") as f:
            data.frombytes(f.read())
    if os.path.exists(raw):
        os.remove(raw)
    return data[0::2], p.returncode


def left_of_sine(x, at, sr, freq):
    """0.1 s of x from `at`: what is left after the sine that suits best (near freq) is taken out, dB of the sound."""
    n = sr // 10
    y = x[at:at + n]
    w = 2 * math.pi * freq / sr
    cols = [[math.cos(w * i) for i in range(n)], [math.sin(w * i) for i in range(n)]]
    cols += [[c * i / n for i, c in enumerate(col)] for col in cols] + [[1.0] * n]     # a frequency slightly off, a constant
    a = [[sum(map(lambda p, q: p * q, u, v)) for v in cols] + [sum(map(lambda p, q: p * q, u, y))] for u in cols]
    for i in range(5):                                                                 # least squares (Gauss-Jordan)
        k = max(range(i, 5), key=lambda j: abs(a[j][i]))
        a[i], a[k] = a[k], a[i]
        a[i] = [v / a[i][i] for v in a[i]]
        for j in range(5):
            if j != i:
                a[j] = [p - a[j][i] * q for p, q in zip(a[j], a[i])]
    rest = sum((v - sum(a[k][5] * cols[k][i] for k in range(5))) ** 2 for i, v in enumerate(y))
    total = sum(v * v for v in y)
    return 10 * math.log10(max(rest, 1e-30) / total) if total > 1e-6 * n else math.inf


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    r = sys.argv[1]
    fails = []

    def check(ok, msg):
        print(("  ok   " if ok else "  FAIL ") + msg, flush=True)
        if not ok:
            fails.append(msg)

    with tempfile.TemporaryDirectory(prefix="verify_osc_range_") as work:
        run_checks(r, work, check)

    print("RESULT:", "PASS" if not fails else "FAIL (%d)" % len(fails))
    sys.exit(1 if fails else 0)


def run_checks(r, work, check):
    base = {"fm_enable": 0, "noise_enable": 0, "osc2Enable": 1, "osc3Enable": 1, "unisonVoices": 4, "unisonDetune": 50.0,
            "pitchEnvAmount": 24.0, "pitchEnvAttack": 0.05, "filterCutoff": 8000.0, "filterResonance": 1.0, "volume": 0.7,
            "attack": 0.001, "decay": 0.05, "sustain": 1.0, "release": 0.05,
            "mod_slot0_source": 4, "mod_slot0_dest": 3, "mod_slot0_amount": 1.0, "mod_slot0_enable": 1}

    print("== 1. bounded output (saw and triangle, the pitch pushed past the sample rate)")
    for wave, name in ((1, "saw"), (3, "triangle")):
        preset = os.path.join(work, "p%d.rdhs" % wave)
        write_preset(preset, {**base, "waveType": wave, "waveType2": wave, "waveType3": wave})
        for sr, note in ((44100, 103), (44100, 120), (44100, 127), (192000, 127)):
            x, code = render(r, work, preset, sr, 0.4, note)
            finite = code == 0 and len(x) > 0 and all(math.isfinite(v) for v in x)
            peak = max(abs(v) for v in x) if finite else float("inf")
            check(finite and peak <= 0.5, "%s note %d at %d Hz: peak %.3f" % (name, note, sr, peak))

    print("== 2. the folded pitch (sine, note 127, matrix +24, 44.1 kHz)")
    preset = os.path.join(work, "fold.rdhs")
    write_preset(preset, {**base, "waveType": 0, "osc2Enable": 0, "osc3Enable": 0, "unisonVoices": 1, "unisonDetune": 0.0,
                          "pitchEnvAmount": 0.0, "filterCutoff": 20000.0})
    x, code = render(r, work, preset, 44100, 1.0, 127)
    seg = x[4410:4410 + 22050]
    crossings = [i + seg[i] / (seg[i] - seg[i + 1]) for i in range(len(seg) - 1) if seg[i] <= 0.0 < seg[i + 1]]
    hz = 44100.0 * (len(crossings) - 1) / (crossings[-1] - crossings[0]) if len(crossings) > 2 else 0.0
    inc = 440.0 * 2.0 ** ((127 - 69) / 12.0) * 4.0 / 44100.0
    want = 44100.0 * min(inc % 1.0, 1.0 - inc % 1.0)
    check(code == 0 and abs(hz - want) <= 0.01 * want, "heard at %.1f Hz (expected %.1f Hz)" % (hz, want))

    print("== 3. sample rates whose half is below the cutoff (sine, note 45, cutoff 20000 Hz)")
    preset = os.path.join(work, "low.rdhs")
    write_preset(preset, {**base, "waveType": 0, "osc2Enable": 0, "osc3Enable": 0, "unisonVoices": 1, "unisonDetune": 0.0,
                          "pitchEnvAmount": 0.0, "mod_slot0_enable": 0, "filterCutoff": 20000.0, "filterResonance": 0.707})
    level = {}
    for sr in (44100, 11025, 22050, 32000, 38000):
        x, code = render(r, work, preset, sr, 0.4, 45)
        finite = code == 0 and len(x) > 0 and all(math.isfinite(v) for v in x)
        level[sr] = 20 * math.log10(max(max(abs(v) for v in x), 1e-15)) if finite else float("inf")
        check(finite and level[44100] > -40.0 and abs(level[sr] - level[44100]) <= 1.0, "%d Hz: peak %.1f dBFS" % (sr, level[sr]))

    print("== 4. FM: a phase step above 1, held")
    fm = dict(waveType=0, osc2Enable=0, osc3Enable=0, unisonVoices=1, attack=0.001, decay=0.001, sustain=0.0, release=0.05, filterCutoff=20000.0,
              filterResonance=0.707, pitchEnvAmount=0.0, volume=0.7, noise_enable=0, mod_slot0_enable=0, fm_enable=1, fm_algorithm=0, fm_output_level=0.5, fm_feedback=0.0, fm_op1_level=1.0,
              fm_op1_attack=0.001, fm_op1_decay=0.001, fm_op1_sustain=1.0, fm_op1_release=0.05, fm_op2_level=0.0)
    for sr, ratio, note, schema in ((44100, 29, 126, None), (48000, 19, 124, None), (44100, 32, 125, None), (44100, 29, 126, "v21"), (44100, 4, 113, None)):
        write_preset(preset, dict(fm, fm_op1_ratio=float(ratio), fm_algorithm=31 if schema else 0), schema)
        x, code = render(r, work, preset, sr, 12.5, note)
        f = 440.0 * 2 ** ((note - 69) / 12.0) * ratio
        step = f / (4 * sr)
        rest = [left_of_sine(x, t * sr, sr, abs(f - round(step) * 4 * sr)) if len(x) >= 10 * sr else math.inf for t in (1, 9)]
        check(code == 0 and max(rest) <= -80, "%d Hz, ratio %d, note %d (step %.3f%s): what is left of the sine %.1f dB at 1 s, %.1f dB at 9 s"
              % (sr, ratio, note, step, ", six operators" if schema else "", rest[0], rest[1]))


if __name__ == "__main__":
    main()
