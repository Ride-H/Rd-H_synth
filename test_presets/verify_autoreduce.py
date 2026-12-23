#!/usr/bin/env python3
"""
CPU 自動軽減(CPU Auto Reduce)を検証する。

    python3 test_presets/verify_autoreduce.py <RdhRender のパス>

レンダラーの擬似負荷(--event <位置> simLoad <値>。テスト用ビルドのみ)で、
処理時間の実測の代わりに決まった負荷率を与える。実行する機械の速さに依らず、
結果は毎回同じになる。--trace-stage の出力(ブロックごとの軽減段・各ボイスの
OS 比・フェード)と、float32 の生出力で次を確かめる。標準ライブラリのみで動く。

  1. 過負荷が続くと 10 窓ごとに 1 段進む: OS 比を先に下げ(4 → 2 → 1)、その後に
     同時発音数(16 → 12 → 8)。そのサンプルレートで効果の無い段は飛ばす
  2. 書き出し(レンダラーの既定。--realtime なし)では、計測も軽減もしない
  3. 無効のとき、または有効でも負荷が閾値未満のとき、出力は通常の描画と
     float32 で一致する
  4. 同時発音数を下げると、古いノートから 5 ms のフェードで止まる
  5. 負荷が下がると、低負荷が 5 秒続くごとに 1 段戻る
  6. 同時発音数を下げているあいだの新しいノート: 最も古いノートを 5 ms でフェード
     させ、新しいノートは空いているボイスで鳴らす
  7. オフにすると段 0 に戻る。過負荷のままオンにすると、数え直して 10 窓後に進む
  8. 戻した直後に再び重くなると待ち時間が 5 → 10 → 20 秒と延び、3 回目で自動の
     回復を止める
  9. 同じサンプルレートで準備し直すと段 0 に戻り、全ボイスの OS 比が元に戻る
 10. 軽減していないとき(16 声)に 17 音目から先のノートが使うボイス: 同じ高さの音、
     離した音、ペダルだけで伸びている音、最も古い音の順(最も低い音と最も高い音は
     残す)。processBlock の中でメモリを確保しない
"""
import hashlib
import math
import os
import re
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
CHAIN = os.path.join(HERE, "test-4op-algo0-chain.rdhs")
LOOP = os.path.join(HERE, "test-dx7-algo4-loop.rdhs")


def run(r, preset, args):
    """(float32 の生出力の md5, stdout, 終了コード)"""
    fd, raw = tempfile.mkstemp(suffix=".f32")
    os.close(fd)
    p = subprocess.run([r, preset, os.devnull, "--raw-f32", raw] + [str(a) for a in args],
                       capture_output=True, text=True)
    with open(raw, "rb") as f:
        digest = hashlib.md5(f.read()).hexdigest()
    os.remove(raw)
    return digest, p.stdout + p.stderr, p.returncode


def traces(out):
    rows = []
    for line in out.splitlines():
        if not line.startswith("TRACE "):
            continue
        d = {"fades": []}
        for tok in line.split()[1:]:
            k, _, v = tok.partition("=")
            if k in ("fadestart", "fadeend"):
                voice, _, off = v.partition("@")
                d["fades"].append((k, int(voice[1:]), int(off)))
            elif k in ("os", "notes"):
                d[k] = v
            else:
                d[k] = int(v)
        rows.append(d)
    return rows


def stage_changes(rows):
    out, prev = [], None
    for x in rows:
        if x["stage"] != prev:
            out.append((x["b"], x["stage"]))
            prev = x["stage"]
    return out


def at(sample, total):
    """--event / --midi の位置(floor(位置 × 全長) = sample)"""
    return f"{(sample + 0.5) / total:.12f}"


def on(load=None):
    """有効化 + 実時間 + 擬似負荷"""
    a = ["--realtime", "--event", "0", "perf_auto_reduce", "1"]
    if load is not None:
        a += ["--event", "0", "simLoad", load]
    return a


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    r = sys.argv[1]
    failures = []

    def check(ok, msg):
        print(("  ok   " if ok else "  FAIL ") + msg)
        if not ok:
            failures.append(msg)

    # 1. 段の進み方(1 音・ブロック 512 = 1 窓)。k 段目はブロック 10k から。
    expected = {44100: [(0, 0), (10, 1), (20, 2), (30, 3), (40, 4)],
                96000: [(0, 0), (10, 2), (20, 3), (30, 4)],
                192000: [(0, 0), (10, 3), (20, 4)]}
    for sr, want in expected.items():
        _, out, code = run(r, CHAIN, ["--secs", 1, "--sr", sr, "--trace-stage"] + on(0.9))
        rows = traces(out)
        got = stage_changes(rows)
        check(code == 0 and got == want, f"{sr} Hz: 段の変化 {got}")
        natural = 4 if sr <= 50000 else 2 if sr <= 100000 else 1
        ratio = {0: natural, 1: min(natural, 2)}
        bad = [x["b"] for x in rows if x["os"] != str(ratio.get(x["stage"], 1)) * 16]
        check(not bad, f"{sr} Hz: 全ボイスの OS 比が段に従う")

    # 2. 書き出し(--realtime なし)では何もしない。
    _, out, code = run(r, CHAIN, ["--secs", 1, "--trace-stage", "--event", "0", "perf_auto_reduce", "1",
                                  "--event", "0", "simLoad", 0.9])
    rows = traces(out)
    check(code == 0 and rows and all(x["stage"] == 0 and not x["warn"] and not x["events"] for x in rows),
          "書き出し: 段 0・警告なし・過負荷イベントなし")

    # 3. 無効、または閾値未満なら通常の描画と float32 で一致。
    for preset, extra in ((CHAIN, ["--poly", 3]), (LOOP, ["--poly", 2])):
        name = os.path.basename(preset)
        plain, _, c0 = run(r, preset, ["--secs", 1] + extra)
        for label, args in (("無効 + 過負荷", ["--realtime", "--event", "0", "simLoad", 0.9]),
                            ("有効 + 負荷 0.6", on(0.6)),
                            ("有効 + 書き出し", ["--event", "0", "perf_auto_reduce", "1"])):
            d, _, c = run(r, preset, ["--secs", 1] + extra + args)
            check(c0 == 0 and c == 0 and d == plain, f"{name} {label}: 通常の描画と一致")

    # 4. 16 音を押さえたまま: 段 3(上限 12)で 0〜3、段 4(上限 8)で 4〜7 番のボイスが
    #    5 ms(221 サンプル)でフェードして止まる。
    _, out, code = run(r, CHAIN, ["--secs", 1, "--trace-stage", "--notes", 16, "--stagger", 0.005,
                                  "--hold", 3] + on(0.9))
    fades = {x["b"]: sorted(x["fades"]) for x in traces(out) if x["fades"]}
    want30 = sorted([("fadeend", v, 221) for v in range(4)] + [("fadestart", v, 0) for v in range(4)])
    want41 = sorted([("fadeend", v, 221) for v in range(4, 8)] + [("fadestart", v, 0) for v in range(4, 8)])
    check(code == 0 and fades.get(30) == want30 and fades.get(41) == want41 and set(fades) == {30, 41},
          "同時発音数を下げると古いノートから 5 ms のフェードで止まる")

    # 5. 回復(192 kHz: 段 0 → 3 → 4、負荷 0.3 にした後、5 秒 = 1875 窓ごとに 4 → 3 → 0)。
    sr, secs = 192000, 11.5
    total = int(sr * secs)
    per = math.ceil(5 * sr / 512)
    pos = f"{(30 * 512 + 0.5) / total:.12f}"
    _, out, code = run(r, CHAIN, ["--secs", secs, "--sr", sr, "--trace-stage", "--notes", 1, "--stagger", 0,
                                  "--hold", 0.5] + on(0.9) + ["--event", pos, "simLoad", 0.3])
    want = [(0, 0), (10, 3), (20, 4), (30 + per, 3), (30 + 2 * per, 0)]
    check(code == 0 and stage_changes(traces(out)) == want, f"回復: {stage_changes(traces(out))}")

    # 以降は 44.1 kHz・ブロック 512(1 窓 = 1 ブロック)。
    total = 44100

    # 6. 段 4(上限 8)に留め、8 音の後に 9 音目(サンプル 25000 = ブロック 48 の 424 サンプル目)。
    args = ["--secs", 1, "--trace-stage", "--realtime", "--event", "0", "perf_auto_reduce", "1",
            "--event", "0", "simLoadByStage", "0.9,0.9,0.9,0.9,0.3"]
    for i in range(8):
        args += ["--midi", at(i * 221, total), "noteon", 60 + 3 * i, 100]
    args += ["--midi", at(25000, total), "noteon", 100, 100]
    _, out, code = run(r, CHAIN, args)
    b48 = next((x for x in traces(out) if x["b"] == 48), {})
    starts = [(v, off) for k, v, off in b48.get("fades", []) if k == "fadestart"]
    notes = b48.get("notes", "").split(",")
    check(code == 0 and starts == [(0, 424)] and len(notes) > 8 and notes[8] == "100",
          "上限 8 で 9 音目: ボイス 0 がフェードし、新しいノートはボイス 8")

    # 7. オフ(ブロック 25)と、過負荷のままのオン(ブロック 20)。
    _, out, code = run(r, CHAIN, ["--secs", 1, "--trace-stage"] + on(0.9)
                       + ["--event", at(25 * 512, total), "perf_auto_reduce", "0"])
    got = stage_changes(traces(out))
    check(code == 0 and got == [(0, 0), (10, 1), (20, 2), (25, 0)], f"オフにすると段 0: {got}")
    _, out, code = run(r, CHAIN, ["--secs", 1, "--trace-stage", "--realtime", "--event", "0", "simLoad", 0.9,
                                  "--event", at(20 * 512, total), "perf_auto_reduce", "1"])
    got = stage_changes(traces(out))
    check(code == 0 and got == [(0, 0), (30, 1), (40, 2), (50, 3), (60, 4)], f"過負荷のままオン: {got}")

    # 8. 往復の抑止(段 0 で負荷 0.85、段 1 で 0.45)。待ち時間 5 / 10 / 20 秒 = 431 / 862 / 1723 窓。
    secs = 3556 * 512 / total
    _, out, code = run(r, CHAIN, ["--secs", f"{secs:.6f}", "--trace-stage", "--notes", 1, "--stagger", 0,
                                  "--hold", 0.5, "--realtime", "--event", "0", "perf_auto_reduce", "1",
                                  "--event", "0", "simLoadByStage", "0.85,0.45,0.45,0.45,0.45"])
    rows = traces(out)
    got = stage_changes(rows)
    stopped = next((x["b"] for x in rows if x["stopped"]), None)
    check(code == 0 and got == [(0, 0), (10, 1), (441, 0), (451, 1), (1313, 0), (1323, 1), (3046, 0), (3056, 1)]
          and stopped == 3055, f"往復の抑止: {got}・回復の停止はブロック {stopped} から")

    # 9. 段 2 の途中(ブロック 25)で同じサンプルレートの再準備。
    _, out, code = run(r, CHAIN, ["--secs", 1, "--trace-stage"] + on(0.9)
                       + ["--event", at(25 * 512, total), "reprepare", "-"])
    b25 = next((x for x in traces(out) if x["b"] == 25), {})
    check(code == 0 and b25.get("stage") == 0 and b25.get("os") == "4" * 16, "再準備で段 0・全ボイスの OS 比が 4")

    # 10. ボイス 0 が最も高い音、1 が最も低い音、2〜15 がその間を下から順に。5 ブロックごとに 1 音ずつ足す。
    def block(b):
        return "@%d" % (b * 512)
    args = ["--secs", 1, "--trace-stage", "--count-alloc"]
    for i, note in enumerate([85, 40] + [43 + 3 * k for k in range(14)]):
        args += ["--midi2", "@%d" % (i * 16), 1, "noteon", note, 100]
    # (ブロック, その前に送る物, チャンネル, ノート, 使うボイス, 理由)
    steps = [(10, [], 1, 62, 2, "最も古い音(最も高い音と最も低い音は残す)"),
             (15, [], 2, 55, 6, "同じ高さの音(別のチャンネル)"),
             (20, [(18, "noteoff", 70, 0), (19, "cc", 64, 127), (19, "noteoff", 49, 0)], 1, 65, 11, "離した音(ペダルで伸びている、もっと古い音より先)"),
             (25, [], 1, 68, 4, "ペダルだけで伸びている音"),
             (30, [(28, "cc", 64, 0), (29, "noteoff", 40, 0)], 1, 71, 1, "離した音(最も低い音でも)"),
             (35, [], 1, 74, 5, "最も古い音(次に低い音は残す)")]
    for b, before, channel, note, _, _ in steps:
        for at_block, *message in before:
            args += ["--midi2", block(at_block), 1] + message
        args += ["--midi2", block(b), channel, "noteon", note, 100]
    _, out, code = run(r, CHAIN, args)
    rows = {x["b"]: x.get("notes", "").split(",") for x in traces(out)}
    for b, _, _, note, voice, label in steps:
        got = [i for i, n in enumerate(rows.get(b, [])) if n == str(note)]
        check(code == 0 and got == [voice], f"16 声の後のノート {note}: {label} = ボイス {voice}(実際 {got})")
    m = re.search(r"ALLOC process_block=(\d+)", out)
    check(m and m.group(1) == "0", f"16 声を超えるノートで processBlock の中の確保が {m.group(1) if m else '?'} 回")

    print("RESULT:", "PASS" if not failures else f"FAIL ({len(failures)})")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
