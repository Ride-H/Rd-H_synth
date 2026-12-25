#!/usr/bin/env python3
"""
LFO でカットオフ・レゾナンスを動かしても段差の音（ザラつき）が出ないことを検証する。

    python3 test_presets/verify_lfo_filter.py <RdhRender のパス>

サイン波の和音（ノート 33〜45、55〜110 Hz・1〜8 kHz に自分の成分を持たない）を鳴らし、Mod Matrix のスロット 1 で
LFO 1（サイン）をカットオフかレゾナンスに掛ける。float32 の生出力の 0.3〜1.3 s を 1〜8 kHz に帯域制限（2 次バター
ワースの帯域通過を前後に掛ける）し、その最大を測る。標準ライブラリのみで動く。

  1. LFO → カットオフ 量 1.0（±4 オクターブ）・8 Hz と、量 0.5・2 Hz（カットオフ 2000・Q 0.707）を、ブロック 64 と
     512 で描き、帯域の最大が -60 dBFS 以下であること（LFO を 16 サンプルごとに計算し、フィルターの係数をその点ごとに
     作るので、ブロックの長さに依らない）。
  2. LFO → レゾナンス 量 0.2・2 Hz で、帯域の最大が -60 dBFS 以下であること。
  3. LFO を使わない同じ和音の帯域の最大が -85 dBFS 以下であること（測り方の床）。
  4. 矩形の LFO で、カットオフを大きく（量 1.0）高いレゾナンスで動かしても出力が有界であること: 16 Hz・Q 10 と
     50 Hz・Q 5（カットオフ 2000）を、ブロック 512 と 64 で描き、有限で、0.8〜1.3 s のピークが 0.3〜0.8 s のピーク
     + 6 dB 以下（増え続けない）、ピークが +12 dBFS 以下（以前のビルドは +7.6〜+8.6 dBFS）。
  5. 矩形の LFO（量 0.4・カットオフ 1000）がカットオフかレゾナンスを動かしている間に、LFO の値が下がる跳びの 3 サンプル
     後に始まるブロック（441 サンプルごと）でカットオフ 1000 → 1100（Q 5）かレゾナンス 3 → 3.5 に変えても、変更の前後
     （300 サンプル前〜20 ms 後）の帯域の最大が、変える値を初めから保った 2 つの描画の大きいほう（跳びそのもの）+ 3 dB
     以下であること（以前のビルドはカットオフで +14.4 dB・レゾナンスで +10.0 dB）。
  6. 同じ測り方で、音の頭（フィルターエンベロープ 量 0.3・アタック 50 ms）の、矩形 20 Hz の LFO の跳びの 9 サンプル前に
     カットオフ 1000 → 1100 に変えたとき（LFO がカットオフを動かす音と、レゾナンスを動かす音）と、サインの LFO の速さを
     5 → 15 Hz に変えるのと同じブロックでカットオフ 1000 → 1100 に変えたとき（比べる相手は、速さだけを変えた描画）も、
     + 3 dB 以下であること（以前のビルドは +16.1・+7.0・+6.6 dB）。
  7. 前の音がフィルターに残した物が、次の音で大きな音にならないこと。
     - 16 音を鳴らしたまま 17 音目を弾き、一番古い音のボイスを奪う: 矩形の LFO がカットオフを跳ばす 1〜32 サンプル前、カット
       オフのつまみを大きく上げた直後、モジュレーションホイールでカットオフを上げた直後。奪われる音を抜いた同じ演奏との差の、
       17 音目から 50 ms の最大（奪われた音が残した物）が、奪われる音そのもののピーク + 6 dB 以下であること
       （以前のビルドは +26〜+55 dB）。
     - 1 音ずつの演奏: 前の音が終わったボイスで、LFO がカットオフを動かす次の音を弾くと、その音だけを弾いた描画と
       サンプルまで一致すること（以前のビルドは +2.2・+5.7 dBFS、1 音だけなら -11.1・-16.8 dBFS）。
  8. 5 と同じ測り方で、LFO がフィルターを限界に当てる所でつまみを動かしても、+ 3 dB 以下であること: 矩形の LFO がカットオフを
     上限まで跳ばす 9 サンプル前に 5000 → 10000、272 サンプル前に 4000 → 6000 に変えたとき（以前のビルドは +25.9・
     +14.5 dB）と、サインの LFO がレゾナンスを下限の 0.1 まで動かしている音の頭で、レゾナンスを 2 → 1.4 に変えたとき（以前の
     ビルドは +6.7 dB）。
  9. 白色ノイズを混ぜた音で、LFO のノコギリ波・矩形波がカットオフを一番上から一気に下げても、とても大きな音にならないこと:
     カットオフ 4000・ノイズの音量 0.5・LFO 1（2 Hz）→ カットオフ 量 1.0 の 4 つの設定で、出力のピークが、カットオフを 20 Hz〜
     20 kHz の 13 か所に止めた同じ音のピークの最大 + 6 dB 以下であること（以前のビルドは +9.0〜+13.2 dB）。
  どの描画も、0.3〜1.3 s の出力のピークが -20 dBFS 以上であること（音が出ている）。1 と 2 の描画は、同じブロックの長さの
  LFO を使わない描画との差の最大が下限以上であること（LFO が効く深さ。量 1.0・8 Hz は -10 dBFS、量 0.5・2 Hz は
  -25 dBFS、レゾナンスは -18.5 dBFS。深さを半分にすると 9〜14 dB 下がって落ちる）。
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
SECS = 1.4
CHORD = [33, 35, 36, 38, 40, 41, 43, 45]
# scipy.signal.butter(2, [1000, 8000], 'bandpass', fs=44100, output='sos'), computed once
SOS = [(0.1434934668551738, 0.2869869337103476, 0.1434934668551738, -0.6409311658571, 0.3077913683340451),
       (1.0, -2.0, 1.0, -1.8053559445629206, 0.82755592038548)]
BASE = {"waveType": 0, "waveType2": 0, "waveType3": 0, "osc2Enable": 0, "osc3Enable": 0, "unisonVoices": 1, "unisonDetune": 0.0,
        "attack": 0.005, "decay": 0.05, "sustain": 1.0, "release": 0.2, "filterCutoff": 2000.0, "filterResonance": 0.707,
        "fm_enable": 0, "noise_enable": 0, "volume": 0.9, "pitchEnvAmount": 0.0, "filter_env_amount": 0.0}


def lfo(rate, amount, dest=1):
    return {"mod_slot1_enable": 1, "mod_slot1_source": 0, "mod_slot1_dest": dest, "mod_slot1_amount": amount, "mod_slot1_curve": 0,
            "lfo1_rate": rate, "lfo1_depth": 1.0, "lfo1_wave": 0, "lfo1_phase": 0.0}


def write_preset(path, overrides):
    with open(os.path.join(HERE, "test-white.rdhs"), encoding="utf-8") as f:
        xml = f.read()
    for pid, value in overrides.items():
        pat = r'<PARAM id="%s" value="[^"]*"/>' % pid
        new = '<PARAM id="%s" value="%s"/>' % (pid, value)
        xml = re.sub(pat, new, xml) if re.search(pat, xml) else xml.replace("</Parameters>", "  %s\n</Parameters>" % new)
    with open(path, "w", encoding="utf-8") as f:
        f.write(xml)


def render(r, work, overrides, block, extra=()):
    preset = os.path.join(work, "p.rdhs")
    write_preset(preset, dict(BASE, **overrides))
    raw = os.path.join(work, "out.f32")
    cmd = [r, preset, os.devnull, "--secs", str(SECS), "--sr", str(SR), "--block", str(block), "--raw-f32", raw] + list(extra)
    for k in CHORD:
        cmd += ["--midi2", "@0", "1", "noteon", str(k), "100"]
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


def play(r, work, overrides, events, n, sr, block):
    """n samples of the left channel with these settings and events, or None."""
    preset, raw = os.path.join(work, "p.rdhs"), os.path.join(work, "out.f32")
    write_preset(preset, dict(BASE, **overrides))
    p = subprocess.run([r, preset, os.devnull, "--secs", repr((n + 0.5) / sr), "--sr", str(sr), "--block", str(block), "--raw-f32", raw]
                       + [str(e) for e in events], capture_output=True, text=True)
    data = array.array("f")
    if os.path.exists(raw):
        with open(raw, "rb") as f:
            data.frombytes(f.read())
        os.remove(raw)
    return list(data[0::2]) if p.returncode == 0 and len(data) == 2 * n else None


def notes(at, keys, on=True):
    return [e for k in keys for e in ("--midi2", "@%d" % at, 1, "noteon" if on else "noteoff", k, 100 if on else 0)]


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


def db(v):
    return 20 * math.log10(v + 1e-15)


def measure(r, work, overrides, block):
    """(samples 0.3-1.3 s, 1-8 kHz band peak in dBFS) or None."""
    x, code = render(r, work, overrides, block)
    if code != 0 or len(x) != int(SECS * SR) or not all(math.isfinite(v) for v in x):
        return None
    a, z = int(0.3 * SR), int(1.3 * SR)
    return x[a:z], db(max(abs(v) for v in band(x)[a:z]))


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    r = sys.argv[1]
    fails = []

    def check(m, limit, msg, plain=None, depth=-40.0):
        if m is None:
            ok, text = False, "render failed"
        else:
            x, level = m
            peak = db(max(abs(v) for v in x))
            ok = level <= limit and peak >= -20.0
            text = "%.1f dBFS (limit %.0f), output peak %.1f dBFS" % (level, limit, peak)
            if plain is not None:
                diff = db(max(abs(p - q) for p, q in zip(x, plain[0]))) if plain else -300.0
                ok = ok and diff >= depth
                text += ", difference from no LFO %.1f dBFS (lower limit %.1f)" % (diff, depth)
        print(("  ok   " if ok else "  FAIL ") + "%s: %s" % (msg, text), flush=True)
        if not ok:
            fails.append(msg)

    def knob(name, ov, block, at, pid, old, new, also=None):
        """`pid` changed from old to new in the block that starts at `at` (with `also` changed there in every render)."""
        a, z, when = max(0, at - 4410), at + 4410, "%.12f" % ((at + 0.5) / (SECS * SR))
        common, level = ["--event", when, also[0], str(also[1])] if also else [], []
        for start, event in ((old, ["--event", when, pid, str(new)]), (old, []), (new, [])):
            x, code = render(r, work, dict(ov, **{pid: start}), block, common + event)
            if code != 0 or len(x) != int(SECS * SR) or not all(math.isfinite(v) for v in x):
                level = None
                break
            level.append(db(max(abs(v) for v in band(x[a:z])[at - 300 - a:at + int(0.02 * SR) - a])))
        ok = level is not None and level[0] <= max(level[1:]) + 3.0
        text = "render failed" if level is None else "%.1f dBFS, the jump itself %.1f dBFS (limit +3 dB over it: %+.1f)" % (
            level[0], max(level[1:]), level[0] - max(level[1:]))
        print(("  ok   " if ok else "  FAIL ") + "%s: %s" % (name, text), flush=True)
        if not ok:
            fails.append(name)

    with tempfile.TemporaryDirectory(prefix="verify_lfo_filter_") as work:
        plain = {b: measure(r, work, {}, b) for b in (64, 256, 512)}
        print("== 1. LFO 1 (sine) -> cutoff, cutoff 2000, Q 0.707 (1-8 kHz band peak over 0.3-1.3 s)")
        for rate, amount, depth in ((8.0, 1.0, -10.0), (2.0, 0.5, -25.0)):
            for block in (64, 512):
                check(measure(r, work, lfo(rate, amount), block), -60.0, "amount %.1f, %.0f Hz, block %d" % (amount, rate, block),
                      plain[block] or (), depth)
        print("== 2. LFO 1 (sine) -> resonance")
        check(measure(r, work, lfo(2.0, 0.2, dest=2), 256), -60.0, "amount 0.2, 2 Hz, block 256", plain[256] or (), -18.5)
        print("== 3. the same chord without the LFO (floor of the measurement)")
        check(plain[256], -85.0, "no LFO, block 256")
        print("== 4. square LFO -> cutoff 1.0, high resonance (the output stays bounded)")
        for rate, q in ((16.0, 10.0), (50.0, 5.0)):
            for block in (512, 64):
                ov = dict(lfo(rate, 1.0)); ov.update(lfo1_wave=3, filterResonance=q)
                x, code = render(r, work, ov, block)
                name = "square %.0f Hz, Q %.0f, block %d" % (rate, q, block)
                if code != 0 or len(x) != int(SECS * SR) or not all(math.isfinite(v) for v in x):
                    print("  FAIL %s: render failed or not finite" % name, flush=True)
                    fails.append(name)
                    continue
                peak = db(max(abs(v) for v in x))
                growth = db(max(abs(v) for v in x[int(0.8 * SR):int(1.3 * SR)])) - db(max(abs(v) for v in x[int(0.3 * SR):int(0.8 * SR)]))
                loud = db(max(abs(v) for v in x[int(0.3 * SR):int(1.3 * SR)]))
                ok = peak <= 12.0 and growth <= 6.0 and loud >= -20.0
                print(("  ok   " if ok else "  FAIL ") + "%s: peak %.1f dBFS (limit +12), growth %+.1f dB (limit +6), output peak %.1f dBFS (lower limit -20)"
                      % (name, peak, growth, loud), flush=True)
                if not ok:
                    fails.append(name)

        print("== 5. a knob moved 3 samples after a jump of a square LFO on the filter (1-8 kHz band peak from 300 samples before to 20 ms after)")
        at = 47 * 441                     # the block that starts 7 samples after a multiple of 16
        rate = SR / (2 * (at - 3) / 5)    # the 5th jump of the square (down) 3 samples before it
        for dest, name, pid, old, new, q in ((1, "LFO on the cutoff, cutoff 1000 -> 1100, Q 5", "filterCutoff", 1000.0, 1100.0, 5.0),
                                             (2, "LFO on the resonance, resonance 3 -> 3.5", "filterResonance", 3.0, 3.5, 3.0)):
            ov = dict(lfo(rate, 0.4, dest), lfo1_wave=3, filterCutoff=1000.0, filterResonance=q)
            knob(name, ov, 441, at, pid, old, new)

        print("== 6. a knob moved at the start of a note, and in the block where the LFO's rate changes (the same measure)")
        env = {"attack": 0.02, "filter_env_amount": 0.3, "filter_env_attack": 0.05, "filter_env_decay": 0.5, "filter_env_sustain": 0.5}
        for dest, name, q in ((1, "cutoff", 5.0), (2, "resonance", 3.0)):   # block 6 starts at 2196, 9 samples before the jump up at 2205
            ov = dict(lfo(20.0, 0.4, dest), lfo1_wave=3, filterResonance=q, **env)
            knob("start of a note, LFO on the %s, cutoff 1000 -> 1100" % name, ov, 366, 2196, "filterCutoff", 1000.0, 1100.0)
        ov = dict(lfo(5.0, 0.4), filterResonance=5.0, **dict(env, filter_env_attack=0.005, filter_env_decay=2.0, filter_env_sustain=0.3))
        knob("LFO (sine) 5 -> 15 Hz in the same block, cutoff 1000 -> 1100", ov, 279, 79 * 279, "filterCutoff", 1000.0, 1100.0, ("lfo1_rate", 15.0))

        print("== 7. what the last note left in a voice's filter does not get loud in the next note")

        def taken(name, ov, sr, at, key, events=lambda n: []):
            """A 17th note at `at` takes over the oldest of 16 (neither the highest nor the lowest)."""
            n, w, first, rest = at + sr // 10, sr // 20, [58], [k for k in range(48, 80, 2) if k != 58]
            x, y, v = (play(r, work, ov, events(n) + e, n, sr, 512) for e in (
                notes(100, first) + notes(200, rest) + notes(at, [key]), notes(200, rest) + notes(at, [key]), notes(100, first)))
            if x is None or y is None or v is None:
                ok, text = False, "render failed or not finite"
            else:
                left, own = db(max(abs(p - q) for p, q in zip(x[at:at + w], y[at:at + w]))), db(max(abs(p) for p in v[at - w:at + w]))
                ok = left <= own + 6.0 and own >= -30.0
                text = "left %.1f dBFS, the note itself %.1f dBFS (limit +6 dB over it: %+.1f), output peak %.1f dBFS" % (
                    left, own, left - own, db(max(abs(p) for p in x[at:at + w])))
            print(("  ok   " if ok else "  FAIL ") + "%s: %s" % (name, text), flush=True)
            if not ok:
                fails.append(name)

        env = {"filter_env_amount": -0.5, "filter_env_attack": 0.1, "filter_env_decay": 0.3, "filter_env_sustain": 0.5}
        jump = int(math.ceil(4 * 48000 / 4.06 / 2))                # the 4th jump of the square
        for wave, d in ((0, 1), (0, 32), (1, 8)):
            taken("%s, LFO -> cutoff, %d samples before its jump" % (("sine", "saw")[wave], d),
                  dict(lfo(4.06, -0.5), lfo1_wave=3, waveType=wave, filterCutoff=8000.0, filterResonance=2.0, **env), 48000, jump - d, 85)
        for low, high, q, d in ((103, 16471, 5.0, 7), (124, 17030, 2.0, 100)):
            taken("cutoff %d -> %d (Q %g) %d samples before" % (low, high, q, d), dict(filterCutoff=low, filterResonance=q), SR, 40 * 512 + d, 85,
                  lambda n: ["--event", "%.15f" % ((40 * 512 + 0.5) / (n + 0.5)), "filterCutoff", high])
        env.update(filter_env_attack=0.005, filter_env_decay=0.1, filter_env_sustain=0.3)
        for cutoff, q, key in ((2751, 5.0, 73), (2300, 2.0, 85)):
            taken("the wheel 0 -> 127 on the cutoff (%d, Q %g), then a note with the filter envelope" % (cutoff, q),
                  dict(filterCutoff=cutoff, filterResonance=q, mod_slot2_enable=1, mod_slot2_source=4, mod_slot2_dest=1, mod_slot2_curve=0,
                       mod_slot2_amount=1.0, **env), SR, 40 * 512, key,
                  lambda n: ["--midi2", "@50", 1, "cc", 1, 0, "--midi2", "@%d" % (40 * 512 - 712), 1, "cc", 1, 127])
        for cutoff, q, amount, rate, release, gap, d, k1, k2, wave in ((2203, 6.14, 0.91, 11.71, 0.1, 10288, 16, 65, 56, 1),
                                                                       (8140, 2.28, 1.0, 8.15, 0.01, 14060, 17, 63, 54, 0)):
            at = int(math.ceil(11 * SR / rate / 2)) - d            # before the 11th jump of the square
            off, n = at - gap - int(release * SR) - 40, at + SR // 10
            ov = dict(lfo(rate, amount), lfo1_wave=3, waveType=wave, filterCutoff=cutoff, filterResonance=q, release=release)
            x, y = (play(r, work, ov, e + notes(at, [k2]), n, SR, 64) for e in (notes(100, [k1]) + notes(off, [k1], False), []))
            name = "one note after another, LFO -> cutoff (%d, Q %g)" % (cutoff, q)
            ok = x is not None and y is not None and x[at:] == y[at:] and max(abs(p) for p in y[at:]) >= 0.03 and max(abs(p) for p in x[:off]) >= 0.03
            text = "render failed or not finite" if x is None or y is None else "difference from the note alone %.1f dBFS, output peak %.1f dBFS (the note alone %.1f)" % (
                db(max(abs(p - q) for p, q in zip(x[at:], y[at:]))), db(max(abs(p) for p in x[at:])), db(max(abs(p) for p in y[at:])))
            print(("  ok   " if ok else "  FAIL ") + "%s: %s" % (name, text), flush=True)
            if not ok:
                fails.append(name)

        print("== 8. a knob moved while the LFO takes the filter to a limit (the same measure as 5)")
        for old, new, amount, block, k, d in ((5000.0, 10000.0, 0.8, 441, 52, 9), (4000.0, 6000.0, 0.7, 300, 36, 272)):
            knob("square LFO to the cutoff's upper limit, cutoff %.0f -> %.0f, %d samples before its jump up" % (old, new, d),
                 dict(lfo(SR / (k * block + d), amount), lfo1_wave=3, filterResonance=5.0, attack=0.02), block, k * block, "filterCutoff", old, new)
        env = {"attack": 0.02, "filter_env_amount": 0.3, "filter_env_attack": 0.05, "filter_env_decay": 0.5, "filter_env_sustain": 0.5}
        knob("start of a note, LFO (sine) on the resonance down to its lower limit, resonance 2 -> 1.4",
             dict(lfo(20.0, 0.4, dest=2), filterCutoff=1000.0, **env), 441, 4 * 441, "filterResonance", 2.0, 1.4)

        print("== 9. white noise, and an LFO that takes the cutoff from the top down at once (peak, against the cutoff held at 13 places)")
        for sr, wave, q in ((48000, 2, 2.0), (48000, 2, 5.0), (48000, 2, 10.0), (44100, 3, 10.0)):
            ov = dict(waveType=1, volume=0.7, filterCutoff=4000.0, filterResonance=q, noise_enable=1, noise_type=0, noise_level=0.5, noise_filter_send=1.0,
                      noise_direct_out=0.0, noise_eg_attack=0.001, noise_eg_sustain=1.0)
            events, n = ["--noise-seed", 1] + notes(100, [48]), 2 * sr
            x = play(r, work, dict(ov, **dict(lfo(2.0, 1.0), lfo1_wave=wave)), events, n, sr, 512)
            still = [play(r, work, dict(ov, filterCutoff=round(20 * 1000 ** (i / 12), 1)), events, n, sr, 512) for i in range(13)]
            name = "%s LFO, Q %g, %d Hz" % (("saw", "square")[wave - 2], q, sr)
            if x is None or None in still:
                ok, text = False, "render failed or not finite"
            else:
                peak, most = db(max(abs(v) for v in x)), max(db(max(abs(v) for v in y)) for y in still)
                ok = peak <= most + 6.0 and most >= -10.0
                text = "%.1f dBFS, held still at most %.1f dBFS (limit +6 dB over it: %+.1f)" % (peak, most, peak - most)
            print(("  ok   " if ok else "  FAIL ") + "%s: %s" % (name, text), flush=True)
            if not ok:
                fails.append(name)

    print("RESULT:", "PASS" if not fails else "FAIL (%d)" % len(fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
