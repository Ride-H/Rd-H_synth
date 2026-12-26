#!/usr/bin/env python3
"""
フィルターエンベロープを使ったノートの弾き始めと離鍵で、発振・クリックが出ないことを検証する。

    python3 test_presets/verify_filter_env.py <RdhRender のパス>

サイン波（1〜8 kHz に自分の成分を持たない低い音）を鳴らし、float32 の生出力を 1〜8 kHz に帯域制限（2 次バターワースの
帯域通過を前後に掛ける）した最大と、ナイキスト付近（0.45 × サンプルレートから上。4 次バターワースの高域通過を前後に
掛ける）の最大を測る。標準ライブラリのみで動く。断りの無い限り、カットオフ 2000・Q 0.707・エンベロープの量 0.5・
アタック 5 ms。

  1. 1 音（ノート 45・110 Hz）の最初の 50 ms が、1〜8 kHz で -60 dBFS 以下、ナイキスト付近で -75 dBFS 以下であること
     （ブロック 64 と 512、ノートの開始の位置 2 通り）。
  2. 8 音の和音（ノート 33〜45）で、アンプのアタックが 20 ms なら、最初の 50 ms の 1〜8 kHz が -60 dBFS 以下であること。
  3. 同じ和音でアンプのアタックが 5 ms のとき、ナイキスト付近が -75 dBFS 以下であること（この和音は、弾き始めそのものが
     1〜8 kHz に -50 dBFS 前後の成分を持つので、そこはナイキスト付近だけを見る）。
  4. フィルターエンベロープを使わず（量 0）、Mod Matrix でモジュレーションホイールをカットオフに掛けた音色（カットオフ
     500・アンプのアタック 20 ms）の弾き始めの 1〜8 kHz が -60 dBFS 以下であること（カットオフが前の値から動いて
     始まらないこと）。
  5. エンベロープのリリース（1 s）がアンプのリリース（50 ms）より長い音色で、鳴り終わった後に同じ和音をもう一度弾くと、
     1 回目とそろえた差の 1〜8 kHz が -80 dBFS 以下であること（エンベロープが前のノートの途中から始まらないこと）。
  6. リリース 20 ms の離鍵の -5〜+50 ms の 1〜8 kHz が -70 dBFS 以下であること（ブロック 512 と 1024）。
  7. 量 0 の描画が、エンベロープの時間を変えてもサンプルまで一致すること。
  8. 和音を鳴らしている途中で量を 0 から動かしたとき、その -5〜+50 ms の 1〜8 kHz とナイキスト付近が上限以下であること
     （0.5 に上げる: カットオフ 2000・Q 0.707 と、カットオフ 500・Q 2。-1.0 に下げる: カットオフ 20000・アタック 10 ms）。
  9. 量 -0.5・カットオフ 500・Q 2・アンプのリリース 20 ms の和音を、鳴り終わった後に同じ位置でもう一度弾くと、1 回目と
     サンプルまで一致すること（前のノートのフィルターの響きが残っていないこと）。
  10. 音を鳴らしている途中で量を 0 からマイナスへ一度に動かし、フィルターが速く閉じるとき、そこから先のピークが、同じ音を
     途中のどのカットオフに止めたときよりも 6 dB を超えて大きくならないこと。閉じている途中で離鍵しても同じこと。
  11. 音を鳴らしている途中で量を動かし、動いている間にエンベロープが速く 0 へ戻るとき（すぐの離鍵・短いディケイ）、そこから先の
     ピークが、同じ音を途中のどのカットオフに止めたときよりも 6 dB を超えて大きくならないこと（量は一度に、または 1 ブロックずつ動かす。
     量を 0 にして 27 ms 後に動かし、すぐ離鍵する場面も見る）。
  どの描画も、出力のピークが -30 dBFS 以上であること（音が出ている）。1・2・3・6・8 の描画は、量 0 の同じ描画との差の
  最大が下限以上であること（エンベロープが効いている。量を半分にすると約 3 dB 下がって落ちる）。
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
CHORD = [33, 35, 36, 38, 40, 41, 43, 45]
# scipy.signal.butter(2, [1000, 8000], 'bandpass', fs=44100, output='sos') and
# scipy.signal.butter(4, 0.45 * 44100, 'highpass', fs=44100, output='sos'), computed once
BAND = [(0.1434934668551738, 0.2869869337103476, 0.1434934668551738, -0.6409311658571, 0.3077913683340451),
        (1.0, -2.0, 1.0, -1.8053559445629206, 0.82755592038548)]
NYQUIST = [(0.0004165992044066, -0.0008331984088132, 0.0004165992044066, 1.479674216931193, 0.5558215432824886),
           (1.0, -2.0, 1.0, 1.7009643319435255, 0.7884997398152976)]
BASE = {"waveType": 0, "waveType2": 0, "waveType3": 0, "osc2Enable": 0, "osc3Enable": 0, "unisonVoices": 1, "unisonDetune": 0.0,
        "attack": 0.005, "decay": 0.05, "sustain": 1.0, "release": 0.2, "filterCutoff": 2000.0, "filterResonance": 0.707,
        "fm_enable": 0, "noise_enable": 0, "volume": 0.7, "pitchEnvAmount": 0.0, "filter_env_amount": 0.5,
        "filter_env_attack": 0.005, "filter_env_decay": 0.2, "filter_env_sustain": 0.6, "filter_env_release": 0.3}
WHEEL = {"mod_slot1_enable": 1, "mod_slot1_source": 4, "mod_slot1_dest": 1, "mod_slot1_amount": 0.4, "mod_slot1_curve": 0}


def write_preset(path, overrides):
    with open(os.path.join(HERE, "test-white.rdhs"), encoding="utf-8") as f:
        xml = f.read()
    for pid, value in overrides.items():
        pat = r'<PARAM id="%s" value="[^"]*"/>' % pid
        new = '<PARAM id="%s" value="%s"/>' % (pid, value)
        xml = re.sub(pat, new, xml) if re.search(pat, xml) else xml.replace("</Parameters>", "  %s\n</Parameters>" % new)
    with open(path, "w", encoding="utf-8") as f:
        f.write(xml)


def render(r, work, overrides, notes, secs, block=512, wheel=None, event=None):
    """Left channel, or None. notes: (sample, note number, on) in time order; wheel: the mod wheel's value from the start;
    event: (block, parameter, value), a change at that block's start, or a list of them."""
    preset, raw = os.path.join(work, "p.rdhs"), os.path.join(work, "out.f32")
    write_preset(preset, dict(BASE, **overrides))
    cmd = [r, preset, os.devnull, "--secs", str(secs), "--sr", str(SR), "--block", str(block), "--raw-f32", raw]
    if wheel is not None:
        cmd += ["--midi2", "@0", "1", "cc", "1", str(wheel)]
    for e in event if isinstance(event, list) else [event] if event is not None else []:
        cmd += ["--event", repr((e[0] * block + 0.5) / (int(secs * SR) + 0.5)), e[1], str(e[2])]
    for at, key, on in notes:
        cmd += ["--midi2", "@%d" % at, "1", "noteon" if on else "noteoff", str(key), "100" if on else "0"]
    p = subprocess.run(cmd, capture_output=True, text=True)
    data = array.array("f")
    if p.returncode != 0:
        print("  renderer failed: " + p.stderr.strip()[-300:], flush=True)
    elif os.path.exists(raw):
        with open(raw, "rb") as f:
            data.frombytes(f.read())
    if os.path.exists(raw):
        os.remove(raw)
    x = list(data[0::2])
    return x if x and all(math.isfinite(v) for v in x) else None


def biquad(x, s):
    b0, b1, b2, a1, a2 = s
    y, x1, x2, y1, y2 = [], 0.0, 0.0, 0.0, 0.0
    for v in x:
        o = b0 * v + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
        x2, x1, y2, y1 = x1, v, y1, o
        y.append(o)
    return y


def through(x, sos):
    for _ in range(2):
        for s in sos:
            x = biquad(x, s)
        x = x[::-1]
    return x


def db(v):
    return 20 * math.log10(v + 1e-15)


def peak(x):
    return db(max(abs(v) for v in x))


def ms(t):
    return int(t * SR / 1000)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    r = sys.argv[1]
    fails = []

    def report(ok, msg):
        print(("  ok   " if ok else "  FAIL ") + msg, flush=True)
        if not ok:
            fails.append(msg)

    def check(name, x, a, z, limits, plain=None, depth=None):
        """limits: (text, sections, limit) for the peak of x[a:z] after the filter; plain: the same render with amount 0."""
        if x is None or (depth is not None and plain is None):
            return report(False, "%s: render failed" % name)
        ok, parts = peak(x) >= -30.0, []
        for text, sos, limit in limits:
            level = peak(through(x, sos)[a:z])
            ok = ok and level <= limit
            parts.append("%s %.1f dBFS (limit %.0f)" % (text, level, limit))
        parts.append("output peak %.1f dBFS" % peak(x))
        if depth is not None:
            diff = peak([p - q for p, q in zip(x, plain)])
            ok = ok and diff >= depth
            parts.append("difference from amount 0 %.1f dBFS (lower limit %.1f)" % (diff, depth))
        report(ok, "%s: %s" % (name, ", ".join(parts)))

    in_band, near_nyquist = ("1-8 kHz", BAND, -60.0), ("near Nyquist", NYQUIST, -75.0)
    with tempfile.TemporaryDirectory(prefix="verify_filter_env_") as work:
        def start(name, keys, limits, at=160, block=512, depth=None, **ov):
            notes = [(at, k, True) for k in keys]
            x = render(r, work, ov, notes, 0.35, block)
            plain = render(r, work, dict(ov, filter_env_amount=0.0), notes, 0.35, block) if depth is not None else None
            check(name, x, at, at + ms(50), limits, plain, depth)

        print("== 1. one note, cutoff 2000, amount 0.5, attack 5 ms (first 50 ms)")
        for block in (64, 512):
            for at in (160, 165):
                start("note 45 at sample %d, block %d" % (at, block), [45], (in_band, near_nyquist), at, block, -43.5)
        print("== 2. chord, amp attack 20 ms (first 50 ms)")
        for block in (64, 512):
            start("chord, block %d" % block, CHORD, (in_band, near_nyquist), block=block, depth=-34.6, attack=0.02)
        print("== 3. chord, amp attack 5 ms (first 50 ms)")
        for block in (64, 512):
            start("chord, block %d" % block, CHORD, (near_nyquist,), block=block, depth=-30.5)
        print("== 4. mod wheel -> cutoff without the envelope: the first note (first 50 ms)")
        ov = dict(attack=0.02, filter_env_amount=0.0, filterCutoff=500.0, **WHEEL)
        notes = [(160, k, True) for k in CHORD]
        x, up = render(r, work, ov, notes, 0.35), render(r, work, ov, notes, 0.35, wheel=127)
        check("chord, cutoff 500", x, 160, 160 + ms(50), (in_band,))
        if x is not None and up is not None:   # the slot is in use
            level = peak([p - q for p, q in zip(up, x)])
            report(level >= -40.0, "the wheel at 127 opens the filter: difference %.1f dBFS (lower limit -40)" % level)
        else:
            report(False, "render failed")
        print("== 5. the same chord again on the same voices, envelope release longer than the amp's")
        t1, t2, n = 160, 160 + 512 * 40, ms(200)
        x = render(r, work, dict(release=0.05, filter_env_release=1.0),
                   [(t + d, k, on) for t in (t1, t2) for d, on in ((0, True), (n, False)) for k in CHORD], 0.8)
        if x is None:
            report(False, "render failed")
        else:
            first, second = x[t1:t1 + n], x[t2:t2 + n]
            level = peak(through([p - q for p, q in zip(first, second)], BAND))
            report(level <= -80.0 and min(peak(first), peak(second)) >= -30.0, "second chord - first chord: 1-8 kHz %.1f dBFS (limit -80), output peaks %.1f and %.1f dBFS"
                   % (level, peak(first), peak(second)))
        print("== 6. release 20 ms (5 ms before to 50 ms after the note-off)")
        for block in (512, 1024):
            off = 160 + ms(300)
            notes = [(160, k, True) for k in CHORD] + [(off, k, False) for k in CHORD]
            ov = dict(filter_env_release=0.02, release=0.5)
            x = render(r, work, ov, notes, 0.5, block)
            plain = render(r, work, dict(ov, filter_env_amount=0.0), notes, 0.5, block)
            check("chord, block %d" % block, x, off - ms(5), off + ms(50), (("1-8 kHz", BAND, -70.0),), plain, -30.5)
        print("== 7. amount 0: the envelope's times do not change the output")
        notes = [(160, k, True) for k in CHORD] + [(160 + ms(100), k, False) for k in CHORD]
        a = render(r, work, dict(filter_env_amount=0.0), notes, 0.35)
        b = render(r, work, dict(filter_env_amount=0.0, filter_env_attack=0.1, filter_env_decay=1.0, filter_env_sustain=0.1, filter_env_release=0.01), notes, 0.35)
        report(a is not None and a == b and peak(a) >= -30.0, "two sets of envelope times: %s" % ("identical" if a is not None and a == b else "different or failed"))
        print("== 8. the amount leaves 0 while the chord sounds (5 ms before to 50 ms after)")
        for amount, depth, limits, ov in ((0.5, -31.5, (in_band, near_nyquist), {}),
                                          (0.5, -28.0, (("1-8 kHz", BAND, -63.0), near_nyquist), dict(filterCutoff=500.0, filterResonance=2.0)),
                                          (-1.0, -15.0, (in_band, near_nyquist), dict(filterCutoff=20000.0, filter_env_attack=0.01))):
            notes, k = [(160, c, True) for c in CHORD], 38
            ov = dict(ov, filter_env_amount=0.0)
            x, plain = render(r, work, ov, notes, 0.6, event=(k, "filter_env_amount", amount)), render(r, work, ov, notes, 0.6)
            check("chord, amount 0 -> %.1f, cutoff %.0f, Q %.3g" % (amount, ov.get("filterCutoff", 2000.0), ov.get("filterResonance", 0.707)),
                  x, 512 * k - ms(5), 512 * k + ms(50), limits, plain, depth)
        print("== 9. the same chord again after its voices have ended, amount -0.5, amp release 20 ms")
        t1, t2, n = 160, 160 + 512 * 60, ms(200)   # well after the first chord's filters have rung out
        x = render(r, work, dict(filter_env_amount=-0.5, filterCutoff=500.0, filterResonance=2.0, release=0.02),
                   [(t + d, k, on) for t in (t1, t2) for d, on in ((0, True), (n, False)) for k in CHORD], 1.0)
        if x is None:
            report(False, "render failed")
        else:
            first, second = x[t1:t1 + n], x[t2:t2 + n]
            report(first == second and peak(first) >= -40.0, "second chord - first chord: %s, output peak %.1f dBFS"
                   % ("identical" if first == second else "difference %.1f dBFS" % peak([p - q for p, q in zip(first, second)]), peak(first)))
        print("== 10. the amount leaves 0 for a negative value while notes sound: the peak from there on, over the same notes with the filter held still on its way")
        for wave, keys, cutoff, q, amount, attack, release, off, k in ((1, [36, 40, 43, 48, 52, 55, 60, 67], 500.0, 5.0, -1.0, 0.005, 0.3, None, 24), (2, [45, 52], 500.0, 10.0, -1.0, 0.005, 0.3, None, 22),
                                                                       (2, [73], 300.0, 8.0, -0.6, 0.003, 0.005, 6.0, 18), (1, [48], 100.0, 5.0, -0.4, 0.003, 0.005, 9.7, 18)):
            t, notes = 512 * k, [(160, c, True) for c in keys]
            notes += [(t + ms(off), c, False) for c in keys] if off else []
            ov = dict(waveType=wave, filterResonance=q, filter_env_amount=0.0, filter_env_attack=attack, filter_env_decay=0.03, filter_env_sustain=1.0, filter_env_release=release, release=0.3)
            x = render(r, work, dict(ov, filterCutoff=cutoff), notes, 0.6, event=(k, "filter_env_amount", amount))
            still = [render(r, work, dict(ov, filterCutoff=max(20.0, cutoff * 2 ** (7 * amount * i / 8))), notes, 0.6) for i in range(9)]
            if x is None or None in still:
                report(False, "render failed")
                continue
            a = t + ms(off) if off else t
            level, most = peak(x[a:]), max(peak(y[t:]) for y in still)
            report(level <= most + 6.0 and peak(x) >= -30.0, "%d note(s), cutoff %.0f, Q %.3g, amount 0 -> %.2f%s: %.1f dBFS, held still at most %.1f (limit +6 dB over it: %+.1f)"
                   % (len(keys), cutoff, q, amount, ", note-off %.0f ms later" % off if off else "", level, most, level - most))
        print("== 11. the amount moves while the envelope goes back to 0 fast: the peak from there on, over the same notes with the filter held still on its way")
        for q, start, decay, sustain, release, steps, off, rest in ((5.0, -0.3, 0.05, 1.0, 0.002, 1, 1.0, 0), (10.0, -0.3, 0.05, 1.0, 0.002, 1, 1.0, 0), (10.0, 0.0, 0.005, 0.0, 0.3, 7, None, 0), (10.0, 0.0, 0.02, 0.0, 0.3, 14, None, 0),
                                                              (10.0, -0.3, 0.05, 1.0, 0.002, 1, 1.0, 20)):
            b, k = 64, 207
            t, notes = b * k, [(160, 72, True)] + ([(b * k + ms(off), 72, False)] if off else [])
            ov = dict(waveType=2, filterResonance=q, filter_env_amount=start, filter_env_attack=0.003, filter_env_decay=decay, filter_env_sustain=sustain, filter_env_release=release, release=0.3)
            moves = ([(k - rest, "filter_env_amount", 0.0)] if rest else []) + [(k + i, "filter_env_amount", round(start + (-0.8 - start) * (i + 1) / steps, 6)) for i in range(steps)]
            x = render(r, work, dict(ov, filterCutoff=250.0), notes, 0.6, block=b, event=moves)
            still = [render(r, work, dict(ov, filter_env_amount=0.0, filterCutoff=max(20.0, 250.0 * 2 ** (-5.6 * i / 8))), notes, 0.6, block=b) for i in range(9)]
            if x is None or None in still:
                report(False, "render failed")
                continue
            level, most = peak(x[t:]), max(peak(y[t:]) for y in still)
            report(level <= most + 6.0 and peak(x) >= -30.0, "Q %.0f, amount %.1f -> %s-0.8 in %d block(s), %s: %.1f dBFS, held still at most %.1f (limit +6 dB over it: %+.1f)"
                   % (q, start, "0 -> " if rest else "", steps, "note-off %.0f ms later" % off if off else "decay %.0f ms" % (1000 * decay), level, most, level - most))

    print("RESULT:", "PASS" if not fails else "FAIL (%d)" % len(fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
