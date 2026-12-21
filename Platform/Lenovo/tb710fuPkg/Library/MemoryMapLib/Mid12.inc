// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB710FU 12 GiB: gaps [0x8AF900000,0x8B0000000), [0x8B7F00000,0x8C0000000),
// and reserved top starting at 0xAEF62C000 (RAM_High ends at 2 MiB-aligned 0xAEF600000).
  {"RAM_Mid0",            0x880000000, 0x2F900000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,  WRITE_BACK_XN},
  {"RAM_Mid1",            0x8B0000000, 0x07F00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,  WRITE_BACK_XN},
  {"RAM_High",            0x8C0000000, 0x22F600000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK_XN},
