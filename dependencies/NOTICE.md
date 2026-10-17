# 依存ライブラリの出典とライセンス

## 著作権表示

YADIFのVideoToolbox実装とMetalシェーダーはFFmpegに含まれます。これらにはPhilip LangdaleとAman Karmaniの著作権表示およびLGPL-2.1-or-laterの告知が適用されます。[LGPL-2.1のライセンス本文](patches/ffmpeg/COPYING.LGPLv2.1)  
## パッチと対応ソース

| 依存ライブラリ | 固定したソース | ライセンスと構成 |
| --- | --- | --- |
| FFmpeg 8.0.1 | `n8.0.1`、コミット`894da5ca7d742e4429ffb2af534fcda0103ef593` | この構成にはLGPL-2.1-or-laterが適用されます。GPL、nonfree、version3、外部依存の自動検出は無効です。 |
| libaribcaption 1.1.2 | コミット`c64c23b8905ba514b87c9789269e9f66f949ffe0` | プロジェクトはMIT。ソースのISCの著作権表示と許諾文、Solar DesignerのMD5のパブリックドメインへの献呈と、献呈が適用できない場合の許諾表示を保持します。バックエンドにはCoreTextを使います。 |

ビルドした依存ライブラリのプレフィックスの`share/licenses/`には、依存元のライセンス本文と著作権表示を収録します。libaribcaptionのISCとMD5の許諾表示も保持します。変更した依存ソースを配布する際は、元の著作権表示とライセンス告知、パッチ、再ビルドに必要なソースと手順を保持してください。
