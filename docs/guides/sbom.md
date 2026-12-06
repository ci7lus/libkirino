# アプリからSBOMを取得する

アプリのターゲットに`KirinoPlayer`製品を追加し、次のように[KirinoSDK.sbomData()](../api/sdk.md)を呼び出します。アプリ側でSBOMをコピーする必要はありません。

```swift
import KirinoPlayer

let data = try KirinoSDK.sbomData()
```

SBOMの`@graph`にはSDKのバージョンとビルド元、依存ライブラリのライセンスと取得元、適用したパッチ、ARIB外字表の出典が含まれます。  
依存ライブラリのライセンスを調べるには、そのパッケージから`hasDeclaredLicense`の関係をたどり、参照先の`simplelicensing_licenseExpression`を読み取ります。  
配布物全体の検証にはSDK直下の`SBOM.spdx.jsonld`と`Package.mtree`を使ってください。
