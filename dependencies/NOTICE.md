# 依存ライブラリの出典とライセンス

libkirino本体にはMPL-2.0を適用します。メディア処理に使う依存ライブラリは個別にビルドし、動的にリンクします。SI解析に組み込むARIB追加記号テーブルにはMITライセンスを適用します。[テーブルの出典と著作権表示](NOTICE-arib-tables.md)を参照してください。

| 依存ライブラリ | 固定したソース | ライセンスと構成 |
| --- | --- | --- |
| Apple SDKのシステムzlib | 対象SDKのヘッダーと`usr/lib/libz.tbd`。実行時のライブラリはOSが提供 | zlibライセンス。実装のソースは同梱も変更もしていません。 |
| FFmpeg 9.0.2 | `n9.0.2`、コミット`946fcce07b6dcd0331c8cc609192aeff5e1924f8` | この構成にはLGPL-2.1-or-laterが適用されます。GPL、nonfree、version3、外部依存の自動検出は無効です。 |
| libaribcaptionのB62フォーク | コミット`e214c13a8566382335817ce87b6dfcb882012cd3` | プロジェクトはMIT。ソースにISCの表示、TinyXML2にzlibライセンス、Solar DesignerのMD5にパブリックドメインへの献呈と、献呈が適用できない場合の許諾表示があります。バックエンドにはCoreTextを使います。 |
| libaribtlv 0.2.0 | コミット`91bafe32479141c660a334cc03aed1f9869a18a5` | MIT。MMT/TLVの逐次パーサーにリソース確保と情報プロファイルのパッチを適用し、対象SDKのzlibと個別にリンクします。 |
| libpng 1.6.59 | コミット`cd952f49f95bb27154ae77dbb103032d95f6e580` | PNG Reference Library License version 2。PNGリソースをデコードする共有ライブラリです。 |
| plutovg 1.3.3 | コミット`bbd91f0d06a71491691b36330f29dffa4af87ccf` | プロジェクトはMIT。ラスタライズ・数値処理の派生コードにはFreeType Licenseが適用されます。同梱のstbはMITまたはパブリックドメインの条件を示しており、このビルドではMITの表示を保持します。 |
| plutosvg 0.0.8 | コミット`fd8a080b3d0bccc41f1ae708d3785e7f08398a58` | MIT。plutovgを使ってSVGリソースを描画する共有ライブラリです。FreeTypeとの連携は無効です。 |

libaribcaptionとlibaribtlvには、それぞれ[makeding/libaribcaption](https://github.com/makeding/libaribcaption/tree/e214c13a8566382335817ce87b6dfcb882012cd3)と[makeding/libaribtlv](https://github.com/makeding/libaribtlv/tree/91bafe32479141c660a334cc03aed1f9869a18a5)のソースを使います。サンプルアプリのプロジェクト生成に使うXcodeGen 2.44.1のライセンスはMITです。

## 著作権表示

SDKの`Licenses/`には、ビルド対象ごとに依存元のライセンス本文を収録しています。libaribcaptionのISC、TinyXML2、MD5の各表示、plutovgのFreeType由来のファイル、`FTL.TXT`、stbの表示全文も含みます。  
以下は、plutovgに含まれるFreeType由来のコードの著作権表示です。

Parts of this software are copyright © 2000–2014 The FreeType Project (www.freetype.org). All rights reserved.

YADIFのVideoToolbox実装とMetalシェーダーはFFmpegに含まれます。これらにはPhilip LangdaleとAman Karmaniの著作権表示およびLGPL-2.1-or-laterの告知が適用されます。[LGPL-2.1のライセンス本文](patches/ffmpeg/COPYING.LGPLv2.1)  
Apple環境では解析ライブラリがSDKのヘッダーとリンク用スタブを使い、OSの`libz.1.dylib`を利用します。macOSの`KirinoMediaReader`にはFFmpegが動的にリンクされます。アプリと拡張の配布時は[再リンクに必要な資料](../packaging/REBUILD.md#relink-reader)を確認してください。

## パッチと対応ソース

依存ソースの取得先、アーカイブのSHA-256、パッチの適用順とSHA-256は[lock.json](lock.json)に記載しています。各パッチの対象と動作は[FFmpeg](patches/ffmpeg/README.md)、[libaribcaption](patches/libaribcaption/README.md)、[libaribtlv](patches/libaribtlv/README.md)を参照してください。  
SDKの`CorrespondingSource.tar.xz`には、libkirinoのソース、依存元のアーカイブ、パッチ、ライセンス、ビルドスクリプトを収録しています。展開した`libkirino-source/packaging/REBUILD.md`に、依存ライブラリの差し替えと再ビルドの手順があります。
