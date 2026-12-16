#!/bin/bash
# 构建 tb710fu UEFI 固件（SILICIUM_UEFI.fd）
#
# 依赖：
#   * Mu-Silicium 源码树（含 Mu_Basecore / Common/Mu / Silicon/Silicium / Silicon/Qualcomm）
#   * LLVM 17（clang / lld-link / llvm-lib / llvm-objcopy），可用 LLVM_BIN 指定
#
# 用法：
#   MU_ROOT=/path/to/Mu-Silicium LLVM_BIN=/path/to/llvm/bin ./Scripts/build.sh
#
# 产物：Artifacts/SILICIUM_UEFI.fd（3 MiB，0xA7100000）与同名 .sha256
set -euo pipefail

REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
MU_ROOT=${MU_ROOT:-$REPO_ROOT/../Mu-Silicium}
LLVM_BIN=${LLVM_BIN:-$HOME/clang+llvm-17.0.6-x86_64-linux-gnu-ubuntu-22.04/bin}
BUILD_TYPE=${BUILD_TYPE:-DEBUG}
JOBS=${JOBS:-$(nproc)}

[ -d "$MU_ROOT/Mu_Basecore" ] || { echo "找不到 Mu-Silicium 源码树：$MU_ROOT" >&2; exit 1; }
[ -d "$MU_ROOT/Binaries/tb710fu" ] || { echo "找不到厂商二进制目录：$MU_ROOT/Binaries/tb710fu" >&2; exit 1; }
[ -x "$LLVM_BIN/clang" ]      || { echo "找不到 clang：$LLVM_BIN" >&2; exit 1; }

# 把本仓库的包挂进 Mu 的 Platforms/Lenovo 下（Mu 的 DSC 用相对路径引用）
PKG_LINK="$MU_ROOT/Platforms/Lenovo/tb710fuPkg"
if [ -L "$PKG_LINK" ]; then
  CURRENT_LINK=$(readlink "$PKG_LINK" 2>/dev/null || true)
  if [ "$CURRENT_LINK" != "$REPO_ROOT/Platform/Lenovo/tb710fuPkg" ]; then
    rm -f "$PKG_LINK"
  fi
fi
if [ ! -e "$PKG_LINK" ]; then
  mkdir -p "$MU_ROOT/Platforms/Lenovo"
  ln -s "$REPO_ROOT/Platform/Lenovo/tb710fuPkg" "$PKG_LINK"
  echo "已建立软链：$PKG_LINK"
fi

export WORKSPACE="$MU_ROOT"
export EDK_TOOLS_PATH="$MU_ROOT/Mu_Basecore/BaseTools"
export PACKAGES_PATH="$MU_ROOT:$MU_ROOT/Platforms/Lenovo:$MU_ROOT/Common/Mu:$MU_ROOT/Common/Mu_OEM_Sample:$MU_ROOT/Mu_Basecore:$MU_ROOT/Silicon/Qualcomm:$MU_ROOT/Silicon/Silicium"
export CONF_PATH="$MU_ROOT/Conf"
export PYTHONPATH="$MU_ROOT/Mu_Basecore/BaseTools/Source/Python"
export PATH="$LLVM_BIN:$MU_ROOT/Mu_Basecore/BaseTools/Bin/Mu-Basetools_extdep/Linux-x86:$MU_ROOT/Mu_Basecore/BaseTools/Source/C/bin:$MU_ROOT/Mu_Basecore/BaseTools/BinWrappers/PosixLike:$PATH"

cd "$MU_ROOT"
python3 Mu_Basecore/BaseTools/Source/Python/build/build.py \
  -p tb710fuPkg/tb710fu.dsc \
  -a AARCH64 -t CLANGPDB -b "$BUILD_TYPE" \
  -D TB710FU_ENABLE_UFS=0 \
  -D FD_BASE=0xA7100000 -D FD_SIZE=0x300000 -D FD_BLOCKS=0x300 \
  -D ENABLE_SECUREBOOT=0 -D DEVICE_MODEL=0 -D MEMORY_PROTECTION=TRUE -D SHIP_MODE=FALSE \
  -D BUILDID_STRING=tb710fu-unixnu \
  -n "$JOBS"

FD="$MU_ROOT/Build/tb710fuPkg/${BUILD_TYPE}_CLANGPDB/FV/SILICIUM_UEFI.fd"
[ -f "$FD" ] || { echo "构建结束但没找到 FD：$FD" >&2; exit 1; }

mkdir -p "$REPO_ROOT/Artifacts"
cp "$FD" "$REPO_ROOT/Artifacts/SILICIUM_UEFI.fd"
( cd "$REPO_ROOT/Artifacts" && sha256sum SILICIUM_UEFI.fd > SILICIUM_UEFI.fd.sha256 )
ls -l "$REPO_ROOT/Artifacts/SILICIUM_UEFI.fd"
cat "$REPO_ROOT/Artifacts/SILICIUM_UEFI.fd.sha256"
