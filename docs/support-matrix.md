<a name="foundation-validation-matrix"></a>

# 対応機能と制約

## 入力と処理

| 機能 | MPEG-TS | TLV/MMT | 条件・制約 |
|---|---|---|---|
| 独自入力コールバック | 対応 | 非対応 | C APIで読み取り・取消・必要に応じたシークを提供します。 |
| CAS・暗号解除 | 非対応 | 非対応 | ライブラリーにCAS処理は含まれません。 |

DVRの固定範囲、容量、ライブ復帰と保存結果は[DVRガイド](guides/dvr.md)、入力の同一性と能力は[Apple入力API](api/apple-input.md)を参照してください。

## 映像・音声・字幕

| 機能 | 対応状況 | 条件・制約 |
|---|---|---|
| AVC映像 | 対応 | ソフトウェアまたはVideoToolbox。ハードウェア必須指定では利用できない場合に失敗します。 |

## Apple環境

| 対象環境 | 最低OSバージョン | 対応アーキテクチャ |
| --- | --- | --- |
| macOS | 15.4 | arm64 |
| iOS | 18.4 | arm64 |

コアはC++20とC ABI、Apple向けの再生制御はSwiftを使います。ビルド対象であることは、すべての機器でのデコード速度・HDR・音声経路を保証しません。

| 機能 | 対応状況 | 条件・制約 |
|---|---|---|
| 通常表示・画像取得 | 対応 | Metalによる表示とPNG/JPEG取得。画像とジョブの保持量に上限があります。 |
| Picture in Picture | 条件付き | iOSのPiP。OSの利用条件、音声セッション、アプリの構成が必要です。 |
| OS音声統合 | 条件付き | 割り込みと出力経路を扱います。マルチチャンネル・空間オーディオはOSと機器の能力に依存します。 |

## 実装が参照する放送・符号化規格

| 対象 | 規格と参照箇所 |
| --- | --- |
| TS・MMTの入力判定 | ARIB STD-B32 3.5版第3部3.3〜3.7節、STD-B60 1.14-E1版6.3.2節・6.4.1.1節 |
| TSの取得範囲 | ARIB STD-B31 2.2版表3-4、STD-B20 3.0版、TR-B14 6.9版第4巻30.3.1節、TR-B15 6.8版第1部第4巻30.3.1節・12.4〜12.6節 |
| BIT・データカルーセル | ARIB STD-B10 5.7版第2部5.2.13節・6.2.14節・6.2.36節・6.2.43節、STD-B24 6.4-E1版第2部9.1.2節、ISO/IEC 13818-6、RFC 1950 |

## 組み込みの参照先

- [コアC API](api/core.md)
- [Apple入力API](api/apple-input.md)
- [Apple再生API](api/apple-playback.md)
- [DVR](guides/dvr.md)
- [TSデータ放送](guides/ts-broadcast-data.md)
- [Picture in Picture](guides/picture-in-picture.md)
- [開発・試験・Finder拡張のビルド](development.md)
- [SDKの再ビルド](../packaging/REBUILD.md)
