# 依存ライブラリの出典とライセンス

libkirino本体にはMPL-2.0を適用します。メディア処理に使う依存ライブラリは個別にビルドし、動的にリンクします。SI解析に組み込むARIB追加記号テーブルにはMITライセンスを適用します。[テーブルの出典と著作権表示](NOTICE-arib-tables.md)を参照してください。

| 依存ライブラリ | 固定したソース | ライセンスと構成 |
| --- | --- | --- |
| libaribcaption 1.1.2 | コミット`c64c23b8905ba514b87c9789269e9f66f949ffe0` | プロジェクトはMIT。ソースのISCの著作権表示と許諾文、Solar DesignerのMD5のパブリックドメインへの献呈と、献呈が適用できない場合の許諾表示を保持します。バックエンドにはCoreTextを使います。 |
| FFmpeg 9.0.2 | `n9.0.2`、コミット`946fcce07b6dcd0331c8cc609192aeff5e1924f8` | この構成にはLGPL-2.1-or-laterが適用されます。GPL、nonfree、version3、外部依存の自動検出は無効です。 |

## 著作権表示

YADIFのVideoToolbox実装とMetalシェーダーはFFmpegに含まれます。これらにはPhilip LangdaleとAman Karmaniの著作権表示およびLGPL-2.1-or-laterの告知が適用されます。[LGPL-2.1のライセンス本文](patches/ffmpeg/COPYING.LGPLv2.1)  
## パッチと対応ソース

ビルドした依存ライブラリのプレフィックスの`share/licenses/`には、依存元のライセンス本文と著作権表示を収録します。libaribcaptionのISCとMD5の許諾表示も保持します。変更した依存ソースを配布する際は、元の著作権表示とライセンス告知、パッチ、再ビルドに必要なソースと手順を保持してください。
