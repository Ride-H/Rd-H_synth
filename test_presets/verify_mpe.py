#!/usr/bin/env python3
"""
MPE(MIDI Polyphonic Expression)を検証する。

    python3 test_presets/verify_mpe.py <RdhRender のパス>

テスト用ビルドのレンダラーで、チャンネル付きの MIDI(--midi2)・RPN(--rpn)・
状態の出力(--trace-mpe)・float32 の生出力を使い、次を確かめる。標準ライブラリのみで動く。

  1. MPE がオフ(既定)のとき、ピッチベンド・プレッシャー・CC74・RPN・MCM を
     各チャンネルに送っても、送らない描画と float32 で一致する
  2. MPE をオンにしても、ch1 だけで弾き、表現のメッセージが無ければ、オフと一致する
  3. メンバーチャンネルのピッチベンドはそのノートだけに効く(既定の幅 48 半音、
     RPN 0 で幅を変えられる)。マスターチャンネル(ch1)のベンドは幅 2 で全ノートに足される
  4. ベンドは 5 ms の直線で滑らかに移り、ノートの前に送ったベンドは最初から効く。
     ピッチエンベロープを使う高いノートでも、中央から少し動かしただけで音程が下がらない
  5. MCM(RPN 6)でゾーンが変わり、ゾーンの外のノートは表現なしで鳴る
  6. 離鍵したノートは、その後のメンバーチャンネルのベンドに追従しない
  7. 内蔵プリセット "MPE Expressive": Note Pressure → 音量(0 で 0.2 倍)と
     Note Slide → カットオフ。プリセットを読んでも MPE の設定は変わらない
  8. 範囲外の内蔵プリセット番号はエラーで止まる
  9. MPE の処理で、オーディオ処理の中のメモリ確保が増えない
 10. Note Pressure → 音量 で無音まで下げた音（弾いている途中で奪われる音と、離して終わった音）のフィルターの響きが、
     同じボイスで弾いた次の音の音量で聞こえてこない（その音を弾かない同じ演奏との差が -60 dBFS 以下。以前のビルドは
     -27〜-13 dBFS）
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
ON = ["--event", "0", "mpe_enable", "1"]


def run(r, preset, args, raw=True):
    """(左チャンネルの float32 列, stdout, 終了コード)"""
    fd, path = tempfile.mkstemp(suffix=".f32")
    os.close(fd)
    cmd = [r, preset, os.devnull] + (["--raw-f32", path] if raw else []) + [str(a) for a in args]
    p = subprocess.run(cmd, capture_output=True, text=True)
    data = array.array("f")
    if raw and p.returncode == 0:
        with open(path, "rb") as f:
            data.frombytes(f.read())
    os.remove(path)
    return data[0::2], p.stdout + p.stderr, p.returncode


def ev(pos, ch, kind, a, b=0):
    return ["--midi2", "@%d" % pos, ch, kind, a, b]


def bend_units(v):
    return (v - 8192) / 8192.0 if v < 8192 else (v - 8192) / 8191.0


def freq(x, a, b):
    """区間 [a, b) の周波数(上向きの零交差を線形補間で数える)"""
    crossings = []
    for i in range(a, b - 1):
        if x[i] <= 0.0 < x[i + 1]:
            crossings.append(i + x[i] / (x[i] - x[i + 1]))
    if len(crossings) < 3:
        return 0.0
    return SR * (len(crossings) - 1) / (crossings[-1] - crossings[0])


def cents(f, f0):
    return 1200.0 * math.log2(f / f0) if f > 0 else float("inf")


def hz(note):
    return 440.0 * 2.0 ** ((note - 69) / 12.0)


def rms(x, a, b):
    return math.sqrt(sum(v * v for v in x[a:b]) / (b - a))


def voices(out, block):
    line = [l for l in out.splitlines() if l.startswith("MPE ")][block]
    res = []
    for part in line.split(" | ")[1:]:
        kv = dict(t.split("=", 1) for t in part.split()[1:])
        if kv.get("note", "-1") != "-1":
            res.append(kv)
    return res


def write_preset(path, base, overrides):
    with open(base, encoding="utf-8") as f:
        xml = f.read()
    for pid, value in overrides.items():
        pat = r'<PARAM id="%s" value="[^"]*"/>' % pid
        new = '<PARAM id="%s" value="%s"/>' % (pid, value)
        xml = re.sub(pat, new, xml) if re.search(pat, xml) else xml.replace("</Parameters>", "  %s\n</Parameters>" % new)
    with open(path, "w", encoding="utf-8") as f:
        f.write(xml)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    r = sys.argv[1]
    fails = []

    def check(ok, msg):
        print(("  ok   " if ok else "  FAIL ") + msg, flush=True)
        if not ok:
            fails.append(msg)

    work = tempfile.mkdtemp(prefix="verify_mpe_")
    base = os.path.join(HERE, "test-white.rdhs")
    sine = os.path.join(work, "sine.rdhs")
    write_preset(sine, base, {"waveType": 0, "noise_enable": 0, "fm_enable": 0, "attack": 0.001, "decay": 0.05,
                              "sustain": 1.0, "release": 1.0, "volume": 0.5, "filterCutoff": 18000})
    secs = ["--secs", "0.4"]

    print("== 1. MPE off: MPE messages leave the sound unchanged")
    notes = ev(1000, 1, "noteon", 60, 100) + ev(1000, 2, "noteon", 64, 100) + ev(1000, 12, "noteon", 67, 100) \
        + ev(12000, 1, "noteoff", 60) + ev(12000, 2, "noteoff", 64) + ev(12000, 12, "noteoff", 67)
    extra = []
    for ch in (1, 2, 3, 9, 16):
        extra += ev(300, ch, "pb", 3000) + ev(300, ch, "cp", 90) + ev(300, ch, "cc", 74, 20) + ev(300, ch, "pat", 60, 70)
        extra += ["--rpn", "@400", ch, 0, 12, "-"]
    extra += ["--rpn", "@600", 1, 6, 7, "-"] + ev(6000, 2, "pb", 0)
    a, _, ca = run(r, sine, secs + notes)
    b, _, cb = run(r, sine, secs + extra + notes)
    check(ca == 0 and cb == 0 and a == b, "pitch bend, pressure, CC74, RPN and MCM on several channels: identical")

    print("== 2. MPE on, ch1 only, no expression = MPE off")
    ch1 = ev(0, 1, "noteon", 60, 100) + ev(0, 1, "noteon", 67, 100) + ev(8000, 1, "noteoff", 60) + ev(8000, 1, "noteoff", 67)
    a, _, _ = run(r, sine, secs + ch1)
    b, _, _ = run(r, sine, secs + ON + ch1)
    check(a == b, "identical")

    print("== 3. per-note and master pitch bend (+-1 cent)")
    for label, args, note, semis in [
            ("member bend +1, range 48", ev(0, 2, "pb", 16383), 36, 48.0),
            ("member bend +1, RPN 0 = 12", ["--rpn", "@0", 2, 0, 12, "-"] + ev(0, 2, "pb", 16383), 36, 12.0),
            ("member bend 12000", ev(0, 2, "pb", 12000), 48, bend_units(12000) * 48),
            ("member +1 and master +1 (range 2)", ev(0, 2, "pb", 16383) + ev(0, 1, "pb", 16383), 36, 50.0)]:
        x, _, _ = run(r, sine, secs + ON + args + ev(0, 2, "noteon", note, 100))
        c = cents(freq(x, 4410, 13230), hz(note) * 2 ** (semis / 12.0))
        check(abs(c) <= 1.0, "%s: %+.3f cents" % (label, c))
    x, _, _ = run(r, sine, secs + ON + ev(0, 2, "pb", 16383) + ev(0, 2, "noteon", 36, 100) + ev(0, 3, "noteon", 48, 100))
    y, _, _ = run(r, sine, secs + ON + ev(0, 3, "noteon", 48, 100))
    z, _, _ = run(r, sine, secs + ON + ev(0, 2, "pb", 16383) + ev(0, 2, "noteon", 36, 100))
    worst = max(abs(x[i] - y[i] - z[i]) for i in range(len(x)))
    check(worst <= 1e-6, "the bend reaches only its note (A + B - A - B = %.1e)" % worst)

    print("== 4. smoothing: a bend moves linearly over 5 ms; a bend sent before the note applies at once")
    _, out, _ = run(r, sine, ["--secs", "0.05", "--trace-mpe"] + ON + ev(0, 2, "noteon", 60, 100) + ev(1000, 2, "pb", 16383), raw=False)
    v1 = [v for v in voices(out, 1) if v["note"] == "60"][0]      # block 1 ends at sample 1023: 24 samples after the bend
    cur = float(v1["semi"].split("/")[0])
    check(abs(cur - 48.0 * 32 / 221) < 1e-5, "24 samples into the ramp: %.4f semitones (2 steps of 16 samples of 221)" % cur)
    _, out, _ = run(r, sine, ["--secs", "0.05", "--trace-mpe"] + ON + ev(400, 2, "pb", 16383) + ev(400, 2, "noteon", 60, 100), raw=False)
    v0 = [v for v in voices(out, 0) if v["note"] == "60"][0]
    check(abs(float(v0["semi"].split("/")[0]) - 48.0) < 1e-5, "bend before the note: 48 semitones from the start")
    high = os.path.join(work, "high.rdhs")
    only_fm = {"sustain": 0.0, "decay": 0.001, "fm_enable": 1, "fm_output_level": 0.3, "fm_algorithm": 3, "fm_op1_ratio": 1.0, "fm_op1_level": 1.0, "fm_op1_sustain": 1.0,
               "fm_op2_level": 0.0, "fm_op3_level": 0.0, "fm_op4_level": 0.0}
    pressed = {"mod_slot0_enable": 1, "mod_slot0_source": 5, "mod_slot0_dest": 4, "mod_slot0_curve": 0, "mod_slot0_amount": 0.5}
    for sound, more in (("the oscillator", {}), ("the FM", only_fm), ("the oscillator with a volume of its own", pressed)):
        write_preset(high, sine, dict(more, pitchEnvAmount=24, pitchEnvAttack=0.005))
        for value, at in ((8192, 0), (8193, 0), (8193, 8000)):
            x, _, _ = run(r, high, secs + ON + ev(0, 2, "cp", 127) + (ev(0, 2, "pb", value) if at == 0 else []) + ev(0, 2, "noteon", 120, 100) + (ev(at, 2, "pb", value) if at else []))
            c = cents(freq(x, 13230, 17640), hz(120))
            check(abs(c) <= 5.0, "note 120 after its pitch envelope of +24, %s, bend value %d %s: %+.1f cents"
                  % (sound, value, "before the note" if at == 0 else "while it sounds", c))

    print("== 5. zones (MCM)")
    _, out, _ = run(r, sine, ["--secs", "0.05", "--trace-mpe"] + ON + ["--rpn", "@0", 1, 6, 7, "-", "--rpn", "@0", 16, 6, 5, "-"]
                    + ev(100, 10, "pb", 16383) + ev(100, 10, "noteon", 60, 100) + ev(100, 13, "pb", 16383) + ev(100, 13, "noteon", 64, 100), raw=False)
    head = dict(t.split("=", 1) for t in [l for l in out.splitlines() if l.startswith("MPE ")][1].split(" | ")[0].split()[1:])
    vs = {v["note"]: v for v in voices(out, 1)}
    check(head["lower"].startswith("7/") and head["upper"].startswith("5/"), "lower 7 and upper 5 member channels")
    check(float(vs["60"]["semi"].split("/")[1]) == 0.0 and float(vs["64"]["semi"].split("/")[1]) == 48.0,
          "ch10 (outside both zones: lower ch2-8, upper ch11-15) ignores its bend; ch13 (upper member) bends")

    print("== 6. a released note does not follow later member bends")
    _, out, _ = run(r, sine, ["--secs", "0.3", "--trace-mpe"] + ON + ev(0, 2, "pb", 12000) + ev(0, 2, "noteon", 60, 100)
                    + ev(2000, 2, "noteoff", 60) + ev(4000, 2, "pb", 2000), raw=False)
    v = [v for v in voices(out, 12) if v["note"] == "60"][0]
    check(abs(float(v["semi"].split("/")[1]) - bend_units(12000) * 48) < 1e-5, "keeps its bend")

    print("== 7. built-in preset \"MPE Expressive\"")
    _, out, code = run(r, base, ["--set", "mpe_enable", 1, "--set", "mpe_bend_range", 24, "--builtin", 5, "--dump-params"], raw=False)
    pv = dict(re.findall(r"^PARAM (\S+)=(\S+)$", out, re.M))
    check(code == 0 and "BUILTIN 5 MPE Expressive" in out, "loads as number 5")
    check(pv.get("mod_slot0_source") == "5" and pv.get("mod_slot0_dest") == "4" and abs(float(pv.get("mod_slot0_amount", 0)) - 0.8) < 1e-6
          and pv.get("mod_slot1_source") == "6" and pv.get("mod_slot1_dest") == "1" and abs(float(pv.get("mod_slot1_amount", 0)) - 0.5) < 1e-6,
          "slot 0: Note Pressure -> Master Volume +0.8; slot 1: Note Slide -> Filter Cutoff +0.5")
    check(pv.get("mpe_enable") == "1" and pv.get("mpe_bend_range") == "24", "the MPE settings stay as they were")
    levels = []
    for cp in (0, 127):
        x, _, _ = run(r, base, ["--secs", "0.3", "--set", "mpe_enable", 1, "--builtin", 5] + ev(0, 2, "cp", cp) + ev(0, 2, "noteon", 60, 100))
        levels.append(rms(x, 4410, 11025))
    check(abs(levels[0] / levels[1] - 0.2) <= 0.002, "pressure 0 / pressure 127 level: %.4f (0.2)" % (levels[0] / levels[1]))
    kept = os.path.join(work, "kept.rdhs")
    write_preset(kept, base, {"mpe_enable": 1, "mpe_bend_range": 24})
    _, out, _ = run(r, kept, ["--dump-params"], raw=False)
    pv = dict(re.findall(r"^PARAM (\S+)=(\S+)$", out, re.M))
    check(pv.get("mpe_enable") == "0" and pv.get("mpe_bend_range") == "48", "a preset file does not change the MPE settings")

    print("== 8. built-in preset numbers outside the list")
    for bad in ("6", "-1", "99"):
        _, out, code = run(r, base, ["--builtin", bad, "--dump-params"], raw=False)
        check(code != 0 and "PARAM" not in out, "--builtin %s: error, no output" % bad)

    print("== 9. no memory allocation in the audio processing from MPE")
    msgs = ON + ["--rpn", "@200", 2, 0, 24, 0, "--rpn", "@300", 1, 6, 7, "-"]
    for i in range(8):
        msgs += ev(1000 + 100 * i, 2 + i, "noteon", 50 + 3 * i, 100) + ev(2000 + 100 * i, 2 + i, "pb", 9000 + 500 * i) + ev(2000, 2 + i, "cp", 50)
    msgs += ev(8000, 1, "cc", 120, 0) + ev(10000, 1, "cc", 123, 0)
    msgs += ["--event", "%.9f" % ((30 * 512 + 1) / (SR * 1.0)), "mpe_enable", 0]
    _, out, code = run(r, sine, ["--secs", "1.0", "--count-alloc"] + msgs, raw=False)
    m = re.findall(r"ALLOC process_block=(\d+)", out)
    check(code == 0 and m and m[-1] == "0", "allocations in processBlock: %s" % (m[-1] if m else "?"))

    print("== 10. what still rings of a note silenced by its pressure is not heard in the next note of its voice")
    low = os.path.join(work, "low.rdhs")
    at, n = 8000, 11025
    slot = {"mod_slot0_enable": 1, "mod_slot0_source": 5, "mod_slot0_dest": 4, "mod_slot0_curve": 0, "mod_slot0_amount": 1.0}
    for cutoff, q, key in ((100, 8.0, 36), (200, 5.0, 48)):
        write_preset(low, base, dict(slot, waveType=0, noise_enable=0, fm_enable=0, osc2Enable=0, osc3Enable=0, unisonVoices=1, attack=0.005, decay=0.05,
                                     sustain=1.0, release=0.003, volume=0.7, filterCutoff=cutoff, filterResonance=q, filter_env_amount=0.0, pitchEnvAmount=0.0))
        loud = ev(40, 2, "cp", 127) + ev(100, 2, "noteon", key, 127) + ev(2600, 2, "cp", 0)
        others = [e for i in range(15) for e in ev(100, 4 + i % 13, "noteon", (24 + i) if i < 14 else 100, 1)]
        new = ev(at - 1, 3, "cp", 127) + ev(at, 3, "noteon", 72, 1)
        for name, first, rest in (("taken over by a 17th note", loud, others + new), ("ended, then the next note", loud + ev(at - 1300, 2, "noteoff", key), new)):
            (x, _, cx), (y, _, cy) = (run(r, low, ["--secs", repr((n + 0.5) / SR)] + ON + e + rest) for e in (first, []))
            left = [abs(p - v) for p, v in zip(x, y)] if cx == 0 and cy == 0 and len(x) == n and len(y) == n else []
            heard, silent, again = (max(left[a:b]) for a, b in ((0, 2600), (at - 400, at - 40), (at, n))) if left else (0.0, 1.0, 1.0)
            check(heard > 0.1 and silent < 1e-5 and again <= 1e-3, "%d Hz, Q %g, %s: %.1f dBFS (the note itself %.1f)" % (
                cutoff, q, name, 20 * math.log10(again + 1e-15), 20 * math.log10(heard + 1e-15)))

    print("RESULT:", "PASS" if not fails else "FAIL (%d)" % len(fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
