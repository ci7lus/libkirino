<a name="core-c-api-contracts"></a>

# コアC APIの仕様

公開ヘッダーにはCの型と不透明ハンドルが含まれます。FFmpeg、Apple、C++の型はこのインターフェースを通過しません。Cの使用例は全ヘッダーを読み込み、`kirino_analysis`だけにリンクします。  
ライブラリの実装にはC++20を使います。

<a name="ownership-and-threads"></a>

## 所有権とスレッド

処理を始める前に、出力ポインターをnullにします。生成、スナップショット取得、カタログ取得、次の要素の取得、受信、描画の各処理は、成功時に呼び出し元が所有する参照を1つ返します。  
その参照は1回だけ解放してください。`retain`は参照を1つ追加します。不変のビューと、その中の配列、文字列、バッファーは、最後の参照を解放するまで有効です。取得した出力を保持している間は、生成側の後続処理、リセット、破棄が出力の内容に影響しません。ビュー自体は参照を持ちません。  
同一の解析、デマルチプレクサー、デコーダー、字幕ハンドルを使う呼び出しは、呼び出し側で直列化してください。  
別々のハンドルは独立して処理できます。保持と解放はアトミックな参照カウントを使うため、それぞれのスレッドが参照を所有していれば、別々のスレッドから行えます。生成側の処理と並行してビューを読めます。  
参照を所有せずにビューを読む処理と、解放を競合させることはできません。生成側はそのワーカーの停止後に破棄します。ワーカーと並行して実行できる操作はデマルチプレクサーの取り消しだけです。  
nullに対する破棄、保持、解放は何も起こさず、ビュー取得にはnullを返します。

| 関数 | 入力と返却する値の所有権 | 終了とリセットの動作 |
| --- | --- | --- |
| `kirino_analysis_create` | 設定をコピーし、解析ハンドルを返します。 | 上限がゼロなら有限の既定値を使います。入力、デコーダー、GPU、音声デバイスは作成しません。 |
| `kirino_analysis_feed` | バイト列を呼び出し中だけ借用し、上限内で受信したセクションを保持します。物理オフセットは連続している必要があります。 | 有限入力モードで`LIMIT`に達すると処理が終了し、連続入力で保持領域が不足した場合はSIの観測結果を破棄します。不正なセクションがあれば診断カウンターを増やします。正常に完了したあとの入力には`END`を返します。 |
| `kirino_analysis_snapshot` | 取得途中の情報や生のテキストを含む不変のスナップショットを返します。呼び出し元が所有します。 | 上限に達したあとや生成側を破棄したあとも利用できます。 |
| `kirino_analysis_finish` | 出力ハンドルはありません。 | EOFでの処理を確定し、取得途中の状態を保持します。繰り返し呼び出すと終了時の結果を返します。 |
| `kirino_analysis_destroy` | 生成側の状態を解放します。 | 呼び出し元が保持するスナップショットは有効です。連続解析で不連続がある場合は`kirino_analysis_begin_epoch`を使います。 |
| `kirino_si_snapshot_view`, `kirino_si_snapshot_retain`, `kirino_si_snapshot_release` | 順にビューを借用し、所有参照を追加し、所有参照を解放します。 | 最後の参照を解放すると、スナップショットとビューの領域全体を解放します。 |
| `kirino_demux_open` | 設定と入力の記述を借用し、成功すると破棄まで入力コンテキストを保持します。 | 準備に使うバイト数と実時間には上限があります。オープン中に取り消すには、入力のコールバックを直接呼びます。 |
| `kirino_demux_open_input` | `KirinoInput`の読み取り位置と分類済みの先頭データを使います。成功すると破棄まで入力を保持します。 | オープン中に取り消すには、渡したハンドルに`kirino_input_cancel`を呼びます。 |
| `kirino_demux_next` | 呼び出し元が所有するパケットを1つ返します。ペイロードはパケットの最後の参照を解放するまで有効です。 | 有限入力のEOFでは`END`を返します。ライブ入力の終了はI/Oエラーです。入力から`AGAIN`が返るとワーカーが読み出しを再試行します。 |
| `kirino_demux_seek` | 要求時刻を借用し、観測した実際の時刻を書き出します。 | シーク可能な入力が必要です。シークに成功するとエポックを進め、待機中の古いパケットを破棄します。 |
| `kirino_demux_catalog` | コーデック設定を含む不変のトラック・サービスカタログを返します。呼び出し元が所有します。 | PMTの更新は古いカタログに影響しません。 |
| `kirino_demux_catalog_changed` | 同じワーカー上で、動作中のデマルチプレクサーと所有済みのカタログを借用します。 | `next`のあとに、選択サービスに属するトラック、トラック種別、コーデック、タイムベース、エポックをメモリー確保なしで比較します。フォーマットを表すペイロードの変化は引き続きデコーダーが管理します。引数がnullの場合は変更ありを返します。 |
| `kirino_demux_cancel` | 動作中のハンドルを借用します。別スレッドからも実行できます。 | 入力の待機を解除します。取り消すと処理が終了します。 |
| `kirino_demux_destroy` | ワーカーの停止後に、入力とデマルチプレクサーの状態を解放します。 | 所有済みのパケットとカタログは有効です。 |
| `kirino_packet_view`, `kirino_packet_retain`, `kirino_packet_release` | 順にパケットビューを借用し、所有参照を追加し、所有参照を解放します。 | 最後の参照を解放するとパケットデータを解放します。 |
| `kirino_catalog_view`, `kirino_catalog_retain`, `kirino_catalog_release` | 順にカタログビューを借用し、所有参照を追加し、所有参照を解放します。 | 最後の参照を解放するとトラック、サービス、コーデック設定を解放します。 |
| `kirino_decoder_create` | トラックとコーデック設定をコピーし、デコーダーを返します。 | 設定済みのMPEG-2 Video、AVC、HEVC、AAC ADTS・LATMに対応します。ハードウェアを必須とするモードで通知なしにソフトウェアへ切り替えることはできません。 |
| `kirino_decoder_send` | 呼び出し中はパケットを借用し、`OK`の場合は必要なネイティブデータを内部で保持します。呼び出し元の所有権はそのままです。 | `AGAIN`の場合は入力を消費していません。受信してから再試行してください。古いエポックには`CANCELLED`を返します。 |
| `kirino_decoder_receive` | 呼び出し元が所有するフレームを返します。CPUから参照できるプレーンがあれば読み取り専用で返します。 | `AGAIN`の場合は入力または排出が必要です。`END`は排出の完了を示します。 |
| `kirino_decoder_drain` | 入力パケットはありません。 | `AGAIN`の場合は受信後に再試行し、`END`が返るまで受信します。 |
| `kirino_decoder_reset` | 新しいエポックを受け取ります。 | コーデック出力のバッファーと時刻の推定値を消去します。所有済みの古いフレームは有効です。 |
| `kirino_decoder_destroy` | デコーダーの状態を解放します。 | 呼び出し元が保持するフレームは有効です。 |
| `kirino_frame_view`, `kirino_frame_retain`, `kirino_frame_release` | 順にフレームビューを借用し、所有参照を追加し、所有参照を解放します。 | 最後の参照を解放するとフレームバッファーを解放します。ハードウェアフレームはCPUプレーンを公開しません。 |
| `kirino_caption_create` | 設定をコピーし、1コンポーネント・1プレーンのハンドルを返します。 | B24はプロファイルA・C、B62はプロファイル`UNKNOWN`を指定します。プロファイルCの文字スーパーには対応しません。 |
| `kirino_caption_feed_at` | 呼び出し中はパケットと時計の根拠を借用し、受理した文書と定義を保持します。 | 局所的な不正データには`INVALID_DATA`、古いエポックや異なる観測には`CANCELLED`を返します。B24同期字幕の文データには有効なPTSが必要です。文字スーパーでは観測時刻や放送時計も使い、根拠が足りない文は保留します。 |
| `kirino_caption_update_clock` | 新しい時計の根拠を呼び出し中だけ借用します。 | 保留中の文を新しい根拠で再評価します。 |
| `kirino_caption_select` | 選択条件と時刻を借用し、不変の文書スナップショットを返します。呼び出し元が所有します。 | B24では`has_language_tag`が偽なら自動選択、真なら0〜7の管理言語タグを指定します。B62ではB24の言語タグ指定を使いません。選択しても共有時計の進行位置は変わりません。 |
| `kirino_caption_advance` | 共有再生時計の時刻を受け取ります。 | 全言語の置換済み過去文書を回収し、現在と将来の文書を保ちます。時刻の逆行や異なるエポックには`CANCELLED`、無効な時刻には`INVALID_DATA`を返し、文書を回収しません。 |
| `kirino_caption_snapshot_view`, `kirino_caption_snapshot_retain`, `kirino_caption_snapshot_release` | 順にビューを借用し、所有参照を追加し、所有参照を解放します。 | 生成側をリセット・破棄したあとも保持済みの文書を読めます。 |
| `kirino_caption_renderer_create`, `kirino_caption_renderer_set_fonts`, `kirino_caption_renderer_destroy` | 順に独立したレンダラーを作成し、フォントを設定し、破棄します。 | レンダラーごとに呼び出しを直列化します。文書の生成側とは独立しています。 |
| `kirino_caption_snapshot_render` | 文書スナップショットと描画条件を借用し、呼び出し元が所有するプリマルチプライドRGBAの領域を返します。 | 領域数がゼロの`OK`は、表示する字幕がないことを示します。領域は左上の位置を保って文字が収まる範囲に縮めるため、放送で指定された寸法より小さいことがあります。生成側の文書や共有時計の進行位置は変わりません。 |
| `kirino_caption_reset` | 新しいエポックを受け取ります。 | 内部の文書、組み立て途中のグループ、言語、DRCS、共有時計の進行位置を消去します。保持済みのスナップショットと画像は有効です。 |
| `kirino_caption_destroy` | 生成側の状態を解放します。 | 呼び出し元が保持する字幕画像は有効です。 |
| `kirino_caption_image_view`, `kirino_caption_image_retain`, `kirino_caption_image_release` | 順に画像ビューを借用し、所有参照を追加し、所有参照を解放します。 | 最後の参照を解放すると全領域のバッファーを解放します。 |

入力の`info`、`read`、`seek`コールバックは呼び出しを直列化するワーカーで動きます。準備中も含めて、`cancel`で`read`の待機を解除できる必要があります。入力の`cancel`、`retain`、`release`はスレッドセーフでなければなりません。コールバックからC++例外を送出してはいけません。  
呼び出し側は、オープンが成功または失敗するまで入力コンテキストの最初の参照を保持します。  
成功したあとは、デマルチプレクサーが独立した参照を保持します。  
`KirinoInput`を渡す場合も、呼び出し側はオープンが終わるまで入力の参照を保持します。  
オープンが成功したあとは、どちらの入口でも`kirino_demux_cancel`で取り消します。  
選択中の音声または映像のデコード時刻が1秒を超えて逆行すると、デマルチプレクサーのエポックが進みます。  
パケットの時刻と現在のカタログにはそのエポックが含まれます。利用者は新しいエポックでは提示状態をリセットします。  
デマルチプレクサーから得たパケットを送る場合は、`kirino_packet_run(packet)->track`とそのエポックでデコーダーを作成します。  
シークや時刻の不連続でトラック、観測、構成リビジョンが変わると、新しいrunの情報で作り直す必要があります。  
`kirino_decoder_reset`は同じ構成のバッファーと時刻をリセットします。時刻が先に飛んだときやMPEG-TSのタイムスタンプが一周したときは、入力の時刻情報を保ちます。PMTが変わると、トラックやコーデックが差し替わる場合があります。  
変更後のパケットには、そのパケットに対応するrunとコーデック設定が含まれます。  
既存のカタログは不変です。  
`kirino_demux_set_run_buffer_limit`は稼働中のrunに適用します。TSでは構成とパーサーの未処理データに必要な予算を確認します。  
MMTではパーサーの未処理データをrunが持たないため、構成の保持サイズを確認します。予算が不足すると`KIRINO_LIMIT`を返します。

<a name="playback-statistics"></a>

## 圧縮トラックとデコードの統計

`KirinoMediaTrackView.codec_metadata`は取得できたプロファイルとレベルを個別に示します。  
数値のIDはコーデックの種類と一緒に解釈してください。名前のポインターは静的な文字列を指します。  
`KirinoVideoMetadata.nominal_frame_rate`の分子と分母は入力の公称FPSを表します。未知の場合はゼロです。  
`kirino_decoder_format`は最後に正常に受け取ったデコード済みの形式をコピーします。映像の場合はデインタレース前のビット深度、フィールド順、ハードウェアデコードの利用状態が含まれます。  
初回の受信前とデコーダーのリセット直後は`KIRINO_AGAIN`を返します。  
`KirinoDemuxConfig.observe_track_bitrates`を有効にすると、再生用のデマルチプレクサーが選択サービスの映像と音声の圧縮ペイロードを集計します。`kirino_demux_track_bitrates`は、トラックごとに完了した最新の区間とbit/sの値を呼び出し元の配列にコピーします。  
区間は開始時刻を含みます。終了時刻のパケットは次の区間に含めます。  
DTSを優先し、利用できない場合はPTSを使います。時刻の種類が変わったとき、欠損や不連続があったとき、対象トラックの形式が変わったとき、シークしたときは集計をやり直します。  
トラックが有効なまま入力が終了した場合は最後の区間を保持します。  
どちらの問い合わせも、デコーダーまたはデマルチプレクサーを所有するワーカーから呼び出します。

<a name="status-and-data-contracts"></a>

## ステータスとデータの仕様

ステータスを返すC APIでは、メモリー確保時の例外を`NO_MEMORY`に、ステータスを明示した内部エラーをそのステータスに、それ以外の例外を`INVALID_DATA`に変換します。C++例外はC APIの境界を越えません。  
SI処理で資源の確保に失敗すると、スナップショットを保ったままハンドルの処理を終了します。  
字幕処理で例外が発生した場合は、次の操作までにネイティブデコーダーを破棄するか、その描画キャッシュを無効にします。資源の確保に失敗したあと、呼び出し元は保持済みの出力を解放し、該当する生成側を破棄またはリセットできます。外部ライブラリで起きるあらゆるメモリー確保の失敗からの復旧を、ステータス変換が保証するわけではありません。  
`OK`、`AGAIN`、`END`は区別します。`CANCELLED`は古いエポックや取り消された操作を拒否したことを示します。`UNSUPPORTED`は利用できないコーデックまたはフォーマットです。`INVALID_DATA`は観測データまたは引数が不正であること、`IO_ERROR`は入力またはネイティブ側のI/Oが失敗したことを示します。  
`LIMIT`は設定された資源の上限を示します。個別の上限と時刻の扱いは、[SIバックエンド](#detailed-si)、[時刻付きデコード](#decode-loop)、[字幕アダプター](apple-playback.md)の設計判断を参照してください。  
`KirinoTime`は`valid`が真の場合、所属するエポック内の`value / timescale`秒を表します。  
メディアの時刻は呼び出し側の再生タイムラインに従います。SIの放送時刻とイベント時刻は、ARIBの日本標準時から変換したUnix時刻のUTC秒を使います。SIテキストの変換が不完全な場合は生データを保持します。  
色、レイアウト、再生時間が不明な場合は不明のまま扱います。

<a name="detailed-si"></a>

## 詳細SI

イベントの短形式テキストは全言語を記述子の順に保持します。拡張テキストの断片、結合した項目、グループの問題を示すフラグ、ジャンルの項目、未知の記述子のペイロードは、スナップショットが所有します。  
言語の優先順位に従って選んだイベント名のフィールドはありません。`programs`は取得中の状態と最後に完全な状態で公開したデータを分け、p/fが空だと確認できた場合も扱います。`service_details`は自TS・他TSのSDT区分と完全な放送識別情報を保持します。情報の完全性、保持期間、処理の上限は[詳細SIの仕様](#detailed-si)を参照してください。

<a name="inspect-example"></a>

## 解析コマンドの使用例

メディア依存ライブラリを使わない利用例をビルドするには、`KIRINO_ANALYSIS_ONLY=ON`で`kirino-inspect`をビルドします。`kirino-inspect --input <path> --max-bytes <n>`を実行すると、テーブルの状態と件数を1つのJSONにまとめて出力します。PAT、PMT、SDT、EIT、時刻がそろうか、バイト数の上限に達するか、有限入力のEOFに到達するか、割り込みで入力が取り消されるまで読み込みます。  
EOFを観測していない場合はバイト数の上限を優先します。JSONの要約には入力パスや番組テキストを含めません。  
`--output <new-path>`を追加すると、ローカルのサービス名、イベント名、名前の生バイト列、イベントの開始時刻を書き出します。既存の出力ファイルには書き込みません。この使用例では出力に使用する保持済みスナップショットを読む前に、解析ハンドルを破棄します。  
終了コードは準備完了またはEOFで0、バイト数または保持量の上限で3、無効な引数、I/Oエラー、資源確保の失敗で2です。シグナルで取り消した場合は128にシグナル番号を加えた値で、SIGINTでは130になります。  
取り消しによって、FIFOの読み出しの待機を中断します。

<a name="recording-time"></a>

## 録画時間

`kirino_demux_time_info`は入力に属する小さな値をコピーします。読み出し、シーク、解析、メモリー確保は行いません。`kirino_recording_time_probe`は、明示的に渡した独立した検証済みの読み手を使います。  
`kirino_demux_probe_time_info`は、再生入力の位置を変えたり再生中のSIを差し替えたりせず、その結果を反映します。  
任意で使う観測器をデマルチプレクサーに接続するときは、新規の連続モードで、まだどこにも接続しておらず、同じ入力の識別情報を持つ必要があります。末尾の観測には新しい取得エポックを使います。  
再生時間の確度、判定理由、観測した両端、シーク可否、既知のシーク範囲は独立したフィールドです。  
不明な再生時間は無効な時刻で表し、ゼロにはしません。上限や連続性の条件は[DVRと保存](../guides/dvr.md)を参照してください。プローブには`kirino_core`が必要です。  
SIだけを扱う利用者は引き続き`kirino_analysis`だけにリンクします。  
`kirino_recording_time_select_measurement`は録画時間の測定値を保持し、現在の取得で観測した連続性とシーク可否を反映します。同一録画のタイムラインを引き継いで開き直した場合は`kirino_recording_time_continue_measurement`で保持済みの測定値を使えます。  
`kirino_recording_seek_plan`は録画の経過時刻を物理バイト位置へ換算します。現在の取得範囲で有効な観測レートと基準位置を優先し、利用できない場合は録画全体の長さとバイト数を使います。  
前後の読み直し時間を指定すると、開始バイト位置と読み取り幅を返します。  
`kirino_recording_seek_estimate`は独立した読み手に渡すバイト位置と、その推定に使ったレートを返します。

<a name="observed-clock-and-program-views"></a>

<a name="clock-and-program-views"></a>

## 観測したクロックと番組のビュー

`KirinoAnalysisConfig.observe_clock`を有効にすると、選択サービスのPCR、PES、UTCの観測情報を上限内で収集します。低負荷の問い合わせにある`clock_mapping`と`clock_mapping_revision`は`clock`にあるTOT/TDTの取得状態と独立しています。  
`kirino_analysis_clock_snapshot`は、区間、UTCの上下限、観測点のスタンプをまとめたビューを返し、呼び出し元が所有します。スタンプは所有元から不透明な観測情報を借用します。  
`kirino_program_project`が完了するまでは所有元を保持してください。射影の結果は、選んだ過去の自TSのp/fデータとクロックの観測情報を所有します。不明、曖昧、情報の失効、完全に取得したうえでの不在の確認は、それぞれ別の結果として扱います。保持量と連続性は[クロックと番組のビュー](#clock-and-program-views)を参照してください。これらのAPIは`kirino_analysis`だけにリンクします。  
所有済みのデマルチプレクサーのパケットやデコード済みフレームのクロックスタンプは、`kirino_packet_clock_stamp`と`kirino_frame_clock_stamp`で借用できます。射影が終わるまでは所有元を保持してください。入力位置とPTSの正確な根拠がなかったり、フレームの時刻が推定値だったりする場合は、観測根拠を返しません。時刻の数値だけでその根拠を補うことはできません。  
独立した[解析ランナー](#bounded-runner)は、情報マスクと、入力、読み出し、保持量、期限の有限の上限を受け取ります。SI専用のファクトリーかメディアを明示したファクトリーを選び、1つのワーカーで処理を進めて問い合わせ、その不変の結果を保持してください。SI専用ライブラリは引き続きメディアフレームワークから独立しています。  
Apple向けの公開情報の問い合わせと独立した結果の変換は、[Apple向け再生API](apple-playback.md)を参照してください。簡潔なクロック情報の公開でも同じ射影規則を使い、全情報を取得できる独立したスナップショットAPIも利用できます。  
再生に対応していない場合でも、デマルチプレクサーを開いたときの報告に入力の判別根拠を保持します。

## TSデータ放送のイベント時刻

`kirino_broadcast_event_time_decode`は、イベントビューの時刻を型付きの値に変換します。  
変換結果には生のモードと値も含まれます。`kirino_broadcast_event_time_eligibility`は、イベントの受信完了位置と呼び出し元が渡す提示時計の根拠から、配信可能、保留、未対応を返します。  
NPTでは有効な参照を1つ渡してください。`kirino_broadcast_npt_project`はSTCから符号付きのNPTを計算します。  
呼び出し元が観測の識別、購読、イベントの順序を管理します。

## トラックの選択

`kirino_catalog_resolve_track`は指定されたトラックを、現在選択しているサービスのトラック一覧から探します。  
同じ入力ではトラックIDを使います。別の入力のTSでは、サービスの識別情報と一意のコンポーネントタグが必要です。  
`kirino_catalog_select_caption`はプレーンと指定IDから字幕コンポーネントを選びます。自動選択ではカタログ順を使います。B62の言語タグを指定すると該当するアセットを選び、B24の言語選択は字幕文書の選択時に行います。

<a name="video-color"></a>

## 映像の色メタデータ

`kirino/video_color.h`は`kirino_core`に属します。`kirino_video_color_resolve`は元の宣言と付随するCICPコード、画素のビット深度とレンジを受け取ります。`declared_fields`には、値が不明でも元の宣言に項目があれば対応するビットを立てます。元の宣言を優先し、レンジには画素形式の値を使います。  
解釈結果には補った項目と矛盾した項目を記録します。  
色の指定がない場合はBT.709を使います。PQまたはHLGでは原色と行列をBT.2020に補い、明示されている原色と行列もBT.2020であること、格納形式が10ビットであることを確認します。  
`kirino_video_color_canonical`は行列の5と6、および伝達特性の1、6、14、15を比較やタグ付けのために同じコードにそろえます。解釈結果では選んだ元のコードを保持します。  
`kirino_video_ycbcr_coefficients`はBT.601、BT.709、BT.2020の行列と、8または10ビットのリミテッド・フルレンジに対応する係数を返します。`kirino_video_linear_gamut`は対応する原色の恒等変換、BT.470 B/G・SMPTE 170M・BT.2020からBT.709への変換、BT.709からBT.2020への変換を返します。  
Appleの画像取得とYUV字幕合成はこれらの係数を使います。


<a name="bounded-runner"></a>

## 上限付き解析ランナー

開いた`KirinoSource`に対して、`KirinoAnalysisRequest.information`に必要な情報だけを指定します。  
`kirino_analysis_run_create`はSI・放送データ用、`kirino_media_analysis_run_create`はトラック・コーデックヘッダー・継続時間も取得する入口です。  
前者でメディアの情報を要求しても、暗黙にメディアバックエンドを起動しません。  
`step`、`query`、`result`は同じ所有ワーカーで直列化し、別スレッドからは`cancel`で読み取り待ちを解除します。  
破棄は実行中の`step`が戻ったあとに行います。  
上限ゼロの既定値は入力64 MiB、65536回の読み取り、5000 ms、保持32 MiB、32ハンドルです。  
期限には作成後の待機時間も含みます。通常の終端でも`step`は`KIRINO_OK`を返すので、`KirinoAnalysisRunState.end`と`status`を確認してください。要求達成、EOF、入力・読み取り・保持上限、期限、取り消し、I/O失敗は異なる終端です。  
`requested`、`satisfied`、`unsupported`を照合し、部分結果を完全な取得と扱わないでください。  
不変の結果は生成側の破棄後も利用できます。現在の進行は固定サイズの`query`、公開済みの内容は`result`で読みます。

## SIを自分の入力ループから解析する

`kirino_analysis_feed`は188・192・204バイトTSまたは生のTLVを受け付けます。  
物理バイト列の途中で分割しても構いませんが、オフセットを連続させてください。  
有限モードの不連続には新しいハンドル、連続モードには`kirino_analysis_begin_epoch`を使います。  
EOFでは`finish`で取得途中の状態を確定します。EOFで情報が欠けていても、空であることが確定した状態にはなりません。

```c
#include <kirino/analysis.h>

/* bytesは先頭物理オフセット0からの有限入力。 */
KirinoStatus inspect_bytes(const uint8_t *bytes, size_t size) {
    KirinoAnalysisConfig config = {0};
    KirinoAnalysis *analysis = NULL;
    KirinoSISnapshot *snapshot = NULL;
    KirinoStatus status = kirino_analysis_create(&config, &analysis);
    if (status != KIRINO_OK) return status;
    status = kirino_analysis_feed(analysis, bytes, size, 0);
    if (status == KIRINO_OK) status = kirino_analysis_finish(analysis);
    /* LIMITなどでも、保持できた部分情報を問い合わせられる。 */
    KirinoStatus published = kirino_analysis_snapshot(analysis, 0, &snapshot);
    kirino_analysis_destroy(analysis);
    if (published == KIRINO_OK) {
        const KirinoSISnapshotView *view = kirino_si_snapshot_view(snapshot);
        (void)view; /* 利用中はsnapshotを保持する。 */
        kirino_si_snapshot_release(snapshot);
    }
    return status == KIRINO_OK ? published : status;
}
```

SIテキストは`raw`と長さ、`utf8`と長さ、`encoding`、`complete`、`invalid_count`を組で扱います。  
NUL終端を仮定せず、不完全な変換を成功した文字列だけで置き換えないでください。  
イベントの拡張記述子は言語と番号の整合を確認した結合結果と、元の断片の両方を保持します。  
未知の記述子は生ペイロードを参照できます。自TS・他TS、サービスとの関連付けが未解決・一意・曖昧の各状態を区別し、数値のservice_idだけで別トランスポートの番組を結合しないでください。  
`KirinoSIState`は公開情報の品質、`KirinoAcquisitionItem`は今回の取得状態です。  
完全な旧版が残っていても新しい取得が`STALE`や`PARTIAL`なら、その状態を利用側へ伝えます。

<a name="decode-loop"></a>

## デコードの送受信ループ

パケットを受け取ったら`kirino_packet_run(packet)`のトラックとエポックを使ってデコーダーを作成します。  
取得したトラック・観測・構成リビジョンが変わったら作り直します。`reset`は元の構成内の状態を消す操作であり、別のrunへの再結合ではありません。`send`が`AGAIN`なら同じパケットを保持し、出力を受信してから再送します。

```c
#include <kirino/decode.h>

/* フレームはこの例では即時解放する。提示キューへ渡す場合は所有参照を移す。 */
static KirinoStatus receive_ready(KirinoDecoder *decoder) {
    for (;;) {
        KirinoFrame *frame = NULL;
        KirinoStatus status = kirino_decoder_receive(decoder, &frame);
        if (status != KIRINO_OK) return status;
        const KirinoFrameView *view = kirino_frame_view(frame);
        (void)view;
        kirino_frame_release(frame);
    }
}

static KirinoStatus send_packet(KirinoDecoder *decoder, const KirinoPacket *packet) {
    for (;;) {
        KirinoStatus status = kirino_decoder_send(decoder, packet);
        if (status != KIRINO_AGAIN) return status;
        status = receive_ready(decoder);
        if (status != KIRINO_AGAIN) return status;
    }
}
```

各送信後にも`receive_ready`で出力を回収します。入力EOFでは`drain`を呼び、`AGAIN`なら受信して再試行し、排出を受理したあとも`receive`が`END`を返すまで受信します。`INVALID_DATA`は局所的な不正データとして扱えますが、`NO_MEMORY`、`LIMIT`、`UNSUPPORTED`、`IO_ERROR`は別に処理します。`kirino_decoder_failure`には理由、ネイティブコード、入力消費の有無が含まれます。  
`source_pts`・`source_dts`・`source_duration`は入力の観測値、`pts`・`duration`は出力に使う時刻です。  
代替値には推定フラグが付き、元の時刻がなければ無効のままです。不正データで推定の連続性を失った区間を、直前の音声へ詰めてはいけません。デコーダーは再生時計を管理しません。  
映像のstrideは行あたりのバイト数、PCMのstrideは1サンプル進むバイト数です。  
プレーナーPCMでは1チャンネル分、インターリーブPCMでは全チャンネル分になります。  
ハードウェアフレームにはCPUプレーンがなく、ネイティブ画像へのアクセスにはAppleアダプターを使います。  
チャンネル数だけでスピーカー配置を推定しないでください。  
TSの放送データは[TSガイド](../guides/ts-broadcast-data.md)、MMTのアプリケーション制御と資源は[MMTガイド](../guides/mmt-broadcast-data.md)、履歴と保存は[DVRガイド](../guides/dvr.md)を参照してください。
