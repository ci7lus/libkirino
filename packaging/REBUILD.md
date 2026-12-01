# KirinoPlayerの再ビルド

macOSで、Metalツールを含むXcode、Swift 6、Python 3.12以降、CMake 3.28以降、Ninja、make、GNU互換のpatchを用意してください。利用側のサンプルアプリもビルドする場合はXcodeGen 2.44.1を使います。  
以下のコマンドは、Gitから取得したリポジトリのルート、または対応ソースを展開した`libkirino-source/`で実行します。

## SDKをビルドする

```sh
./scripts/build_package.sh
```

macOS向けのarm64・x86_64と、iOS実機・iOS Simulator向けのarm64をまとめてビルドします。生成先は`.local/packages/KirinoPlayer/`です。このディレクトリは実行のたびに置き換わります。Xcodeでローカルパッケージとして追加し、`KirinoPlayer`製品を選択してください。  
パッケージにはKirinoPlayerのSwiftソース、KirinoAppleBridgeと各動的依存ライブラリのXCFrameworkが入ります。利用側はXcodeでパッケージを追加すればビルドできます。依存ライブラリのプレフィックスやビルド用の環境変数をアプリに設定する必要はありません。  
Gitからビルドする場合、依存ライブラリのソースは[lock.json](../dependencies/lock.json)に記載されたURLから取得します。対応ソースからのビルドでは`upstream/`に同梱されたアーカイブを使います。どちらもSHA-256を照合し、ロックに記載された順番でパッチを適用します。

## 変更した依存ライブラリでアプリをビルドする

以下はApple SiliconのMacでFFmpegなどの依存ライブラリを編集し、利用側のアプリに組み込む例です。

1. 同じチェックアウトで依存ライブラリを使うビルドを止めてください。次のコマンドは固定版のソースを展開し、パッチ適用済みの各ライブラリを編集用のディレクトリにコピーします。

   ```sh
   python3 - <<'PY'
   import json
   import shutil
   import sys
   from pathlib import Path

   sys.path.insert(0, "scripts")
   from dependencies import source_for

   work = Path(".local/work-source")
   work.mkdir(parents=True, exist_ok=False)
   lock = json.loads(Path("dependencies/lock.json").read_text())
   for name, dep in lock["dependencies"].items():
       shutil.copytree(source_for(name, dep), work / name)
   PY
   ```

2. `.local/work-source/`内の対象ライブラリを編集し、専用のインストール先にビルドします。

   ```sh
   python3 scripts/dependencies.py rebuild --destination macos-arm64 \
     --work-source .local/work-source --prefix .local/prefix/modified-macos
   ```

3. 同じインストール先を指定してサンプルアプリをビルドします。

   ```sh
   python3 scripts/apple_consumer.py build --destination macos-arm64 \
     --deps-prefix .local/prefix/modified-macos \
     --build-root .local/build/consumer-modified/macos-arm64
   ```

## 変更をSDKと対応ソースに含める

変更をパッチとして`dependencies/patches/`に保存し、[lock.json](../dependencies/lock.json)の対象ライブラリの`patches`に適用順とSHA-256を記録します。FFmpegでは変更したファイルの日付入り告知も更新してください。  
Gitチェックアウトでは追加したパッチをステージします。展開した対応ソースでは、新しいファイルを`SOURCE-MANIFEST.json`の`files`に登録します。その後、`./scripts/build_package.sh`を実行してください。SDKの生成にはロックから構築した依存ライブラリを使います。  
生成したSDKには、依存元のアーカイブ、パッチ、ライセンス、ビルドスクリプトを収録した`CorrespondingSource.tar.xz`が入ります。アプリに組み込む際に必要な表示は[依存ライブラリの告知](../dependencies/NOTICE.md)を参照してください。
