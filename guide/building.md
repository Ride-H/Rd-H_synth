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
    [--midi <frac> noteon|noteoff <note> <vel>] [--midi <frac> cc <num> <value>] [--realtime] [--trace-stage] \
    [--midi2 <pos> <ch> <kind> <a> <b>] [--rpn|--nrpn <pos> <ch> <number> <msb> <lsb|->] [--pb-sweep <every> <first-ch> <last-ch>] \
    [--set <id> <value>] [--builtin <n>] [--trace-mpe] [--force-segments] [--count-alloc] [--trace-builtin] \
    [--midbuiltin <n>] [--midstate <file>] [--midaimatch <7 values>] [--midload-split <preset> <ms>] \
    [--load-during-read <preset> <ms>] [--load-begin-only <preset> [--load-end-at <ms>]] [--test-load-at <ms>] [--prepare-at <ms>] \
    [--trace-fade] [--fade-gain-off] [--fade-gain-f32 <file>] [--trace-voice-params] [--noise-seed <n>] \
    [--ramp <id> <from> <to> <t0> <t1>] [--block-pattern <n,n,...>] [--trace-ramp] [--trace-release] [--trace-lfo-filter]
./build/RdhRender_artefacts/Release/RdhRender --dump-dx7      # DX7 アルゴリズム表（接続・キャリア・フィードバックの入口と出口）を出力
./build/RdhRender_artefacts/Release/RdhRender --list-params   # 全パラメーターの ID・既定値・バージョンヒント、選択肢の名前、MPE 対応の名乗り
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
| `--event <frac> simLoad <v>` / `simLoadByStage <v0,..,v4>` / `reprepare -` / `reprepare <rate>:<block>` | `--event` の特別な ID。擬似負荷（窓ごとの負荷率を固定値に置き換える。段ごとの指定が優先）と、同じサンプルレートとブロック長での再準備、別のサンプルレートかブロック長での再準備（書き出すファイルと 1 回に描く長さは変わらない）。擬似負荷はレンダラーのビルドにだけある |
| `--state-check` | 状態を保存して新しいインスタンスに復元し、全パラメーターと集合の指定が一致するかを確認 |
| `--midi2 <pos> <ch> noteon\|noteoff\|cc\|pb\|cp\|pat <a> <b>` | チャンネル（1〜16）付きの MIDI イベント（複数指定可）。`<pos>` は `@<サンプル番号>` か全長の割合。`pb` は 14 bit（0〜16383・`<b>` は無視）、`cp` はチャンネルプレッシャー、`pat` はポリフォニックアフタータッチ（ノート・値）。範囲外はエラー。同じ位置のイベントは指定した順に送る |
| `--rpn <pos> <ch> <number> <msb> <lsb\|->` / `--nrpn …` | RPN / NRPN（CC101/100 または CC99/98 で番号を選び、CC6 = MSB、`-` でなければ CC38 = LSB）。例: `--rpn @0 2 0 12 -`（メンバーのベンドの幅 12 半音）、`--rpn @0 1 6 7 -`（MCM: lower 7 本） |
| `--pb-sweep <every> <first-ch> <last-ch>` | 指定したチャンネルすべてに `<every>` サンプルごとのピッチベンドを、ブロックごとに作って送る（密なベンドの負荷の計測用） |
| `--set <id> <value>` | プリセットのファイルを読んだ後に、パラメーターを 1 つ直接決める（複数指定可。範囲外・数でない値はエラー） |
| `--builtin <n>` | ファイルと `--set` の後に、内蔵プリセット n を読む（FACTORY と同じ。名前を出力。範囲外はエラーで止まり何も出力しない） |
| `--dump-params` | 読み込み（ファイル → `--set` → `--builtin`）の後、互換性と内蔵プリセットに関わる ID（MPE の設定と Mod Matrix の 80 項目を含む）を出力して終わる |
| `--trace-mpe` | ブロックごとに MPE の状態（オン・オフ、ゾーンと幅、チャンネルの表、各ボイスのチャンネル・ベンド・Note Pressure・Note Slide・ノートの利得）を出力（テスト用のビルド） |
| `--force-segments` | ベンドが一定でも全ボイスを 16 サンプルの区間で描く（区間の経路のビット一致の確認用。テスト用のビルド） |
| `--count-alloc` | オーディオ処理（processBlock）の中のメモリ確保の回数を出力（テスト用のビルド） |
| `--trace-builtin` | `--builtin` が書いたパラメーターを順に出力（テスト用のビルド） |
| `--midbuiltin <n>` / `--midstate <file>` / `--midaimatch <波形> <カットオフ> <レゾナンス> <A> <D> <S> <R>` | 全長の 30% の位置から始まるブロックで、内蔵プリセット n の読み込み（FACTORY と同じ経路）・ファイルをホストの状態として読み込み（MPE の設定は状態のものになる）・AI MATCH の APPLY と同じ 7 個の書き込みを行う（`--midload` と違い 80% の読み直しはしない。テスト用のビルド） |
| `--midload-split <preset> <ms>` / `--load-during-read <preset> <ms>` / `--load-begin-only <preset> [--load-end-at <ms>]` | 読み込みを途中の状態で止める試験: 半分を書いて <ms> 後に残りを書いて終える・パラメーターの読み取りの途中で読み込みを始めて全部書き <ms> 後に終える・始めて書いたまま終えない（テスト用のビルド） |
| `--test-load-at <ms>` / `--prepare-at <ms>` | 上の試験の読み込みを始める位置を 30% から <ms> ずらす・30% から <ms> 後に prepareToPlay を呼び直す（テスト用のビルド） |
| `--trace-fade` | ブロックごとに、発音中のプリセットの切替の状態（下げ中・保持・上げ中、読み込み中の数と世代、確定したか）と、読み込みにかかった時間を出力（テスト用のビルド） |
| `--fade-gain-off` / `--fade-gain-f32 <file>` | 切替の下げ・上げのゲインを計算するが掛けない・サンプルごとのゲインを float32 で書き出す（テスト用のビルド） |
| `--trace-voice-params` | 描画後に各ボイスの設定（波形・アンプエンベロープ・フィルター係数・FM・ノイズ）を出力（テスト用のビルド） |
| `--noise-seed <n>` | ボイス i のノイズの乱数の種を n + i に固定する（ノイズを含む描画の比較用。テスト用のビルド） |
| `--ramp <id> <from> <to> <t0> <t1>` | <t0> 秒から <t1> 秒まで、ブロックの頭ごとにパラメーターを <from> から <to> への直線の値にする（<t1> の後に最後の値を 1 回。複数指定可。オートメーションの追従の検査用。テスト用のビルド） |
| `--block-pattern <n,n,...>` | ブロックの長さを列の順に繰り返す（1〜8192。いちばん長い値で準備する。テスト用のビルド） |
| `--trace-ramp` | ブロックごとに、パラメーターの変更の移しの状態（音量・従来の経路のフィルター・各ボイスの補正とフィルターの移し。FM とノイズの値の動きは含まない）を出力（テスト用のビルド） |
| `--trace-release` | ブロックごとに、各ボイスのエンベロープの段・値・離鍵の時の値・リリースの率と、ブロックの中の離鍵を出力（エンベロープのリリースの検査用。テスト用のビルド） |
| `--trace-lfo-filter` | ブロックごとに、LFO でフィルターを動かすかを決める入力（LFO の状態・全スロット・インスタンスの源・カットオフとレゾナンス）と、各ボイスが LFO かフィルターエンベロープでフィルターを動かす処理に入る・出ること（`LFE`。`start`・`enter`・`exit` は LFO、`fstart`・`fenter`・`fexit` はエンベロープ、`fhold` は鳴っている途中で量が 0 から動いた所、`hsvf`・`hdf1` はその間に状態変数フィルターへ替えた所と直接形 I へ戻した所）・ブロックの境のつなぎ・16 サンプルごとに先に求めた点のカットオフとレゾナンス（`LFG`。入ったとき・速さが変わったときと、フィルターエンベロープの動き出しと速い段の間はその時点の値）・中間点の係数（`LFM`）・ノートの開始で合わせた基のカットオフ（`LFN`）・ボイスの終わりで戻したフィルターエンベロープ（`LFX`）を出力（フィルターを動かす処理の検査用。テスト用のビルド） |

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

MPE の検証（標準ライブラリのみ・数秒）、極端なピッチで出力が有界であることの検証、発音中のプリセットの切替の検証、
発音中のパラメーターの変更の検証、エンベロープのリリースの検証、LFO でフィルターを動かしたときの段差の音の検証、
フィルターエンベロープの弾き始めと離鍵の検証、
ベンドの平滑化と OSC の位相とエンベロープと LFO でフィルターを動かすときのフィルターの単体テスト:

```sh
python3 test_presets/verify_mpe.py ./build/RdhRender_artefacts/Release/RdhRender
python3 test_presets/verify_osc_range.py ./build/RdhRender_artefacts/Release/RdhRender
python3 test_presets/verify_preset_switch.py ./build/RdhRender_artefacts/Release/RdhRender
python3 test_presets/verify_param_click.py ./build/RdhRender_artefacts/Release/RdhRender
python3 test_presets/verify_release.py ./build/RdhRender_artefacts/Release/RdhRender
python3 test_presets/verify_lfo_filter.py ./build/RdhRender_artefacts/Release/RdhRender
python3 test_presets/verify_filter_env.py ./build/RdhRender_artefacts/Release/RdhRender
cmake --build build --target RdhMpeTest RdhEnvelopeTest RdhLfoFilterTest --parallel
./build/RdhMpeTest_artefacts/Release/RdhMpeTest
./build/RdhEnvelopeTest_artefacts/Release/RdhEnvelopeTest
./build/RdhLfoFilterTest_artefacts/Release/RdhLfoFilterTest
```

## CI と同じ検証をローカルで走らせる

```sh
cmake -S . -B build-ci -DCMAKE_BUILD_TYPE=Release
cmake --build build-ci --target RdhRender --parallel
./build-ci/RdhRender_artefacts/Release/RdhRender \
    test_presets/test-4op-algo0-chain.rdhs smoke.wav --secs 1 --poly 2
# smoke.wav が生成され、無音でなければ OK（CI は自動判定）
```
