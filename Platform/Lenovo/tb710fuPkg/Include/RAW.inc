  #
  # 以下 RAW 文件与 SoC 平台强相关，随 Binaries/tb710fu 一起提供。
  # 首次移植时按 UniXNU 的做法沿用同 SoC（SM8650）参考集，
  # 其中 SecParti.cfg 是分区布局、uefipil.cfg 是 PIL 镜像清单、
  # QcomChargerCfg.cfg 是充电配置，实机验证前需与本机分区表核对。
  #
  FILE FREEFORM = A1E235DE-E825-4591-9623-C43175811826 {
    SECTION UI = "SecParti.cfg"
    SECTION RAW = Binaries/tb710fu/RawFiles/SecParti.cfg
  }

  FILE FREEFORM = 21E9BDD9-6C3F-4F10-84A5-BBEC322741F1 {
    SECTION UI = "uefipil.cfg"
    SECTION RAW = Binaries/tb710fu/RawFiles/uefipil.cfg
  }

  FILE FREEFORM = 45FE4B7C-150C-45DA-A021-4BEB2048EC6F {
    SECTION UI = "QcomChargerCfg.cfg"
    SECTION RAW = Binaries/tb710fu/RawFiles/QcomChargerCfg.cfg
  }
