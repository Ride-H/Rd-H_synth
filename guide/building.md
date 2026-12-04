# ビルドガイド / Building

## 必要なもの

- macOS（Apple Silicon / Intel）
- CMake 3.22+
- Xcode Command Line Tools（`xcode-select --install`）
- JUCE 8 — **任意**。`/Applications/JUCE` にあればそれを使用、無ければ CMake が
  自動でフェッチします（初回のみダウンロード時間がかかります）。

## プラグイン（VST3 / AU / Standalone）

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target RdhSynth_All --parallel
```

生成物:

```
build/RdhSynth_artefacts/Release/
├── VST3/Rd-H Synth.vst3
├── AU/Rd-H Synth.component
└── Standalone/Rd-H Synth.app
```

手元で使う場合のインストール先（ユーザー単位）:

- VST3 → `~/Library/Audio/Plug-Ins/VST3/`
- AU → `~/Library/Audio/Plug-Ins/Components/`

> Release ページの zip は**未署名**です。Gatekeeper に止められた場合は
> 右クリック → 開く、または `xattr -d com.apple.quarantine <ファイル>`。

## ヘッドレスレンダラー（RdhRender）

GUI・DAW なしでプリセットを WAV に描画する検証ツール。CI のスモークテストにも使用。

```sh
cmake --build build --target RdhRender --parallel
./build/RdhRender_artefacts/Release/RdhRender <preset.rdhs> <out.wav> \
    [--note N] [--secs S] [--sr SR] [--vel V] [--poly P] [--bench] \
    [--preload <preset>] [--midload <preset>] [--dump-params] [--state-check] \
    [--raw-f32 <path>] [--notes N --stagger S [--hold H]] [--event <frac> <id> <value>] [--dump-voices] \
    [--midi <frac> noteon|noteoff <note> <vel>] [--midi <frac> cc <num> <value>] [--realtime] [--trace-stage]
./build/RdhRender_artefacts/Release/RdhRender --dump-dx7      # DX7 アルゴリズム表（接続・キャリア・フィードバックの入口と出口）を出力
./build/RdhRender_artefacts/Release/RdhRender --list-params   # 全パラメーターの ID・既定値・バージョンヒント
```

| オプション | 内容 |
|---|---|
| `--raw-f32 <path>` | 出力を float32（ステレオ・リトルエンディアン）でも書き出す（量子化なしの比較用） |
| `--notes N --stagger S [--hold H]` | 和音の代わりに N 個のノートを S 秒間隔で鳴らす（前の 16 音がまだ鳴っている間に 17 個目を鳴らすと、ボイスのスチールが起きる） |
| `--event <frac> <id> <value>` | 全長の frac（0 以上 1 未満）の位置を含むブロックの先頭で、パラメーター 1 つか `fmAlgoSchema`（`-` で削除）だけを変える（複数指定可。範囲外・未知の ID はエラー） |
| `--dump-voices` | 描画後に全ボイスの発音状態と、各 FM オペレーターのエンベロープの状態・オーバーサンプリング比・ノート番号を出力 |
| `--midi <frac> noteon\|noteoff <note> <vel>` / `--midi <frac> cc <num> <value>` | 全長の frac の位置（サンプル単位）に MIDI イベントを 1 つ送る（複数指定可・チャンネル 1）。`--notes` が無いときは既定の和音を鳴らさない |
| `--realtime` | リアルタイムのホストとして描画する。既定ではレンダラーは書き出し（非リアルタイム）として処理し、CPU 自動軽減は働かない。`--realtime` のときは擬似負荷を 0 から始め、機械自体の負荷は判定に入らない |
| `--trace-stage` | ブロックごとに CPU 自動軽減の状態（段・警告・過負荷・回復の停止・発音中のボイス数と上限）、各ボイスのオーバーサンプリング比とノート、始まった／終わったフェードを出力 |
| `--event <frac> simLoad <v>` / `simLoadByStage <v0,..,v4>` / `reprepare -` | `--event` の特別な ID。擬似負荷（窓ごとの負荷率を固定値に置き換える。段ごとの指定が優先）と、同じサンプルレートでの再準備。擬似負荷はレンダラーのビルドにだけある |
| `--state-check` | 状態を保存して新しいインスタンスに復元し、全パラメーターと集合の指定が一致するかを確認 |

出力に NaN / Inf が含まれる場合は終了コード 2 で失敗します。

例:

```sh
# 4-OP FM プリセットを 2 秒・4 和音で描画
./build/RdhRender_artefacts/Release/RdhRender \
    test_presets/test-4op-algo0-chain.rdhs out.wav --secs 2 --poly 4

# CPU ベンチ（リアルタイム比を表示・WAV は書かない）
./build/RdhRender_artefacts/Release/RdhRender \
    test_presets/test-4op-algo0-chain.rdhs /dev/null --secs 5 --poly 8 --bench
```

`test_presets/` に検証用プリセット（FM 4 アルゴリズム・フィードバック・DX7 集合（ループのアルゴリズム 4・6 を含む）・White/Pink/Brown）があります。

DX7 アルゴリズム集合の検証（32 アルゴリズム・標準ライブラリのみ・20〜30 秒）:

```sh
python3 test_presets/verify_dx7.py ./build/RdhRender_artefacts/Release/RdhRender
```

CPU 自動軽減の検証（擬似負荷・標準ライブラリのみ・数秒）と、判定・エンジンの単体テスト:

```sh
python3 test_presets/verify_autoreduce.py ./build/RdhRender_artefacts/Release/RdhRender
cmake --build build --target RdhAutoReduceTest RdhEngineTest --parallel
./build/RdhAutoReduceTest
./build/RdhEngineTest_artefacts/Release/RdhEngineTest
```

## CI と同じ検証をローカルで走らせる

```sh
cmake -S . -B build-ci -DCMAKE_BUILD_TYPE=Release
cmake --build build-ci --target RdhRender --parallel
./build-ci/RdhRender_artefacts/Release/RdhRender \
    test_presets/test-4op-algo0-chain.rdhs smoke.wav --secs 1 --poly 2
# smoke.wav が生成され、無音でなければ OK（CI は自動判定）
```
