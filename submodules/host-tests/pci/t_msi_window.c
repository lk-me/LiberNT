/*
 * PROJECT:     LiberNT host-native tests
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Verify PCI PDO suppresses MSI/MSI-X and falls back to INTx when the MSI doorbell overlaps a bridge or BAR memory window
 * COPYRIGHT:   Copyright 2026 LiberNT
 */

#include "drivers/bus/pci/pci.h"
#include <libernt/hal/msi.h>
#include <hostrt.h>

static PCI_COMMON_CONFIG MockEndpointConfig;
static PCI_COMMON_CONFIG MockBridgeConfig;
static ULONG MockEndpointBar0Orig;
static ULONG MockEndpointBar0Mask;
static BOOLEAN MockBar0Probing;
static struct {
    CM_RESOURCE_LIST Base;
    CM_PARTIAL_RESOURCE_DESCRIPTOR Extra[2];
} MockAllocated;
static IO_RESOURCE_REQUIREMENTS_LIST MockRequirements;
static ULONGLONG MockDoorbellAddress;
static ULONG MockMsiAllocCount;
static ULONG MockMsiReleaseCount;
static ULONG MockNextVector = 0x60;

ULONG
NTAPI
HalGetBusDataByOffset(
    _In_ BUS_DATA_TYPE BusDataType,
    _In_ ULONG BusNumber,
    _In_ ULONG SlotNumber,
    _Out_writes_bytes_(Length) PVOID Buffer,
    _In_ ULONG Offset,
    _In_ ULONG Length)
{
    PCI_COMMON_CONFIG Snapshot;
    (void)BusDataType;
    (void)SlotNumber;

    Snapshot = (BusNumber == 0) ? MockBridgeConfig : MockEndpointConfig;
    if (BusNumber != 0 && MockBar0Probing)
        Snapshot.u.type0.BaseAddresses[0] = MockEndpointBar0Mask;
    if (Offset >= sizeof(Snapshot))
        return 0;
    if (Offset + Length > sizeof(Snapshot))
        Length = sizeof(Snapshot) - Offset;
    RtlCopyMemory(Buffer, ((const UCHAR *)&Snapshot) + Offset, Length);
    return Length;
}

ULONG
NTAPI
HalSetBusDataByOffset(
    _In_ BUS_DATA_TYPE BusDataType,
    _In_ ULONG BusNumber,
    _In_ ULONG SlotNumber,
    _In_reads_bytes_(Length) PVOID Buffer,
    _In_ ULONG Offset,
    _In_ ULONG Length)
{
    (void)BusDataType;
    (void)SlotNumber;

    if (BusNumber != 0 &&
        Offset == FIELD_OFFSET(PCI_COMMON_CONFIG, u.type0.BaseAddresses[0]) &&
        Length == sizeof(ULONG))
    {
        ULONG Val;
        RtlCopyMemory(&Val, Buffer, sizeof(Val));
        if (Val == 0xFFFFFFFFUL)
            MockBar0Probing = TRUE;
        else
        {
            MockBar0Probing = FALSE;
            MockEndpointConfig.u.type0.BaseAddresses[0] = Val;
        }
    }
    return Length;
}

NTSTATUS
NTAPI
HalGetMessageRoutingInfo(
    _Inout_ PHAL_MESSAGE_ROUTING_INFO RoutingInfo)
{
    if (!RoutingInfo)
        return STATUS_INVALID_PARAMETER;
    if (RoutingInfo->Flags & HAL_MSI_ROUTING_ALLOCATE_VECTOR)
    {
        MockMsiAllocCount++;
        RoutingInfo->Vector = MockNextVector++;
        RoutingInfo->MessageAddress.QuadPart = (LONGLONG)MockDoorbellAddress;
        RoutingInfo->MessageData = 0x10;
        return STATUS_SUCCESS;
    }
    if (RoutingInfo->Flags & HAL_MSI_ROUTING_RELEASE_VECTOR)
    {
        MockMsiReleaseCount++;
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

KAFFINITY
NTAPI
KeQueryActiveProcessors(VOID)
{
    return 1;
}

static NTSTATUS
MockGetDeviceProperty(
    _In_ PDEVICE_OBJECT Pdo,
    _In_ DEVICE_REGISTRY_PROPERTY Key,
    _In_ ULONG Size,
    _Out_ PVOID Buffer,
    _Out_ PULONG Length)
{
    const void *Src;
    ULONG Bytes;
    (void)Pdo;

    if (Key == DevicePropertyAllocatedResources)
    {
        Src = &MockAllocated.Base;
        Bytes = sizeof(MockAllocated);
    }
    else if (Key == DevicePropertyResourceRequirements)
    {
        Src = &MockRequirements;
        Bytes = sizeof(MockRequirements);
    }
    else
    {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    *Length = Bytes;
    if (Size < Bytes)
        return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(Buffer, Src, Bytes);
    return STATUS_SUCCESS;
}

BOOLEAN HasDebuggingDevice = FALSE;
BOOLEAN PciMsiEnabledByPolicy = TRUE;
BOOLEAN PciMsixEnabledByPolicy = TRUE;
NTSTATUS NTAPI IoOpenDeviceRegistryKey(PDEVICE_OBJECT d, ULONG t, ACCESS_MASK a, PHANDLE h) { (void)d;(void)t;(void)a; *h=NULL; return STATUS_OBJECT_NAME_NOT_FOUND; }
NTSTATUS NTAPI ZwOpenKey(PHANDLE h, ACCESS_MASK a, POBJECT_ATTRIBUTES o) { (void)a;(void)o; *h=NULL; return STATUS_OBJECT_NAME_NOT_FOUND; }
NTSTATUS NTAPI ZwClose(HANDLE h) { (void)h; return STATUS_SUCCESS; }
NTSTATUS NTAPI IoGetDevicePropertyData(PDEVICE_OBJECT d, const DEVPROPKEY *k, LCID l, ULONG f, ULONG s, PVOID b, PULONG r, PDEVPROPTYPE t) { (void)d;(void)k;(void)l;(void)f;(void)s;(void)b;(void)r;(void)t; return STATUS_OBJECT_NAME_NOT_FOUND; }
ULONG NTAPI HalGetInterruptVector(INTERFACE_TYPE it, ULONG b, ULONG lv, ULONG iv, PKIRQL irql, PKAFFINITY aff) { (void)it;(void)b;(void)iv; *irql=0; *aff=1; return lv; }
NTSTATUS NTAPI HalAdjustResourceList(PIO_RESOURCE_REQUIREMENTS_LIST *l) { (void)l; return STATUS_SUCCESS; }

BOOLEAN NTAPI HalQueryPciRoutedInterrupt(ULONG s, ULONG b, ULONG d, ULONG f, ULONG p, PULONG g) { (void)s;(void)b;(void)d;(void)f;(void)p;*g=0; return FALSE; }
#define IoGetDeviceProperty MockGetDeviceProperty
#include "drivers/bus/pci/pdo.c"

static BOOLEAN
RequirementsHaveMessageInterrupt(
    _In_opt_ const IO_RESOURCE_REQUIREMENTS_LIST *List)
{
    ULONG i, j;
    const IO_RESOURCE_LIST *Alt;

    if (!List)
        return FALSE;

    Alt = &List->List[0];
    for (i = 0; i < List->AlternativeLists; i++)
    {
        for (j = 0; j < Alt->Count; j++)
        {
            if (Alt->Descriptors[j].Type == CmResourceTypeInterrupt &&
                (Alt->Descriptors[j].Flags & CM_RESOURCE_INTERRUPT_MESSAGE))
            {
                return TRUE;
            }
        }
        Alt = (const IO_RESOURCE_LIST *)&Alt->Descriptors[Alt->Count];
    }
    return FALSE;
}

static BOOLEAN
RequirementsHaveLegacyInterrupt(
    _In_opt_ const IO_RESOURCE_REQUIREMENTS_LIST *List)
{
    ULONG i, j;
    const IO_RESOURCE_LIST *Alt;

    if (!List)
        return FALSE;

    Alt = &List->List[0];
    for (i = 0; i < List->AlternativeLists; i++)
    {
        for (j = 0; j < Alt->Count; j++)
        {
            if (Alt->Descriptors[j].Type == CmResourceTypeInterrupt &&
                !(Alt->Descriptors[j].Flags & CM_RESOURCE_INTERRUPT_MESSAGE))
            {
                return TRUE;
            }
        }
        Alt = (const IO_RESOURCE_LIST *)&Alt->Descriptors[Alt->Count];
    }
    return FALSE;
}

typedef struct _TEST_TOPOLOGY
{
    DEVICE_OBJECT BridgePdoObj;
    PDO_DEVICE_EXTENSION BridgePdoExt;
    PCI_DEVICE BridgeDev;

    DEVICE_OBJECT ChildFdoObj;
    FDO_DEVICE_EXTENSION ChildFdoExt;
    DEVICE_OBJECT EndpointPdoObj;
    PDO_DEVICE_EXTENSION EndpointPdoExt;
    PCI_DEVICE EndpointDev;
} TEST_TOPOLOGY;

static VOID
InitTopology(
    _Out_ TEST_TOPOLOGY *T,
    _In_ UCHAR InterruptPin,
    _In_ ULONG EndpointBar0,
    _In_ ULONG EndpointBar0Len,
    _In_ USHORT BridgeMemBase,
    _In_ USHORT BridgeMemLimit,
    _In_ USHORT BridgePrefBase,
    _In_ USHORT BridgePrefLimit,
    _In_ ULONG BridgePrefBaseUpper,
    _In_ ULONG BridgePrefLimitUpper)
{
    UCHAR *RawCfg;

    RtlZeroMemory(T, sizeof(*T));
    RtlZeroMemory(&MockEndpointConfig, sizeof(MockEndpointConfig));
    RtlZeroMemory(&MockBridgeConfig, sizeof(MockBridgeConfig));
    RtlZeroMemory(&MockAllocated, sizeof(MockAllocated));
    RtlZeroMemory(&MockRequirements, sizeof(MockRequirements));
    MockBar0Probing = FALSE;
    MockEndpointBar0Orig = EndpointBar0;
    MockEndpointBar0Mask = ~(EndpointBar0Len - 1UL);

    MockBridgeConfig.VendorID = 0x0014;
    MockBridgeConfig.DeviceID = 0x7A09;
    MockBridgeConfig.HeaderType = PCI_BRIDGE_TYPE;
    MockBridgeConfig.BaseClass = PCI_CLASS_BRIDGE_DEV;
    MockBridgeConfig.SubClass = PCI_SUBCLASS_BR_PCI_TO_PCI;
    MockBridgeConfig.u.type1.MemoryBase = BridgeMemBase;
    MockBridgeConfig.u.type1.MemoryLimit = BridgeMemLimit;
    MockBridgeConfig.u.type1.PrefetchBase = BridgePrefBase;
    MockBridgeConfig.u.type1.PrefetchLimit = BridgePrefLimit;
    MockBridgeConfig.u.type1.PrefetchBaseUpper32 = BridgePrefBaseUpper;
    MockBridgeConfig.u.type1.PrefetchLimitUpper32 = BridgePrefLimitUpper;

    T->BridgeDev.BusNumber = 0;
    T->BridgeDev.Pdo = &T->BridgePdoObj;
    T->BridgeDev.PciConfig = MockBridgeConfig;
    T->BridgePdoExt.Common.IsFDO = FALSE;
    T->BridgePdoExt.PciDevice = &T->BridgeDev;
    T->BridgePdoObj.DeviceExtension = &T->BridgePdoExt;

    T->ChildFdoExt.Common.IsFDO = TRUE;
    T->ChildFdoExt.BusNumber = 1;
    T->ChildFdoExt.BusRangeStart = 1;
    T->ChildFdoExt.BusRangeEnd = 1;
    T->ChildFdoExt.ParentPdo = &T->BridgePdoExt;
    T->ChildFdoExt.MsiSupported = TRUE;
    T->ChildFdoObj.DeviceExtension = &T->ChildFdoExt;

    MockEndpointConfig.VendorID = 0x1002;
    MockEndpointConfig.DeviceID = 0x6779;
    MockEndpointConfig.Command = PCI_ENABLE_MEMORY_SPACE;
    MockEndpointConfig.Status = PCI_STATUS_CAPABILITIES_LIST;
    MockEndpointConfig.HeaderType = PCI_DEVICE_TYPE;
    MockEndpointConfig.BaseClass = PCI_CLASS_DISPLAY_CTLR;
    MockEndpointConfig.SubClass = PCI_SUBCLASS_VID_VGA_CTLR;
    MockEndpointConfig.u.type0.CapabilitiesPtr = 0x50;
    MockEndpointConfig.u.type0.InterruptPin = InterruptPin;
    MockEndpointConfig.u.type0.InterruptLine = InterruptPin ? 11 : 0;
    MockEndpointConfig.u.type0.BaseAddresses[0] = EndpointBar0;

    RawCfg = (UCHAR *)&MockEndpointConfig;
    RawCfg[0x50] = PCI_CAPABILITY_ID_MSI;
    RawCfg[0x51] = 0;

    T->EndpointDev.BusNumber = 1;
    T->EndpointDev.Pdo = &T->EndpointPdoObj;
    T->EndpointDev.PciConfig = MockEndpointConfig;
    T->EndpointDev.MsiCapability = 0x50;

    T->EndpointPdoExt.Common.IsFDO = FALSE;
    T->EndpointPdoExt.Fdo = &T->ChildFdoObj;
    T->EndpointPdoExt.PciDevice = &T->EndpointDev;
    T->EndpointPdoObj.DeviceExtension = &T->EndpointPdoExt;

    MockAllocated.Base.Count = 1;
    MockAllocated.Base.List[0].PartialResourceList.Count = 2;
    MockAllocated.Base.List[0].PartialResourceList.PartialDescriptors[0].Type = CmResourceTypeMemory;
    MockAllocated.Base.List[0].PartialResourceList.PartialDescriptors[0].u.Memory.Start.QuadPart = EndpointBar0;
    MockAllocated.Base.List[0].PartialResourceList.PartialDescriptors[0].u.Memory.Length = EndpointBar0Len;
    MockAllocated.Base.List[0].PartialResourceList.PartialDescriptors[1].Type = CmResourceTypeInterrupt;
    MockAllocated.Base.List[0].PartialResourceList.PartialDescriptors[1].Flags = 0;

    MockRequirements.ListSize = sizeof(MockRequirements);
    MockRequirements.AlternativeLists = 1;
    MockRequirements.List[0].Count = 0;
}

static NTSTATUS
QueryReqs(
    _In_ TEST_TOPOLOGY *T,
    _Out_ BOOLEAN *HasMsi,
    _Out_ BOOLEAN *HasLegacy)
{
    IRP Irp;
    IO_STACK_LOCATION IrpSp;
    NTSTATUS Status;
    PIO_RESOURCE_REQUIREMENTS_LIST List;

    RtlZeroMemory(&Irp, sizeof(Irp));
    RtlZeroMemory(&IrpSp, sizeof(IrpSp));
    *HasMsi = FALSE;
    *HasLegacy = FALSE;

    Status = PdoQueryResourceRequirements(&T->EndpointPdoObj, &Irp, &IrpSp);
    List = (PIO_RESOURCE_REQUIREMENTS_LIST)Irp.IoStatus.Information;
    if (NT_SUCCESS(Status) && List)
    {
        *HasMsi = RequirementsHaveMessageInterrupt(List);
        *HasLegacy = RequirementsHaveLegacyInterrupt(List);
        ExFreePoolWithTag(List, TAG_PCI);
    }
    return Status;
}

int main(void)
{
    TEST_TOPOLOGY T;
    BOOLEAN HasMsi, HasLegacy;
    NTSTATUS Status;

    PciMsiEnabledByPolicy = TRUE;
    PciMsixEnabledByPolicy = TRUE;

    /* Case 1: Parent bridge non-prefetchable window 0x20000000..0x2FFFFFFF overlaps doorbell 0x2FF00000 */
    MockDoorbellAddress = 0x2FF00000ULL;
    InitTopology(&T, 1, 0x40000000UL, 0x01000000UL,
                 0x2000, 0x2FF0, 0xFFF0, 0x0000, 0, 0);
    HOST_CHECK_MSG(!PciPdoNeedsMessageInterruptRequirementsRefresh(&T.EndpointPdoExt),
                   "bridge non-prefetchable window overlap must suppress MSI refresh");
    Status = QueryReqs(&T, &HasMsi, &HasLegacy);
    HOST_CHECK(NT_SUCCESS(Status));
    HOST_CHECK_MSG(!HasMsi && HasLegacy,
                   "bridge non-prefetchable window overlap must drop MSI and keep INTx");

    /* Case 2: Parent bridge 64-bit prefetchable window 0x4_00000000..0x4_FFFFFFFF overlaps 64-bit doorbell */
    MockDoorbellAddress = 0x000000042FF00000ULL;
    InitTopology(&T, 1, 0x40000000UL, 0x01000000UL,
                 0x5000, 0x5FF0, 0x0001, 0xFFF1, 0x00000004UL, 0x00000004UL);
    HOST_CHECK_MSG(!PciPdoNeedsMessageInterruptRequirementsRefresh(&T.EndpointPdoExt),
                   "bridge 64-bit prefetchable window overlap must suppress MSI refresh");
    Status = QueryReqs(&T, &HasMsi, &HasLegacy);
    HOST_CHECK(NT_SUCCESS(Status));
    HOST_CHECK_MSG(!HasMsi && HasLegacy,
                   "bridge 64-bit prefetchable window overlap must drop MSI and keep INTx");

    /* Case 3: Bridge window disjoint, but endpoint BAR overlaps doorbell 0x2FF00000 */
    MockDoorbellAddress = 0x2FF00000ULL;
    InitTopology(&T, 1, 0x2F000000UL, 0x01000000UL,
                 0x5000, 0x5FF0, 0xFFF0, 0x0000, 0, 0);
    HOST_CHECK_MSG(!PciPdoNeedsMessageInterruptRequirementsRefresh(&T.EndpointPdoExt),
                   "endpoint BAR overlap in allocated resources must suppress MSI refresh");
    Status = QueryReqs(&T, &HasMsi, &HasLegacy);
    HOST_CHECK(NT_SUCCESS(Status));
    HOST_CHECK_MSG(!HasMsi && HasLegacy,
                   "endpoint BAR overlap must drop MSI and keep INTx");

    /* Case 4: Non-overlapping bridge and BAR windows must still allow MSI */
    MockDoorbellAddress = 0x2FF00000ULL;
    InitTopology(&T, 1, 0x50000000UL, 0x01000000UL,
                 0x5000, 0x5FF0, 0xFFF0, 0x0000, 0, 0);
    HOST_CHECK_MSG(PciPdoNeedsMessageInterruptRequirementsRefresh(&T.EndpointPdoExt),
                   "disjoint windows must allow MSI refresh");
    Status = QueryReqs(&T, &HasMsi, &HasLegacy);
    HOST_CHECK(NT_SUCCESS(Status));
    HOST_CHECK_MSG(HasMsi && HasLegacy,
                   "disjoint windows must advertise both MSI and legacy INTx");

    /* Case 5: Overlapping bridge window without INTx fallback keeps MSI */
    MockDoorbellAddress = 0x2FF00000ULL;
    InitTopology(&T, 0, 0x40000000UL, 0x01000000UL,
                 0x2000, 0x2FF0, 0xFFF0, 0x0000, 0, 0);
    Status = QueryReqs(&T, &HasMsi, &HasLegacy);
    HOST_CHECK(NT_SUCCESS(Status));
    HOST_CHECK_MSG(HasMsi && !HasLegacy,
                   "MSI-only device with no legacy INTx must keep MSI");

    /* Case 6: Every probed MSI vector must be released */
    HOST_CHECK_MSG(MockMsiAllocCount == MockMsiReleaseCount,
                   "MSI doorbell probe leaked vectors: alloc=%lu release=%lu",
                   (unsigned long)MockMsiAllocCount,
                   (unsigned long)MockMsiReleaseCount);

    return HOST_CHECK_DONE();
}
