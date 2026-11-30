#!/bin/sh -eu
# GitHubリリースの説明文(Markdown)を標準出力へ書く。
# 使い方: scripts/release-notes.sh <バージョン(タグ名)>
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
VERSION=${1:?"使い方: $0 <バージョン>"}

cat <<EOT
# XinOS $VERSION

MikanOS をベースにした x86-64 UEFI OS です。**QEMU でのみ動作確認しています(実機は未確認)。**
機能の一覧は [docs/features.md](https://github.com/rimsky-yamatov/xinos/blob/$VERSION/docs/features.md) を参照してください。

## 配布物

| ファイル | 内容 | 使い方 |
| --- | --- | --- |
| \`xinos-$VERSION.iso\` | 起動用ISO(UEFI)。永続化なしのRAMモード | QEMU や USB メモリ(\`dd\`)で試す |
| \`xinos-$VERSION-install.img.zip\` | GPT付きインストールイメージ(EFI 80MiB + 永続領域 192MiB) | 展開して \`dd\` でディスクへ書く。内容は全て消えます |
| \`xinos-$VERSION-disk.img.zip\` | 永続ディスク(FAT32、ラベル \`XINOSDISK\`、64MiB) | QEMU で ISO と一緒に接続すると、変更が残ります |
| \`xinos-$VERSION-licenses.zip\` | LICENSE / NOTICE / IPAフォントのライセンス | 各イメージの zip にも同梱しています |
| \`SHA256SUMS\` | 上のファイルのチェックサム | \`sha256sum -c SHA256SUMS\` |

## 使い方

### QEMU で ISO を起動する
\`\`\`sh
cp /usr/share/OVMF/OVMF_VARS_4M.fd vars.fd
qemu-system-x86_64 -m 1G -cpu qemu64 \\
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \\
  -drive if=pflash,format=raw,file=vars.fd \\
  -drive format=raw,media=cdrom,readonly=on,file=xinos-$VERSION.iso \\
  -device nec-usb-xhci,id=xhci -device usb-mouse -device usb-kbd
\`\`\`

### 永続ディスクを付けて起動する(変更が再起動後も残る)
\`xinos-$VERSION-disk.img.zip\` を展開し、上のコマンドに次の2つのオプションを足します(NVMe/SATA/USBでもよい)。
\`\`\`sh
  -drive file=xinos-$VERSION-disk.img,if=none,id=xinosdisk,format=raw \\
  -device virtio-blk-pci,drive=xinosdisk,disable-modern=on
\`\`\`
ターミナルで \`disk\` と打つと、マウント元が表示されます。

### インストールイメージをディスクへ書く
\`\`\`sh
unzip xinos-$VERSION-install.img.zip
# 書き込み先を lsblk などで必ず確認すること(そのディスクの内容は全て消えます)
sudo dd if=xinos-$VERSION-install.img of=/dev/<対象ディスク> bs=4M conv=fsync status=progress
\`\`\`
書き込み後は、UEFI(BIOS)の設定で **Secure Boot を無効** にして、そのディスクから起動してください(ローダは署名されていません)。
キーボードとマウスは **xHCI(USB3)のUSB機器** のみ対応です。

EOT
# --- 変更点 (直前のタグからのコミット。タグが無ければ最近の50件) ---
REF=$VERSION
git rev-parse -q --verify "refs/tags/$VERSION" > /dev/null 2>&1 || REF=HEAD
PREV=$(git describe --tags --abbrev=0 "$REF^" 2>/dev/null || true)
if [ -n "$PREV" ]; then
  echo "## $PREV からの変更"
  echo
  git log --no-merges --pretty='- %s' "$PREV..$REF"
else
  echo "## 最近の変更"
  echo
  git log --no-merges -n 50 --pretty='- %s' "$REF"
fi
