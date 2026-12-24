#!/usr/bin/env python3
"""
エンベロープのリリースを検証する（減衰・アタックの途中で離鍵した音が、次のブロックで切れたり、極端に長くなったりしないこと。
終わった音が、次の音や無音の間に残らないこと）。

    python3 test_presets/verify_release.py <RdhRender のパス>

リリースは、離鍵の時の値から、リリースの時間で 0 になる。レンダラーの float32 の生出力で次を確かめる。標準ライブラリのみで動く。
エンベロープの模擬は、JUCE の ADSR と同じ計算を float32 で写したもの（毎ブロックの頭で値を渡し、リリースの率は離鍵の時の値から）。

  1. アンプのエンベロープ（サイン 110 Hz・カットオフ 20 kHz）: サステイン 0 で減衰中に離鍵、サステイン 0.001 で減衰中に離鍵、
     アタック中に離鍵。出力 − 離鍵しない描画 × 模擬の比（離鍵あり ÷ 離鍵なし）の最大が 1e-5 以下。
  2. ノイズのエンベロープ（サステイン 0・減衰中に離鍵・種を固定）: 同じ形の差を 1〜8 kHz に帯域制限した最大が -80 dBFS 以下。
  3. ピッチのエンベロープ（+12 半音・アタック中に離鍵）: 上がるゼロ交差の 2 周期ごとの周波数が、同じ区間の模擬の平均周波数から
     10 セント以内。
  4. 内蔵プリセット Pluck（ノート 36・48・60・ブロック 256 / 512）: 離鍵の後 20 ms の 1〜8 kHz 帯の最大が、離鍵の前 20 ms の最大
     + 1 dB 以下。最後に 0 でないサンプルが、模擬が 0 になる最初のサンプルを含むブロックの中にあり（ボイスはエンベロープが
     終わったブロックの終わりまで描かれ、フィルターの尾が残る）、模擬の終わりの後の出力が離鍵の前 20 ms の最大の 1e-3 倍以下。
  5. 全 16 ボイスを使う和音が鳴り終わった後の 1 音が、和音の無いときの同じ音と、サンプルまで一致すること: ピッチエンベロープ
     （±12 半音）のアタックの途中・ディケイの途中で離した和音、フィルターエンベロープのディケイの途中で離した和音。
  6. FM / ノイズを、和音を押さえている間に切り、鳴り終わってから入れ直しても、鍵を押すまで音が出ないこと。
  7. 低いカットオフの音の終わり（サイン・リリース 20 / 50 ms・8 音の和音と 1 音・離鍵の時刻 4 点）: リリースの終わりの 5 ms 前から
     後の 1〜8 kHz 帯の最大が -60 dBFS 以下。同じ和音をすぐ後にもう一度弾いた最初の 50 ms も -60 dBFS 以下。フィルターの響きは
     アンプのエンベロープが終わった後も自然に消えるまで続き、最後は 0 になる（1 秒後からの出力が 0）。
  どの検査も、対象の音が鳴っていることを確かめる（無音で通らない）。
"""
import array
import math
import os
import re
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
SR = 44100
# scipy.signal.butter(2, [1000, 8000], 'bandpass', fs=44100, output='sos'), computed once
SOS = [(0.1434934668551738, 0.2869869337103476, 0.1434934668551738, -0.6409311658571, 0.3077913683340451),
       (1.0, -2.0, 1.0, -1.8053559445629206, 0.82755592038548)]
BASE = {"waveType": 0, "waveType2": 0, "waveType3": 0, "osc2Enable": 0, "osc3Enable": 0, "unisonVoices": 1,
        "attack": 0.005, "decay": 0.05, "sustain": 1.0, "release": 0.5, "filterCutoff": 20000.0, "filterResonance": 0.707,
        "fm_enable": 0, "noise_enable": 0, "volume": 0.7, "pitchEnvAmount": 0.0, "filter_env_amount": 0.0}


def f32(x):
    return struct.unpack("f", struct.pack("f", x))[0]


def rate(distance, t):
    t = f32(t)
    return f32(f32(distance) / (t * SR)) if t > 0 else -1.0


def envelope(a, d, s, r, n, block, off):
    """The envelope's values per sample (see the module text); off = None: no note-off."""
    a, d, s, r = f32(a), f32(d), f32(s), f32(r)
    st, v, v0 = 0, 0.0, 0.0   # 1 attack 2 decay 3 sustain 4 release 0 idle
    ar = dr = rr = 0.0
    out = [0.0] * n
    for i in range(n):
        if i % block == 0:
            ar, dr = rate(1.0, a), rate(f32(1.0 - s), d)
        if i == 0:   # the note-on (after the block's parameters)
            if ar > 0:
                st = 1
            elif dr > 0:
                v, st = 1.0, 2
            else:
                v, st = s, 3
        if i % block == 0:
            rr = rate(v0 if st == 4 else s, r)
            if st == 1 and ar <= 0:
                st = 2 if dr > 0 else 3
            elif st == 2 and (dr <= 0 or v <= s):
                st = 3
            elif st == 4 and rr <= 0:
                st, v = 0, 0.0
        if off is not None and i == off and st != 0:
            if r > 0:
                v0 = v
                rr, st = f32(v / (r * SR)), 4
            else:
                st, v = 0, 0.0
        if st == 1:
            v = f32(v + ar)
            if v >= 1.0:
                v, st = 1.0, (2 if dr > 0 else 3)
        elif st == 2:
            v = f32(v - dr)
            if v <= s:
                v, st = s, 3
        elif st == 3:
            v = s
        elif st == 4:
            v = f32(v - rr)
            if v <= 0.0:
                st, v = 0, 0.0
        out[i] = v
    return out


def write_preset(path, overrides, base_file):
    with open(os.path.join(HERE, base_file), encoding="utf-8") as f:
        xml = f.read()
    for pid, value in overrides.items():
        pat = r'<PARAM id="%s" value="[^"]*"/>' % pid
        new = '<PARAM id="%s" value="%s"/>' % (pid, value)
        xml = re.sub(pat, new, xml) if re.search(pat, xml) else xml.replace("</Parameters>", "  %s\n</Parameters>" % new)
    with open(path, "w", encoding="utf-8") as f:
        f.write(xml)


def note_events(at, notes=(64,), on=True):
    ev = []
    for k in notes:
        ev += ["--midi2", "@%d" % at, "1", "noteon" if on else "noteoff", str(k), "100" if on else "0"]
    return ev


def chord_events(at, off):
    return note_events(at, range(40, 56)) + note_events(off, range(40, 56), False)


def render(r, work, overrides, secs, block, note, vel, off, extra=(), base_file="test-white.rdhs"):
    events = ["--midi2", "@0", "1", "noteon", str(note), str(vel)] + list(extra)
    if off is not None:
        events += ["--midi2", "@%d" % off, "1", "noteoff", str(note), "0"]
    return render_notes(r, work, overrides, secs, block, events, base_file)


def render_notes(r, work, overrides, secs, block, events, base_file="test-white.rdhs"):
    preset = os.path.join(work, "p.rdhs")
    write_preset(preset, overrides, base_file)
    raw = os.path.join(work, "out.f32")
    cmd = [r, preset, os.devnull, "--secs", str(secs), "--sr", str(SR), "--block", str(block), "--raw-f32", raw] + events
    p = subprocess.run(cmd, capture_output=True, text=True)
    data = array.array("f")
    if p.returncode == 0 and os.path.exists(raw):
        with open(raw, "rb") as f:
            data.frombytes(f.read())
    else:
        print("  renderer failed: " + p.stderr.strip()[-300:], flush=True)
    if os.path.exists(raw):
        os.remove(raw)
    return list(data[0::2])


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
    return 20 * math.log10(max(v, 1e-15))


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    r = sys.argv[1]
    fails = []

    def check(ok, msg):
        print(("  ok   " if ok else "  FAIL ") + msg, flush=True)
        if not ok:
            fails.append(msg)

    block = 512
    with tempfile.TemporaryDirectory(prefix="verify_release_") as work:
        print("== 1. amp envelope: output - held render x model ratio (limit 1e-5)")
        for label, ov in (("sustain 0, note-off in the decay", {"decay": 1.0, "sustain": 0.0}),
                          ("sustain 0.001, note-off in the decay", {"decay": 1.0, "sustain": 0.001}),
                          ("note-off in the attack (attack 1 s)", {"attack": 1.0, "sustain": 1.0})):
            secs, off = 1.0, int(0.2 * SR)
            n = int(secs * SR)
            p = dict(BASE, **ov)
            xr = render(r, work, p, secs, block, 45, 100, off)
            xh = render(r, work, p, secs, block, 45, 100, None)
            mr = envelope(p["attack"], p["decay"], p["sustain"], p["release"], n, block, off)
            mh = envelope(p["attack"], p["decay"], p["sustain"], p["release"], n, block, None)
            ok = len(xr) == n and len(xh) == n and max(abs(v) for v in xh) > 1e-2   # the note sounds
            res = max(abs(xr[i] - xh[i] * (mr[i] / mh[i] if mh[i] > 0 else 0.0)) for i in range(n)) if ok else float("inf")
            check(ok and res <= 1e-5, "%s: max %.2e" % (label, res))

        print("== 2. noise envelope (sustain 0, note-off in the decay): band of the same difference (limit -80 dBFS)")
        nb = dict(BASE, noise_enable=1, noise_type=0, noise_level=0.5, noise_direct_out=1.0, noise_filter_send=0.0,
                  noise_eg_attack=0.005, noise_eg_decay=1.0, noise_eg_sustain=0.0, noise_eg_release=0.5)
        secs, off = 1.0, int(0.2 * SR)
        n = int(secs * SR)
        xr = render(r, work, nb, secs, block, 45, 100, off, ["--noise-seed", "1"])
        xh = render(r, work, nb, secs, block, 45, 100, None, ["--noise-seed", "1"])
        if len(xr) == n and len(xh) == n:
            mr = envelope(0.005, 1.0, 0.0, 0.5, n, block, off)
            mh = envelope(0.005, 1.0, 0.0, 0.5, n, block, None)
            br, bh = band(xr), band(xh)
            a, b = off - 2205, off + int(0.45 * SR)
            res = db(max(abs(br[i] - bh[i] * (mr[i] / mh[i] if mh[i] > 0 else 0.0)) for i in range(a, b)))
            level = db(max(abs(v) for v in bh[a:b]))
            check(level > -40.0 and res <= -80.0, "band max %.1f dBFS (noise band %.1f dBFS)" % (res, level))
        else:
            check(False, "noise renders")

        print("== 3. pitch envelope (+12, attack 0.1 s, note-off at 50 ms): 2-period frequency vs the model (limit 10 cents)")
        secs, off = 0.5, int(0.05 * SR)
        x = render(r, work, dict(BASE, pitchEnvAmount=12.0, pitchEnvAttack=0.1), secs, block, 45, 100, off)
        n = len(x)
        env = envelope(0.1, 0.05, 0.0, 0.05, n, block, off)
        fmod = [110.0 * 2.0 ** e for e in env]
        z = [i + x[i] / (x[i] - x[i + 1]) for i in range(n - 1) if x[i] <= 0.0 < x[i + 1]]
        worst = 0.0
        for k in range(len(z) - 2):
            t0, t1 = z[k], z[k + 2]
            if t0 < 0.02 * SR or t1 > 0.4 * SR:
                continue
            seg = fmod[int(t0):int(t1) + 1]
            worst = max(worst, abs(1200.0 * math.log2((2.0 * SR / (t1 - t0)) / (sum(seg) / len(seg)))))
        check(len(z) >= 50 and worst <= 10.0, "max %.1f cents (%d crossings)" % (worst, len(z)))

        print("== 4. built-in Pluck: band after vs before the note-off (limit +1 dB) and the end of the sound")
        for note in (36, 48, 60):
            for blk in (256, 512):
                secs, off = 0.6, int(0.2 * SR)
                n = int(secs * SR)
                x = render(r, work, {}, secs, blk, note, 100, off, ["--builtin", "3"], base_file="test-4op-algo0-chain.rdhs")
                if len(x) != n or max(abs(v) for v in x[off - int(0.02 * SR):off]) < 1e-3:
                    check(False, "Pluck note %d block %d: no render or silent before the note-off" % (note, blk)); continue
                b = band(x)
                k = int(0.02 * SR)
                ratio = db(max(abs(v) for v in b[off:off + k])) - db(max(abs(v) for v in b[off - k:off]))
                m = envelope(0.001, 0.4, 0.0, 0.15, n, blk, off)
                me = max(i for i in range(n) if m[i] != 0.0)
                ln = max(i for i in range(n) if x[i] != 0.0)
                lo = ((me + 1) // blk) * blk   # the block holding the model's first zero sample
                hi = lo + blk
                pre = max(abs(v) for v in x[off - k:off])
                tail = max([abs(v) for v in x[me + 1:]] + [0.0])
                ok = ratio <= 1.0 and lo <= ln < hi and tail <= 1e-3 * pre
                check(ok, "note %d block %d: after - before %+.1f dB, last nonzero %d in [%d, %d), tail / peak %.1e"
                      % (note, blk, ratio, ln, lo, hi, tail / pre))

        print("== 5. a note after a chord on all 16 voices has ended: the same samples as without the chord")
        secs, at = 0.7, int(0.45 * SR)
        n = int(secs * SR)
        fenv = {"filterCutoff": 800.0, "filter_env_amount": 0.5, "filter_env_attack": 0.005, "filter_env_decay": 0.3,
                "filter_env_sustain": 0.2, "filter_env_release": 0.3}
        for label, ov, off in (("pitch envelope +12, released in its attack", {"pitchEnvAmount": 12.0, "pitchEnvAttack": 0.1}, 0.05),
                               ("pitch envelope -12, released in its attack", {"pitchEnvAmount": -12.0, "pitchEnvAttack": 0.1}, 0.05),
                               ("pitch envelope +12, released in its decay", {"pitchEnvAmount": 12.0, "pitchEnvAttack": 0.01}, 0.04),
                               ("filter envelope, released in its decay", fenv, 0.05)):
            p = dict(BASE, **{"filter_env_amount": 0.001, "release": 0.005, **ov})
            x = render_notes(r, work, p, secs, 256, chord_events(0, int(off * SR)) + note_events(at))
            y = render_notes(r, work, p, secs, 256, note_events(at))
            ok = len(x) == n and len(y) == n and max(abs(v) for v in y[at:]) > 1e-2 and max(abs(v) for v in x[:at]) > 1e-2
            diff = max(abs(a - b) for a, b in zip(x[at:], y[at:])) if ok else float("inf")
            check(ok and diff == 0.0, "%s: largest difference %.2g" % (label, diff))

        print("== 6. FM or noise switched off under held notes and on again after they have ended: silence")
        secs, off, again = 0.8, int(0.1 * SR), int(0.3 * SR)
        n = int(secs * SR)
        for label, pid, ov in (("FM", "fm_enable", {"fm_output_level": 0.5, "fm_op1_level": 0.8, "fm_op1_release": 1.0}),
                               ("noise", "noise_enable", {"noise_level": 0.5, "noise_eg_release": 1.0})):
            p = dict(BASE, **{"release": 0.005, pid: 1, **ov})
            ev = chord_events(0, off)
            for pos, value in ((off // 2, 0), (again, 1)):
                ev += ["--event", "%.9f" % ((pos + 0.5) / n), pid, str(value)]
            x = render_notes(r, work, p, secs, 256, ev + note_events(int(0.7 * SR)))
            ok = len(x) == n and max(abs(v) for v in x[:off]) > 1e-2 and max(abs(v) for v in x[int(0.7 * SR):]) > 1e-2
            rest = max(abs(v) for v in x[int(0.2 * SR):int(0.7 * SR)]) if ok else float("inf")
            check(ok and rest == 0.0, "%s: peak before the next note %.2g" % (label, rest))

        print("== 7. the end of a note at a low cutoff, and the same chord again: band 1-8 kHz (limit -60 dBFS)")
        chord = (33, 35, 36, 38, 40, 41, 43, 45)
        low = {"attack": 0.02, "filter_env_attack": 0.005, "filter_env_decay": 0.2, "filter_env_sustain": 0.6, "filter_env_release": 0.3}
        for cut, q, amount, rel in ((1000.0, 1.0, -1.0, 0.02), (1000.0, 1.0, -1.0, 0.05), (500.0, 0.71, -0.5, 0.02),
                                    (500.0, 0.71, -0.5, 0.05), (200.0, 1.0, 0.0, 0.02), (100.0, 5.0, 0.0, 0.05)):
            for keys in (chord, (45,)):
                worst, rest = 0.0, 0.0
                for k in range(4):
                    off = int(0.25 * SR) + 97 * k
                    end = off + int(rel * SR)
                    secs = (end + int((1.1 if k == 0 else 0.15) * SR)) / SR
                    p = dict(BASE, **dict(low, filterCutoff=cut, filterResonance=q, filter_env_amount=amount, release=rel))
                    x = render_notes(r, work, p, secs, block, note_events(160, keys) + note_events(off, keys, False))
                    ok = len(x) > end and max(abs(v) for v in x[off - 2205:off]) > 1e-2
                    worst = max(worst, max(abs(v) for v in band(x[:end + int(0.15 * SR)])[end - int(0.005 * SR):])) if ok else float("inf")
                    if k == 0 and ok:
                        rest = max(abs(v) for v in x[end + SR:])
                check(worst <= 1e-3 and rest == 0.0, "cutoff %g, Q %g, amount %+g, release %g ms, %d note(s): %.1f dBFS, after 1 s %.2g"
                      % (cut, q, amount, rel * 1000, len(keys), db(worst), rest))
        for q in (1.0, 2.0, 5.0):
            worst, again = 0.0, 160 + 512 * 30
            for k in range(4):
                off = int(0.2 * SR) + 97 * k
                p = dict(BASE, **dict(low, filterCutoff=200.0, filterResonance=q, release=0.02))
                x = render_notes(r, work, p, (again + int(0.1 * SR)) / SR, block,
                                 note_events(160, chord) + note_events(off, chord, False) + note_events(again, chord))
                ok = len(x) > again and max(abs(v) for v in x[again + 2205:]) > 1e-2
                worst = max(worst, max(abs(v) for v in band(x)[again:again + int(0.05 * SR)])) if ok else float("inf")
            check(worst <= 1e-3, "the chord again, cutoff 200, Q %g: %.1f dBFS" % (q, db(worst)))

    print("RESULT:", "PASS" if not fails else "FAIL (%d)" % len(fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
