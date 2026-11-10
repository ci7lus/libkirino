# KirinoPlayerの再ビルド

macOSで、Metalツールを含むXcode、Swift 6、Python 3.12以降、CMake 3.28以降、Ninja、make、GNU互換のpatchを用意してください。利用側のサンプルアプリもビルドする場合はXcodeGen 2.44.1を使います。  

## SDKをビルドする

```sh
./scripts/build_package.sh
```

パッケージにはKirinoPlayerのSwiftソース、KirinoAppleBridgeと各動的依存ライブラリのXCFrameworkが入ります。利用側はXcodeでパッケージを追加すればビルドできます。依存ライブラリのプレフィックスやビルド用の環境変数をアプリに設定する必要はありません。
