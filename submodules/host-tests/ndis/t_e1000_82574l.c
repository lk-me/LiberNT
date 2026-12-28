/*
 * PROJECT:     LiberNT host-native tests
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Intel 82574L bare-metal reset, EEPROM MAC fallback, PCI bus master,
 *              MSI-X interrupt masking, and TXDCTL/RXDCTL write-back control
 * COPYRIGHT:   Copyright 2026 LiberNT
 */

#include "drivers/network/dd/e1000e/e1000.h"

static ULONG ReadRegister(volatile ULONG *Register);
static VOID WriteRegister(volatile ULONG *Register, ULONG Value);

#undef READ_REGISTER_ULONG
#undef WRITE_REGISTER_ULONG
#define READ_REGISTER_ULONG ReadRegister
#define WRITE_REGISTER_ULONG WriteRegister

#include "drivers/network/dd/e1000e/hardware.c"
#include "drivers/network/dd/e1000e/init.c"
#include "drivers/network/dd/e1000e/interrupt_ndis6.c"
#include "drivers/network/dd/e1000e/send_ndis6.c"
#include "drivers/network/dd/e1000e/receive_ndis6.c"
#include <hostrt.h>

#define HW_REG_RXDCTL               0x2828U
#define HW_CTRL_EXT_DRV_LOAD        (1U << 28)
#define HW_CTRL_EXT_PBA_CLR         (1U << 31)
#define HW_DCTL_FULL_DESC_WB        0x01010000U
#define HW_MTA_ENTRIES              128U
#define TEST_RING_COUNT             32U

/* Simulated 82574L MMIO register file and behavioral state */
static UCHAR Registers[0x20000];
static USHORT EepromWords[64];
static BOOLEAN EepromTimeout;
static ULONG ElapsedUs;
static ULONG ResetAssertedAtUs;
static ULONG ResetDurationUs;
static ULONG ResetClearedAtUs;
static ULONG AutoRdDurationUs;
static BOOLEAN ResetStuck;
static BOOLEAN ResetInProgress;
static BOOLEAN AutoRdPending;
static ULONG GioMasterDisablePollsLeft;
static BOOLEAN GioMasterDisableWritten;
static BOOLEAN TctlPspWrittenBeforeReset;
static ULONG PostResetImcValue;
static ULONG ImsEnabledBits;
static ULONG LastEiacWritten;
static BOOLEAN RstHasHappened;
static KIRQL MockIrql;
static ULONG SleepCalls;
static ULONG StallCalls;

static PULONG RegPtr(ULONG Offset)
{
    return (PULONG)(Registers + Offset);
}

static VOID AdvanceTime(ULONG Microseconds)
{
    ElapsedUs += Microseconds;
    if (ResetInProgress && !ResetStuck && (ElapsedUs - ResetAssertedAtUs) >= ResetDurationUs)
    {
        *RegPtr(E1000_REG_CTRL) &= ~E1000_CTRL_RST;
        ResetInProgress = FALSE;
        ResetClearedAtUs = ElapsedUs;
        if (AutoRdDurationUs == 0)
            *RegPtr(E1000_REG_EECD) |= E1000_EECD_AUTO_RD;
        else
            AutoRdPending = TRUE;
    }
    if (AutoRdPending && (ElapsedUs - ResetClearedAtUs) >= AutoRdDurationUs)
    {
        *RegPtr(E1000_REG_EECD) |= E1000_EECD_AUTO_RD;
        AutoRdPending = FALSE;
    }
}

static ULONG ReadRegister(volatile ULONG *Register)
{
    ULONG Offset = (ULONG)((PUCHAR)Register - Registers);

    if (Offset == E1000_REG_STATUS)
    {
        if (GioMasterDisableWritten && GioMasterDisablePollsLeft > 0)
        {
            GioMasterDisablePollsLeft--;
            if (GioMasterDisablePollsLeft == 0)
                *RegPtr(E1000_REG_STATUS) &= ~E1000_STATUS_GIO_MASTER_EN;
        }
    }
    return *Register;
}

static VOID WriteRegister(volatile ULONG *Register, ULONG Value)
{
    ULONG Offset = (ULONG)((PUCHAR)Register - Registers);

    if (Offset == E1000_REG_TCTL && !RstHasHappened && (Value & E1000_TCTL_PSP))
    {
        TctlPspWrittenBeforeReset = TRUE;
    }

    if (Offset == E1000_REG_CTRL && (Value & E1000_CTRL_GIO_MASTER_DIS))
    {
        GioMasterDisableWritten = TRUE;
    }

    if (Offset == E1000_REG_CTRL && (Value & E1000_CTRL_RST))
    {
        RstHasHappened = TRUE;
        ResetInProgress = TRUE;
        ResetAssertedAtUs = ElapsedUs;
        *RegPtr(E1000_REG_CTRL) = Value;
        *RegPtr(E1000_REG_EECD) &= ~E1000_EECD_AUTO_RD;
        *RegPtr(E1000_REG_CTRL_EXT) = 0;
        PostResetImcValue = 0;
        return;
    }

    if (Offset == E1000_REG_IMC)
    {
        ImsEnabledBits &= ~Value;
        if (RstHasHappened && !ResetInProgress)
            PostResetImcValue = Value;
    }

    /* Note: on 82574L, E1000_REG_IMS and E1000_REG_EIMS alias 0x00D0 (Write-1-To-Set) */
    if (Offset == E1000_REG_IMS)
    {
        ImsEnabledBits |= Value;
    }
    else if (Offset == E1000_REG_EIAC)
    {
        LastEiacWritten = Value;
    }

    if (Offset == E1000_REG_EERD && (Value & E1000_EERD_START))
    {
        if (EepromTimeout)
        {
            *Register = Value & ~(E1000_EERD_DONE | E1000_EERD_DONE_PCIE);
        }
        else
        {
            ULONG Addr = (Value >> E1000_EERD_ADDR_SHIFT_PCIE) & 0x3F;
            USHORT Word = EepromWords[Addr];
            *Register = Value | E1000_EERD_DONE_PCIE | ((ULONG)Word << E1000_EERD_DATA_SHIFT);
        }
        return;
    }

    *Register = Value;
}

static VOID ResetHardwareMock(VOID)
{
    RtlZeroMemory(Registers, sizeof(Registers));
    RtlZeroMemory(EepromWords, sizeof(EepromWords));
    EepromTimeout = FALSE;
    ElapsedUs = 0;
    ResetAssertedAtUs = 0;
    ResetDurationUs = 3000;
    ResetClearedAtUs = 0;
    AutoRdDurationUs = 2000;
    ResetStuck = FALSE;
    ResetInProgress = FALSE;
    AutoRdPending = FALSE;
    GioMasterDisablePollsLeft = 0;
    GioMasterDisableWritten = FALSE;
    TctlPspWrittenBeforeReset = FALSE;
    PostResetImcValue = 0;
    ImsEnabledBits = 0;
    LastEiacWritten = 0;
    RstHasHappened = FALSE;
    MockIrql = PASSIVE_LEVEL;
    SleepCalls = 0;
    StallCalls = 0;
}

/* Kernel / NDIS stubs */
KIRQL NTAPI KeGetCurrentIrql(VOID)
{
    return MockIrql;
}

VOID NTAPI NdisMSleep(ULONG Microseconds)
{
    SleepCalls++;
    AdvanceTime(Microseconds);
}

VOID NTAPI NdisStallExecution(ULONG Microseconds)
{
    StallCalls++;
    AdvanceTime(Microseconds);
}

VOID NTAPI NdisFreeMemory(PVOID VirtualAddress, UINT Length, UINT MemoryFlags)
{
    (void)Length; (void)MemoryFlags;
    if (VirtualAddress != NULL)
        ExFreePool(VirtualAddress);
}

VOID NTAPI NdisMAllocateSharedMemory(NDIS_HANDLE Handle, ULONG Length, BOOLEAN Cached, PVOID *VirtualAddress, PNDIS_PHYSICAL_ADDRESS PhysicalAddress)
{
    (void)Handle; (void)Cached;
    *VirtualAddress = calloc(1, Length);
    PhysicalAddress->QuadPart = (*VirtualAddress != NULL) ? 0x10000000ULL : 0ULL;
}

VOID NTAPI NdisMFreeSharedMemory(NDIS_HANDLE Handle, ULONG Length, BOOLEAN Cached, PVOID VirtualAddress, NDIS_PHYSICAL_ADDRESS PhysicalAddress)
{
    (void)Handle; (void)Length; (void)Cached; (void)PhysicalAddress;
    free(VirtualAddress);
}

PMDL NTAPI IoAllocateMdl(PVOID VirtualAddress, ULONG Length, BOOLEAN SecondaryBuffer, BOOLEAN ChargeQuota, PIRP Irp)
{
    PMDL Mdl;
    (void)SecondaryBuffer; (void)ChargeQuota; (void)Irp;
    Mdl = calloc(1, sizeof(MDL));
    if (Mdl)
    {
        Mdl->MappedSystemVa = VirtualAddress;
        Mdl->StartVa = VirtualAddress;
        Mdl->ByteCount = Length;
    }
    return Mdl;
}

VOID NTAPI MmBuildMdlForNonPagedPool(PMDL MemoryDescriptorList)
{
    (void)MemoryDescriptorList;
}

VOID NTAPI IoFreeMdl(PMDL Mdl)
{
    free(Mdl);
}

/* PCI Bus Interface & InitializeEx failure-path mocks */
static UCHAR MockPciConfig[256];
static ULONG PciSetBusDataCalls;
static ULONG BusInterfaceDerefCalls;
static DEVICE_OBJECT MockPdo;
static IRP MockIrp;
static IO_STACK_LOCATION MockIrpSp;

static ULONG NTAPI MockGetBusData(PVOID Context, ULONG DataType, PVOID Buffer, ULONG Offset, ULONG Length)
{
    (void)Context;
    if (DataType != PCI_WHICHSPACE_CONFIG || Offset + Length > sizeof(MockPciConfig))
        return 0;
    RtlCopyMemory(Buffer, MockPciConfig + Offset, Length);
    return Length;
}

static ULONG NTAPI MockSetBusData(PVOID Context, ULONG DataType, PVOID Buffer, ULONG Offset, ULONG Length)
{
    (void)Context;
    if (DataType != PCI_WHICHSPACE_CONFIG || Offset + Length > sizeof(MockPciConfig))
        return 0;
    PciSetBusDataCalls++;
    RtlCopyMemory(MockPciConfig + Offset, Buffer, Length);
    return Length;
}

static VOID NTAPI MockInterfaceRef(PVOID Context)
{
    (void)Context;
}

static VOID NTAPI MockInterfaceDeref(PVOID Context)
{
    (void)Context;
    BusInterfaceDerefCalls++;
}

VOID NTAPI NdisMGetDeviceProperty(NDIS_HANDLE Handle, PDEVICE_OBJECT *Pdo, PDEVICE_OBJECT *Fdo,
                                  PDEVICE_OBJECT *NextDo, PCM_RESOURCE_LIST *Allocated, PCM_RESOURCE_LIST *Translated)
{
    (void)Handle; (void)Fdo; (void)NextDo; (void)Allocated; (void)Translated;
    if (Pdo)
        *Pdo = &MockPdo;
}

NDIS_STATUS NTAPI NdisMSetMiniportAttributes(NDIS_HANDLE Handle, PNDIS_MINIPORT_ADAPTER_ATTRIBUTES Attr)
{
    (void)Handle; (void)Attr;
    return NDIS_STATUS_SUCCESS;
}

PVOID NTAPI MmMapIoSpace(PHYSICAL_ADDRESS PhysicalAddress, SIZE_T NumberOfBytes, MEMORY_CACHING_TYPE CacheType)
{
    (void)PhysicalAddress; (void)NumberOfBytes; (void)CacheType;
    return Registers;
}

VOID NTAPI MmUnmapIoSpace(PVOID BaseAddress, SIZE_T NumberOfBytes)
{
    (void)BaseAddress; (void)NumberOfBytes;
}

PDEVICE_OBJECT NTAPI IoGetAttachedDeviceReference(PDEVICE_OBJECT DeviceObject)
{
    return DeviceObject;
}

PIRP NTAPI IoBuildSynchronousFsdRequest(ULONG MajorFunction, PDEVICE_OBJECT DeviceObject, PVOID Buffer,
                                        ULONG Length, PLARGE_INTEGER StartingOffset, PKEVENT Event,
                                        PIO_STATUS_BLOCK IoStatusBlock)
{
    (void)MajorFunction; (void)DeviceObject; (void)Buffer; (void)Length;
    (void)StartingOffset; (void)Event; (void)IoStatusBlock;
    RtlZeroMemory(&MockIrp, sizeof(MockIrp));
    RtlZeroMemory(&MockIrpSp, sizeof(MockIrpSp));
    MockIrp.StackCount = 1;
    MockIrp.CurrentLocation = 2;
    MockIrp.Tail.Overlay.CurrentStackLocation = &MockIrpSp + 1;
    return &MockIrp;
}

NTSTATUS NTAPI IofCallDriver(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PBUS_INTERFACE_STANDARD BusIf;
    (void)DeviceObject;
    if (MockIrpSp.MajorFunction == IRP_MJ_PNP && MockIrpSp.MinorFunction == IRP_MN_QUERY_INTERFACE)
    {
        BusIf = (PBUS_INTERFACE_STANDARD)MockIrpSp.Parameters.QueryInterface.Interface;
        BusIf->Size = sizeof(*BusIf);
        BusIf->Version = 1;
        BusIf->Context = &MockPdo;
        BusIf->InterfaceReference = MockInterfaceRef;
        BusIf->InterfaceDereference = MockInterfaceDeref;
        BusIf->GetBusData = MockGetBusData;
        BusIf->SetBusData = MockSetBusData;
        Irp->IoStatus.Status = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

LONG_PTR FASTCALL ObfDereferenceObject(PVOID Object)
{
    (void)Object;
    return 0;
}

NDIS_STATUS NTAPI NdisMRegisterScatterGatherDma(NDIS_HANDLE Handle, PNDIS_SG_DMA_DESCRIPTION Desc, PNDIS_HANDLE DmaHandle)
{
    (void)Handle; (void)Desc; (void)DmaHandle;
    /* Stop MiniportInitializeEx right after E1000EnablePciBusMaster() to test PCI Command & Cleanup */
    return NDIS_STATUS_RESOURCES;
}

/* Stubs for external driver routines referenced by init.c / hardware.c */
BOOLEAN E1000PchRecognize(PE1000_ADAPTER Adapter) { (void)Adapter; return FALSE; }
BOOLEAN E1000IgcRecognize(PE1000_ADAPTER Adapter) { (void)Adapter; return FALSE; }
BOOLEAN E1000PchIsDevice(USHORT DeviceId) { (void)DeviceId; return FALSE; }
BOOLEAN E1000IgcIsDevice(USHORT DeviceId) { (void)DeviceId; return FALSE; }
NDIS_STATUS E1000PchResetHardware(PE1000_ADAPTER Adapter) { (void)Adapter; return NDIS_STATUS_SUCCESS; }
NDIS_STATUS E1000IgcResetHardware(PE1000_ADAPTER Adapter) { (void)Adapter; return NDIS_STATUS_SUCCESS; }
NDIS_STATUS E1000IgcStartQueues(PE1000_ADAPTER Adapter) { (void)Adapter; return NDIS_STATUS_SUCCESS; }
VOID E1000IgcEnableInterrupts(PE1000_ADAPTER Adapter) { (void)Adapter; }
VOID E1000IgcDisableInterrupts(PE1000_ADAPTER Adapter) { (void)Adapter; }
VOID E1000IgcHandleInterrupt(PE1000_ADAPTER Adapter, ULONG Icr) { (void)Adapter; (void)Icr; }
VOID E1000IgcHandleMessageInterrupt(PE1000_ADAPTER Adapter, ULONG MessageId) { (void)Adapter; (void)MessageId; }
BOOLEAN E1000IgcCheckLink(PE1000_ADAPTER Adapter) { (void)Adapter; return FALSE; }
VOID E1000IgcHalt(PE1000_ADAPTER Adapter) { (void)Adapter; }
VOID E1000PchHalt(PE1000_ADAPTER Adapter) { (void)Adapter; }
BOOLEAN E1000PchCheckLink(PE1000_ADAPTER Adapter) { (void)Adapter; return FALSE; }
NDIS_STATUS E1000PchInitializeHardware(PE1000_ADAPTER Adapter) { (void)Adapter; return NDIS_STATUS_SUCCESS; }
NDIS_STATUS E1000PchReadMacAddress(PE1000_ADAPTER Adapter) { (void)Adapter; return NDIS_STATUS_SUCCESS; }
VOID E1000PchSetupLink(PE1000_ADAPTER Adapter) { (void)Adapter; }
VOID E1000PchHandleLinkInterrupt(PE1000_ADAPTER Adapter) { (void)Adapter; }
BOOLEAN E1000WakesFromD3(PE1000_ADAPTER Adapter) { (void)Adapter; return FALSE; }
NDIS_STATUS E1000RssInitialize(PE1000_ADAPTER Adapter) { (void)Adapter; return NDIS_STATUS_SUCCESS; }
NDIS_STATUS NTAPI E1000MiniportOidRequest(NDIS_HANDLE Ctx, PNDIS_OID_REQUEST Req) { (void)Ctx; (void)Req; return NDIS_STATUS_SUCCESS; }
VOID NTAPI E1000MiniportCancelOidRequest(NDIS_HANDLE Ctx, PVOID Id) { (void)Ctx; (void)Id; }
NDIS_STATUS NTAPI E1000MiniportPause(NDIS_HANDLE Ctx, PNDIS_MINIPORT_PAUSE_PARAMETERS Params) { (void)Ctx; (void)Params; return NDIS_STATUS_SUCCESS; }
NDIS_STATUS NTAPI E1000MiniportRestart(NDIS_HANDLE Ctx, PNDIS_MINIPORT_RESTART_PARAMETERS Params) { (void)Ctx; (void)Params; return NDIS_STATUS_SUCCESS; }
NDIS_STATUS NTAPI E1000MiniportResetEx(NDIS_HANDLE Ctx, PBOOLEAN AddrReset) { (void)Ctx; (void)AddrReset; return NDIS_STATUS_SUCCESS; }
BOOLEAN NTAPI E1000MiniportCheckForHangEx(NDIS_HANDLE Ctx) { (void)Ctx; return FALSE; }

static VOID TestReset82574L(VOID)
{
    E1000_ADAPTER Adapter;
    NDIS_STATUS Status;
    ULONG i;

    /* 1. Realistic 82574L bare-metal reset: GIO quiesce, 3 ms reset, 2 ms AUTO_RD, MTA clear, DRV_LOAD */
    ResetHardwareMock();
    RtlZeroMemory(&Adapter, sizeof(Adapter));
    Adapter.IoBase = Registers;
    Adapter.IsPCIe = TRUE;
    *RegPtr(E1000_REG_STATUS) = E1000_STATUS_GIO_MASTER_EN;
    GioMasterDisablePollsLeft = 3;
    for (i = 0; i < HW_MTA_ENTRIES; i++)
        *RegPtr(E1000_REG_MTA + i * sizeof(ULONG)) = 0xDEADBEEFU;

    Status = E1000ResetHardware(&Adapter);
    HOST_CHECK_MSG(Status == NDIS_STATUS_SUCCESS, "82574L reset taking 3 ms must succeed (got 0x%x)", (unsigned)Status);
    HOST_CHECK_MSG(TctlPspWrittenBeforeReset, "TCTL.PSP must be written before reset");
    HOST_CHECK_MSG(GioMasterDisableWritten, "CTRL.GIO_MASTER_DIS must be asserted before reset");
    HOST_CHECK_MSG((*RegPtr(E1000_REG_STATUS) & E1000_STATUS_GIO_MASTER_EN) == 0,
                   "GIO_MASTER_EN must be polled until clear");
    HOST_CHECK_MSG((*RegPtr(E1000_REG_EECD) & E1000_EECD_AUTO_RD) != 0,
                   "EECD.AUTO_RD must be polled until NVM auto-read completes");
    HOST_CHECK_MSG(PostResetImcValue == 0xFFFFFFFFU, "IMC must be re-masked after reset");
    HOST_CHECK_MSG((*RegPtr(E1000_REG_CTRL_EXT) & HW_CTRL_EXT_DRV_LOAD) != 0,
                   "CTRL_EXT.DRV_LOAD must be set after PCIe reset");
    HOST_CHECK_MSG(*RegPtr(E1000_REG_MTA) == 0 && *RegPtr(E1000_REG_MTA + 127 * sizeof(ULONG)) == 0,
                   "MTA[0..127] must be cleared after reset");
    HOST_CHECK_MSG(SleepCalls > 0, "PASSIVE_LEVEL reset should use NdisMSleep instead of spinning 10 ms");

    /* 2. DISPATCH_LEVEL reset uses NdisStallExecution (<= 50 us chunks) and still succeeds */
    ResetHardwareMock();
    MockIrql = DISPATCH_LEVEL;
    RtlZeroMemory(&Adapter, sizeof(Adapter));
    Adapter.IoBase = Registers;
    Adapter.IsPCIe = TRUE;
    Status = E1000ResetHardware(&Adapter);
    HOST_CHECK_MSG(Status == NDIS_STATUS_SUCCESS, "DISPATCH_LEVEL reset must succeed");
    HOST_CHECK_MSG(SleepCalls == 0 && StallCalls > 0, "DISPATCH_LEVEL reset must stall, not sleep");

    /* 3. Stuck CTRL.RST times out cleanly */
    ResetHardwareMock();
    ResetStuck = TRUE;
    RtlZeroMemory(&Adapter, sizeof(Adapter));
    Adapter.IoBase = Registers;
    Adapter.IsPCIe = TRUE;
    Status = E1000ResetHardware(&Adapter);
    HOST_CHECK_MSG(Status == NDIS_STATUS_HARD_ERRORS, "stuck CTRL.RST must fail with NDIS_STATUS_HARD_ERRORS");
}

static VOID TestMacAddressFallback(VOID)
{
    E1000_ADAPTER Adapter;
    NDIS_STATUS Status;
    static const UCHAR ExpectedMac[6] = { 0x00, 0x1B, 0x21, 0x3C, 0x4D, 0x5E };

    /* 1. RAL0/RAH0 empty -> fallback to PCIe EEPROM and program RAL0/RAH0 with AV */
    ResetHardwareMock();
    RtlZeroMemory(&Adapter, sizeof(Adapter));
    Adapter.IoBase = Registers;
    Adapter.IsPCIe = TRUE;
    EepromWords[0] = 0x1B00;
    EepromWords[1] = 0x3C21;
    EepromWords[2] = 0x5E4D;

    Status = E1000ReadMacAddress(&Adapter);
    HOST_CHECK_MSG(Status == NDIS_STATUS_SUCCESS, "EEPROM fallback MAC read must succeed");
    HOST_CHECK_MSG(memcmp(Adapter.PermanentMacAddress, ExpectedMac, 6) == 0,
                   "PermanentMacAddress must match EEPROM words");
    HOST_CHECK_MSG(*RegPtr(E1000_REG_RAL0) == 0x3C211B00U, "RAL0 must be programmed from EEPROM");
    HOST_CHECK_MSG(*RegPtr(E1000_REG_RAH0) == (0x00005E4DU | E1000_RAH_AV),
                   "RAH0 must be programmed with E1000_RAH_AV");

    /* 2. Valid RAL0/RAH0 missing AV bit -> AV bit programmed without corrupting MAC */
    ResetHardwareMock();
    RtlZeroMemory(&Adapter, sizeof(Adapter));
    Adapter.IoBase = Registers;
    Adapter.IsPCIe = TRUE;
    *RegPtr(E1000_REG_RAL0) = 0x3C211B00U;
    *RegPtr(E1000_REG_RAH0) = 0x00005E4DU;

    Status = E1000ReadMacAddress(&Adapter);
    HOST_CHECK_MSG(Status == NDIS_STATUS_SUCCESS, "RAL0/RAH0 without AV must succeed");
    HOST_CHECK_MSG((*RegPtr(E1000_REG_RAH0) & E1000_RAH_AV) != 0,
                   "RAH0 must have E1000_RAH_AV set when originally missing");

    /* 3. Multicast MAC in RAL0/RAH0 -> rejected and recovered from valid EEPROM */
    ResetHardwareMock();
    RtlZeroMemory(&Adapter, sizeof(Adapter));
    Adapter.IoBase = Registers;
    Adapter.IsPCIe = TRUE;
    *RegPtr(E1000_REG_RAL0) = 0x005E0001U; /* bit 0 of byte 0 set => multicast */
    *RegPtr(E1000_REG_RAH0) = 0x00000100U | E1000_RAH_AV;
    EepromWords[0] = 0x1B00;
    EepromWords[1] = 0x3C21;
    EepromWords[2] = 0x5E4D;

    Status = E1000ReadMacAddress(&Adapter);
    HOST_CHECK_MSG(Status == NDIS_STATUS_SUCCESS, "multicast RAL0/RAH0 must fall back to EEPROM");
    HOST_CHECK_MSG(memcmp(Adapter.PermanentMacAddress, ExpectedMac, 6) == 0,
                   "recovered MAC must replace multicast RAL0/RAH0");

    /* 4. Both RAL0/RAH0 and EEPROM invalid -> returns failure with PermanentMacAddress zeroed */
    ResetHardwareMock();
    RtlZeroMemory(&Adapter, sizeof(Adapter));
    Adapter.IoBase = Registers;
    Adapter.IsPCIe = TRUE;
    memset(Adapter.PermanentMacAddress, 0xAA, 6);
    *RegPtr(E1000_REG_RAL0) = 0x005E0001U; /* multicast */
    *RegPtr(E1000_REG_RAH0) = 0x00000100U;
    EepromTimeout = TRUE;

    Status = E1000ReadMacAddress(&Adapter);
    HOST_CHECK_MSG(Status == NDIS_STATUS_FAILURE, "multicast RAL + EEPROM timeout must fail");
    HOST_CHECK_MSG(Adapter.PermanentMacAddress[0] == 0 && Adapter.PermanentMacAddress[5] == 0,
                   "PermanentMacAddress must remain zeroed on failure");
}

static VOID TestMsixMaskingAndCtrlExt(VOID)
{
    E1000_ADAPTER Adapter;
    IO_INTERRUPT_MESSAGE_INFO MsgInfo;
    const ULONG LegacyBits = E1000_IMS_TXDW | E1000_IMS_RXDMT0 | E1000_IMS_RXO | E1000_IMS_RXT0;

    /* 1. ConfigureIvarRegisters sets CTRL_EXT.PBA_CLR | DRV_LOAD */
    ResetHardwareMock();
    RtlZeroMemory(&Adapter, sizeof(Adapter));
    RtlZeroMemory(&MsgInfo, sizeof(MsgInfo));
    Adapter.IoBase = Registers;
    Adapter.IsPCIe = TRUE;
    Adapter.InterruptMode = E1000InterruptModeMsix;
    Adapter.RxQueueCount = 1;
    Adapter.TxQueueCount = 1;
    MsgInfo.MessageCount = 3;

    E1000ConfigureIvarRegisters(&Adapter, &MsgInfo);
    HOST_CHECK_MSG((*RegPtr(E1000_REG_CTRL_EXT) & (HW_CTRL_EXT_PBA_CLR | HW_CTRL_EXT_DRV_LOAD)) ==
                   (HW_CTRL_EXT_PBA_CLR | HW_CTRL_EXT_DRV_LOAD),
                   "ConfigureIvarRegisters must set CTRL_EXT.PBA_CLR | DRV_LOAD");
    HOST_CHECK_MSG(*RegPtr(E1000_REG_IVAR) == Adapter.Ivar && Adapter.Ivar != 0,
                   "ConfigureIvarRegisters must program IVAR");

    /* 2. RestoreInterruptConfiguration restores CTRL_EXT.PBA_CLR | DRV_LOAD */
    *RegPtr(E1000_REG_CTRL_EXT) = 0;
    *RegPtr(E1000_REG_IVAR) = 0;
    E1000RestoreInterruptConfiguration(&Adapter);
    HOST_CHECK_MSG((*RegPtr(E1000_REG_CTRL_EXT) & (HW_CTRL_EXT_PBA_CLR | HW_CTRL_EXT_DRV_LOAD)) ==
                   (HW_CTRL_EXT_PBA_CLR | HW_CTRL_EXT_DRV_LOAD),
                   "RestoreInterruptConfiguration must restore CTRL_EXT.PBA_CLR | DRV_LOAD");

    /* 3. EnableInterrupts in 82574L MSI-X mode omits legacy TXDW/RXT0/RXDMT0/RXO from IMS */
    E1000EnableInterrupts(&Adapter);
    HOST_CHECK_MSG((ImsEnabledBits & LegacyBits) == 0,
                   "82574L MSI-X IMS must NOT enable legacy bits (got 0x%x)", (unsigned)ImsEnabledBits);
    HOST_CHECK_MSG(ImsEnabledBits == (E1000_EIMS_RXQ0 | E1000_EIMS_TXQ0 | E1000_EIMS_OTHER | E1000_IMS_LSC),
                   "82574L MSI-X IMS must equal EIMS | LSC (got 0x%x)", (unsigned)ImsEnabledBits);
    HOST_CHECK_MSG(LastEiacWritten == (E1000_EIMS_RXQ0 | E1000_EIMS_TXQ0 | E1000_EIMS_OTHER),
                   "82574L MSI-X EIAC must match extended causes");

    /* 4. Multi-queue 82574L MSI-X includes RXQ1 and TXQ1 without legacy bits */
    ResetHardwareMock();
    Adapter.RxQueueCount = 2;
    Adapter.TxQueueCount = 2;
    E1000EnableInterrupts(&Adapter);
    HOST_CHECK_MSG((ImsEnabledBits & LegacyBits) == 0, "multi-queue MSI-X IMS must omit legacy bits");
    HOST_CHECK_MSG(ImsEnabledBits == (E1000_EIMS_RXQ0 | E1000_EIMS_TXQ0 | E1000_EIMS_RXQ1 |
                                      E1000_EIMS_TXQ1 | E1000_EIMS_OTHER | E1000_IMS_LSC),
                   "multi-queue MSI-X IMS must include RXQ1/TXQ1");

    /* 5. Legacy INTx mode still sets legacy IMS causes */
    ResetHardwareMock();
    Adapter.InterruptMode = E1000InterruptModeLegacy;
    E1000EnableInterrupts(&Adapter);
    HOST_CHECK_MSG((ImsEnabledBits & (LegacyBits | E1000_IMS_LSC)) == (LegacyBits | E1000_IMS_LSC),
                   "legacy INTx mode must keep standard IMS bits");
}

static VOID TestDescriptorWritebackControl(VOID)
{
    E1000_ADAPTER Adapter;
    E1000_RECEIVE_DESCRIPTOR RxRing[TEST_RING_COUNT];
    E1000_TRANSMIT_DESCRIPTOR TxRing[TEST_RING_COUNT];
    E1000_RX_BUFFER RxBufs[TEST_RING_COUNT];
    E1000_TX_BUFFER TxBufs[TEST_RING_COUNT];
    NDIS_STATUS Status;

    /* 1. InitializeTxQueue and InitializeRxQueue program TXDCTL/RXDCTL on 82574L */
    ResetHardwareMock();
    RtlZeroMemory(&Adapter, sizeof(Adapter));
    Adapter.IoBase = Registers;
    Adapter.IsPCIe = TRUE;
    Adapter.TxQueueCount = 1;
    Adapter.RxQueueCount = 1;

    Status = E1000InitializeTxQueue(&Adapter, 0);
    HOST_CHECK_MSG(Status == NDIS_STATUS_SUCCESS, "E1000InitializeTxQueue must succeed");
    HOST_CHECK_MSG(*RegPtr(E1000_REG_TXDCTL) == HW_DCTL_FULL_DESC_WB,
                   "InitializeTxQueue must write TXDCTL=0x01010000 on 82574L (got 0x%x)",
                   (unsigned)*RegPtr(E1000_REG_TXDCTL));

    Status = E1000InitializeRxQueue(&Adapter, 0);
    HOST_CHECK_MSG(Status == NDIS_STATUS_SUCCESS, "E1000InitializeRxQueue must succeed");
    HOST_CHECK_MSG(*RegPtr(HW_REG_RXDCTL) == HW_DCTL_FULL_DESC_WB,
                   "InitializeRxQueue must write RXDCTL=0x01010000 on 82574L (got 0x%x)",
                   (unsigned)*RegPtr(HW_REG_RXDCTL));

    E1000FreeTxQueue(&Adapter.TxQueues[0]);
    E1000FreeRxQueue(&Adapter.RxQueues[0]);

    /* 2. E1000RestartQueues (reset & wake path) reprograms both TXDCTL and RXDCTL on 82574L */
    ResetHardwareMock();
    RtlZeroMemory(&Adapter, sizeof(Adapter));
    RtlZeroMemory(RxRing, sizeof(RxRing));
    RtlZeroMemory(TxRing, sizeof(TxRing));
    RtlZeroMemory(RxBufs, sizeof(RxBufs));
    RtlZeroMemory(TxBufs, sizeof(TxBufs));
    Adapter.IoBase = Registers;
    Adapter.IsPCIe = TRUE;
    Adapter.RxQueues[0].Count = TEST_RING_COUNT;
    Adapter.RxQueues[0].Descriptors = RxRing;
    Adapter.RxQueues[0].Buffers = RxBufs;
    Adapter.RxQueues[0].Tail = TEST_RING_COUNT - 1;
    Adapter.TxQueues[0].Count = TEST_RING_COUNT;
    Adapter.TxQueues[0].Descriptors = TxRing;
    Adapter.TxQueues[0].Buffers = TxBufs;

    E1000RestartQueues(&Adapter);
    HOST_CHECK_MSG(*RegPtr(HW_REG_RXDCTL) == HW_DCTL_FULL_DESC_WB,
                   "E1000RestartQueues must write RXDCTL=0x01010000 on 82574L");
    HOST_CHECK_MSG(*RegPtr(E1000_REG_TXDCTL) == HW_DCTL_FULL_DESC_WB,
                   "E1000RestartQueues must write TXDCTL=0x01010000 on 82574L");

    /* 3. Legacy PCI (!IsPCIe) leaves TXDCTL/RXDCTL untouched */
    ResetHardwareMock();
    Adapter.IsPCIe = FALSE;
    E1000RestartQueues(&Adapter);
    HOST_CHECK_MSG(*RegPtr(HW_REG_RXDCTL) == 0 && *RegPtr(E1000_REG_TXDCTL) == 0,
                   "legacy PCI adapter must not write 82574L TXDCTL/RXDCTL");
}

static VOID TestPciBusMasterAndCleanup(VOID)
{
    NDIS_MINIPORT_INIT_PARAMETERS InitParams;
    struct {
        USHORT Version;
        USHORT Revision;
        ULONG Count;
        CM_PARTIAL_RESOURCE_DESCRIPTOR Descriptors[2];
    } ResList;
    PPCI_COMMON_CONFIG PciCfg = (PPCI_COMMON_CONFIG)MockPciConfig;
    NDIS_STATUS Status;

    /* 1. Command starts at 0x0000 -> MiniportInitializeEx sets MEM | BUS_MASTER and derefs BusInterface on cleanup */
    ResetHardwareMock();
    RtlZeroMemory(MockPciConfig, sizeof(MockPciConfig));
    PciSetBusDataCalls = 0;
    BusInterfaceDerefCalls = 0;
    PciCfg->VendorID = HW_VENDOR_INTEL;
    PciCfg->DeviceID = 0x10D3; /* Intel 82574L */
    PciCfg->Command = 0x0000;

    RtlZeroMemory(&ResList, sizeof(ResList));
    ResList.Count = 2;
    ResList.Descriptors[0].Type = CmResourceTypeMemory;
    ResList.Descriptors[0].u.Memory.Start.QuadPart = 0xFE000000ULL;
    ResList.Descriptors[0].u.Memory.Length = 0x20000;
    ResList.Descriptors[1].Type = CmResourceTypeInterrupt;
    ResList.Descriptors[1].u.Interrupt.Vector = 11;
    ResList.Descriptors[1].u.Interrupt.Level = 11;

    RtlZeroMemory(&InitParams, sizeof(InitParams));
    InitParams.AllocatedResources = (PNDIS_RESOURCE_LIST)&ResList;

    Status = E1000MiniportInitializeEx((NDIS_HANDLE)1, NULL, &InitParams);
    HOST_CHECK_MSG(Status == NDIS_STATUS_RESOURCES, "init should stop cleanly at mock DMA registration");
    HOST_CHECK_MSG(PciSetBusDataCalls == 1, "PCI Command register should be written once to enable bus master");
    HOST_CHECK_MSG((PciCfg->Command & (PCI_ENABLE_MEMORY_SPACE | PCI_ENABLE_BUS_MASTER)) ==
                   (PCI_ENABLE_MEMORY_SPACE | PCI_ENABLE_BUS_MASTER),
                   "PCI Command must have MEMORY_SPACE | BUS_MASTER set (got 0x%04x)", PciCfg->Command);
    HOST_CHECK_MSG(BusInterfaceDerefCalls == 1,
                   "Cleanup path must dereference BUS_INTERFACE_STANDARD once");

    /* 2. Command already has MEM | BUS_MASTER -> no redundant PCI config write */
    PciSetBusDataCalls = 0;
    BusInterfaceDerefCalls = 0;
    Status = E1000MiniportInitializeEx((NDIS_HANDLE)1, NULL, &InitParams);
    HOST_CHECK_MSG(Status == NDIS_STATUS_RESOURCES, "second init stops at mock DMA registration");
    HOST_CHECK_MSG(PciSetBusDataCalls == 0, "no redundant SetBusData when MEM | BUS_MASTER already set");
    HOST_CHECK_MSG(BusInterfaceDerefCalls == 1, "Cleanup path still dereferences BUS_INTERFACE_STANDARD");
}

int main(void)
{
    TestReset82574L();
    TestMacAddressFallback();
    TestMsixMaskingAndCtrlExt();
    TestDescriptorWritebackControl();
    TestPciBusMasterAndCleanup();
    return HOST_CHECK_DONE();
}
