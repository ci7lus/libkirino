# DVRと録画の組み込み

ライブDVRは再生と同じ受信から履歴を保持し、表示中の位置から履歴再生へ移ります。`DVRSession`が履歴と保存ジョブを所有し、`PlaybackSession`が提示位置・シーク・ライブ復帰を制御します。同じ`LiveInputSession`を共有すると、再生・履歴・録画のために別々の受信接続を作らずに利用できます。

## 入力ごとの動作

| 入力 | 保持方式 | 利用方法 |
|---|---|---|
| TSライブ | 正規化した188バイトTSの履歴 | DVRへの移行、履歴シーク、ライブ復帰、書き出し・録画 |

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

## ライブへの復帰と封止

| `returnToLive(mode:)`のモード | 動作 |
|---|---|
| `.immediate` | 最新位置へ移ります。封止後は古い位置を失効させ、録画中なら継続中の受信へ合流し、録画がなければ新しい接続を始めます。 |
| `.catchUp(rate: 2)` | `1 < rate <= 2`で追いつきます。実際の提示位置で完了を判定し、同じリーダーで速度を1へ戻します。 |

未来上限などで履歴が`.sealed`になると追加保持を止め、追いつきを拒否します。独立した録画ジョブがあれば、録画用の同じ受信は続きます。履歴の封止、入力の終了、保存ジョブの終了は別の状態です。  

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

## C APIで組み込む

宣言は[`kirino/dvr.h`](../../core/include/kirino/dvr.h)、入力と解析の契約は[コアC API](../api/core.md)を参照してください。
