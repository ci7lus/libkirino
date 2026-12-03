# 開発と試験

KirinoTestはファイル・HTTP入力を使ってKirinoPlayerを操作するサンプルアプリです。入力形式と機能の組み合わせは[対応表](support-matrix.md)、ビルドツールと依存ライブラリの用意は[SDKの再ビルド手順](../packaging/REBUILD.md)を参照してください。以下のコマンドはリポジトリのルートで実行します。

## サンプルアプリを起動する

Apple SiliconのMacでは次のコマンドでSDKとアプリをビルドし、KirinoTestを開きます。

```sh
./scripts/build_macos_app.sh
open .local/build/package-consumer/xcode/Build/Products/Debug/KirinoTest.app
```

Intel向けは`./scripts/build_macos_app.sh macos-x86_64`でビルドします。生成先は`.local/build/package-consumer/macos-x86_64/xcode/Build/Products/Debug/KirinoTest.app`です。  
iPhoneで起動するには、開発用署名と`io.github.ci7lus.libkirino.test`に使用できるプロビジョニングプロファイルを用意します。デベロッパモードを有効にしてペアリングした端末を選んでください。次のスクリプトはその端末にサンプルアプリをインストールして起動します。

```sh
xcrun devicectl list devices
./scripts/run_ios_app.sh --device DEVICE_ID --development-team TEAM_ID
```

## 再生情報の比較用コードを生成する

`InformationContent.swift`は`PlaybackTypes.swift`と`InformationSnapshot.swift`の公開フィールドから生成します。生成と照合にはswift-format 602.0.0とリポジトリ直下の`.swift-format`を使います。通常のビルドには生成済みのファイルを使います。

```sh
python3 scripts/generate_information_content.py
python3 scripts/generate_information_content.py --check
```

## 変更に対応する試験を実行する

Apple SiliconのMacでは次のコマンドで、依存の準備、入力の生成、CヘッダーのC11・C++20でのコンパイル、ネイティブ試験、対象のSwiftスイートの実行までを行えます。入力の生成にはlibx264、AAC、MPEG-2でエンコードできる`ffmpeg`を用意してください。生成先の`.local/fixtures/`と`.local/acceptance/`を他のチェックアウトと共有する環境では、個別の試験を使います。

```sh
python3 scripts/check_public.py
```

このコマンドはCTestの`acceptance`ラベルを除外します。実録画、GPU、実表示・実音、iOS実機が必要な試験は、それぞれ必要な入力やデバイスを用意して実行してください。  
個別に実行する場合は、macOS用の依存とコアを先にビルドします。下記はApple Silicon向けです。

```sh
python3 scripts/dependencies.py build --destination macos-arm64 \
  --prefix .local/prefix/video-owned/macos-arm64 --verify
cmake -S . -B .local/build/core -G Ninja -DBUILD_TESTING=ON \
  -DCMAKE_C_COMPILER="$(xcrun -f clang)" -DCMAKE_CXX_COMPILER="$(xcrun -f clang++)" \
  -DCMAKE_OSX_SYSROOT="$(xcrun --sdk macosx --show-sdk-path)" \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DKIRINO_DEPS_PREFIX="$PWD/.local/prefix/video-owned/macos-arm64"
cmake --build .local/build/core
```

合成入力が必要な場合は次を実行します。共有先にある入力の再生成は元のチェックアウトで行ってください。

```sh
python3 tests/probes/generate_apple_fixtures.py
python3 tests/integration/generate_cases.py
.local/build/core/mmt_analysis_tests --write-fixture .local/fixtures/mmt-information.mmts
```

<a name="choose-the-test-scope"></a>

変更した機能から試験を選びます。たとえばDVRのネイティブ試験とSwift試験は次のように指定します。

```sh
ctest --test-dir .local/build/core -R 'dvr|remote_cache|recording_origin' \
  --no-tests=error --output-on-failure
swift test --package-path apple --scratch-path .local/build/apple \
  --filter 'DVR|RemoteRecordingCache|LivePause'
```

再生制御、時刻処理、デコード、複数の機能にまたがる変更、依存やパッチの変更には全スイートを使います。実時間のSwift試験は直列に実行してください。全件実行で失敗した試験は同じ入力・構成で個別にも実行し、両方の結果を記録します。

```sh
ctest --test-dir .local/build/core --output-on-failure
swift test --package-path apple --scratch-path .local/build/apple
```

## 静的解析

C、C++、Objective-C、Objective-C++の解析にはclang-tidy 21.1.6と、上記のCMake設定で生成する`compile_commands.json`を使います。

```sh
python3 -m venv .local/tools/clang-tidy-21.1.6
.local/tools/clang-tidy-21.1.6/bin/python -m pip install 'clang-tidy==21.1.6'
python3 scripts/clang_tidy.py -p .local/build/core \
  --clang-tidy .local/tools/clang-tidy-21.1.6/bin/clang-tidy
```

単独ビルドするプローブを含めるには`--probe-prefix .local/prefix/video-owned/macos-arm64`を追加します。

## Finderで録画を開く

Apple SiliconのMacでKirinoTestのMediaExtensionを使うには、フォーマットリーダー用のエンタイトルメントと、`io.github.ci7lus.libkirino.test.formatreader`用の開発プロファイルが必要です。`KIRINO_DEVELOPMENT_TEAM`にTeam ID、`KIRINO_FORMAT_READER_PROFILE`にインストール済みのプロファイル名を設定してください。

```sh
python3 scripts/dependencies.py build --destination macos-arm64 --app-extension --verify
python3 scripts/apple_consumer.py build --destination macos-arm64 --media-extension \
  --configuration Release --deps-prefix .local/prefix/media-extension/macos-arm64 \
  --development-team "$KIRINO_DEVELOPMENT_TEAM" \
  --media-extension-profile "$KIRINO_FORMAT_READER_PROFILE"
```

生成したKirinoTest.appを開き、システム設定でKirinoFormatReaderとKirinoTransportPreviewを有効にします。Finderでローカルの録画を選択し、スペースキーで開きます。配布用SDKの作成は[SDKリリース手順](validation/sdk-release.md)を参照してください。
