# 開発と試験

KirinoMacはファイル・HTTP入力を使ってKirinoPlayerを操作するサンプルアプリです。入力形式と機能の組み合わせは[対応表](support-matrix.md)を参照してください。以下のコマンドはリポジトリのルートで実行します。

## サンプルアプリをビルドする

Apple SiliconのMacでは、次のコマンドで依存ライブラリとサンプルアプリをビルドします。

```sh
python3 scripts/dependencies.py build --destination macos-arm64 --verify
python3 scripts/apple_consumer.py build --destination macos-arm64 --deps-prefix .local/prefix/macos-arm64
```

## 変更に対応する試験を実行する

個別に実行する場合は、macOS用の依存とコアを先にビルドします。下記はApple Silicon向けです。

```sh
python3 scripts/dependencies.py build --destination macos-arm64 \
  --prefix .local/prefix/macos-arm64 --verify
cmake -S . -B .local/build/core -G Ninja -DBUILD_TESTING=ON \
  -DCMAKE_C_COMPILER="$(xcrun -f clang)" -DCMAKE_CXX_COMPILER="$(xcrun -f clang++)" \
  -DCMAKE_OSX_SYSROOT="$(xcrun --sdk macosx --show-sdk-path)" \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DKIRINO_DEPS_PREFIX="$PWD/.local/prefix/macos-arm64"
cmake --build .local/build/core
```

合成入力が必要な場合は次を実行します。共有先にある入力の再生成は元のチェックアウトで行ってください。

```sh
ctest --test-dir .local/build/core --output-on-failure
swift test --package-path apple --scratch-path .local/build/apple
```
