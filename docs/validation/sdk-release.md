# KirinoPlayer SDKの導入と配布

<a name="install-a-release"></a>

## リリースをインストールする

Xcodeで`https://github.com/ci7lus/libkirino.git`をパッケージ依存関係に追加し、公開されているタグのバージョンを選びます。アプリのターゲットに`KirinoPlayer`製品を追加してください。SwiftPMはXCFrameworkのZIPをタグの`Package.swift`に記載されたチェックサムと照合します。  
手動で導入する場合は、同じリリースから`KirinoPlayer-<タグ>.zip`と`SHA256SUMS`を取得します。`shasum -a 256`でZIPのSHA-256を求め、対応する行と照合してください。ZIPを展開し、`KirinoPlayer`ディレクトリをXcodeのローカルパッケージとして追加します。  
macOSのMediaExtensionには同じパッケージの[`KirinoMediaReader`](../guides/media-reader.md)を使います。SDKに同梱する`CorrespondingSource.tar.xz`は、リリースの`KirinoPlayer-<タグ>-Source.tar.xz`からも取得できます。展開した`libkirino-source/packaging/REBUILD.md`に、SDKの再ビルド手順と、[変更したFFmpegでアプリと拡張を再リンクする手順](../../packaging/REBUILD.md#relink-reader)があります。

## クラッシュ情報を解析する

動的ライブラリのXCFrameworkには各環境のバイナリと同じUUIDのdSYMが同梱されます。SDKのZIPとSwiftPM用の各XCFrameworkのZIPの両方に含まれます。展開後の配置は`<名前>.xcframework/<環境>/dSYMs/<名前>.framework.dSYM`です。  
`KirinoPlayer`のSwiftソースはアプリのビルド時にコンパイルされ、静的ライブラリの`KirinoMediaReader`は拡張のバイナリへリンクされます。この2つに専用のdSYMは同梱されません。アプリと拡張のRelease構成でDebug Information Formatを`DWARF with dSYM File`（`DEBUG_INFORMATION_FORMAT=dwarf-with-dsym`）に設定し、配布したアプリのXcodeアーカイブを保管してください。  
解析するクラッシュ情報のBinary Imagesセクションで、対象のライブラリ、アーキテクチャ、UUIDを確認します。同じリリースのSDKを展開し、次の例でバイナリとdSYMのUUIDを照合してください。macOSのUniversal版はarm64とx86_64のUUIDがそれぞれ表示されます。

```sh
SLICE=Artifacts/KirinoAppleBridge.xcframework/macos-arm64_x86_64
DSYM="$SLICE/dSYMs/KirinoAppleBridge.framework.dSYM"
xcrun dwarfdump --uuid "$SLICE/KirinoAppleBridge.framework/KirinoAppleBridge"
xcrun dwarfdump --uuid "$DSYM"
```

Xcodeでの解析には展開したdSYMを利用します。コマンドでアドレスを調べる場合は、`LOAD_ADDRESS`にBinary Imagesにある対象ライブラリの先頭アドレス、`CRASH_ADDRESS`に調べるスタックフレームのアドレスを設定し、次を実行してください。`-arch`にはクラッシュ情報のアーキテクチャを指定します。

```sh
atos -arch arm64 -o "$DSYM/Contents/Resources/DWARF/KirinoAppleBridge" \
  -l "$LOAD_ADDRESS" "$CRASH_ADDRESS"
```

最適化のため、インライン展開などでソース行とスタックフレームが1対1で対応しない場合があります。ビルド時のローカルパスは固定のパスに置換され、dSYMにソース本文は含まれません。コードを確認するには同じリリースの対応ソースを使ってください。  
別のビルドのdSYMは、ソースとバージョンが同じでもUUIDが異なると使えません。配布したバイナリに対応するdSYMを保管してください。詳細はAppleの[dSYMの確認手順](https://developer.apple.com/documentation/xcode/locating-a-missing-debug-symbol-file)を参照してください。

## GitHub Actionsで公開する

PRを自動作成するには、リポジトリの**Settings → Actions → General**で**Allow GitHub Actions to create and approve pull requests**を有効にします。

1. `SDKVersion.json`のバージョンとビルド番号を確認し、`main`で`release_prepare`を実行します。ワークフローはSDKをビルドして配布候補を保存し、ルートの`Package.swift`を更新するPRを作成します。PR本文でビルド元のコミットと配布候補を確認できます。
2. PRでCIの実行承認を求められたら、書き込み権限を持つ人が**Approve workflows to run**を選びます。PRの差分とCIの結果を確認し、`main`にマージします。
3. `main`で`release_finalize`を実行するときは、`pull_request`にマージしたPRの番号を入力します。ワークフローはSDKの部品表にあるビルド元のコミットを準備時のコミットと照合し、各XCFrameworkのZIPをマージ後の`Package.swift`にあるチェックサムと照合します。配布ファイルをGitHub Releaseの下書きに添付してから公開します。

配布候補の保存期限が過ぎた場合や、ビルド元とマージ結果の間でルートの`Package.swift`以外に差分がある場合は、最新の`main`で準備からやり直してください。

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
