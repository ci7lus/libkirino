# FFmpegパッチ

対象はFFmpeg 9.0.2です。libkirinoはパッチを適用したFFmpegを共有ライブラリとしてビルドします。YADIFのVideoToolbox実装とMetalシェーダーはFFmpegに含まれます。ライセンスはLGPL-2.1-or-laterです。[ライセンス本文](COPYING.LGPLv2.1)

| パッチ（適用順） | 対象と動作 |
| --- | --- |
| [0001-yadif-videotoolbox-retain-command-objects](0001-yadif-videotoolbox-retain-command-objects.patch) | YADIFがMetalのコマンドバッファとコンピュートエンコーダーを保持し、コマンド完了後に解放します。 |
| [0002-yadif-metal-errors-and-coordinate-bounds](0002-yadif-metal-errors-and-coordinate-bounds.patch) | YADIFのMetal処理で発生したエラーを呼び出し元に返します。シェーダーの読み取り座標を、対象フィールドと同じパリティの行に収めます。 |
| [0003-mpegts-recognize-arib-superimpose](0003-mpegts-recognize-arib-superimpose.patch) | MPEG-TSのデータコンポーネント0x0008で、コンポーネントタグ0x30〜0x37を字幕、0x38〜0x3fを文字スーパーとして識別します。 |
| [0004-mpegts-stream-retirement](0004-mpegts-stream-retirement.patch) | 除去されたMPEG-TSストリームのPESとパーサーに残るデータを個別に排出します。圧縮データに容量上限を設け、打ち切り位置以降の入力を計数します。 |
| [0005-video-storage-admission](0005-video-storage-admission.patch) | デコード用の映像バッファを割り当てる際に容量を予約し、所有者が解放するまで使用量に計上します。VideoToolboxへ渡す設定データと形式情報は、作成後にもOSがメモリーを確保するため、作成前に必要な容量をまとめて予約します。 |
| [0006-yadif-operation-texture-cache](0006-yadif-operation-texture-cache.patch) | MetalのテクスチャキャッシュをYADIFの処理単位で管理します。 |
| [0007-parser-storage-admission](0007-parser-storage-admission.patch) | H.264・HEVCのNAL配列、RBSP、パラメーターセットなどの容量を、対応する所有者が解放するまで計上します。 |
| [0008-aac-element-side-data](0008-aac-element-side-data.patch) | AAC・AAC-LATMで、DSEのペイロードと適用したPCEを符号化順にフレームの付加データとして渡します。 |
| [0009-latm-full-configuration-change](0009-latm-full-configuration-change.patch) | LATMのAudioSpecificConfigの符号化ビットを比較し、内容が異なる場合にデコーダーを再構成します。 |
| [0010-latm-dual-mono](0010-latm-dual-mono.patch) | AAC-LATMの各フレームにデュアルモノの選択を適用します。 |
| [0011-yadif-window-textures-single-command](0011-yadif-window-textures-single-command.patch) | YADIFが参照する入力フレームのテクスチャは、同じIOSurfaceに限って再利用されます。出力フィールドごとにMetalコマンドが1回送られます。 |
| [0012-aac-restart-state](0012-aac-restart-state.patch) | AACの再開時に、SBRとパラメトリックステレオの準備状態をフレームの付加データで通知します。 |
| [0013-modified-source-notices](0013-modified-source-notices.patch) | 変更対象のFFmpegソースファイルに日付入りの変更告知を付けます。 |

文字スーパーの識別はARIB TR-B14 Version 6.7-E1（Volume 2 fascicle 3 Part 1、4.2.8.1節・4.2.8.5節）とARIB STD-B24 Version 6.4-E1（Volume 3、5.1節・5.2節）を参照します。AACのマルチチャンネル音声に用いるDSEとPCEの対応はARIB STD-B32 Version 3.5（Part 2、6.2.3節）に基づきます。  
各パッチのSHA-256は[依存ロック](../../lock.json)に記載しています。変更を配布する場合は、対象ファイルの著作権表示、LGPLの告知、日付入りの変更告知を保持してください。
