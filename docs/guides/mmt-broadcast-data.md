<a name="bs4k-data-broadcast-validation"></a>

# MMTのアプリケーション制御と資源を利用する

TLV/MMTの選択サービスでは、MPTで宣言した経路からMH-AIT、配置、イベント、放送ファイルを収集します。  
TSのBML・DSM-CCとは[別のAPI](ts-broadcast-data.md)です。受信順の状態と、提示時計で有効になった状態を区別してください。  
libkirinoはHTMLの実行・描画、HTTP通信、受信機API、キー入力、dボタン、文書の権限適用、映像との合成を行いません。

## 受信状態を読む

`kirino/mmt_application_data.h`のコレクターを作成し、MMT解析と同じ直列ワーカーで接続します。  
サービスには、このソースのカタログやSIから取得した正規のMMTサービスIDを指定します。  
数値のservice_idだけから別ソースのIDを作らないでください。新たな接続は、そのサービスの新しいMPTを待ちます。

```c
#include <kirino/mmt_application_data.h>

KirinoStatus attach_applications(KirinoAnalysis *analysis, KirinoServiceID service,
                                 KirinoMMTApplicationData **out) {
    *out = NULL;
    KirinoMMTApplicationLimits limits = {0};
    KirinoMMTApplicationData *data = NULL;
    KirinoStatus status = kirino_mmt_application_data_create(&limits, &data);
    if (status != KIRINO_OK) return status;
    status = kirino_analysis_set_mmt_application_data(analysis, data, service);
    if (status != KIRINO_OK) {
        kirino_mmt_application_data_release(data);
        return status;
    }
    *out = data;
    return KIRINO_OK;
}
```

解析はコレクターを保持し、同時に接続できる解析は1個です。`NULL`で取り外します。  
`kirino_mmt_application_data_read`は入力処理と並行して呼べます。  
最初はnullカーソルでアトミックな`BASELINE`を取得し、`next`から`CHANGES`を読み、`KIRINO_AGAIN`になるまで進めます。`GAP`ではカーソルと反映待ちの処理を捨て、基準を取り直します。  
関数のステータスに加えてページの`status`も確認してください。ページは解放まで全ビューを所有します。  
最小のページ1個も予算に収まらない場合は`LIMIT`です。  
wakeコールバックは入力または資源ワーカーで呼ばれます。読み手への通知だけを行い、コレクターへ再入しないでください。  
解除は実行中のコールバックを待つため、解除後にcontextを解放できます。

## MH-AIT、経路、権限を評価する

アプリケーション記述子は欠落・不正・宣言済みを区別します。profile、service bound、priority、visibilityを読み、対応プロファイルと制御コードを評価して起動してください。visibilityの予約値2を可視に補正してはいけません。  
permissionの欠落・不正・宣言済みも区別し、bitmapとmanaged URLを文書ごとに適用します。  
URLを持たない明示的なルールは管理対象URL全体を対象とします。  
録画向けの起動先・期限の記述子がある場合は、録画対応状態を別途確認してください。  
放送エントリーは基準ディレクトリと初期パス、HTTPエントリーはHTTP(S) URLを返します。  
Type 1の放送経路は`DT_message_flag=1`と`protocol_id 0x0005`、Type 2の通信経路は`DT_message_flag=0`と`protocol_id 0x0003`を使います。Type 1サービスにも通信経路があり得るため、個々のアプリが参照する入口を使います。HTTP取得、リダイレクト、権限と取得先の検証は利用側の責任です。  
非同期HTTP応答を採用する直前にもAITのreceiptを照合してください。  
LCTはdevice、region、座標、layer order、任意の背景色を返します。未指定の背景色と黒は別です。  
受信した配置を直ちに適用せず、提示用projectionで対象MPUの宣言との一致を確認します。

## 放送資源とscope

AITの基準ディレクトリと、確定したdirectoryを照合し、その`KirinoMMTApplicationResourceScope`で取得します。  
scopeにはコレクター、要求、観測、サービス、DTとdirectoryの世代が含まれます。  
初期パスのクエリとフラグメントは資源検索から取り除き、基準ディレクトリからのUTF-8相対パスを渡します。

```c
#include <kirino/mmt_application_data.h>

/* scopeは現在採用するdirectoryから取得する。 */
KirinoStatus read_html(KirinoMMTApplicationData *data,
                       const KirinoMMTApplicationResourceScope *scope) {
    static const uint8_t path[] = "index.html";
    KirinoMMTApplicationResourceResult result = {0};
    KirinoStatus status = kirino_mmt_application_data_resource(
        data, scope, path, sizeof(path) - 1, &result);
    if (status != KIRINO_OK) return status;
    if (result.status == KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE) {
        const KirinoMMTApplicationResourceView *view =
            kirino_mmt_application_resource_view(result.resource);
        /* bodyとcontent_typeは長さ付き。採用直前にreceiptを照合する。 */
        if (kirino_mmt_application_data_is_resource_current(data, &view->receipt)) {
            (void)view->body;
        }
        kirino_mmt_application_resource_release(result.resource);
    }
    /* PENDING、ABSENT、STALE、LIMITEDは呼び出し側で別々に扱う。 */
    return KIRINO_OK;
}
```

`OK`だけで本文があるとは限りません。`PENDING`は未着、`ABSENT`は不在、`STALE`は失効、`LIMITED`は上限、`AVAILABLE`だけが所有resourceを返します。AITの現在性とファイルの現在性は別々に確認します。  
AIT receiptはDTだけの更新や解像度変更では失効しませんが、ファイルの資格は保証しません。  
directoryの差し替え後に旧scopeで再取得すると失効します。取得済み本文は解放まで読み続けられます。  
収集器は同じ伝送セッションの完全なDDMTとDAMT集合を使い、選択MPTが許可したpacket IDと非時刻型assetを照合します。セクションCRCと宣言された各チェックサムを検査してからファイルを公開します。  
展開は有限のメモリーとキューを使う資源ワーカーで行います。ファイル到着は読み手を起こしますが、AITの変更とは区別します。  
`resource_status`はAITの取得状態とは独立した資源取得の失敗・上限を表します。

## ディレクトリ単位で蓄積する

`kirino/mmt_application_directory.h`のdirectory APIは、scope内のprefixの一覧と各ファイルの状態を返します。  
空または`./`はルート、それ以外のprefixは`/`で終える必要があります。不正なUTF-8や安全でないパスは`INVALID_DATA`です。  
`membership_complete`と`received_count`を確認してください。未宣言prefixは`ABSENT`、宣言済みの空directoryは`AVAILABLE`です。`AVAILABLE`には閉じた配下一覧と全宣言本文が必要です。  
directory snapshotはメタデータだけを所有します。完全な本文集合を固定するには`cache_directory`を使います。  
cacheは一致する不変本文をアトミックに保持し、異なるscopeの新旧ファイルを混在させません。  
`is_directory_current`はそのprefixの資格を照合し、無関係のprefixの進行だけでは完全な証拠を失効させません。  
cacheから借用するsnapshotをcache解放後も使う場合は独立にretainしてください。  
バインディングのコピーには`reserve_copied_bytes`を使い、対応するleaseを解放します。

## 提示時計に合わせる

受信先行がある再生では、`kirino_mmt_application_data_snapshot`から版付き履歴を保持し、`kirino_mmt_application_project`に時計publication、サービス、所有メディア由来のclock stampを渡します。  
受信位置だけでは適用可能になりません。stampの所有元もprojectionが終わるまで保持してください。  
時計不明、範囲外、履歴欠損、上限を、空の正常状態に置き換えてはいけません。  
projectionは受信完了位置に加え、同じ時計ドメインと欠損世代のNTPが与える適用時刻の上限と、提示時刻のUTC下限を照合します。未確定の後継AITを通過した場合も、古い権限へ巻き戻しません。  
必要な時刻根拠がない間はpendingとし、表と有効な時計の再受信を待ちます。  
snapshotが固定したdirectoryの次版を先読みしても、その旧版の本文を置き換えません。  
同じ版の未着ファイルはsnapshot作成後も到着でき、取り外し後も固定した版を読み出せます。  
EMTは一般イベント、NPT参照、視聴者参加を別種で公開します。一般イベントは即時・NPT指定を扱い、他のモードやscale 3以外の参照は未対応として生値とsupport statusを保持します。  
非現行、CRC不正、宣言外経路、1024バイトを超えるprivate dataは受理しません。  
`kirino_mmt_application_event_timing`ではNPT参照タグを最大1個選び、一般イベントとは別タグを使います。  
`kirino_mmt_application_npt_time`は現在のprojectionの参照による変換です。  
受理済みイベントを保持する利用側は、receipt、経路、受信時の適用境界を別に保ち、参照更新や提示世代変更で再評価してください。数値NPTだけでは新しいイベントの資格になりません。

## Appleの再生セッションで使う

`PlaybackSession.observeMMTApplicationPresentation()`は選択サービスに従い、提示位置で有効な基準、変更、イベント、視聴者参加、未対応信号、gapを非同期シーケンスで返します。  
一般イベントは最大3タグと、独立したNPT参照タグ1個を指定します。資源取得後と文書採用直前に`isCurrent`で提示receiptを再確認してください。詳細は[Apple再生API](../api/apple-playback.md)を参照してください。  
通常録画のpauseは取得済み版を保持して発火を止めます。seekでは旧receiptと発火予約を撤回し、通常のプリロールと再送からpendingで再取得します。着地点以前のイベントをまとめて発火しません。  
専用の過去探索や追加接続はなく、再送がなければpendingのままです。MMTアプリケーション提示のDVR利用は未対応です。  
ライブの停止・pause・サービス変更・入力差し替え・DVR移行は購読を終了します。  
同じライブ観測内の提示世代変更では受信を続け、gapとpendingの基準から新receiptで再公開します。  
EOF後も出力キューの提示を処理し、排出後にシーケンスを終了します。未着資源の待機は`unavailableAtEnd`となります。  
取得済み最終版とreceiptは停止・seekまで利用でき、本文の所有権はその後も保持できます。  
Cコレクターの既定上限は履歴64件、制御情報8 MiB、資源32 MiBです。  
保持ページ・snapshot・本文も予算を使うため、不要な所有参照を解放してください。  
遅れや履歴喪失はgapとして利用側へ伝え、旧文書と権限を撤回して基準から再同期します。
