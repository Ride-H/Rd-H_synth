#!/usr/bin/env python3
"""
発音中のアルゴリズム集合の切り替え(従来集合 ⇄ DX7 集合)を検証する。

    python3 test_presets/verify_switch.py <RdhRender のパス>

レンダラーの --event で集合(状態プロパティ fmAlgoSchema)だけを途中で切り替え、
FM 成分(FM を有効にした描画 − 無効にした描画)と、描画後の全ボイスの状態
(--dump-voices)で次を確かめる。標準ライブラリのみで動く。

  1. フェード中の再切り替え: 切り替え → 取り消し → 再び切り替え、のとき、最後の
     フェードは「その時点の音量」から始まり、決まった時間内に無音になる
  2. 取り消し: 切り替えてすぐ元に戻すと、音は止まらず、終了時に全ボイスが休止している
  3. 空きボイスへの発音: フェード中に解放されたボイスへ次のノートが割り当てられても、
     そのノートは新しい集合で鳴り続ける
  4. FM 無効中の切り替え: FM を無効にして切り替え → 離鍵 → 元の集合に戻す → FM を
     有効に戻しても、前のノートが鳴らない
"""
import array
import os
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from generate import DEFAULTS, TEST_BASE, fmt  # noqa: E402

FADE = 0.005


def params(extra=None):
    d = dict(DEFAULTS)
    d.update(TEST_BASE)
    d.update({"fm_enable": 1, "fm_output_level": 0.8, "fm_algorithm": 31})
    for n in range(1, 7):
        d.update({f"fm_op{n}_ratio": 1.0, f"fm_op{n}_sustain": 1.0, f"fm_op{n}_decay": 0.5, f"fm_op{n}_level": 0.0})
    d.update({"fm_op1_level": 0.4, "fm_op5_level": 0.3, "fm_op6_level": 0.3})
    d.update(extra or {})
    return d


class Renderer:
    def __init__(self, binary, workdir):
        self.binary, self.workdir, self.n = binary, workdir, 0

    def render(self, p, schema, args):
        self.n += 1
        pr = os.path.join(self.workdir, f"p{self.n}.rdhs")
        raw = pr + ".f32"
        root = '<Parameters rdh_version="2.0"' + (f' fmAlgoSchema="{schema}"' if schema else "") + ">"
        with open(pr, "w", encoding="utf-8") as f:
            f.write("\n".join(['<?xml version="1.0" encoding="UTF-8"?>', "", root]
                              + [f'  <PARAM id="{k}" value="{fmt(v)}"/>' for k, v in p.items()]
                              + ["</Parameters>"]) + "\n")
        r = subprocess.run([self.binary, pr, "/dev/null", "--raw-f32", raw, "--dump-voices"] + [str(a) for a in args],
                           capture_output=True, text=True)
        x = array.array("f")
        if os.path.exists(raw):
            with open(raw, "rb") as f:
                x.frombytes(f.read())
            if sys.byteorder != "little":
                x.byteswap()
        return list(x[0::2]), r.stdout, r.returncode

    def fm_part(self, extra, schema, args):
        """FM component (FM on minus FM off) and the voice dump of the FM-on render."""
        on, dump, code = self.render(params(extra), schema, args)
        off_p = dict(extra or {}); off_p["fm_enable"] = 0
        off, _, _ = self.render(params(off_p), schema, strip_fm_events(args))   # reference ignores fm_enable events
        return [p - q for p, q in zip(on, off)], dump, code


def strip_fm_events(args):
    out, i = [], 0
    while i < len(args):
        if args[i] == "--event" and args[i + 2] == "fm_enable":
            i += 4
            continue
        out.append(args[i])
        i += 1
    return out


def idle_problems(dump):
    bad = []
    for line in dump.splitlines():
        if not line.startswith("VOICE "):
            continue
        f = dict(tok.split("=", 1) for tok in line.split() if "=" in tok)
        if f.get("playing") != "0" or f.get("env") != "0" or set(f.get("adsr", "")) != {"I"} \
                or set(f.get("rl", "")) != {"I"} or f.get("switch") != "steady":
            bad.append(line)
    return bad


def peak(x, sr, t0, t1):
    a, b = int(t0 * sr), int(t1 * sr)
    return max((abs(v) for v in x[a:b]), default=0.0)


def rms(x, sr, t0, t1):
    seg = x[int(t0 * sr):int(t1 * sr)]
    return (sum(v * v for v in seg) / max(1, len(seg))) ** 0.5


def rms_periods(x, sr, t0, f, periods):
    """RMS over a whole number of periods (exact when sr / f is an integer)."""
    a = int(t0 * sr)
    n = int(round(periods * sr / f))
    seg = x[a:a + n]
    return (sum(v * v for v in seg) / max(1, len(seg))) ** 0.5


def ev(t, secs, pid, val):
    return ["--event", f"{t / secs:.9f}", pid, val]


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    failures = []
    with tempfile.TemporaryDirectory() as wd:
        r = Renderer(sys.argv[1], wd)
        sr, blk, secs = 88000, 64, 1.2           # long enough for every release to end
        bt = blk / sr
        tk = (int(0.2 * sr / blk) * blk + 1) / sr          # just after a block start
        base = ["--secs", secs, "--sr", sr, "--block", blk, "--note", 69]

        # 1. switch, cancel 3 blocks later, switch again 1 block later: the last fade starts from the
        #    current gain (about 0.71), so it ends about 3.6 ms later, before a fade from full gain would.
        fm, dump, code = r.fm_part(None, "v21", base + ev(tk, secs, "fmAlgoSchema", "-")
                                   + ev(tk + 3 * bt, secs, "fmAlgoSchema", "v21") + ev(tk + 4 * bt, secs, "fmAlgoSchema", "-"))
        t3 = tk + 4 * bt - 1 / sr
        mid, late = peak(fm, sr, t3 + 0.0015, t3 + 0.0020), peak(fm, sr, t3 + 0.0040, t3 + 0.0045)
        if code or not (mid > 1e-3 and late < 1e-6):
            failures.append(f"再切り替え: フェード途中 {mid:.2e}・4 ms 後 {late:.2e}(4 ms 後には無音のはず)")
        failures += [f"再切り替え後に休止していない: {b}" for b in idle_problems(dump)]

        # 2. switch and switch back one block later (cancel): the note keeps sounding; all idle at the end.
        fm, dump, code = r.fm_part(None, "v21", base + ev(tk, secs, "fmAlgoSchema", "-") + ev(tk + bt, secs, "fmAlgoSchema", "v21"))
        before = rms_periods(fm, sr, tk - 0.050, 440.0, 20)   # 20 periods = 4000 samples (45 ms) at 88 kHz, ends before the switch
        after = rms_periods(fm, sr, tk + 0.008, 440.0, 20)
        if code or not (before > 0.01 and abs(after - before) <= 0.002 * before):
            failures.append(f"取り消し: 切り替え前 {before:.4f}・後 {after:.4f}(元の音量に戻るはず)")
        failures += [f"取り消し後に休止していない: {b}" for b in idle_problems(dump)]

        # 3. note-on on a voice the synthesiser has just freed while it is fading out.
        sr3, blk3, secs3 = 44100, 512, 0.5
        sb = 20 * blk3
        rel = {"release": 0.001}
        rel.update({f"fm_op{n}_release": 0.001 for n in range(1, 7)})
        args3 = ["--secs", secs3, "--sr", sr3, "--block", blk3, "--note", 69, "--notes", 2,
                 "--stagger", f"{(sb + 110) / sr3:.9f}", "--hold", f"{(sb - 9) / sr3:.9f}"]
        fm, dump, code = r.fm_part(rel, "v21", args3 + ev((sb + 1) / sr3, secs3, "fmAlgoSchema", "-"))
        ref, _, _ = r.fm_part(rel, None, args3)               # same notes, original set from the start
        t2 = (sb + 110) / sr3
        got, want = rms(fm, sr3, t2 + FADE + 0.010, t2 + FADE + 0.030), rms(ref, sr3, t2 + FADE + 0.010, t2 + FADE + 0.030)
        if code or want <= 0 or got < 0.9 * want:
            failures.append(f"空きボイスへの発音: 2 音目の FM {got:.4f}(基準 {want:.4f} の 90% 以上のはず)")
        failures += [f"空きボイスへの発音の後に休止していない: {b}" for b in idle_problems(dump)]

        # 4. FM off, switch, key up, switch back while off, FM on: nothing of the old note may sound.
        off_t = 0.6 * secs
        for final in ("v21", None):
            evs = ev(0.15, secs, "fm_enable", "0") + ev(0.2, secs, "fmAlgoSchema", "-")
            if final:
                evs += ev(off_t + 0.05, secs, "fmAlgoSchema", final)
            evs += ev(off_t + 0.1, secs, "fm_enable", "1")
            fm, dump, code = r.fm_part(None, "v21", base + evs)
            tail = peak(fm, sr, off_t + 0.1, secs)
            if code or tail > 1e-6:
                failures.append(f"FM 無効中の切り替え({'DX7' if final else '従来'}集合で終了): FM 有効化後に {tail:.2e}")
            failures += [f"FM 無効中の切り替えの後に休止していない: {b}" for b in idle_problems(dump)]

        print(f"renders: {r.n}")
    for m in failures:
        print("FAIL", m)
    print("RESULT:", "PASS" if not failures else f"FAIL ({len(failures)})")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
