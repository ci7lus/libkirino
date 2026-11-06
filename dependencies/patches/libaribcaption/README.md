# libaribcaptionパッチ

対象は[依存ロック](../../lock.json)で指定するlibaribcaptionのB62フォークです。字幕の描画にはCoreTextを使います。ライセンスは[依存ライブラリの告知](../../NOTICE.md)を参照してください。対象ファイルのISCの著作権表示と許諾文を保持します。

| パッチ（適用順） | 対象と動作 |
| --- | --- |
| [0001-premultiply-region-canvas-fills](0001-premultiply-region-canvas-fills.patch) | 字幕領域の塗りつぶしでは、RGBの各成分にアルファを乗算してRGBAバッファーに書き込みます。 |
| [0002-report-missing-drcs-text](0002-report-missing-drcs-text.patch) | 未定義のDRCSを下駄記号に置き換えた場合はフラグを付け、字幕本文に含まれる通常のU+3013と区別します。 |
| [0003-coretext-font-fallback](0003-coretext-font-fallback.patch) | CoreTextで指定されたフォントファミリーを照合し、文字ごとに設定順でフォールバック候補を選びます。 |
| [0004-apple-default-wide-glyph-fallback](0004-apple-default-wide-glyph-fallback.patch) | Apple環境では、日本語以外の既定のサンセリフに続く候補にHiragino Sansを使います。 |
| [0005-coretext-replace-msz-halfwidth-glyphs](0005-coretext-replace-msz-halfwidth-glyphs.patch) | 中型文字（MSZ）の半角置換にOpenTypeの`hwid`を使います。選んだフォントの字形がセル幅に収まる場合に適用します。CoreTextの半角パッチの作者はci7lusです。 |
| [0006-profile-c-initialization](0006-profile-c-initialization.patch) | プロファイルCでは各ステートメントの表示位置を左上に置き、DRCSを初期化します。テキストデータユニットごとに文字サイズと色を初期化します。 |
| [0007-b62-empty-document-clears](0007-b62-empty-document-clears.patch) | B62のライブ・セグメント運用で段落に表示内容がない場合に画面消去を通知します。ライブ運用では先行する表示の継続指定も判定します。 |
| [0008-b62-segment-cues-last-until-replaced](0008-b62-segment-cues-last-until-replaced.patch) | セグメント運用で`end`と`dur`の両方を省略した段落は、次の文書が届くまで表示します。ライブ運用と番組運用の既定値は5秒です。 |

プロファイルCの表示状態はARIB TR-B14 Version 6.7-E1（Volume 3 Section 4、6.7.1〜6.7.4節、表6-13）を参照します。B62文書のセグメント運用と時刻制御はARIB STD-B60のOPM 1、TMD 15に対応します。
