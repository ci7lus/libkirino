<a name="broadcast-data-validation"></a>

# TSの放送データを利用する

libkirinoはBMLブラウザーではありません。BMLの実行・描画、受信機API、キー入力、通信、映像との合成、文書の起動・終了と権限の管理は利用側が担当します。

## コレクターを接続する

`kirino/broadcast.h`の`KirinoBroadcast`を作成し、SIを入力する解析ハンドルに接続します。  
解析ハンドルの作成と物理オフセットの扱いは[C API](../api/core.md)を参照してください。

```c
#include <kirino/broadcast.h>

KirinoStatus attach_catalog(KirinoAnalysis *analysis, KirinoBroadcast **out) {
    *out = NULL;
    KirinoBroadcastLimits limits = {0};
    KirinoBroadcastRequest request = {0};
    request.mask = KIRINO_BROADCAST_CATALOG;
    KirinoBroadcast *collector = NULL;
    KirinoStatus status = kirino_broadcast_create(&limits, &collector);
    if (status != KIRINO_OK) return status;
    status = kirino_analysis_set_broadcast(analysis, collector, &request);
    if (status != KIRINO_OK) {
        kirino_broadcast_release(collector);
        return status;
    }
    *out = collector;
    return KIRINO_OK;
}
```

接続・取り外しは`analysis_feed`と同じ直列の所有ワーカーで実行します。解析はコレクターを保持し、コレクター1個を同時に接続できる解析は1個です。`NULL`を渡すと取り外します。  
作成だけでは入力、スレッド、デコーダー、描画装置を起動しません。マスクゼロは収集を停止します。  
サービス、コンポーネントタグ、生セクションPIDのフィルターは要求に指定します。  

## カタログの品質と識別情報

スナップショットのPAT・PMT・BITは、現在有効な完全な公開結果と組み立て途中の版を区別します。  
新しい版が不完全な間は、直近の完全な版が残る場合があります。`catalog`の取得状態とstampも確認してください。  
BITはONIDを維持し、SDTとの一致を確認できない情報には選択サービスの識別情報を付与しません。  
BXMLエントリー、データコンテンツのセレクター、コンポーネントタグは別の情報です。  
未知の記述子も上限付きの生ペイロードとして保持します。  
BITの対象はARIB STD-B10 Version 5.7 Part 2の5.2.13節、6.2.14・6.2.36・6.2.43節の記述子です。  
PMTのデータコンポーネントはARIB STD-B24 Version 6.4-E1に対応する解析を使います。  
この範囲の解析を、すべての放送プロファイルへの適合と扱わないでください。

## イベント、NPT、生セクション

`kirino_broadcast_raw`は完成したセクションのノンブロッキングなページ取得です。  
カーソルは観測、要求、フィルターに結び付きます。既知のCRC付き形式は正しいCRCを要求し、TDTはCRCなし、不明なテーブルは未検査を示します。未完成や必須CRC不正のデータを完全な観測として返しません。  
ページ末尾、期限、欠損、未観測、確定した不在は区別してください。切り詰めた基準の欠損は、すべての基準ページを新たな欠損なしで読み終えるまで残ります。
