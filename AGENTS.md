# libkirinoで作業するエージェントへ

## 着手時

1. `git rev-parse --git-dir`と`git rev-parse --git-common-dir`を比較する。linked worktreeなら、再開時も含め、最初に`python3 scripts/worktree.py setup`を実行する。`conflict`・`collision`は解消してから進む。
2. `git status --short`と`git log -8 --oneline`を確認する。他者の変更を巻き戻さず、混在するcheckoutでbranch切替・stash・checkoutをしない。指示なくworktreeを作成したりbranchを移動したりしない。
3. [対応表](docs/support-matrix.md)、[開発と試験](docs/development.md)、[再ビルド手順](packaging/REBUILD.md)、依頼に対応するコード・試験を読む。実装済みと検証済みを区別する。
4. `git rev-parse --path-format=absolute --git-common-dir`の出力の親を元checkoutとして、その`.local/agent/project-context.md`を読む。そこから再利用許諾の確定・訂正記録、参照先、task記録へ進む。
5. 過去の引き継ぎは元checkoutの`.local/agent/worktree-archives/*/handoff.md`も探す。親ディレクトリ名が`.tmp-`で始まるものは除く。該当する`handoff.md`があれば先に読み、相対パスは元checkout、コードは記録の適用commitを基準に解決する。

コミット外資料がなければ不足を報告し、その資料に依存する判断だけを保留する。公開コードで可能な作業は続け、ホーム全体を探索しない。古いメモより現在の依頼・コード・確定済み設計を優先する。

## 公開文書と内部記録

### 日本語とMarkdown

- 文書とコミットメッセージは日本語で書く。公開Markdownの本文と見出しはJTF日本語標準スタイルガイドを基本とする。和文と英数字の間は原則として詰め、補足には全角括弧`（）`を使って内外を詰める。API名、識別子、コマンド、URL、英文・数式の括弧、数値と単位記号の間隔、引用と第三者原文は保つ。
- 本文で表示上の改行を入れるときは、前の行の末尾に半角スペースをちょうど2つ付け、次の行に本文を続ける。本文同士の区切りに空行を使わない。表示上の改行を意図しない和文は、文の途中でソースを折り返さず、前後を空白なしでつなぐ。
- 見出し、箇条書き、表、コードブロック、引用、独立したアンカーの前後には、Markdownの構造に必要な空行を保つ。これらの区切りと本文の最終行には改行用のスペースを付けない。コード例、引用、第三者ライセンスの原文には本文の整形規則を適用しない。
- 文書を移動・統合したらREADMEを含む参照元を更新する。公開前に差分とMarkdownの表示を確認し、意図した改行、表、コード例、リンク先と見出しアンカーを確かめる。配布用のリンクは成果物内の配置を基準に確認する。内部用の見出し・アンカーを残すのは既存リンクに必要な場合に限る。

## 作業と記録の分離

- 配置は`scripts/worktree.py`を正とする。共有symlinkは読み取り専用とする。ただし、`scripts/dependencies.py`は共有先の`.local/cache`に依存アーカイブを一時ファイルとして取得し、チェックサムが一致したものだけを保存する。依存・patch変更後は`setup`を再実行する。他worktreeのbuild、生成プロジェクト、実行中の成果物を共有して書き換えない。
- libkirinoの台帳・手順・引き継ぎは元checkoutの`.local/agent/`に置く。linked worktreeの`.local/agent/`は元checkoutの`.local/agent/worktrees/<task>/`を指す。記録は自身のtask領域に書き、検証レポートは`.local/reports/`に置く。linked worktreeからは他taskと元checkoutの台帳を参照するだけにとどめる。
- worktreeの作成・統合、記録の整理、build・packageの後片付け、履歴整理の前には、元checkoutの`.local/agent/agent-operations.md`の該当手順を読む。資料がない場合も、他者の変更、原本、実行中の成果物を変更・削除しない。
- worktree・branchの削除は利用者の指示に従う。worktreeを削除する前に処理の停止と`summary.md`の保存を確認する。
- task記録を削除するのは、利用者が対象のtaskを指定して削除を指示した場合に限る。`python3 scripts/worktree.py records`で対象が`finished`であることを確かめる。変更を統合または放棄し、後続作業に必要な判断と検証結果を転記してから`python3 scripts/worktree.py prune <task>`を実行する。
- `.local/`は`git check-ignore`で除外を確認し、コミットしない。`git add -f`で迂回しない。

## 実装と検証

- 処理の入出力・利用箇所・Apple API依存と、既存実装・試験・依存patchを確認し、配置理由を設計または作業記録へ残す。共通解析・メディア処理はC++20とC ABI、再生制御はSwift、Apple型変換はObjective-C++を使う。
- 試作段階ではAPI・ABI・パッケージ構成の破壊的変更を許容し、互換性だけの旧層は残さない。利用箇所・試験・文書を更新し、機能要件や対象OSを無断で縮小しない。
- 自前コードの再利用は、対象・条件を含む確定済み許諾と訂正記録を確認する。LICENSEやsource headerの不在だけで確認済みの許諾を覆さない。第三者の出自・表示は別に確認する。
- 本体はMPL 2.0。依存のライセンス、変更履歴、再build方法、必要な表示を保つ。ライセンス境界や必須機能を変える場合は利用者へ確認する。
- 変更箇所に対応する試験から始める。Swiftの再生制御、複数の機能、共通の時刻処理やデコード、依存ライブラリやパッチを変更した場合はSwiftの全スイートを実行する。全件で失敗した試験は単独でも再実行し、両結果を報告する。fixture・実機の不足をPASSにしない。
- build先はdestination・構成・依存ごとの固定パスを再利用し、prefixのmanifestとハッシュを確認する。macOSサンプルは`scripts/build_macos_app.sh`を使う。不要な一時生成物だけを停止確認後に削除し、原本と現行の増分cacheを保つ。

## 音声・画面の取得

- `scripts/debug_capture.py`を使い、固定ヘルパー`.local/debug-capture/KirinoCapture.app`を再利用する。  
- `status`と必要に応じて権限要求のない`preflight`で確認する。新規許可、TCC reset、設定操作は自動実行しない。権限不足は未実施とし、独立した試験を続ける。検証済みPIDとそのウィンドウだけを取得し、マイク・全画面・他アプリ・既定音声routeを変更しない。CUA画像をネイティブ取得の代替証拠にしない。

## Gitと公開

- GitHubリポジトリの作成・forkは禁止。push、release、store uploadは利用者の指示に従い、個別作業の完成を公開承認と扱わない。
- mainへの統合はmainにrebase後、元checkoutがmainで未コミット変更のない場合だけfast-forwardし、履歴を直線に保つ。
- 件名は`type(scope): 日本語の要約`または`type: 日本語の要約`とする。本文を加える場合は件名との間に空行を置く。
- 作業したエージェントが自身の名義とメールアドレスを判断し、`git commit --trailer "Co-authored-by: エージェント名 <メールアドレス>"`でtrailerを付ける。本文との間に空行を置き、同一のtrailerは重複させない。コミット後に件名とtrailerを確認する。
