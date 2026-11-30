#!/bin/sh -eu
# MikanLoaderPkg (UEFIブートローダ) を edk2 でビルドし、Loader.efi を build/ に置く。
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/scripts/env.sh"
if [ ! -f "$XINOS_EDK2/Conf/tools_def.txt" ]; then
  echo "edk2 が未設定です ($XINOS_EDK2)。先に scripts/setup-env.sh を実行してください" >&2
  exit 1
fi
cd "$XINOS_EDK2"
export WORKSPACE=$PWD EDK_TOOLS_PATH=$PWD/BaseTools PACKAGES_PATH=$ROOT PYTHON_COMMAND=python3
export PATH=$PWD/BaseTools/BinWrappers/PosixLike:$PATH
[ -d MdePkg/Library/MipiSysTLib/mipisyst/library/include ] || \
  mkdir -p MdePkg/Library/MipiSysTLib/mipisyst/library/include
build -p MikanLoaderPkg/MikanLoaderPkg.dsc -b DEBUG -a X64 -t CLANGDWARF > /dev/null
mkdir -p "$ROOT/build"
LOADER=Build/MikanLoaderX64/DEBUG_CLANGDWARF/X64/Loader.efi
if [ ! -f "$LOADER" ]; then
  echo "Loader.efi を作れませんでした(edk2のビルドエラーを確認してください)" >&2
  exit 1
fi
cp "$LOADER" "$ROOT/build/Loader.efi"
echo "built build/Loader.efi"
