# libaribtlvパッチ

対象は[依存ロック](../../lock.json)で指定するlibaribtlv 0.2.0です。パッチにはlibaribtlvと同じMITライセンスを適用します。C++の呼び出し側とライブラリは、ビルド対象ごとに同じパッチを適用したヘッダーでビルドしてください。

| パッチ（適用順） | 対象と動作 |
| --- | --- |
| [0001-bounded-allocation-domain](0001-bounded-allocation-domain.patch) | デマルチプレクサーとそのコンテナーが、呼び出し側の指定したメモリーリソースで確保・解放します。 |
| [0002-information-profile](0002-information-profile.patch) | PlaybackとInformationで収集する信号を選びます。InformationはMPUメディアを組み立てません。 |
| [0003-repeat-information-observations](0003-repeat-information-observations.patch) | 有効なMH-EIT、MH-SDT、MH-TOTを受信のたびに通知します。 |
| [0004-bs-present-following-profile](0004-bs-present-following-profile.patch) | PlaybackとInformationで、MH-EIT p/fのセクション0を現在番組、1を次番組として処理します。 |
| [0005-stateless-information-receipts](0005-stateless-information-receipts.patch) | 情報取得用の通知では、受信したセクションの所有権と重複判定を呼び出し側で管理できます。 |
| [0006-package-scoped-product-inventory](0006-package-scoped-product-inventory.patch) | 完全なPLTとMPTから、パッケージ単位でトラック一覧とその取得経路を通知します。 |
| [0007-route-time-evidence](0007-route-time-evidence.patch) | 圧縮IPの経路、NTPヘッダー、MPTの時刻情報、コンポーネントタグの有無と値を報告します。 |
| [0008-ordinary-ip-contexts](0008-ordinary-ip-contexts.patch) | 通常のIPv4・IPv6のUDPヘッダーとチェックサムを検査し、同一フローのMMTPを振り分けます。 |
| [0009-media-provenance](0009-media-provenance.patch) | メディアの入力範囲と受信したタイムスタンプを示し、サンプルからその取得元をたどれるようにします。 |
| [0010-timing-receipts](0010-timing-receipts.patch) | 時刻の対応を受信した位置と内容をC・C++の利用側に渡し、該当するサンプルに結び付けます。 |
| [0011-arib-access-unit-order](0011-arib-access-unit-order.patch) | 時刻付きMFUの順序とHEVCの画像境界を、観測したAU順序とHEVC構文から決定します。 |
| [0012-received-mpu-head](0012-received-mpu-head.patch) | MPUの先頭とRAPの受信状態を保持し、フラグメントが欠けた場合はAUの順序番号を無効にします。 |
| [0013-used-mpu-timing](0013-used-mpu-timing.patch) | 各アクセスユニットに実際に使ったMPUの時刻情報を記録します。 |
| [0014-configuration-change-continuity](0014-configuration-change-continuity.patch) | 伝送経路・コーデック・タイムスケールが同じMPTの宣言変更では、MPUの組み立てを継続し、構成変更を通知します。 |
| [0015-product-application-signalling](0015-product-application-signalling.patch) | ARIB-HTML5のサービス記述子と、指定した経路から受信したMH-AITのメッセージを渡します。 |
| [0016-product-application-data](0016-product-application-data.patch) | 指定したアプリケーションのデータを収集し、資源の削除とリセットを利用側に通知します。 |
| [0017-bs4k-application-resources](0017-bs4k-application-resources.patch) | BS4Kアプリケーションの伝送情報を使って資源を識別し、受信したデータを組み立てます。 |
| [0009-application-presentation-signalling](0009-application-presentation-signalling.patch) | 要求されたLCTの受信完了位置と、EMTが通知するNPT・UTCの対応を報告します。 |
| [0018-directory-index-catalogue](0018-directory-index-catalogue.patch) | DDMT・DAMTのコンポーネント、MPU、ディレクトリの対応をコールバック中に参照できる一覧で渡します。 |
| [0019-first-framed-packet-offset](0019-first-framed-packet-offset.patch) | 入力区間で最初に確定したTLVパケットのバイト位置を報告します。 |

パッケージ、経路、現在・次番組の扱いはARIB TR-B39 2.5-E1の13.1、14.3.1、18.1、34.1〜34.3、34.17節を参照します。時刻付きMFUの順序は同規格の第1部第7編5.5.2.3節、表5-15・5-17に従います。IPとUDPのチェックサムはRFC 791の3.1節、RFC 768、RFC 2460の8.1節に基づきます。
