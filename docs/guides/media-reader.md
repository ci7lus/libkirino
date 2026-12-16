# macOSアプリにMediaExtensionを組み込む

macOS 15.4以降のarm64・x86_64で使えます。アプリの開発者がFinderで扱う拡張子とリーダーで受け付ける録画形式を選びます。SDKの追加だけではFinderに登録されません。以下のファイルはリポジトリまたは対応ソースの`libkirino-source/`にあります。

## 対象形式を選ぶ

サンプルの`examples/apple-player/PackageFormatReader.m`では登録した拡張子だけを受け付けます。拡張子の大文字と小文字は区別しません。`.mmts`にはMMT/TLVを、TS系にはMPEG-TSを[`KirinoCreateMediaReader`](../api/media-reader.md)で指定するため、拡張子を`.mmts`に変えたTSは拒否されます。

## アプリと拡張を設定する

1. アプリには`KirinoPlayer`、ExtensionKit拡張には同じパッケージの`KirinoMediaReader`を追加します。`examples/apple-player/package-extension.yml`を参考に、拡張で`PackageFormatReader.m`をコンパイルし、`MediaExtension.framework`をリンクします。
2. `examples/apple-player/format-reader.yml`を参考に、拡張の`EXAppExtensionAttributes`にある`MTFileNameExtensionArray`と`MTUTTypeArray`に対象の拡張子とUTIを指定します。MMTSにはアプリと共通のUTIを使い、型宣言の`UTTypeConformsTo`の先頭に`com.apple.mediaextension-content`を置きます。対象外の形式の型宣言は除きます。
3. TS系をFinderで扱う場合は`examples/apple-player/transport-preview.yml`のQuick Look拡張も組み込みます。システムの標準リーダーが優先される場合に備え、プレビュー用に`.kirinoql`の一時リンクを使います。リーダーにもこの拡張子と専用UTIを登録し、`PreviewViewController.swift`内のリーダーIDを自分の拡張のBundle IDに合わせます。`.mts`と`.m2ts`はUTIが共通なので、`KirinoTransportExtensions`にも許可する拡張子を指定します。MMTSだけを扱う場合はQuick Look拡張と`.kirinoql`の登録を省きます。
4. アプリの`Contents/Extensions/`にリーダー拡張を、`Contents/Frameworks/`に両製品の動的依存ライブラリを各1コピー埋め込みます。リーダー拡張の`LD_RUNPATH_SEARCH_PATHS`に`@executable_path/../../../../Frameworks`を追加します。`KirinoMediaReader`は静的にリンクされるため、埋め込み対象から外します。
5. リーダー拡張の`APPLICATION_EXTENSION_API_ONLY`とApp Sandboxを有効にし、`extensions/media-reader/format-reader.entitlements`を設定します。自分のTeam IDとBundle IDに対応するプロファイルで署名します。[AppleのFormat Readerの要件](https://developer.apple.com/documentation/mediaextension/format-reader-entitlement)を確認してください。

## ローカルパッケージでサンプルをビルドする

`--reader-extensions`で`ts`、`m2ts`、`mts`、`mmts`から登録する拡張子を選べます。省略すると全種類が登録されます。次の例ではMMTSだけを登録します。Intel向けには`macos-x86_64`を指定します。

```sh
python3 scripts/apple_consumer.py build --destination macos-arm64 \
  --package .local/packages/KirinoPlayer --media-extension --configuration Release \
  --reader-extensions mmts
```

署名引数を省略するとアドホック署名になり、Finderでの動作は確認できません。開発用の署名には`--development-team`でTeam IDを、`--media-extension-profile`でリーダー拡張用の開発プロファイル名を指定します。署名後にアプリを開き、システム設定で対象の拡張を有効にします。配布時は[再リンク手順](../../packaging/REBUILD.md#relink-reader)も参照してください。
