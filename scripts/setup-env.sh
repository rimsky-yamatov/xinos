#!/bin/sh -eu
# XinOS のビルドに必要な外部環境を用意する。
#   XINOS_ELF_DIR : MikanOS用 x86_64-elf (newlib / libc++ / freetype) の展開先 (既定 $HOME/osbook/x86_64-elf)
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
