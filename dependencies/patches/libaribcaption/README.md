# libaribcaptionパッチ

対象は[依存ロック](../../lock.json)で指定するlibaribcaption 1.1.2（コミット`c64c23b8905ba514b87c9789269e9f66f949ffe0`）です。字幕の描画にはCoreTextを使います。対象ファイルのISCの著作権表示と許諾文を保持します。

| パッチ（適用順） | 対象と動作 |
| --- | --- |
| [0001-premultiply-region-canvas-fills](0001-premultiply-region-canvas-fills.patch) | 字幕領域の塗りつぶしでは、RGBの各成分にアルファを乗算してRGBAバッファーに書き込みます。 |
