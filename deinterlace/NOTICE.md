<a name="kirinodeinterlace-provenance"></a>

# KirinoDeinterlaceの出自

C API、プロセッサ、公開API用アダプター、試験のソースは独自に実装し、MPL-2.0を適用しています。AppleのCoreVideoとCoreMedia、および別にビルドしたFFmpegライブラリを使います。これらのソースには、FFmpegのシェーダー、非公開ヘッダー、上流のアルゴリズムを別の言語に移した実装は含まれません。

バックエンドはFFmpeg 9.0.2のlibavfilterとlibavutilの公開APIを動的に呼び出します。使用するのは`buffer`、`send_field`または`send_frame`モードでの`yadif_videotoolbox`、`buffersink`、VideoToolboxのハードウェアデバイスおよびフレームコンテキストの公開APIです。フィルターのピクセル処理アルゴリズムとMetalシェーダーはLGPL-2.1-or-laterの依存ライブラリに含まれます。固定の構成ではGPL、nonfree、version3、外部ライブラリの自動検出を無効にしています。

ソースはFFmpegのタグ`n9.0.2`、リビジョン`946fcce07b6dcd0331c8cc609192aeff5e1924f8`に文書に記載したFFmpegのパッチ一式を適用したものです。上流の著作権表示にはPhilip LangdaleとAman Karmaniが含まれます。LGPLを適用する依存パッチの管理先は、独立した`dependencies/patches/ffmpeg/`です。適用と再現の手順、ソースのハッシュ、ビルド引数、更新基準は依存ライブラリの記録に残しています。この独立ターゲットにはlibkirinoのコアライブラリとSwiftプレーヤーをリンクしません。

このソースのチェックアウトで`scripts/dependencies.py`が生成するインストール先を使ってビルドするか、`KD_FFMPEG_PREFIX`で同等のFFmpeg共有ライブラリのインストール先を指定してください。対応するソース、ライセンス本文、構成と再ビルドの手順は、[依存ライブラリのロックファイル](../dependencies/lock.json)、[パッチの説明](../dependencies/patches/ffmpeg/README.md)、[依存ライブラリの告知](../dependencies/NOTICE.md)に記載しています。このビルドは非公開の開発用です。ストアその他の配布経路での互換性は実証していません。
