/** @file
  Publish the FAT image appended after the UEFI firmware volume as a read-only
  block device.

  BootShim passes the payload base and size to the firmware entry point; PrePi
  stores both in an ELDEN_PAYLOAD_INFO HOB.  DiskIoDxe, PartitionDxe and FatDxe
  bind to this handle, so UniXNU can read \\EFI\\UniXNU\\unixnu.toml from the
  FAT volume even when the bootloader replaces the Android ramdisk field.
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/GraphicsOutput.h>

#include "EldenPayloadLz4.h"

#define ELDEN_PAYLOAD_BLOCK_SIZE  512
#define ELDEN_FDT_MAILBOX_OFFSET  0x1c0

typedef struct {
  UINT64  Base;
  UINT64  Size;
  UINT64  EntryFdt;
} ELDEN_PAYLOAD_INFO;

//
// Must match patches/overlays/mu_wide_platforms/Platforms/AndromedaPkg/PrePi/PrePi.c.
//
STATIC CONST EFI_GUID  mEldenPayloadHobGuid = {
  0x5E1D9C3A, 0x7B24, 0x4F0E, { 0x9A, 0x6D, 0x2C, 0x8F, 0x1B, 0x4E, 0x7D, 0x10 }
};

STATIC CONST EFI_GUID  mEldenPayloadDeviceGuid = {
  0x9F3C2A11, 0x6D4B, 0x47E8, { 0xB2, 0x5A, 0x71, 0xC3, 0x0D, 0x8E, 0x44, 0x96 }
};

STATIC UINT8                 *mPayload;
STATIC UINTN                  mPayloadSize;
STATIC UINT64                 mEntryFdt;
STATIC CONST UINT32          *mChunkOffsets;
STATIC CONST UINT8           *mChunkData;
STATIC UINT8                 *mChunkBuffer;
STATIC UINTN                  mCachedChunk = MAX_UINTN;
STATIC EFI_BLOCK_IO_MEDIA     mMedia;
STATIC EFI_BLOCK_IO_PROTOCOL  mBlockIo;

//
// Screen checkpoint: a coloured band at the bottom of the panel tells the
// operator which layer failed without needing a photo of the log.
//   red    - driver ran but no payload HOB arrived (BootShim/PrePi handoff)
//   yellow - HOB arrived but the payload is not a valid FAT image
//   green  - payload validated and the BlockIo handle is installed
//
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL  *mIndicatorGop;
STATIC EFI_EVENT                     mIndicatorTimer;
STATIC UINT32                        mIndicatorTicks;
STATIC EFI_GRAPHICS_OUTPUT_BLT_PIXEL mIndicatorColor = { 0x00, 0x00, 0xE0, 0x00 };

#ifdef ELDEN_HANDOFF_WATCHDOG
//
// Unattended recovery for kernel bring-up: arm the Gunyah virtual watchdog
// when the loader exits boot services and never pet it again.  A kernel that
// stops anywhere before its own keepalive is bitten after 30 s; the v80 Elden
// trial (UniXNU_elden drivers/EldenCpuActivation) returned to bootloader
// fastboot this way.  ABI of Lenovo gh_virt_wdt / upstream gunyah_wdt:
// SMCCC 1.1 SMC32 vendor-hypervisor calls; 27 s bark, 30 s bite.
//
#define ELDEN_VDOG_CONTROL     0x86000005U
#define ELDEN_VDOG_STATUS      0x86000006U
#define ELDEN_VDOG_PET         0x86000007U
#define ELDEN_VDOG_TIME        0x86000008U
#define ELDEN_VDOG_BARK_MS     27000U
#define ELDEN_VDOG_TIMEOUT_MS  30000U

//
// Restart reason for a watchdog bite. Stock ABL reads the PMK8550 SDAM
// restart_reason cell (DT: sdam@7100 restart@48, 7-bit reason from bit 1,
// bootloader = 2) on a warm reset; device 2026-11-20: 0x04 there plus a
// warm reset stopped in fastboot. The IMEM cookie is not honoured.
// SPMI arbiter v7.2 windows as used by the verified Elden SDAM/ADC routes.
//
#define ELDEN_SPMI_CORE        0x0C400000ULL
#define ELDEN_SPMI_OWNER       0x0C42D000ULL
#define ELDEN_SPMI_OBSERVER    0x0C440000ULL
#define ELDEN_SPMI_WRITER      0x0C500000ULL
#define ELDEN_SPMI_VERSION     0x70020000U
#define ELDEN_SPMI_APIDS       896U
#define ELDEN_SPMI_EE          0U
#define ELDEN_SDAM_PPID        0x071U     // SID 0, peripheral 0x71 (PMK8550 SDAM 0x7100)
#define ELDEN_SDAM_RESTART     0x48U
#define ELDEN_SDAM_REASON_MASK 0xFEU
#define ELDEN_SDAM_BOOTLOADER  (2U << 1)

STATIC EFI_EVENT  mWatchdogEvent;

STATIC
INT32
EldenVdogCall (
  IN  UINT32  Function,
  IN  UINT32  Arg1,
  IN  UINT32  Arg2,
  OUT UINT64  *Value1 OPTIONAL,
  OUT UINT64  *Value2 OPTIONAL
  )
{
  register UINT64  X0 __asm__ ("x0") = Function;
  register UINT64  X1 __asm__ ("x1") = Arg1;
  register UINT64  X2 __asm__ ("x2") = Arg2;
  register UINT64  X3 __asm__ ("x3") = 0;

  __asm__ volatile (
    "smc #0"
    : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3)
    :
    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
      "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory"
    );
  if (Value1 != NULL) {
    *Value1 = X1;
  }

  if (Value2 != NULL) {
    *Value2 = X2;
  }

  return (INT32)(UINT32)X0;
}

STATIC
UINT32
EldenRead32 (
  IN UINT64  Address
  )
{
  return *(volatile UINT32 *)(UINTN)Address;
}

STATIC
VOID
EldenWrite32 (
  IN UINT64  Address,
  IN UINT32  Value
  )
{
  *(volatile UINT32 *)(UINTN)Address = Value;
  __asm__ volatile ("dsb sy" ::: "memory");
}

STATIC
INT32
EldenSpmiWait (
  IN UINT64  Channel
  )
{
  UINT32  Status;
  UINTN   Index;

  for (Index = 0; Index < 1000000; Index++) {
    Status = EldenRead32 (Channel + 8);
    if ((Status & 1) != 0) {
      return ((Status & 0xE) != 0) ? -(INT32)Status : 0;
    }
  }

  return -1;
}

//
// Set the SDAM restart reason to "bootloader". Returns 0 on a verified write.
//
STATIC
INT32
EldenSdamRestartToBootloader (
  OUT UINT8  *Before,
  OUT UINT8  *After
  )
{
  UINT32  Row;
  UINT32  Apid;
  UINT32  Matches;
  UINT32  Index;
  UINT64  Observer;
  UINT64  Writer;
  UINT8   Desired;
  INT32   Result;

  *Before = 0;
  *After  = 0;
  if ((EldenRead32 (ELDEN_SPMI_CORE) != ELDEN_SPMI_VERSION) ||
      ((EldenRead32 (ELDEN_SPMI_CORE + 4) & 0x7FF) != ELDEN_SPMI_APIDS))
  {
    return -10;
  }

  Apid    = 0;
  Matches = 0;
  for (Index = 0; Index < ELDEN_SPMI_APIDS; Index++) {
    Row = EldenRead32 (ELDEN_SPMI_CORE + 0x2000 + 4 * Index);
    if ((Row != 0) && (((Row >> 8) & 0xFFF) == ELDEN_SDAM_PPID) &&
        ((EldenRead32 (ELDEN_SPMI_OWNER + 4 * Index) & 7) == ELDEN_SPMI_EE))
    {
      Apid = Index;
      Matches++;
    }
  }

  if (Matches != 1) {
    return -11;
  }

  Observer = ELDEN_SPMI_OBSERVER + 0x8000ULL * ELDEN_SPMI_EE + 0x20ULL * Apid;
  Writer   = ELDEN_SPMI_WRITER + 0x1000ULL * Apid;

  EldenWrite32 (Observer, (1U << 27) | (ELDEN_SDAM_RESTART << 4));
  Result = EldenSpmiWait (Observer);
  if (Result != 0) {
    return -12;
  }

  *Before = (UINT8)EldenRead32 (Observer + 0x18);
  Desired = (UINT8)((*Before & ~ELDEN_SDAM_REASON_MASK) | ELDEN_SDAM_BOOTLOADER);

  EldenWrite32 (Writer + 0x10, Desired);
  EldenWrite32 (Writer, ELDEN_SDAM_RESTART << 4);
  Result = EldenSpmiWait (Writer);
  if (Result != 0) {
    return -13;
  }

  EldenWrite32 (Observer, (1U << 27) | (ELDEN_SDAM_RESTART << 4));
  Result = EldenSpmiWait (Observer);
  if (Result != 0) {
    return -14;
  }

  *After = (UINT8)EldenRead32 (Observer + 0x18);
  return (*After == Desired) ? 0 : -15;
}

STATIC
VOID
EFIAPI
EldenArmHandoffWatchdog (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT64  Control;
  UINT64  Elapsed;
  INT32   Result;
  UINT8   ReasonBefore;
  UINT8   ReasonAfter;

  //
  // A bite is a warm reset: make it stop in fastboot instead of booting
  // Android, whose /data may no longer exist once userdata holds the root.
  //
  Result = EldenSdamRestartToBootloader (&ReasonBefore, &ReasonAfter);
  DEBUG ((DEBUG_ERROR, "ELDEN-WDOG: SDAM restart_reason %d: 0x%02x -> 0x%02x\n", Result, ReasonBefore, ReasonAfter));

  Result = EldenVdogCall (ELDEN_VDOG_STATUS, 0, 0, &Control, &Elapsed);
  if ((Result != 0) || ((Control & 1) != 0) || ((Control >> 31) & 1)) {
    // Never take over a watchdog someone else enabled, or one already firing.
    DEBUG ((DEBUG_ERROR, "ELDEN-WDOG: not armed: status %d control 0x%lx\n", Result, Control));
    return;
  }

  Result = EldenVdogCall (ELDEN_VDOG_TIME, ELDEN_VDOG_BARK_MS, ELDEN_VDOG_TIMEOUT_MS, NULL, NULL);
  if (Result == 0) {
    Result = EldenVdogCall (ELDEN_VDOG_CONTROL, 3, 0, NULL, NULL);
  }

  if (Result == 0) {
    // One initial pet establishes the epoch, as Lenovo's qcom_wdt_init does.
    Result = EldenVdogCall (ELDEN_VDOG_PET, 0, 0, NULL, NULL);
  }

  if (Result == 0) {
    Result = EldenVdogCall (ELDEN_VDOG_STATUS, 0, 0, &Control, &Elapsed);
  }

  if ((Result == 0) && ((Control & 1) != 0) && (((Control >> 31) & 1) == 0)) {
    DEBUG ((DEBUG_ERROR, "ELDEN-WDOG: armed bark %u ms bite %u ms; no pet after handoff\n",
            ELDEN_VDOG_BARK_MS, ELDEN_VDOG_TIMEOUT_MS));
    return;
  }

  // Leave the boot path unchanged when arming did not verify.
  DEBUG ((DEBUG_ERROR, "ELDEN-WDOG: arm failed: %d control 0x%lx; disabling\n", Result, Control));
  (VOID)EldenVdogCall (ELDEN_VDOG_CONTROL, 2, 0, NULL, NULL);
}
#endif

STATIC
VOID
EldenDrawIndicator (
  VOID
  )
{
  if ((mIndicatorGop == NULL) || (mIndicatorGop->Mode == NULL) ||
      (mIndicatorGop->Mode->Info == NULL))
  {
    return;
  }

  mIndicatorGop->Blt (
                    mIndicatorGop,
                    &mIndicatorColor,
                    EfiBltVideoFill,
                    0,
                    0,
                    0,
                    mIndicatorGop->Mode->Info->VerticalResolution - 160,
                    mIndicatorGop->Mode->Info->HorizontalResolution,
                    160,
                    0
                    );
}

STATIC
VOID
EFIAPI
EldenIndicatorTick (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mIndicatorGop == NULL) {
    gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mIndicatorGop);
  }
  EldenDrawIndicator ();
  mIndicatorTicks++;
  if (mIndicatorTicks > 150) {
    gBS->CloseEvent (Event);
    mIndicatorTimer = NULL;
  }
}

STATIC
VOID
EldenSetIndicator (
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Color
  )
{
  mIndicatorColor = Color;
  if (mIndicatorGop == NULL) {
    gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mIndicatorGop);
  }
  EldenDrawIndicator ();
}

STATIC
VOID
EldenStartIndicator (
  VOID
  )
{
  mIndicatorGop = NULL;
  gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mIndicatorGop);
  EldenDrawIndicator ();

  if (gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  EldenIndicatorTick,
                  NULL,
                  &mIndicatorTimer
                  ) == EFI_SUCCESS)
  {
    gBS->SetTimer (mIndicatorTimer, TimerPeriodic, 2000000);
  }
}

STATIC
EFI_STATUS
EFIAPI
EldenBlockReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                 ExtendedVerification
  )
{
  return EFI_SUCCESS;
}

STATIC
BOOLEAN
EldenReadChunk (
  UINTN  Chunk
  )
{
  UINTN        Offset;
  UINTN        Size;
  UINTN        PackedSize;
  CONST UINT8  *Source;

  if (Chunk == mCachedChunk) {
    return TRUE;
  }
  mCachedChunk = MAX_UINTN;
  Offset = Chunk * ELDEN_PACKED_CHUNK;
  Size = MIN (ELDEN_PACKED_CHUNK, mPayloadSize - Offset);
  Source = mChunkData + mChunkOffsets[Chunk];
  PackedSize = mChunkOffsets[Chunk + 1] - mChunkOffsets[Chunk];
  if (PackedSize == Size) {
    CopyMem (mChunkBuffer, Source, Size);
  } else if (!EldenLz4Decode (Source, PackedSize, mChunkBuffer, Size)) {
    return FALSE;
  }
  mCachedChunk = Chunk;
  return TRUE;
}

STATIC
EFI_STATUS
EldenOpenPackedPayload (
  UINTN  StoredSize
  )
{
  UINTN  Chunks;
  UINTN  TableSize;
  UINTN  Chunk;
  UINTN  Size;

  // The magic is followed by a u32 logical size and an array of u32
  // offsets into the packed data, including its final end offset.
  mPayloadSize = ((CONST UINT32 *)mPayload)[2];
  if ((mPayloadSize == 0) || (mPayloadSize > ELDEN_PACKED_MAX_VOLUME) ||
      ((mPayloadSize % ELDEN_PAYLOAD_BLOCK_SIZE) != 0)) {
    return EFI_VOLUME_CORRUPTED;
  }
  Chunks = (mPayloadSize + ELDEN_PACKED_CHUNK - 1) / ELDEN_PACKED_CHUNK;
  TableSize = 12 + (Chunks + 1) * sizeof (UINT32);
  if (TableSize >= StoredSize) {
    return EFI_VOLUME_CORRUPTED;
  }
  mChunkOffsets = (CONST UINT32 *)(mPayload + 12);
  mChunkData = mPayload + TableSize;
  if ((mChunkOffsets[0] != 0) || (mChunkOffsets[Chunks] > StoredSize - TableSize)) {
    return EFI_VOLUME_CORRUPTED;
  }
  for (Chunk = 0; Chunk < Chunks; Chunk++) {
    Size = MIN (ELDEN_PACKED_CHUNK, mPayloadSize - Chunk * ELDEN_PACKED_CHUNK);
    if ((mChunkOffsets[Chunk + 1] <= mChunkOffsets[Chunk]) ||
        (mChunkOffsets[Chunk + 1] - mChunkOffsets[Chunk] > Size)) {
      return EFI_VOLUME_CORRUPTED;
    }
  }
  mChunkBuffer = AllocatePool (ELDEN_PACKED_CHUNK);
  if (mChunkBuffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  if (!EldenReadChunk (0)) {
    return EFI_VOLUME_CORRUPTED;
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
EldenBlockRead (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  UINT64  Offset;
  UINT64  EndOffset;
  UINT64  PayloadEnd;

  if ((Buffer == NULL) || (BufferSize == 0)) {
    return EFI_INVALID_PARAMETER;
  }
  if (MediaId != This->Media->MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if ((BufferSize % ELDEN_PAYLOAD_BLOCK_SIZE) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }
  if (Lba > This->Media->LastBlock) {
    return EFI_INVALID_PARAMETER;
  }

  Offset = (UINT64)Lba * ELDEN_PAYLOAD_BLOCK_SIZE;
  PayloadEnd = (UINT64)mPayloadSize;
  if (Offset >= PayloadEnd) {
    return EFI_INVALID_PARAMETER;
  }
  EndOffset = Offset + BufferSize;
  if ((EndOffset < Offset) || (EndOffset > PayloadEnd)) {
    return EFI_INVALID_PARAMETER;
  }

  if (mChunkBuffer == NULL) {
    CopyMem (Buffer, mPayload + (UINTN)Offset, BufferSize);
  } else {
    UINT8  *Output = Buffer;

    while (BufferSize != 0) {
      UINTN  InChunk = (UINTN)Offset % ELDEN_PACKED_CHUNK;
      UINTN  Length = MIN (BufferSize, ELDEN_PACKED_CHUNK - InChunk);

      if (!EldenReadChunk ((UINTN)Offset / ELDEN_PACKED_CHUNK)) {
        return EFI_DEVICE_ERROR;
      }
      CopyMem (Output, mChunkBuffer + InChunk, Length);
      Output += Length;
      Offset += Length;
      BufferSize -= Length;
    }
  }

  // Expose the live ABL pointer in the reserved FAT mailbox. Leave the
  // original packed data and any mailbox already populated by BootShim intact.
  if (Lba == 0 && mEntryFdt != 0) {
    UINT8 *Mailbox = (UINT8 *)Buffer + ELDEN_FDT_MAILBOX_OFFSET;
    if (CompareMem (Mailbox, "ELDFDT01", 8) == 0 &&
        ReadUnaligned32 ((CONST UINT32 *)(Mailbox + 8)) == 1 &&
        ReadUnaligned32 ((CONST UINT32 *)(Mailbox + 12)) == 0 &&
        ReadUnaligned64 ((CONST UINT64 *)(Mailbox + 16)) == 0) {
      WriteUnaligned64 ((UINT64 *)(Mailbox + 16), mEntryFdt);
    }
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
EldenBlockWrite (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

STATIC
EFI_STATUS
EFIAPI
EldenBlockFlush (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
EldenPayloadDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                  Status;
  EFI_HANDLE                  Handle;
  EFI_HOB_GUID_TYPE           *Hob;
  ELDEN_PAYLOAD_INFO          *Info;
  CONST UINT8                 *BootSector;
  MEDIA_RAM_DISK_DEVICE_PATH  *RamDiskPath;
  EFI_DEVICE_PATH_PROTOCOL    *EndPath;
  UINTN                       DevicePathSize;

  Handle = NULL;
  mPayload = NULL;
  mPayloadSize = 0;
  mEntryFdt = 0;

#ifdef ELDEN_HANDOFF_WATCHDOG
  Status = gBS->CreateEvent (
                  EVT_SIGNAL_EXIT_BOOT_SERVICES,
                  TPL_NOTIFY,
                  EldenArmHandoffWatchdog,
                  NULL,
                  &mWatchdogEvent
                  );
  DEBUG ((DEBUG_ERROR, "ELDEN-WDOG: handoff watchdog %r\n", Status));
#endif

  EldenSetIndicator ((EFI_GRAPHICS_OUTPUT_BLT_PIXEL){ 0x00, 0x00, 0xE0, 0x00 });
  EldenStartIndicator ();

  Hob = GetFirstGuidHob (&mEldenPayloadHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < OFFSET_OF (ELDEN_PAYLOAD_INFO, EntryFdt))) {
    DEBUG ((DEBUG_ERROR, "ELDEN-PAYLOAD: entry argument HOB is missing\n"));
    return EFI_NOT_FOUND;
  }

  Info = (ELDEN_PAYLOAD_INFO *)GET_GUID_HOB_DATA (Hob);
  EldenSetIndicator ((EFI_GRAPHICS_OUTPUT_BLT_PIXEL){ 0x00, 0xE0, 0xE0, 0x00 });
  if ((Info->Base == 0) ||
      (Info->Size == 0) ||
      ((Info->Size % ELDEN_PAYLOAD_BLOCK_SIZE) != 0))
  {
    DEBUG ((
      DEBUG_ERROR,
      "ELDEN-PAYLOAD: invalid payload 0x%lx size 0x%lx\n",
      Info->Base,
      Info->Size
      ));
    return EFI_LOAD_ERROR;
  }

  mPayload = (UINT8 *)(UINTN)Info->Base;
  mPayloadSize = (UINTN)Info->Size;
  if (GET_GUID_HOB_DATA_SIZE (Hob) >= sizeof (*Info) && (Info->EntryFdt & 3) == 0) {
    mEntryFdt = Info->EntryFdt;
  }
  BootSector = mPayload;
  if (CompareMem (mPayload, ELDEN_PACKED_MAGIC, 8) == 0) {
    Status = EldenOpenPackedPayload ((UINTN)Info->Size);
    if (EFI_ERROR (Status)) {
      goto Failed;
    }
    BootSector = mChunkBuffer;
  }
  if ((BootSector[510] != 0x55) || (BootSector[511] != 0xAA)) {
    DEBUG ((
      DEBUG_ERROR,
      "ELDEN-PAYLOAD: no FAT boot signature at 0x%lx\n",
      Info->Base
      ));
    Status = EFI_LOAD_ERROR;
    goto Failed;
  }

  ZeroMem (&mMedia, sizeof (mMedia));
  mMedia.MediaId = 0x454C4445;
  mMedia.RemovableMedia = TRUE;
  mMedia.MediaPresent = TRUE;
  mMedia.LogicalPartition = FALSE;
  mMedia.ReadOnly = TRUE;
  mMedia.BlockSize = ELDEN_PAYLOAD_BLOCK_SIZE;
  mMedia.LastBlock = (mPayloadSize / ELDEN_PAYLOAD_BLOCK_SIZE) - 1;
  mMedia.IoAlign = 0;

  ZeroMem (&mBlockIo, sizeof (mBlockIo));
  mBlockIo.Revision = EFI_BLOCK_IO_PROTOCOL_REVISION;
  mBlockIo.Media = &mMedia;
  mBlockIo.Reset = EldenBlockReset;
  mBlockIo.ReadBlocks = EldenBlockRead;
  mBlockIo.WriteBlocks = EldenBlockWrite;
  mBlockIo.FlushBlocks = EldenBlockFlush;

  DevicePathSize = sizeof (MEDIA_RAM_DISK_DEVICE_PATH) + sizeof (EFI_DEVICE_PATH_PROTOCOL);
  RamDiskPath = AllocateZeroPool (DevicePathSize);
  if (RamDiskPath == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto Failed;
  }

  RamDiskPath->Header.Type = MEDIA_DEVICE_PATH;
  RamDiskPath->Header.SubType = MEDIA_RAM_DISK_DP;
  SetDevicePathNodeLength (RamDiskPath, sizeof (*RamDiskPath));
  RamDiskPath->StartingAddr[0] = (UINT32)(UINTN)mPayload;
  RamDiskPath->StartingAddr[1] = (UINT32)(((UINT64)(UINTN)mPayload) >> 32);
  RamDiskPath->EndingAddr[0] =
    (UINT32)(Info->Base + Info->Size - 1);
  RamDiskPath->EndingAddr[1] =
    (UINT32)((Info->Base + Info->Size - 1) >> 32);
  CopyMem (&RamDiskPath->TypeGuid, &mEldenPayloadDeviceGuid, sizeof (EFI_GUID));

  EndPath =
    (EFI_DEVICE_PATH_PROTOCOL *)(
      (UINT8 *)RamDiskPath + sizeof (MEDIA_RAM_DISK_DEVICE_PATH)
      );
  SetDevicePathEndNode (EndPath);

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiBlockIoProtocolGuid,
                  &mBlockIo,
                  &gEfiDevicePathProtocolGuid,
                  RamDiskPath,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "ELDEN-PAYLOAD: BlockIo install failed: %r\n", Status));
    FreePool (RamDiskPath);
    goto Failed;
  }

  DEBUG ((
    DEBUG_INFO,
    "ELDEN-PAYLOAD: OK at 0x%lx size 0x%lx blocks %lu\n",
    Info->Base,
    Info->Size,
    (UINT64)mMedia.LastBlock + 1
    ));
  EldenSetIndicator ((EFI_GRAPHICS_OUTPUT_BLT_PIXEL){ 0x00, 0xE0, 0x00, 0x00 });
  return EFI_SUCCESS;

Failed:
  if (mChunkBuffer != NULL) {
    FreePool (mChunkBuffer);
    mChunkBuffer = NULL;
  }
  return Status;
}
