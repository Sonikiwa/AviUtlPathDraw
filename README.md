# AviUtlPathDraw（Path Draw）

線やベジェ曲線を編集中の映像に重ねるプラグインです。このリリースは試用版です。

- [AviUtl 1.x 版](https://github.com/Sonikiwa/AviUtlPathDraw/releases/download/v0.2.0-preview.1/AviUtlPathDraw.zip)
- [AviUtl2 版](https://github.com/Sonikiwa/AviUtlPathDraw/releases/download/v0.2.0-preview.1/AviUtlPathDraw2.zip)

## AviUtl 1.x

AviUtl 1.10 と日本語版拡張編集 0.92 で検証しました。ZIP 内の `Plugins` と `script` を AviUtl 本体のフォルダーにコピーします。拡張編集付属の `lua51.dll` を使います。

1. AviUtl の「フィルタ」で **Path Draw** を有効にし、「設定 → Path Draw の設定」を開きます。
2. **Show Canvas** と **Layer Object Only** をオンにします。キャンバスで点をクリックして追加し、ドラッグして調整します。
3. キャンバスの「ファイル → レイヤー用データ ID をコピー」を選びます。
4. 拡張編集の置きたいレイヤーに「メディアオブジェクトの追加 → カスタムオブジェクト」を追加します。種類を **PathDraw Canvas** に切り替え、**Data ID** に番号を入れます。開始位置と長さはタイムラインで調整します。

キャンバスの「ファイル」から編集点と描画設定を `.pdpath` に保存・読込できます。`.aup` は Data ID で本体フォルダーの `path_draw_save.dat` を参照します。別環境へ持ち出す場合は `.pdpath` も保存し、取り込み後にオブジェクトの Data ID を合わせてください。

## AviUtl2

AviUtl ExEdit2 2.1.21a（64bit）で検証しました。ZIP 内の `Plugin` と `Script` を AviUtl2 のデータフォルダー（通常は `C:\ProgramData\aviutl2`、ポータブル構成では本体と同じ場所の `data`）にコピーします。

「編集 → プラグイン → Path Draw 2」から新規曲線または `.pdpath` を選び、レイヤー・開始フレーム・長さを指定します。同じレイヤーの既存オブジェクトと重なる場合は配置を中止します。編集点と描画設定は `.aup2` に保存されます。取り込みはパス128本、編集点1,024個までです。

## ビルドとライセンス

Visual Studio の C++ と CMake を使います。サブモジュールを含めてクローンしてください。

```powershell
git clone --recurse-submodules https://github.com/Sonikiwa/AviUtlPathDraw.git
cd AviUtlPathDraw
cmake -S . -B build32 -A Win32
cmake --build build32 --config Release
cmake -S aviutl2 -B build64 -A x64
cmake --build build64 --config Release
```

自作コードは MIT です。SDK と描画ライブラリの著作権表示は [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) を参照してください。

[作者のツール一覧](https://sonikiwa.netlify.app/tools.html)
