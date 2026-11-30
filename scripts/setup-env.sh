#!/bin/sh -eu
# XinOS のビルドに必要な外部環境を用意する。
#   XINOS_ELF_DIR : MikanOS用 x86_64-elf (newlib / libc++ / freetype) の展開先 (既定 $HOME/osbook/x86_64-elf)
# --- 必要なコマンドの確認 ---
MISSING=""
for CMD in clang ld.lld llvm-ar nasm mcopy xorriso sfdisk python3 iasl git curl make zip; do
  command -v "$CMD" > /dev/null 2>&1 || MISSING="$MISSING $CMD"
done
if [ -n "$MISSING" ]; then
  echo "足りないコマンド:$MISSING" >&2
  echo "Debian/Ubuntu: sudo apt install clang lld llvm nasm mtools xorriso fdisk python3 acpica-tools uuid-dev build-essential git curl zip" >&2
  exit 1
fi

ELF_DIR=${XINOS_ELF_DIR:-$HOME/osbook/x86_64-elf}
ELF_URL=${XINOS_ELF_URL:-https://github.com/uchan-nos/mikanos-build/releases/download/v2.0/x86_64-elf.tar.gz}

if [ -d "$ELF_DIR/include" ] && [ -d "$ELF_DIR/lib" ]; then
  echo "x86_64-elf: $ELF_DIR (取得済み)"
else
  TMP=$(mktemp -d)
  echo "x86_64-elf を取得します: $ELF_URL"
  curl -fsSL -o "$TMP/x86_64-elf.tar.gz" "$ELF_URL"
  mkdir -p "$(dirname "$ELF_DIR")"
  tar xzf "$TMP/x86_64-elf.tar.gz" -C "$(dirname "$ELF_DIR")"
  rm -rf "$TMP"
  echo "x86_64-elf: $ELF_DIR"
fi

# --- edk2 (UEFIローダのビルドに使う) ---
#   XINOS_EDK2     : edk2 のチェックアウト先 (既定 $HOME/edk2)
#   XINOS_EDK2_TAG : 取得するタグ (既定 edk2-stable202511。動作確認済み)
EDK2=${XINOS_EDK2:-$HOME/edk2}
EDK2_TAG=${XINOS_EDK2_TAG:-edk2-stable202511}

if [ -d "$EDK2/MdePkg" ]; then
  echo "edk2: $EDK2 (取得済み)"
else
  echo "edk2 ($EDK2_TAG) を取得します"
  git clone -q --depth 1 --branch "$EDK2_TAG" https://github.com/tianocore/edk2.git "$EDK2"
  # BaseTools のビルドに必要な brotli だけをサブモジュールから取得する
  git -C "$EDK2" submodule update --init --depth 1 \
    BaseTools/Source/C/BrotliCompress/brotli \
    MdeModulePkg/Library/BrotliCustomDecompressLib/brotli
  echo "edk2: $EDK2"
fi

# --- edk2 の設定ファイルと BaseTools ---
if [ ! -f "$EDK2/Conf/tools_def.txt" ]; then
  mkdir -p "$EDK2/Conf"
  for T in tools_def build_rule target; do
    case $T in
      tools_def) DST=tools_def.txt ;;
      build_rule) DST=build_rule.txt ;;
      target) DST=target.txt ;;
    esac
    cp "$EDK2/BaseTools/Conf/$T.template" "$EDK2/Conf/$DST"
  done
  echo "edk2: Conf を作成しました"
fi

if [ -x "$EDK2/BaseTools/Source/C/bin/GenFw" ] || [ -x "$EDK2/BaseTools/Source/C/bin/GenFw.exe" ]; then
  echo "edk2 BaseTools: ビルド済み"
else
  echo "edk2 BaseTools をビルドします"
  make -C "$EDK2/BaseTools" -j"$(nproc 2>/dev/null || echo 2)" > /dev/null
fi
