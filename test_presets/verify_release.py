#!/usr/bin/env python3
"""
エンベロープのリリースを検証する（減衰・アタックの途中で離鍵した音が、次のブロックで切れたり、極端に長くなったりしないこと）。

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


def render(r, work, overrides, secs, block, note, vel, off, extra=(), base_file="test-white.rdhs"):
    preset = os.path.join(work, "p.rdhs")
    write_preset(preset, overrides, base_file)
    raw = os.path.join(work, "out.f32")
    cmd = [r, preset, os.devnull, "--secs", str(secs), "--sr", str(SR), "--block", str(block), "--raw-f32", raw,
           "--midi2", "@0", "1", "noteon", str(note), str(vel)] + list(extra)
    if off is not None:
        cmd += ["--midi2", "@%d" % off, "1", "noteoff", str(note), "0"]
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

    print("RESULT:", "PASS" if not fails else "FAIL (%d)" % len(fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
