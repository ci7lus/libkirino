# libkirino

統合デジタル放送サービス処理ライブラリ実装研究資料

## 概要

libkirinoは、統合デジタル放送サービス（ISDB-T/S/S3）のストリームを処理するライブラリの実装を研究・検証する目的で頒布される研究資料です。  
本ライブラリにCAS処理は含まれていません。

## 文書

- [対応機能と制約](docs/support-matrix.md)
- [コアC API](docs/api/core.md)
- [Apple向け再生API](docs/api/apple-playback.md)
- [開発・ビルド・検証手順](docs/development.md)

## ライセンス

libkirino本体は[Mozilla Public License 2.0（MPL-2.0）](LICENSE)です。  
依存ライブラリには、それぞれのライセンスが適用されます。[依存ライブラリの告知](dependencies/NOTICE.md)と[対応ソースと再ビルド手順](packaging/REBUILD.md)を参照してください。
