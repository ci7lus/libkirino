<a name="broadcast-data-validation"></a>

# TSの放送データを利用する

TSでは、SIの番組情報と、データ放送のカタログ、DSM-CCカルーセルの資源、イベントを別々に要求します。  
libkirinoはBMLブラウザーではありません。BMLの実行・描画、受信機API、キー入力、通信、映像との合成、文書の起動・終了と権限の管理は利用側が担当します。MMTのMH-AITとディレクトリには[MMT用API](mmt-broadcast-data.md)を使います。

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
入力ループは完全なセクションを上限付きキューへ渡します。処理側は`kirino_broadcast_process`を定期的に呼び、`remaining_sections`を使って残りを処理します。`max_sections`ゼロでは既定のバッチ上限を使います。  
無制限に処理して再生ワーカーを占有しないようにしてください。

## カタログの品質と識別情報

スナップショットのPAT・PMT・BITは、現在有効な完全な公開結果と組み立て途中の版を区別します。  
新しい版が不完全な間は、直近の完全な版が残る場合があります。`catalog`の取得状態とstampも確認してください。  
BITはONIDを維持し、SDTとの一致を確認できない情報には選択サービスの識別情報を付与しません。  
BXMLエントリー、データコンテンツのセレクター、コンポーネントタグは別の情報です。  
未知の記述子も上限付きの生ペイロードとして保持します。  
BITの対象はARIB STD-B10 Version 5.7 Part 2の5.2.13節、6.2.14・6.2.36・6.2.43節の記述子です。  
PMTのデータコンポーネントはARIB STD-B24 Version 6.4-E1に対応する解析を使います。  
この範囲の解析を、すべての放送プロファイルへの適合と扱わないでください。

## 完全なDIIとモジュールを取得する

`kirino_broadcast_changes`は変更のあったコンポーネントごとに、現在の完全なDII一覧を返します。  
nullカーソルは全件の取得です。削除は削除マーカーになります。差分は操作履歴ではないので、個々のモジュール変更を足し合わせて完全なDIIを推測しないでください。  
`has_dii`と取得状態を確認します。有効な空のDIIは`AVAILABLE`で項目ゼロ、未観測は`has_dii`が偽です。  
伝送サイズが不明な場合の`declared_size`はゼロであり、展開後の本文長ではありません。  
`return_to_entry_flag`は存在しない場合と明示的なfalseを区別します。  
モジュールの取得は次の順に行います。

1. DII項目の`KirinoModuleKey`を使うか、`kirino_broadcast_module_key`で現在のキーを求めます。
2. `kirino_broadcast_acquire_module`の戻りステータスと`KirinoModuleResult.state`を確認します。
3. `AVAILABLE`の所有済みbundleから`kirino_module_bundle_resource`で資源を取得します。
4. `kirino_resource_bytes`のバイト列を利用し、resourceとbundleをそれぞれ解放します。

ドメイン上の未取得・失効・上限などは、関数が`OK`でもbundleがnullで返ります。  
`transaction_id`は最後に掲載したDIIの値で、モジュールの同一性には含みません。  
トランザクションだけが変わっても同じモジュールの旧キーと所有済みbundleは使えます。  
観測・要求・モジュールの世代が変わった場合は新しいキーを取得してください。  
DII・DDBは長さ、CRC、識別情報、ブロック整合を検査します。現在のPMTが宣言した所属に従い、stream_type `0x0d`のセクションをカルーセルに供給します。字幕PESをDSM-CC資源として扱いません。  
不完全・拒否された差し替えは古い一覧を確認用に保持する場合がありますが、品質状態が現在性を示します。  
圧縮とmultipartの展開には、伝送量・展開量・資源数・階層数の上限が適用されます。  
`kirino_broadcast_wait_begin`は待機制御ハンドルを作り、`wait_poll`は入力I/Oを行いません。  
入力とprocessを別途進めてください。期限ゼロは5000 ms、最大30000 msです。  
終端のpollを繰り返して`AVAILABLE`を得るたび、bundleの所有参照を1つ解放する必要があります。  
一覧だけ保持するならmodule metadataを使うと本文を固定せずに済みます。

## イベント、NPT、生セクション

`kirino/broadcast_events.h`のイベントページは記述子順の観測を返します。  
受信は発火ではありません。利用側がサービス・観測・提示エポック・購読対象と重複発火防止を管理します。  
`kirino_broadcast_event_time_decode`で生の時刻モードを解釈し、`kirino_broadcast_event_time_eligibility`へ受信完了位置と提示時計の根拠を渡します。  
NPTには有効な参照1個とその受信完了位置を使います。`PENDING`を即時イベントへ変換してはいけません。  
履歴欠損、要求変更、観測変更を検出したら、古いカーソルから再開せず、`kirino_broadcast_resynchronize`でカタログ・NPT基準・将来カーソルをアトミックに取り直します。  
基準には過去の意味的な操作履歴が含まれないため、過去イベントを再発火しないでください。  
`kirino_broadcast_raw`は完成したセクションのノンブロッキングなページ取得です。  
カーソルは観測、要求、フィルターに結び付きます。既知のCRC付き形式は正しいCRCを要求し、TDTはCRCなし、不明なテーブルは未検査を示します。未完成や必須CRC不正のデータを完全な観測として返しません。  
ページ末尾、期限、欠損、未観測、確定した不在は区別してください。切り詰めた基準の欠損は、すべての基準ページを新たな欠損なしで読み終えるまで残ります。

## 所有権と資源の上限

スナップショット、差分、ページ、bundle、resourceは所有する不変の出力です。  
入れ子のビューを読む間は所有元を保持します。生成側の更新・リセット・破棄後も所有済み出力は読めますが、保持していることは現在性の保証にはなりません。  
バインディングで配列や本文をコピーして保持するときは、対応する`reserve_copied_bytes`と`kirino_information_bytes_release`で同じ予算に計上します。  
保持バイト数、メタデータ、ハンドル、取り込みキュー、モジュール、展開量、イベント、待機、コピーには有限の上限があります。  
`kirino_broadcast_work`とdiagnosticsで使用量と欠損を観測できます。不要な所有参照を解放し、`LIMIT`や欠損を利用側へ伝えてください。コレクターの圧迫は通常SIの組み立て予算とは分離されています。  
単独の有限入力には解析ランナーの`KIRINO_INFO_APPLICATIONS`、`RAW_SI`、`RESOURCES`、`DATA_EVENTS`を使えます。  
資源要求には1〜256個の一意なmodule selectorが必要です。最初のDII識別情報を固定するため、途中で対象が変わると`STALE`で終了し、取得済みbundleを部分結果として保持します。  
BMLの文書遷移、イベント購読、通信先の検証、Hybridcastへの切り替えは、その結果を受け取る利用側で実装します。  
EOFや上限到達までに取得できなかった本文を、空の正常な文書として実行してはいけません。
