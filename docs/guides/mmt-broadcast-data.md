<a name="bs4k-data-broadcast-validation"></a>

# MMTのアプリケーション制御と資源を利用する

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

## MH-AIT、経路、権限を評価する

permissionの欠落・不正・宣言済みも区別し、bitmapとmanaged URLを文書ごとに適用します。  
URLを持たない明示的なルールは管理対象URL全体を対象とします。  
録画向けの起動先・期限の記述子がある場合は、録画対応状態を別途確認してください。  
放送エントリーは基準ディレクトリと初期パス、HTTPエントリーはHTTP(S) URLを返します。  
Type 1の放送経路は`DT_message_flag=1`と`protocol_id 0x0005`、Type 2の通信経路は`DT_message_flag=0`と`protocol_id 0x0003`を使います。Type 1サービスにも通信経路があり得るため、個々のアプリが参照する入口を使います。HTTP取得、リダイレクト、権限と取得先の検証は利用側の責任です。  
非同期HTTP応答を採用する直前にもAITのreceiptを照合してください。
