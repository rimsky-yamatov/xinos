#!/bin/sh -eu
# GitHubリリースに添付する配布物を dist/ に作る。
# 使い方: scripts/mkrelease.sh [バージョン(既定: git describe)]
# 事前に build-loader.sh と build-os.sh を実行しておくこと。
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

VERSION=${1:-$(git describe --tags --always --dirty 2>/dev/null || echo dev)}
VERSION=$(printf '%s' "$VERSION" | tr '/ ' '--')   # ファイル名に使えるようにする
DIST=${XINOS_DIST:-dist}

for F in build/Loader.efi kernel/kernel.elf; do
  [ -f "$F" ] || { echo "$F がありません。先に build-loader.sh / build-os.sh を実行してください" >&2; exit 1; }
done

rm -rf "$DIST"
mkdir -p "$DIST"
echo "XinOS $VERSION の配布物を $DIST/ に作ります"

# --- ISO (UEFI起動。永続化なしのRAMモード) ---
"$ROOT/scripts/mkiso.sh" > /dev/null
cp build/xinos.iso "$DIST/xinos-$VERSION.iso"
echo "  xinos-$VERSION.iso"

# --- 実機/VM用インストールイメージ (GPT: ESP + XINOSDISK)。ほぼ空白なのでzipで大きく小さくなる ---
INSTALL_IMG="build/xinos-$VERSION-install.img"
XINOS_INSTALL_IMG="$INSTALL_IMG" "$ROOT/scripts/mkinstall.sh" "${XINOS_DATA_MIB:-192}" > /dev/null
zip -q -9 -j "$DIST/xinos-$VERSION-install.img.zip" "$INSTALL_IMG"
rm -f "$INSTALL_IMG"
echo "  xinos-$VERSION-install.img.zip"

# --- QEMU用の永続ディスク (FAT32, ラベル XINOSDISK) ---
DISK_IMG="build/xinos-$VERSION-disk.img"
rm -f "$DISK_IMG"
XINOS_DISK="$DISK_IMG" "$ROOT/scripts/mkdisk.sh" "${XINOS_DISK_MIB:-64}" > /dev/null
zip -q -9 -j "$DIST/xinos-$VERSION-disk.img.zip" "$DISK_IMG"
rm -f "$DISK_IMG"
echo "  xinos-$VERSION-disk.img.zip"

# --- ライセンス文書 (Apache-2.0 / IPAフォント)。ISOには入らないので単体のzipにし、各イメージのzipにも同梱する ---
LICENSE_FILES="LICENSE NOTICE IPA_Font_License_Agreement_v1.0.txt"
zip -q -9 -j "$DIST/xinos-$VERSION-licenses.zip" $LICENSE_FILES
for Z in "$DIST/xinos-$VERSION-install.img.zip" "$DIST/xinos-$VERSION-disk.img.zip"; do
  zip -q -9 -j "$Z" $LICENSE_FILES
done
echo "  xinos-$VERSION-licenses.zip"

# --- チェックサム ---
(cd "$DIST" && sha256sum xinos-"$VERSION"* > SHA256SUMS)
echo "  SHA256SUMS"
echo
ls -l "$DIST"
