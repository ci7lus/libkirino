# KirinoPlayer SDKの導入と配布

<a name="install-a-release"></a>

## リリースをインストールする

Xcodeで`https://github.com/ci7lus/libkirino.git`をパッケージ依存関係に追加し、公開されているタグのバージョンを選びます。アプリのターゲットに`KirinoPlayer`製品を追加してください。SwiftPMはXCFrameworkのZIPをタグの`Package.swift`に記載されたチェックサムと照合します。  
手動で導入する場合は、同じリリースから`KirinoPlayer-<タグ>.zip`と`SHA256SUMS`を取得します。`shasum -a 256`でZIPのSHA-256を求め、対応する行と照合してください。ZIPを展開し、`KirinoPlayer`ディレクトリをXcodeのローカルパッケージとして追加します。  
SDKに同梱する`CorrespondingSource.tar.xz`は、リリースの`KirinoPlayer-<タグ>-Source.tar.xz`からも取得できます。展開した`libkirino-source/packaging/REBUILD.md`に、SDKの再ビルド手順と、変更した依存ライブラリをアプリに組み込む方法があります。

## 配布ファイルを作成する

リリース担当者は、ビルド前に`SDKVersion.json`のバージョンとビルド番号を設定します。タグはバージョンの先頭に`v`を付けたものです。配布済みの成果物を変更するときは新しいバージョンを使います。

1. ビルド対象のコミットに作業ツリーが一致する状態で、リポジトリのルートから次を実行します。

   ```sh
   ./scripts/build_package.sh
   python3 scripts/apple_release.py prepare
   ```

2. `.local/releases/<タグ>/Package.swift`をリポジトリのルートにコピーし、そのファイルだけをコミットします。生成されたマニフェストは、準備したXCFrameworkのZIPとそのSHA-256を指定しています。

3. 作業ツリーがコミットと一致する状態で配布ファイルを確定します。ビルド元のコミットと異なる箇所はルートの`Package.swift`だけにしてください。

   ```sh
   python3 scripts/apple_release.py finalize
   ```

4. `.local/releases/<タグ>/Assets/`で`shasum -a 256 -c SHA256SUMS`を実行します。SDKのZIP、各XCFrameworkのZIP、対応ソース、SPDX部品表のチェックサムを照合できます。部品表にはバイナリのビルド元と対応ソースのコミットを記録します。

ビルド対象のコードや依存を変更した場合はSDKから作り直してください。別のリリース候補を用意するには、`prepare`と`finalize`に同じ新しいディレクトリを`--candidate`で指定します。  
手元から公開する場合は、`gh release create`の`--target`に`finalize`が示すコミットを指定し、`Assets/`の全ファイルを下書きに添付してから公開します。公開後は、そのタグを指定してXcodeからパッケージを解決し、ダウンロードした成果物のチェックサムを照合してください。
