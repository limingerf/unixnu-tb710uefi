/** @file
  TB710FU USB CDC-ACM 串口驱动（USB 设备协议客户端）。

  设计：
    不直接操作 DWC3 控制器，而是作为 EFI_USB_DEVICE_PROTOCOL 的客户端，
    提交 CDC-ACM（通信类 + 抽象控制模型）描述符集，把两个批量端点
    包装成 EFI_SERIAL_IO_PROTOCOL。这样：
      - 控制器初始化、PHY 上电、角色切换由基座的 USB 设备栈负责，
        不会与厂商固件争抢同一组寄存器；
      - 若基座未提供 USB 设备协议（例如纯源码构建且未带厂商 DXE），
        本驱动安静退出，不影响启动。

  已知限制：
    - USB 设备协议同一时刻只服务一个客户端。若基座已启动 USB 大容量存储
      客户端，本驱动的 Start 会失败并记录日志；此时可用菜单里的
      “USB 串口”项重试，或把 PcdUsbCdcPreferOverMsd 设为 1 让本驱动先占位。
    - 端点号按设备协议约定：批量 IN = 3，批量 OUT = 2（与 CDC 描述符一致）。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <IndustryStandard/Usb.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include <Protocol/SerialIo.h>
#include <Protocol/UsbDevice.h>

#include "Tb710fuBoard.h"

#define CDC_EP_IN       3
#define CDC_EP_OUT      2
#define CDC_RX_RING     4096
#define CDC_TX_CHUNK    512
#define CDC_TX_TIMEOUT  100000

#pragma pack(1)

//
// MdePkg 的 Usb.h 只提供通用描述符，CDC 的功能描述符在这里按规范补上
// （UFS/CDC 规范字节序均为小端，与 x86 习惯一致）。
//
typedef struct {
  UINT8   Length;               // 0x05
  UINT8   DescriptorType;       // 0x24 = CS_INTERFACE
  UINT8   SubType;              // 0x00 header
  UINT16  BcdCdc;
  UINT8   DataInterfaceNumber;
} CDC_HEADER_FUNCTIONAL;

typedef struct {
  UINT8   Length;               // 0x05
  UINT8   DescriptorType;       // 0x24
  UINT8   SubType;              // 0x01 call management
  UINT8   Capabilities;
  UINT8   DataInterfaceNumber;
} CDC_CALL_MANAGEMENT_FUNCTIONAL;

typedef struct {
  UINT8   Length;               // 0x04
  UINT8   DescriptorType;       // 0x24
  UINT8   SubType;              // 0x02 ACM
  UINT8   Capabilities;
} CDC_ACM_FUNCTIONAL;

typedef struct {
  UINT8   Length;               // 0x05
  UINT8   DescriptorType;       // 0x24
  UINT8   SubType;              // 0x06 union
  UINT8   MasterInterface;
  UINT8   SlaveInterface;
} CDC_UNION_FUNCTIONAL;

//
// CDC-ACM 描述符集：配置 + 接口0（通信类）+ 接口1（数据类，两个批量端点）
//
typedef struct {
  USB_CONFIG_DESCRIPTOR              Config;
  USB_INTERFACE_ASSOCIATION_DESCRIPTOR Iad;
  USB_INTERFACE_DESCRIPTOR           CommInterface;
  CDC_HEADER_FUNCTIONAL              HeaderFunc;
  CDC_CALL_MANAGEMENT_FUNCTIONAL     CallMgmt;
  CDC_ACM_FUNCTIONAL                 Acm;
  CDC_UNION_FUNCTIONAL               Union;
  USB_ENDPOINT_DESCRIPTOR            NotifyEp;
  USB_INTERFACE_DESCRIPTOR           DataInterface;
  USB_ENDPOINT_DESCRIPTOR            DataOutEp;
  USB_ENDPOINT_DESCRIPTOR            DataInEp;
} TB710FU_CDC_CONFIG;

#pragma pack()

#define USB_DESC_TYPE_CONFIG_VALUE     0x02
#define USB_DESC_TYPE_INTERFACE_VALUE  0x04
#define USB_DESC_TYPE_ENDPOINT_VALUE   0x05
#define USB_DESC_TYPE_DEVICE_VALUE     0x01
#define USB_DESC_TYPE_CS_IFACE_VALUE   0x24
#define USB_EP_TYPE_INTERRUPT_VALUE    0x03
#define USB_EP_TYPE_BULK_VALUE         0x02
#define USB_CLASS_CDC_VALUE            0x02
#define USB_CLASS_CDC_DATA_VALUE       0x0A
#define USB_CLASS_MISC_VALUE           0xEF

//
// 说明：上面的 DataInEp 地址需要在运行时改成 0x83，避免与通知端点 0x81 冲突。
// 因为批量 IN 端点号为 3，故 CDC_EP_IN 实际为 3，见下方修正函数。
//

STATIC EFI_SERIAL_IO_PROTOCOL  mSerialIo;
STATIC EFI_SERIAL_IO_MODE      mSerialMode;
STATIC USB_DEVICE_PROTOCOL     *mUsbDevice;
STATIC BOOLEAN                 mStarted;

//
// 设备描述符：VID/PID 在 FixupDescriptors 里按 PCD 覆盖，便于板级调整。
//
STATIC USB_DEVICE_DESCRIPTOR mDeviceDescriptor = {
  18,                          // Length
  USB_DESC_TYPE_DEVICE_VALUE,  // DescriptorType
  0x0200,                      // BcdUSB 2.0
  USB_CLASS_MISC_VALUE,        // DeviceClass（IAD 复合设备）
  0x02,                        // DeviceSubClass
  0x01,                        // DeviceProtocol
  64,                          // MaxPacketSize0
  0x2717,                      // IdVendor（占位，运行时按 PCD 覆盖）
  0x710F,                      // IdProduct（占位）
  0x0100,                      // BcdDevice
  1, 2, 3,                     // 字符串索引
  1                            // NumConfigurations
};

//
// CDC-ACM 描述符集（75 字节），顺序必须与规范一致。
// 端点地址在 FixupDescriptors 里再校正一次，避免静态初值写错。
//
STATIC TB710FU_CDC_CONFIG mConfig = {
  { 9, USB_DESC_TYPE_CONFIG_VALUE, sizeof (TB710FU_CDC_CONFIG), 2, 1, 0, 0x80, 250 },
  { 8, 0x0B, 0, 2, USB_CLASS_CDC_VALUE, 0x02, 0x01, 0 },
  { 9, USB_DESC_TYPE_INTERFACE_VALUE, 0, 0, 1, USB_CLASS_CDC_VALUE, 0x02, 0x01, 0 },
  { 5, USB_DESC_TYPE_CS_IFACE_VALUE, 0x00, 0x0110, 1 },
  { 5, USB_DESC_TYPE_CS_IFACE_VALUE, 0x01, 0x00, 1 },
  { 4, USB_DESC_TYPE_CS_IFACE_VALUE, 0x02, 0x02 },
  { 5, USB_DESC_TYPE_CS_IFACE_VALUE, 0x06, 0, 1 },
  { 7, USB_DESC_TYPE_ENDPOINT_VALUE, 0x81, USB_EP_TYPE_INTERRUPT_VALUE, 16, 16 },
  { 9, USB_DESC_TYPE_INTERFACE_VALUE, 1, 0, 2, USB_CLASS_CDC_DATA_VALUE, 0, 0, 0 },
  { 7, USB_DESC_TYPE_ENDPOINT_VALUE, 0x02, USB_EP_TYPE_BULK_VALUE, 512, 0 },
  { 7, USB_DESC_TYPE_ENDPOINT_VALUE, 0x83, USB_EP_TYPE_BULK_VALUE, 512, 0 },
};

STATIC UINT8   mRxRing[CDC_RX_RING];
STATIC UINTN   mRxHead;
STATIC UINTN   mRxTail;
STATIC volatile BOOLEAN mTxBusy;

/**
  USB 设备协议收到主机数据时回调。
**/
STATIC
VOID
UsbRxCallback (
  IN UINTN  Size,
  IN VOID   *Buffer
  )
{
  UINT8 *Bytes = Buffer;
  UINTN  Index;

  if ((Buffer == NULL) || (Size == 0)) {
    return;
  }

  for (Index = 0; Index < Size; Index++) {
    UINTN Next = (mRxHead + 1) % CDC_RX_RING;
    if (Next == mRxTail) {
      break;  // 环形缓冲满，丢弃
    }
    mRxRing[mRxHead] = Bytes[Index];
    mRxHead = Next;
  }

  FreePool (Buffer);
}

/**
  主机发出 IN 令牌后回调（发送完成）。
**/
STATIC
VOID
UsbTxCallback (
  IN UINT8  EndpointIndex
  )
{
  // 当前只有一个待发送块；不再依赖具体端点编号，避免不同设备栈索引差异。
  (VOID)EndpointIndex;
  mTxBusy = FALSE;
}

STATIC
EFI_STATUS
EFIAPI
SerialReset (
  IN EFI_SERIAL_IO_PROTOCOL *This
  )
{
  mRxHead = 0;
  mRxTail = 0;
  mTxBusy = FALSE;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SerialSetAttributes (
  IN EFI_SERIAL_IO_PROTOCOL *This,
  IN UINT64                 BaudRate,
  IN UINT32                 ReceiveFifoDepth,
  IN UINT32                 Timeout,
  IN EFI_PARITY_TYPE        Parity,
  IN UINT8                  DataBits,
  IN EFI_STOP_BITS_TYPE     StopBits
  )
{
  // USB CDC 的线路参数由主机侧设置，固件侧只记录
  mSerialMode.BaudRate         = BaudRate;
  mSerialMode.ReceiveFifoDepth = ReceiveFifoDepth;
  mSerialMode.Timeout          = Timeout;
  mSerialMode.Parity           = Parity;
  mSerialMode.DataBits         = DataBits;
  mSerialMode.StopBits         = StopBits;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SerialSetControl (
  IN EFI_SERIAL_IO_PROTOCOL *This,
  IN UINT32                 Control
  )
{
  mSerialMode.ControlMask = Control;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SerialGetControl (
  IN  EFI_SERIAL_IO_PROTOCOL *This,
  OUT UINT32                 *Control
  )
{
  if (Control == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *Control = mSerialMode.ControlMask;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SerialWrite (
  IN     EFI_SERIAL_IO_PROTOCOL *This,
  IN OUT UINTN                  *BufferSize,
  IN     VOID                   *Buffer
  )
{
  EFI_STATUS  Status;
  UINTN       Offset;
  UINTN       Total;
  UINTN       Wait;

  if (BufferSize == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Total = *BufferSize;
  if ((Buffer == NULL) && (Total != 0)) {
    return EFI_INVALID_PARAMETER;
  }
  if (!mStarted) {
    return EFI_DEVICE_ERROR;
  }

  for (Offset = 0; Offset < Total; Offset += CDC_TX_CHUNK) {
    UINTN Chunk = MIN (CDC_TX_CHUNK, Total - Offset);

    if (mTxBusy) {
      return EFI_DEVICE_ERROR;
    }
    mTxBusy = TRUE;
    Status  = mUsbDevice->Send (CDC_EP_IN, Chunk, (UINT8 *)Buffer + Offset);
    if (EFI_ERROR (Status)) {
      mTxBusy = FALSE;
      *BufferSize = Offset;
      return Status;
    }

    // UsbDevice 协议要求等 TxCallback 后才能再次 Send，不能连续排队。
    for (Wait = 0; (Wait < CDC_TX_TIMEOUT) && mTxBusy; Wait++) {
      gBS->Stall (10);
    }
    if (mTxBusy) {
      mTxBusy = FALSE;
      *BufferSize = Offset;
      return EFI_TIMEOUT;
    }
  }

  *BufferSize = Total;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SerialRead (
  IN     EFI_SERIAL_IO_PROTOCOL *This,
  IN OUT UINTN                  *BufferSize,
  OUT    VOID                   *Buffer
  )
{
  UINTN Count;

  if ((BufferSize == NULL) || (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Count = 0;
  while ((Count < *BufferSize) && (mRxTail != mRxHead)) {
    ((UINT8 *)Buffer)[Count++] = mRxRing[mRxTail];
    mRxTail = (mRxTail + 1) % CDC_RX_RING;
  }

  *BufferSize = Count;
  return (Count == 0) ? EFI_TIMEOUT : EFI_SUCCESS;
}

/**
  启动 CDC 客户端。
**/
STATIC
EFI_STATUS
StartCdc (
  )
{
  EFI_STATUS  Status;
  VOID        *DescriptorArray[1];

  if (mStarted) {
    return EFI_SUCCESS;
  }

  if (mUsbDevice == NULL) {
    Status = gBS->LocateProtocol (&gUsbDeviceProtocolGuid, NULL, (VOID **)&mUsbDevice);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  DescriptorArray[0] = &mConfig;

  Status = mUsbDevice->Start (&mDeviceDescriptor, DescriptorArray, UsbRxCallback, UsbTxCallback);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuCdc: USB 设备 Start 失败 (%r)，可能已被其他客户端占用\n", Status));
    return Status;
  }

  mStarted = TRUE;
  DEBUG ((DEBUG_INFO, "Tb710fuCdc: CDC-ACM 串口已启动（VID 0x2717 PID 0x710F）\n"));
  return EFI_SUCCESS;
}

STATIC
VOID
FixupDescriptors (
  )
{
  // 数据 IN 端点必须是 0x83（批量 IN 端点号 3），修正静态初值
  mConfig.DataInEp.EndpointAddress = 0x83;
  mConfig.DataOutEp.EndpointAddress = 0x02;
  mConfig.Config.TotalLength       = sizeof (TB710FU_CDC_CONFIG);

  // VID/PID 由板级 PCD 决定，默认 0x2717/0x710F（本固件自用标识）
  mDeviceDescriptor.IdVendor  = (UINT16)PcdGet16 (PcdUsbCdcVendorId);
  mDeviceDescriptor.IdProduct = (UINT16)PcdGet16 (PcdUsbCdcProductId);
}

EFI_STATUS
EFIAPI
InitializeTb710fuCdc (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  VOID        *DevicePath;

  if (PcdGet8 (PcdUsbCdcEnable) == 0) {
    DEBUG ((DEBUG_INFO, "Tb710fuCdc: PcdUsbCdcEnable=0，跳过\n"));
    return EFI_SUCCESS;
  }

  FixupDescriptors ();

  ZeroMem (&mSerialMode, sizeof (mSerialMode));
  mSerialMode.BaudRate         = 115200;
  mSerialMode.ReceiveFifoDepth = 1;
  mSerialMode.Timeout          = 0;
  mSerialMode.Parity           = NoParity;
  mSerialMode.DataBits         = 8;
  mSerialMode.StopBits         = OneStopBit;

  mSerialIo.Revision    = EFI_SERIAL_IO_PROTOCOL_REVISION;
  mSerialIo.Reset       = SerialReset;
  mSerialIo.SetAttributes = SerialSetAttributes;
  mSerialIo.SetControl  = SerialSetControl;
  mSerialIo.GetControl  = SerialGetControl;
  mSerialIo.Write       = SerialWrite;
  mSerialIo.Read        = SerialRead;
  mSerialIo.Mode        = &mSerialMode;

  Status = StartCdc ();
  if (EFI_ERROR (Status)) {
    // 启动失败就不安装 SerialIo，避免上层把“协议存在”误判成“串口可用”。
    DEBUG ((DEBUG_WARN, "Tb710fuCdc: CDC 启动失败 (%r)，不安装 SerialIo\n", Status));
    return Status;
  }

  DevicePath = NULL;

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gEfiSerialIoProtocolGuid,
                  &mSerialIo,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuCdc: 安装 SerialIo 失败 (%r)\n", Status));
    mStarted = FALSE;
    return Status;
  }

  return EFI_SUCCESS;
}
