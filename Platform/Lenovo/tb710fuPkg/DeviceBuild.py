##
# TB710FU 平台构建脚本（Packages 路径以 Mu-Silicium 为根）
#
# 与 Project-Silicium 的 Platforms/<vendor>/<device>Pkg/DeviceBuild.py 同构，
# 差别只有包名、DSC 名与 SOC_TYPE（3 = SM8650-Q-AB）。
#
# 用法（在 Mu-Silicium 根目录）：
#   python3 build_uefi.py -d tb710fu -r Resources/Configs/tb710fu.toml
# 或直接：
#   python3 Platforms/Lenovo/tb710fuPkg/DeviceBuild.py --update
#   python3 Platforms/Lenovo/tb710fuPkg/DeviceBuild.py
#
# SPDX-License-Identifier: BSD-2-Clause-Patent
##

import logging
import os

from edk2toolext.environment import shell_environment
from edk2toolext.environment.uefi_build import UefiBuilder
from edk2toolext.invocables.edk2_platform_build import BuildSettingsManager
from edk2toolext.invocables.edk2_pr_eval import PrEvalSettingsManager
from edk2toolext.invocables.edk2_setup import (RequiredSubmodule, SetupSettingsManager)
from edk2toolext.invocables.edk2_update import UpdateSettingsManager
from edk2toolext.invocables.edk2_parse import ParseSettingsManager


class CommonPlatform ():
    PackagesSupported = ("tb710fuPkg",)
    ArchSupported = ("AARCH64",)
    TargetsSupported = ("DEBUG", "RELEASE")
    Scopes = ('tb710fu', 'gcc_aarch64_linux', 'edk2-build')
    #
    # 优先用 TB710FU_WORKSPACE：本包既可以被直接放在 Mu-Silicium/Platforms/Lenovo 下，
    # 也可以作为独立仓库通过软链挂进去，两种方式都要能定位到 Mu 基座根目录。
    #
    _here = os.path.realpath(__file__)
    WorkspaceRoot = os.environ.get("TB710FU_WORKSPACE") or os.path.abspath(
        os.path.join(os.path.dirname(_here), "..", "..", ".."))
    PackagesPath = (
        "Platforms/Lenovo",
        "Common/Mu",
        "Common/Mu_OEM_Sample",
        "Mu_Basecore",
        "Silicon/Qualcomm",
        "Silicon/Silicium",
        "Silicium-ACPI",
        "Silicium-ACPI/Platforms/Lenovo",
        "Silicium-ACPI/Silicon/Qualcomm"
    )


class SettingsManager (UpdateSettingsManager, SetupSettingsManager, PrEvalSettingsManager, ParseSettingsManager):

    def GetPackagesSupported (self):
        return CommonPlatform.PackagesSupported

    def GetArchitecturesSupported (self):
        return CommonPlatform.ArchSupported

    def GetTargetsSupported (self):
        return CommonPlatform.TargetsSupported

    def GetRequiredSubmodules (self):
        #
        # Binaries 允许缺失：缺失时以 TB710FU_BINARIES=FALSE 走源码档，
        # 仅用于编译校验。要产出可刷写的 FD，必须具备 Binaries/tb710fu。
        #
        return [
            RequiredSubmodule ("Binaries", False),
            RequiredSubmodule ("Common/Mu", True),
            RequiredSubmodule ("Common/Mu_OEM_Sample", True),
            RequiredSubmodule ("Mu_Basecore", True),
            RequiredSubmodule ("Silicium-ACPI", False),
            RequiredSubmodule ("Silicon/Silicium/OpensslPkg/Library/OpensslLib/openssl", False)
        ]

    def SetArchitectures (self, list_of_requested_architectures):
        unsupported = set(list_of_requested_architectures) - set(self.GetArchitecturesSupported())
        if (len(unsupported) > 0):
            errorString = ("Unsupported Architecture Requested: " + " ".join(unsupported))
            logging.critical (errorString)
            raise Exception (errorString)

        self.ActualArchitectures = list_of_requested_architectures

    def GetWorkspaceRoot (self):
        return CommonPlatform.WorkspaceRoot

    def GetActiveScopes (self):
        return CommonPlatform.Scopes

    def FilterPackagesToTest (self, changedFilesList: list, potentialPackagesList: list) -> list:
        build_these_packages = []
        possible_packages = potentialPackagesList.copy ()
        for f in changedFilesList:
            if "BaseTools" in f:
                if os.path.splitext(f) not in [".txt", ".md"]:
                    build_these_packages = possible_packages
                    break
            if "platform-build-run-steps.yml" in f:
                build_these_packages = possible_packages
                break
        return build_these_packages

    def GetPlatformDscAndConfig (self) -> tuple:
        return ("tb710fuPkg/tb710fu.dsc", {})

    def GetName (self):
        return "tb710fu"

    def GetPackagesPath (self):
        return CommonPlatform.PackagesPath


class PlatformBuilder (UefiBuilder, BuildSettingsManager):
    def __init__ (self):
        UefiBuilder.__init__ (self)

    def AddCommandLineOptions (self, parserObj):
        parserObj.add_argument ('-a', "--arch", dest="build_arch", type=str, default="AARCH64",
                                help="Optional - CSV of architecture to build.")
        parserObj.add_argument ('--no-binaries', dest="no_binaries", action="store_true", default=False,
                                help="Force source-only profile (TB710FU_BINARIES=FALSE).")

    def RetrieveCommandLineOptions (self, args):
        if args.build_arch.upper() != "AARCH64":
            raise Exception("Invalid Arch Specified. AARCH64 is the only valid option for this platform.")
        self.NoBinaries = args.no_binaries

    def GetWorkspaceRoot (self):
        return CommonPlatform.WorkspaceRoot

    def GetPackagesPath (self):
        result = [ shell_environment.GetBuildVars().GetValue("FEATURE_CONFIG_PATH", "") ]
        for a in CommonPlatform.PackagesPath:
            result.append(a)
        return result

    def GetActiveScopes (self):
        return CommonPlatform.Scopes

    def GetName (self):
        return "tb710fuPkg"

    def GetLoggingLevel (self, loggerType):
        return logging.INFO

    def SetPlatformEnv (self):
        logging.debug ("PlatformBuilder SetPlatformEnv")

        binaries_dir = os.path.join(CommonPlatform.WorkspaceRoot, "Binaries", "tb710fu")
        use_binaries = os.path.isdir(binaries_dir) and not self.NoBinaries
        if self.NoBinaries:
            logging.warning("已显式要求源码档：FV 不含厂商 DXE，产物不可刷机")

        self.env.SetValue ("PRODUCT_NAME", "tb710fu", "Platform Hardcoded")
        self.env.SetValue ("ACTIVE_PLATFORM", "tb710fuPkg/tb710fu.dsc", "Platform Hardcoded")
        self.env.SetValue ("TARGET_ARCH", "AARCH64", "Platform Hardcoded")
        self.env.SetValue ("TOOL_CHAIN_TAG", "CLANGPDB", "set default to clangpdb")
        self.env.SetValue ("EMPTY_DRIVE", "FALSE", "Default to false")
        self.env.SetValue ("RUN_TESTS", "FALSE", "Default to false")
        self.env.SetValue ("SHUTDOWN_AFTER_RUN", "FALSE", "Default to false")
        self.env.SetValue ("BLD_*_BUILDID_STRING", "tb710fu-unixnu", "Default")
        self.env.SetValue ("BUILDREPORTING", "TRUE", "Enabling build report")
        self.env.SetValue ("BUILDREPORT_TYPES",
                           "PCD DEPEX FLASH BUILD_FLAGS LIBRARY FIXED_ADDRESS HASH",
                           "Setting build report types")
        self.env.SetValue ("BLD_*_MEMORY_PROTECTION", "TRUE", "Default")
        self.env.SetValue ("BLD_*_SHIP_MODE", "FALSE", "Default")
        self.env.SetValue ("BLD_*_DEVICE_MODEL", os.environ.get("DEVICE_MODEL", "0"), "Default")
        self.env.SetValue ("BLD_*_ENABLE_SECUREBOOT", os.environ.get("ENABLE_SECUREBOOT", "0"), "Default")
        self.env.SetValue ("BLD_*_FD_BASE", os.environ.get("FD_BASE", "0xA7100000"), "Default")
        self.env.SetValue ("BLD_*_FD_SIZE", os.environ.get("FD_SIZE", "0x300000"), "Default")
        self.env.SetValue ("BLD_*_FD_BLOCKS", os.environ.get("FD_BLOCKS", "0x300"), "Default")

        self.env.SetValue ("BLD_*_TB710FU_BINARIES", "TRUE" if use_binaries else "FALSE",
                           "由 Binaries/tb710fu 是否存在决定")

        return 0

    def PlatformPreBuild (self):
        return 0

    def PlatformPostBuild (self):
        return 0

    def FlashRomImage (self):
        return 0


if __name__ == "__main__":
    import argparse
    import sys

    from edk2toolext.invocables.edk2_platform_build import Edk2PlatformBuild
    from edk2toolext.invocables.edk2_setup import Edk2PlatformSetup
    from edk2toolext.invocables.edk2_update import Edk2Update

    SCRIPT_PATH = os.path.relpath (__file__)

    parser = argparse.ArgumentParser (add_help=False)
    parse_group = parser.add_mutually_exclusive_group()
    parse_group.add_argument ("--update", "--UPDATE", action='store_true', help="Invokes stuart_update")
    parse_group.add_argument ("--setup",  "--SETUP",  action='store_true', help="Invokes stuart_setup")

    args, remaining = parser.parse_known_args()

    new_args = ["stuart", "-c", SCRIPT_PATH]
    new_args = new_args + remaining

    sys.argv = new_args

    if args.setup:
        Edk2PlatformSetup().Invoke()
    elif args.update:
        Edk2Update().Invoke()
    else:
        Edk2PlatformBuild().Invoke()
