# MovPlay

Windows 純正の「メディア プレーヤー」で、そのままでは開けない動画（ProRes 4444 の透過 MOV、MXF、FLV など）を再生できるようにする小さな補助ツールです。
エクスプローラーのサムネイルも表示します。透過のある動画は、市松模様の背景で透けて見えます。

- 純正プレーヤーの見た目と操作のまま使えます
- 必要な FFmpeg（LGPL の最小構成）を同梱しています。ほかのソフトのインストールは要りません
- 常駐しません。一時ファイルは最終利用から 2 日で自動削除します
- 色は元の動画から変えません

## ダウンロード

[Releases](../../releases/latest) から `MovPlaySetup.exe` をダウンロードしてください。

各版の SHA-256（ファイルが本物か確かめる番号）は Release のページに載せています。

PowerShell で確かめる場合:

```powershell
Get-FileHash .\MovPlaySetup.exe -Algorithm SHA256
```

## 入れ方

1. `MovPlaySetup.exe` を開き、「インストール」を押します。
2. 本体と FFmpeg は `%LOCALAPPDATA%\MovPlay` に保存されます（ユーザーごと）。
3. PC 内の配信を受け取る許可がない場合だけ、管理者の確認が出ます。許可しなくても、MP4 に変換してから再生する方法で使えます。
4. 「完了後に MOV の既定アプリ設定を開く」にチェックを入れると、既定のアプリの設定画面が開きます。

署名のない exe なので、初回は Windows の SmartScreen が警告を出すことがあります。

## 使い方

- エクスプローラーで動画をダブルクリック、または右クリック →「メディア プレーヤーで再生」。
- ダブルクリックで別のアプリが開く場合は「プログラムから開く」→「メディア プレーヤー」→「常に使う」。
- 複数選択すると名前順にまとめて渡します。
- 元の場所にない動画は、同じ名前のファイルを探して開きます。

## 消し方

`MovPlaySetup.exe` をもう一度開いて「アンインストール」を押します。

## 対応形式

mov / mxf / mkv / webm / avi / flv / m2ts / mts / ts / mpg / mpeg / vob / ogv / 3gp / m4v / wmv / dv / gif

## 動作環境

- Windows 10 / 11（64 ビット・32 ビット）
- NVIDIA / AMD の GPU があれば、変換に GPU を使います（なくても Windows 標準の機能で動きます）

## ソースからビルドする

`main` に送るたびに、GitHub Actions が 64 / 32 ビット版とインストーラーを自動でビルドします（[Actions](../../actions) の「MovPlaySetup」からダウンロードできます）。`v` で始まるタグを送ると、できた `MovPlaySetup.exe` をそのタグの Release に載せます。FFmpeg は確かめ済みのもの（Release「deps-ffmpeg-8.1.1」）を使います。

手元でビルドする場合:

| 場所 | 中身 |
|---|---|
| `src/MovPlay.cpp`, `src/Inproc.h` | 本体（再生・合成・配信） |
| `src/MovPlayThumb.cpp` | エクスプローラーのサムネイル |
| `src/Setup.cs` | インストーラー |
| `MovPlay.ps1` | 登録と削除の処理 |
| `src/build-ffmpeg.sh`, `src/build-vpx.sh` | 同梱 FFmpeg / libvpx のビルド（MSYS2） |

1. MSYS2 UCRT64 で `src/build-vpx.sh`、続けて `src/build-ffmpeg.sh <ffmpeg-8.1.1.tar.xz> <出力先>` を実行し、出力をリポジトリ直下の `ffmpeg/` に置きます。
2. Visual Studio Build Tools（C++）を入れて `src/build.bat` を実行します。32 ビット版は `src/build-x86.bat`。
3. `dist/MovPlaySetup.exe` ができます。

## 改造と配布について

ソースは公開しているので、自由に改造して使ってください。

- 改造したものを配布するのは大丈夫です。
- ここで配っている `MovPlaySetup.exe` を、そのまま別の場所で配るのはやめてね。紹介するときは、このページのリンクを貼ってもらえるとうれしいです。

## ライセンス

- 同梱の FFmpeg 8.1.1 は LGPL 2.1 以降です。ソース: https://ffmpeg.org/releases/ffmpeg-8.1.1.tar.xz 。設定は [LICENSES/FFMPEG-LICENSE.txt](LICENSES/FFMPEG-LICENSE.txt) にあります。
- 同梱の libvpx は BSD-3-Clause（[LICENSES/VPX-LICENSE.txt](LICENSES/VPX-LICENSE.txt)）、dav1d は BSD-2-Clause、zlib は zlib ライセンスです。
- インストーラーの展開には 7-Zip LZMA SDK（パブリックドメイン）を使っています（[LICENSES/LZMA-SDK.txt](LICENSES/LZMA-SDK.txt)）。
- MovPlay 本体の扱いは、上の「改造と配布について」のとおりです。改造版を配布するときも、同梱の FFmpeg などは上のそれぞれのライセンスに従ってください。
