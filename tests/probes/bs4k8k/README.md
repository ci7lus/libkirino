# BS4K・BS8Kのプローブ

以下のコマンドはmacOSでリポジトリのルートから実行します。各プローブは`.local/build/bs4k8k-feasibility/`などの固定ディレクトリを使います。同じプローブの実行は一度に1つにしてください。製品で扱う形式と機能は[対応表](../../../docs/support-matrix.md)を参照してください。

## MMTサンプルとB62字幕文書を取り出す

次のソースと統合試験ファイルを用意します。環境変数にはそれぞれのローカルパスを指定してください。

| 環境変数 | 入力 |
| --- | --- |
| `LIBARIBTLV_SOURCE` | libaribtlvのリビジョン`91bafe32479141c660a334cc03aed1f9869a18a5`の変更のないチェックアウト |
| `B62_SOURCE` | B62版libaribcaptionのリビジョン`e214c13a8566382335817ce87b6dfcb882012cd3`の変更のないチェックアウト |
| `MMT_INTEGRATION_SOURCE` | プローブに組み込む統合試験のソースファイル |

```sh
python3 tests/probes/bs4k8k/mmt_probe.py \
  --tlv-source "$LIBARIBTLV_SOURCE" \
  --b62-source "$B62_SOURCE" \
  --integration-source "$MMT_INTEGRATION_SOURCE"
```

プローブはMMT抽出とB62字幕文書のデコードに別々の合成入力を使います。字幕の描画とEXIの処理は対象外です。

## HEVC Main 10の出力を調べる

`hevc_videotoolbox`と`hevc_metadata`を使える外部の`ffmpeg`、`ffprobe`、VideoToolboxサービスへのアクセスが必要です。

```sh
python3 tests/probes/bs4k8k/video_probe.py --label service
```

圧縮データのHLGメタデータ、VideoToolboxが出力するサーフェス、Metalで読み戻した画素を調べます。画面上の輝度や実時間再生の測定は別途必要です。  
圧縮データやパラメーターセットの保持を調べる場合は、Apple SiliconのMacで[開発手順](../../../docs/development.md)に従って依存ライブラリをビルドし、FFmpegのオブジェクトファイルと構成ヘッダーを残してください。入力生成用のFFmpegにはlibx265も必要です。以下の順で入力を生成し、同じビルドのプレフィックスを指定します。

```sh
python3 tests/probes/bs4k8k/video_probe.py --generate-codec-fixtures
python3 tests/probes/bs4k8k/video_probe.py --generate-storage-fixtures
python3 tests/probes/bs4k8k/video_storage_probe.py \
  --deps-prefix .local/prefix/video-owned/macos-arm64
```

## MediaExtensionのプロトコルを呼び出す

```sh
python3 tests/probes/bs4k8k/media_extension_probe.py
```

署名なしのバンドルをビルドし、同じプロセス内で合成ステレオPCMを供給します。Finderから実際に録画を開く手順は[開発と試験](../../../docs/development.md)にあります。
