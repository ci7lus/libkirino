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
ネイティブコードと依存ライブラリは最適化を有効にしたままデバッグ情報付きでビルドされ、動的ライブラリのdSYMがXCFrameworkに同梱されます。パッケージの生成時とリリースの準備・確定時には、各アーキテクチャのUUIDとデバッグ情報の有無が検査されます。デバッグ情報のない依存プレフィックスは`build_package.sh`で再ビルドされます。解析には[クラッシュ情報の解析手順](../docs/validation/sdk-release.md#クラッシュ情報を解析する)を参照してください。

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

<a name="relink-reader"></a>

## 変更したFFmpegでアプリとMediaExtensionを再リンクする

`KirinoMediaReader`に静的に含まれるのはlibkirinoのリーダー、コア、解析処理です。アプリと拡張の両方から、アプリに同梱するFFmpegの動的ライブラリが使われます。署名済みのアプリ内でライブラリを置き換えると署名の検証に失敗する場合があるため、次の手順で両ターゲットをビルドし直します。

1. 配布版と同じ`CorrespondingSource.tar.xz`を展開します。`libkirino-source/`で、既存のパッチを適用したFFmpegに対する変更を`patch -p1`で適用できる差分にします。前節に従い、パッチを`dependencies/patches/ffmpeg/`に保存し、`dependencies/lock.json`の`dependencies.ffmpeg.patches`の末尾に`path`と`sha256`を追加します。`SOURCE-MANIFEST.json`の`files`には同じ相対パスをキーに、`sha256`と`mode`（通常ファイルは10進数の420）を登録します。
2. 次の例ではApple Silicon向けに拡張用の依存ライブラリとローカルパッケージを作成し、サンプルアプリと拡張を再リンクします。出力先には未使用のディレクトリを指定してください。

   ```sh
   python3 scripts/dependencies.py build --destination macos-arm64 --app-extension \
     --prefix .local/prefix/relink/macos-arm64 --verify
   python3 scripts/apple_package.py --prefix macos-arm64=.local/prefix/relink/macos-arm64 \
     --build-root .local/build/relink --output .local/relink/KirinoPlayer
   python3 scripts/apple_consumer.py build --destination macos-arm64 \
     --package .local/relink/KirinoPlayer --media-extension --configuration Release
   ```

3. Intel向けには`macos-x86_64`で依存ライブラリをビルドします。ユニバーサル版のSDKを作るには、両方の`--prefix`を同じ`apple_package.py`の呼び出しに指定します。
4. 利用側のアプリでは、配布元が提供するソースまたは再リンク用のオブジェクトと手順を使います。Xcodeではパッケージ参照を生成したローカルパッケージに変更し、アプリの`KirinoPlayer`と拡張の`KirinoMediaReader`を一緒に更新します。[組み込み手順](../docs/guides/media-reader.md)に従い、両ターゲットを再ビルドします。Finderで使うには、利用者自身の署名と拡張用プロファイルが必要です。

### アプリの配布元が用意するもの

[LGPL 2.1第6条](../dependencies/patches/ffmpeg/COPYING.LGPLv2.1)の（a）に沿って再リンクに必要な資料を提供する場合は、次を配布物に含めます。同条（d）に沿ってダウンロードで提供する場合は、同じ場所から同等の方法で取得できるようにします。

- FFmpegの使用とライセンスの明示、ライセンス本文、必要な著作権表示、配布版に対応する変更済みFFmpegを再現できるSDKの対応ソース
- アプリと拡張の両方を変更版FFmpegと再リンクできるソースまたはオブジェクト、必要なデータ、ビルドスクリプト、ツールのバージョン、署名手順。SDKの対応ソースに利用側のアプリ固有のファイルは含まれません。
- 利用者が自分で使うための変更と、その変更のデバッグに必要なリバースエンジニアリングを認める利用条件

配布元の秘密鍵は含めません。再リンク後に必要な署名資格と、署名できない場合に使えない機能を明記し、実際の配布条件とあわせてライセンスの要件を確認してください。
