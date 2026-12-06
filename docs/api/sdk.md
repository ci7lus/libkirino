# KirinoSDK

## sbomData()

`KirinoSDK.sbomData() throws -> Data`は、アプリがロードした`KirinoAppleBridge.framework`からSBOMを読み込みます。戻り値は[SPDX 3.0.1第6章「Serialization in JSON-LD」](https://spdx.github.io/spdx-spec/v3.0.1/serializations/#serialization-in-json-ld)に沿ったJSON-LDのバイト列です。  
フレームワークまたはSBOMが見つからない場合は`CocoaError.fileReadNoSuchFile`を投げます。ファイルの読み込みに失敗した場合は、そのエラーを呼び出し元に伝えます。

## ビルド元の識別

製品から`hasPrerequisite`で参照する`libkirino build source revision`の`software_packageVersion`に、ビルド元のコミットIDを記録します。未コミットの変更がある場合は、コミットIDの末尾に`-dirty.`とソース一覧のSHA-256を付け、コミットへのダウンロードURLを省きます。  
SHA-256を再計算するには、対応ソースの`SOURCE-MANIFEST.json`から`files`を取り出します。Pythonの`json.dumps(files, sort_keys=True, separators=(',', ':'))`で直列化した文字列をUTF-8に変換し、そのバイト列のハッシュを求めます。

[アプリからSBOMを取得する](../guides/sbom.md)
