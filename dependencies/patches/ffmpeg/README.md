# FFmpegパッチ

対象はFFmpeg 9.0.2です。libkirinoはパッチを適用したFFmpegを共有ライブラリとしてビルドします。YADIFのVideoToolbox実装とMetalシェーダーはFFmpegに含まれます。ライセンスはLGPL-2.1-or-laterです。[ライセンス本文](COPYING.LGPLv2.1)

| パッチ（適用順） | 対象と動作 |
| --- | --- |
| [0001-yadif-videotoolbox-retain-command-objects](0001-yadif-videotoolbox-retain-command-objects.patch) | YADIFがMetalのコマンドバッファとコンピュートエンコーダーを保持し、コマンド完了後に解放します。 |
| [0002-yadif-metal-errors-and-coordinate-bounds](0002-yadif-metal-errors-and-coordinate-bounds.patch) | YADIFのMetal処理で発生したエラーを呼び出し元に返します。シェーダーの読み取り座標を、対象フィールドと同じパリティの行に収めます。 |
| [0003-mpegts-recognize-arib-superimpose](0003-mpegts-recognize-arib-superimpose.patch) | MPEG-TSのデータコンポーネント0x0008で、コンポーネントタグ0x30〜0x37を字幕、0x38〜0x3fを文字スーパーとして識別します。 |
| [0004-mpegts-stream-retirement](0004-mpegts-stream-retirement.patch) | 除去されたMPEG-TSストリームのPESとパーサーに残るデータを個別に排出します。圧縮データに容量上限を設け、打ち切り位置以降の入力を計数します。 |
| [0013-modified-source-notices](0013-modified-source-notices.patch) | 変更対象のFFmpegソースファイルに日付入りの変更告知を付けます。 |
各パッチのSHA-256は[依存ロック](../../lock.json)に記載しています。変更を配布する場合は、対象ファイルの著作権表示、LGPLの告知、日付入りの変更告知を保持してください。
