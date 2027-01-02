/** @file
  SM8650 TCSR_BOOT_MISC_DETECT (0x01FD9000) download/EDL cookie helpers.

  Stock XBL/UEFI sets DloadCookieValue = 0x10 (full ramdump) in
  TCSR_BOOT_MISC_DETECT during boot. If bit 4 (0x10) or bit 5 (0x20) remains
  set alongside bit 0 (0x01, PBL USB EDL) across a warm reset, PBL still
  enters 9008 Sahara and accepts the programmer image, but xbl_s_devprg_ns
  checks (TCSR_BOOT_MISC_DETECT & 0x30) in boot_ramdump.c and diverts away
  from Firehose DeviceProgrammer mode.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef TB710FU_EDL_COOKIE_H
#define TB710FU_EDL_COOKIE_H

#define TB_TCSR_BOOT_MISC_DETECT  0x01FD9000ULL
#define TB_TCSR_EDL_USB_BIT       0x00000001U
#define TB_TCSR_DLOAD_CLEAR_MASK  0x0000003FU  // bits [5:0]: EDL, PCIe EDL, full/mini ramdump
#define TB_TCSR_EDL_TIMEOUT_BIT   0x00001000U  // bit 12: EMERGENCY_DLOAD_TIMEOUT_COOKIE
#define TB_TCSR_EDL_COOKIE_MASK   (TB_TCSR_DLOAD_CLEAR_MASK | TB_TCSR_EDL_TIMEOUT_BIT)

STATIC
UINT32
TbEdlCookieWant (
  IN UINT32  OldVal
  )
{
  return (OldVal & ~TB_TCSR_EDL_COOKIE_MASK) | TB_TCSR_EDL_USB_BIT;
}

STATIC
BOOLEAN
TbEdlCookieValid (
  IN UINT32  NewVal
  )
{
  return (BOOLEAN)((NewVal & TB_TCSR_EDL_COOKIE_MASK) == TB_TCSR_EDL_USB_BIT);
}

STATIC
UINT32
TbDloadClearWant (
  IN UINT32  OldVal
  )
{
  return OldVal & ~TB_TCSR_DLOAD_CLEAR_MASK;
}

#endif
