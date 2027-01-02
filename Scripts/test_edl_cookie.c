#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define STATIC static
#define IN
typedef uint32_t UINT32;
typedef bool     BOOLEAN;

#include "../Platform/Lenovo/tb710fuPkg/Applications/Tb710fuMenu/Tb710fuEdlCookie.h"

int
main (void)
{
  // Stock uefi_a leaves 0x10 (full ramdump) in TCSR_BOOT_MISC_DETECT.
  // Preserving 0x10 (writing 0x11) breaks Firehose startup in xbl_s_devprg.
  assert (TbEdlCookieWant (0x00000000U) == 0x00000001U);
  assert (TbEdlCookieWant (0x00000010U) == 0x00000001U);
  assert (TbEdlCookieWant (0x00000020U) == 0x00000001U);
  assert (TbEdlCookieWant (0x00000030U) == 0x00000001U);
  assert (TbEdlCookieWant (0x0000003FU) == 0x00000001U);
  assert (TbEdlCookieWant (0x00001010U) == 0x00000001U);
  assert (TbEdlCookieWant (0xABCD0010U) == 0xABCD0001U);

  assert (TbEdlCookieValid (0x00000001U));
  assert (TbEdlCookieValid (0xABCD0001U));
  assert (!TbEdlCookieValid (0x00000000U));
  assert (!TbEdlCookieValid (0x00000010U));
  assert (!TbEdlCookieValid (0x00000011U));
  assert (!TbEdlCookieValid (0x00000021U));
  assert (!TbEdlCookieValid (0x00000031U));
  assert (!TbEdlCookieValid (0x00000005U));
  assert (!TbEdlCookieValid (0x00001001U));

  // Clearing stale ramdump bits before launching macOS / Linux target.
  assert (TbDloadClearWant (0x00000000U) == 0x00000000U);
  assert (TbDloadClearWant (0x00000010U) == 0x00000000U);
  assert (TbDloadClearWant (0x00000020U) == 0x00000000U);
  assert (TbDloadClearWant (0x00000031U) == 0x00000000U);
  assert (TbDloadClearWant (0xABCD0010U) == 0xABCD0000U);

  puts ("edl_cookie: 20/20 cases passed");
  return 0;
}
