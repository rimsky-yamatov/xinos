# XinOS の機能

MikanOS をベースにした x86-64 UEFI OS の、現時点の機能の一覧です。使い方の詳細は [README](../README.md) を参照してください。
**動作確認は QEMU のみです。実機での動作は未確認です。**

## 起動
- UEFI からローダ(`BOOTX64.EFI`)が `kernel.elf` を読み込んで起動します。
- 黒背景に金色の「XinOS」と、Windows XP 風の進捗バーを約5秒表示してから、デスクトップに移ります。
- ISO(RAMボリューム。変更は残らない)と、GPT付きインストールイメージ(永続ディスク付き)の2通りで起動できます。

## ストレージと永続化
- 対応デバイス: **NVMe**(512B/4Kn)、**SATA(AHCI)**、**USBメモリ(Mass Storage)**、virtio-blk(QEMU用)。ディスク全体・GPT・MBR のパーティションを探します。
- ボリュームラベルが `XINOSDISK` の FAT32 だけをルートとして使い、**それ以外のボリュームには書き込みません**(読み取りもしません)。
- 起動時にボリューム全体をRAMへ読み込みます(最大 256MiB)。変更したブロックだけを書き戻し、コマンド終了ごと・`reboot`/`poweroff` 時・ファイル変更の約2秒後に自動で反映します。
- `sync` で手動の書き戻し、`disk` でマウント元(デバイス名・位置)を表示します。
- 永続ボリュームが見つからないときは、ISO内のRAMボリュームで動きます(変更は再起動で消えます)。

## ファイルシステム
- FAT32 上のディレクトリ(`/apps` `/home` `/samples` `/icons` `/desktop` `/menu` など)。ファイル名は 8.3 形式です。
- プロンプトにカレントディレクトリを表示します。相対パス・`.`・`..` が使えます。アプリの `fopen` も、実行した端末のカレントディレクトリが基準です。
- ファイルとフォルダの作成・更新日時を UEFI の時計から記録します(`ls -l` と Files に表示)。
- ゴミ箱(`trash` で移動、`restore` で復元、`emptytrash` で空にする)があります。

## 入力デバイス
- キーボード・マウスは **xHCI(USB3)のUSB機器**のみです。ノートPC内蔵のPS/2キーボードは動きません。
- USB は xHCI ホストコントローラに加え、HID(キーボード・マウス)と Mass Storage のクラスドライバを備えます。

## デスクトップ
- 左下の「XinOS」ボタンでスタートメニュー、デスクトップのアイコンはダブルクリックで起動します。
- アイコンとメニューは、ボリューム上のファイルから**動的に**作られます(`/desktop/*.LNK` `/menu/*.LNK` `/icons/*.XIC`)。シェルの `link` / `unlink` で追加・削除できます。
- タスクバーに開いているウィンドウが並び、前面化・最小化・復元ができます。右端に日時を表示します。
- ゴミ箱アイコンは、中身があると見た目が変わります。

## アプリ
- **Files**(`filer`): フォルダ移動、新しいフォルダ、名前変更、ゴミ箱、復元、完全削除。Ctrl/Shift クリックの複数選択、コピー/切り取り/貼り付け、ドラッグ&ドロップ(フォルダ・別ウィンドウ・ゴミ箱アイコン・エディタ)に対応します。
- **Editor**(`edit`): 保存・開く・検索・元に戻す/やり直す、範囲選択とクリップボード(ウィンドウ間で共有)、行番号、現在行の強調、UTF-8 の日本語表示(入力は ASCII のみ)、`.xh` と `.xa` の色分け。
- **ターミナル**(XinTerm)とシェル: `help` `ver` `uname` `uptime` `echo` `clear` `ls` `cat` `date` `memstat` `cd` `pwd` `mkdir` `rmdir` `rm` `touch` `mv` `sync` `disk` `trash` `restore` `emptytrash` `link` `unlink` `lspci` `lsusb` `reboot` `poweroff` など。パイプが使えます。
- **標準プログラム**: `wc` `head` `tail` `grep` `sort` `more` `cp`。
- MikanOS 由来のアプリ: `tedit` `paint` `gview`(画像ビューア) `blocks` `cube` `stars` `eye` `mandel` `timer` など。

## プログラミング言語
- **`xasm`**: 簡易アセンブリ言語とVM。レジスタ `a b c d`、算術・比較・分岐・`push`/`pop`/`call`/`ret`・メモリ参照・入出力の命令を持ちます(`apps/xasm/xvm.hpp`)。
- **`xhl`**: xasm へコンパイルして実行する簡易高水準言語(`.xh`)。`var`、`if`/`else`、`while`、引数なしの `func`、整数と文字リテラル、C風の `printf`(`%d` `%c` `%s` `%%`)と `scanf`(`%d` `%c`、EOF は `-1`)。`-S` で生成コードだけ表示します。
- サンプルは `/samples` にあります(`hello.xh` `demo.xh` `primes.xh` `input.xh` `hello.xa`)。

## 配布とビルド
- `scripts/mkiso.sh`(ISO)、`mkinstall.sh`(GPT付きインストールイメージ)、`mkdisk.sh`(QEMU用の永続ディスク)で作れます。
- `scripts/mkrelease.sh` が配布物をまとめ、`v*` タグの push で GitHub Actions がリリースに添付します。
- `scripts/smoke-test.py` で、QEMU のヘッドレス起動と画面の描画を確認できます。

## 制限
- ストレージは NVMe・SATA(AHCI)・USBメモリのみ(SDカード、RAIDモードのSATA、4Kn のUSBメモリは未対応)。
- 永続ボリュームは最大 256MiB。ファイル名は 8.3 形式。エディタの入力は ASCII のみ。
- ローダは署名されていないため、実機では Secure Boot を無効にする必要があります。
