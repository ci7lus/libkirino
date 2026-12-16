# KirinoCreateMediaReader

macOS 15.4以降で、録画を読み込む`MEFormatReader`を作成します。[アプリと拡張の設定](../guides/media-reader.md)で、Finderに登録する拡張子とUTIを選びます。関数内ではファイル名による制限はありません。

```objc
#import <KirinoMediaReader/KirinoMediaReader.h>

id<MEFormatReader> _Nullable KirinoCreateMediaReader(MEByteSource *_Nonnull source,
                                                     KirinoMediaReaderFormat format,
                                                     NSError *_Nullable *_Nullable error);
```

## 入力と対象形式

`source`には長さが既知の空でない録画を渡します。`format`で受け付ける形式を指定します。

| `format` | 受け付ける録画 | 対応する拡張子の例 |
| --- | --- | --- |
| `KirinoMediaReaderFormatAutomatic` | MPEG-TSとMMT/TLV | `.ts`、`.m2ts`、`.mts`、`.mmts` |
| `KirinoMediaReaderFormatTransportStream` | MPEG-TS（188・192・204バイト） | `.ts`、`.m2ts`、`.mts` |
| `KirinoMediaReaderFormatMMT` | MMT/TLV | `.mmts` |

## 戻り値とエラー

成功時はリーダーが返されます。録画の形式は初回の読み込み時に判定されます。指定した形式と異なる場合は、その読み込みが`MEErrorUnsupportedFeature`で失敗します。作成に失敗すると`nil`が返されます。`error`に格納先を渡すと、次のエラーを取得できます。

| 条件 | エラーコード |
| --- | --- |
| `source`が`nil`、長さが負、または`format`が未定義の値 | `MEErrorInvalidParameter` |
| `source.fileLength`が0 | `MEErrorUnsupportedFeature` |
| セッションのメモリを確保できない | `MEErrorAllocationFailure` |
