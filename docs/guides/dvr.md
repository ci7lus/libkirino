# DVRと録画の組み込み

ライブDVRは再生と同じ受信から履歴を保持し、表示中の位置から履歴再生へ移ります。`DVRSession`が履歴と保存ジョブを所有し、`PlaybackSession`が提示位置・シーク・ライブ復帰を制御します。同じ`LiveInputSession`を共有すると、再生・履歴・録画のために別々の受信接続を作らずに利用できます。

## 入力ごとの動作

| 入力 | 保持方式 | 利用方法 |
|---|---|---|
| TSライブ | 正規化した188バイトTSの履歴 | DVRへの移行、履歴シーク、ライブ復帰、書き出し・録画 |
| MMTライブ | 完全な元のTLVパケットと独立した索引 | 同じDVR API。再開にIPヘッダーのコンテキスト、シグナリング、アクセス点が必要です。 |
| HTTPのTS録画 | 過去キャッシュ | [保持範囲をバイト単位で取得](../api/apple-playback.md#録画キャッシュの保持範囲)できます。時刻シークで再開に必要なデータがそろっていれば再取得が省かれます。 |
| HTTPのMMT録画 | キャッシュなし | 通常の録画再生・シーク。`buffering`は`.unsupported(.mmtTransport)`です。 |
| ローカル録画 | リングなし | ファイルを読み直す通常の録画シークを使います。 |

HTTP録画のキャッシュはライブの固定DVR窓ではありません。入力と能力スナップショットの詳細は[Apple入力API](../api/apple-input.md)を参照してください。

## 容量を指定する

過去容量`pastBufferBytes`をP、未来容量`futureBufferBytes`をFとすると、ライブの履歴容量はP+F、HTTP録画の過去キャッシュはPです。P=0ではFにかかわらずDVRと過去キャッシュを無効にします。負値、正値で188バイト未満の値、加算のオーバーフローは拒否します。TSは188バイト単位へ切り下げます。容量は時間長を保証しません。  
`DVRResourceLimits`は履歴以外に索引、初期化情報、リーダー、保存ジョブ、書き込みキュー、書き出し中の保持、スナップショットにも上限を設けます。総量はプロセス全体のRSS制限ではなく、管理する保持容量と予約量の制限です。ライブ入力側にも別の受信・購読キューの予算があります。

```swift
import Foundation
import KirinoPlayer

func makeDVR() throws -> DVRSession {
    let buffers = PlaybackBufferConfiguration(
        pastBufferBytes: 32 * 1024 * 1024,
        futureBufferBytes: 16 * 1024 * 1024)
    let limits = try DVRResourceLimits().recommended(for: buffers)
    return try DVRSession(configuration: DVRConfiguration(
        buffers: buffers, resourceLimits: limits))
}
```

`recommended(for:)`はTS/MMT共通の推奨総量を計算し、他の個別上限は維持します。無効な個別上限を修復する処理ではありません。MMTの履歴パーサー用の予約も必要なため、P+Fだけを総上限に指定しないでください。

## 共有受信で再生する

次の関数は利用側で作ったライブ入力と再生セッションを受け取ります。入力のHTTP要求には`.live`を指定してください。

```swift
func prepareLive(
    input: LiveInputSession,
    playback: PlaybackSession
) async throws -> DVRSession {
    let dvr = try makeDVR()
    try await dvr.start(input)
    do {
        _ = try await playback.prepare(input)
        return dvr
    } catch {
        _ = await dvr.cancel()
        throw error
    }
}
```

`PlaybackSession.prepare(_:buffering:resourceLimits:service:)`でライブの`PlaybackSourceContext`を準備すると、共有入力とDVRをまとめて作成できます。その場合の所有者は`playback.dvrSession`です。HTTP録画にも同じオーバーロードで過去キャッシュを指定できます。  
P=0の`DVRSession.start(_:)`は履歴用のバックグラウンド受信を始めません。再生側や録画側の受信権とは独立しています。最後の受信権を解放すると受信を取り消し、終了を待ちます。

## 履歴へ移り、範囲を選ぶ

通常のライブ視聴中は履歴が循環します。`enterDVR(_:)`は実際の提示位置を同じ受信・サービス・時系列の履歴位置Aへ対応付け、その位置を基準に`[max(0, A-P), A+F)`のバイト範囲を固定します。既に受信した先読みもFに含みます。一時停止やシークで固定範囲は動きません。

```swift
func replayEarliestRetained(
    playback: PlaybackSession, dvr: DVRSession
) async throws {
    _ = try await playback.enterDVR(dvr)
    let snapshot = try await dvr.snapshot()
    guard snapshot.rangesComplete, let range = snapshot.ranges.first else {
        return
    }
    let position = try snapshot.position(in: 0, at: range.begin.time)
    let result = try await playback.playDVR(dvr, at: position)
    _ = result.actual
}
```

`snapshot.ranges`は再開可能な時系列ごとの範囲です。保持バイト範囲全体がシーク可能とは限りません。`rangesComplete`が偽なら範囲一覧は完全ではなく、空配列だけで履歴なしとは判断できません。`snapshot.position(in:at:)`で位置を作り、履歴再生中は`seekDVR(to:)`で移動します。要求位置、デコード開始点`accessPoint`、実際の提示位置`actual`は区別します。  
`DVRPosition`にはDVR・入力・サービス・時系列・索引の同一性が含まれます。秒数だけを保存して別の受信へ流用せず、範囲更新や復旧後には新しいスナップショットから取得してください。

## ライブへの復帰と封止

| `returnToLive(mode:)`のモード | 動作 |
|---|---|
| `.immediate` | 最新位置へ移ります。封止後は古い位置を失効させ、録画中なら継続中の受信へ合流し、録画がなければ新しい接続を始めます。 |
| `.catchUp(rate: 2)` | `1 < rate <= 2`で追いつきます。実際の提示位置で完了を判定し、同じリーダーで速度を1へ戻します。 |
| `.preserveDelay` | 未封止で受信・取り込みが続く履歴の固定範囲を解放し、同じリーダーで1倍速再生を続けます。 |

未来上限などで履歴が`.sealed`になると追加保持を止め、追いつきを拒否します。独立した録画ジョブがあれば、録画用の同じ受信は続きます。履歴の封止、入力の終了、保存ジョブの終了は別の状態です。  
`.preserveDelay`は現在の遅れを引き継ぎますが、一定の遅延時間を保証しません。一時停止中は凍結した提示位置から再生を再開します。遅れた位置が循環履歴から追い出されても、自動的にライブへ飛びません。利用側で即時復帰を選択できます。復帰の進行と失敗は`dvrReturnUpdates()`で購読できます。

## 履歴を書き出す・受信を録画する

`export(_:to:options:)`は既に保持した範囲を書き出し、`record(from:to:options:)`はライブ端または指定した履歴位置から録画を続けます。保存前に範囲と資源を予約し、既存ファイルは上書きしません。履歴から受信中の録画へ移る位置は一度だけ固定します。

```swift
func saveRange(
    dvr: DVRSession, range: DVRRange, destination: URL
) async throws -> TSWriteResult {
    let job = try await dvr.export(
        range, to: destination,
        options: TSWriteOptions(synchronizeToStorage: true))
    return await job.result()
}
```

継続録画は`let job = try await dvr.record(from: .liveEdge, to: destination)`で始め、`try await job.finish()`で終了を要求してから`await job.result()`を待ちます。取消は`await job.cancel()`です。`TSWriteJob`という名前でも、MMTでは元のTLVを保存し、`savedOriginalTLV`が真になります。TSでは全PIDを保ち、192・204バイトの外装を除いた188バイトパケットを保存します。別形式への変換や再エンコードはしません。  
結果の`end`で完了・終了要求・取消・入力終了・キュー上限・I/O失敗を区別します。`actualRange`は初期化情報を含む実際の範囲で、要求範囲と一致するとは限りません。`partialFile`、`completePacketBytes`、`fileSize`、`unsavedAcceptedBytes`、`savedRange(at:)`も確認してください。`flushCompleted`、`closeCompleted`、`storageSyncCompleted`は別々の完了条件です。ジョブ開始の成功だけで保存完了とは判断しません。部分ファイルは結果を確認したうえで利用側が扱います。

## 障害を扱う

`status()`は履歴を列挙するスナップショットとは別に、受信・窓・メモリ・録画可否を取得します。`DVRFailure.context`には操作、失敗段階、原因、資源の要求量・使用量・上限、取得可能な状態が含まれます。容量不足、初期化情報不足、位置の追い出し、入力終了、入力失敗を分けて扱ってください。  
`restartReception()`は必要な場合に履歴と受信の対応を作り直します。録画の終了処理中や履歴リーダーを利用中には実行できません。履歴再生を終了し、録画ジョブの結果を回収してから呼びます。明示的に`finish()`したセッションと取消済みセッションは再開できません。入力そのものの再作成が必要という失敗もあります。  
`finish()`は履歴への取り込みを終了し、継続録画へ終了を要求して各保存ジョブの結果を待ち、保持済み範囲を残します。`cancel()`は取消完了と保存ジョブの結果を返します。保存済みの結果オブジェクトは所有者を取り消した後も参照できます。

## C APIで組み込む

宣言は[`kirino/dvr.h`](../../core/include/kirino/dvr.h)、入力と解析の契約は[コアC API](../api/core.md)を参照してください。

### HTTP録画のキャッシュ

`kirino_remote_cache_retained_range(cache, &begin, &end)`で`true`が返された場合に限り、元ファイルの保持範囲を`[begin, end)`として参照できます。

### ライブDVR

1. `KirinoDVRLimits`の各上限を設定し、`kirino_dvr_validate_limits`で検査します。`kirino_dvr_recommended_total_bytes`は総量の計算用です。索引件数の自動設定には`KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES`を使います。明示的な0は無効です。
2. `kirino_dvr_create`で所有者を作り、`kirino_dvr_bind_source`で生入力・受信・接続を関連付けます。`kirino_dvr_feed`へ元の入力オフセットとバイト列を渡します。前方の欠落は部分パケットを破棄し、新しい履歴時系列を始めます。
3. `kirino_dvr_snapshot`と`kirino_dvr_position`から位置を取得します。提示位置から移る場合は`kirino_dvr_resolve_source_position`で同じ受信との対応を解決します。`kirino_dvr_entry_prepare`後に準備内容を確認し、`kirino_dvr_entry_commit`で固定範囲とリーダーを確定します。未確定のリーダーは読めません。中止時は`kirino_dvr_entry_abort`を使います。
4. `kirino_dvr_reader_source`の借用コールバックを、返された時計の関連付けとともにデマルチプレクサーへ接続します。コールバックの利用中はリーダーを保持します。TSとTLVの座標・タイムスケールを混同しないでください。
5. `kirino_dvr_export_create`または`kirino_dvr_record_create`で保存ジョブを作り、`kirino_ts_write_job_run`または`step`で進めます。`run`は入力やファイルI/Oで待つため、UIスレッドや受信ロック内で呼びません。結果とスナップショットを含む所有ハンドルは対応する`release`で解放します。

Cの戻り値と結果の`reason`は別々に確認します。保存可否は再開根拠、デコード可否はコーデックと機器に依存します。録画開始UTCの根拠が不足する場合も、推測値で補わず不明として扱います。
