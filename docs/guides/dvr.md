# DVRと録画の組み込み

## ライブへの復帰と封止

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
