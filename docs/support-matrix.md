<a name="foundation-validation-matrix"></a>

# 対応機能と制約

## 入力と処理

| 機能 | MPEG-TS | TLV/MMT | 条件・制約 |
|---|---|---|---|
| 独自入力コールバック | 対応 | 非対応 | C APIで読み取り・取消・必要に応じたシークを提供します。 |
| CAS・暗号解除 | 非対応 | 非対応 | ライブラリーにCAS処理は含まれません。 |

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

## 実装が参照する放送・符号化規格

| 対象 | 規格と参照箇所 |
| --- | --- |
| TSの取得範囲 | ARIB STD-B31 2.2版表3-4、STD-B20 3.0版、TR-B14 6.9版第4巻30.3.1節、TR-B15 6.8版第1部第4巻30.3.1節・12.4〜12.6節 |

## 組み込みの参照先

- [コアC API](api/core.md)
- [Apple入力API](api/apple-input.md)
- [Apple再生API](api/apple-playback.md)
- [開発・試験・Finder拡張のビルド](development.md)
- [SDKの再ビルド](../packaging/REBUILD.md)
