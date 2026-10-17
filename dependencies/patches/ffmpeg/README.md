# FFmpegパッチ

対象はFFmpeg 8.0.1です。libkirinoはパッチを適用したFFmpegを共有ライブラリとしてビルドします。YADIFのVideoToolbox実装とMetalシェーダーはFFmpegに含まれます。ライセンスはLGPL-2.1-or-laterです。対象ファイルの著作権表示とライセンス告知を保持します。[ライセンス本文](COPYING.LGPLv2.1)

| パッチ（適用順） | 対象と動作 |
| --- | --- |
| [0001-yadif-videotoolbox-retain-command-objects](0001-yadif-videotoolbox-retain-command-objects.patch) | YADIFがMetalのコマンドバッファとコンピュートエンコーダーを保持し、コマンド完了後に解放します。 |
| [0013-modified-source-notices](0013-modified-source-notices.patch) | 変更対象のFFmpegソースファイルに日付入りの変更告知を付けます。 |
各パッチのSHA-256は[依存ロック](../../lock.json)に記載しています。変更を配布する場合は、対象ファイルの著作権表示、LGPLの告知、日付入りの変更告知を保持してください。
