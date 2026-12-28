/*
 * PROJECT:     LiberNT host-native tests
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     UserEnumDisplayDevices synthesizes one active Generic Non-PnP Monitor
 *              for an attached headless display adapter without a physical monitor PDO
 * COPYRIGHT:   Copyright 2026 LiberNT
 */

#include <ntifs.h>
#include "subsystems/win/win32k/user/ntuser/display.c"
#include <hostrt.h>
#include "win32k_displays.h"

static DEVICE_OBJECT FakeMonitorPdo;
static BOOL HasRealMonitor;
static ULONG MonitorPdoDerefs;

/* Stubs required by UserEnumDisplayDevices() */
ULONG gulRemoteSessionId = (ULONG)-1;
BOOLEAN gbConsoleSession = TRUE;
PPDEVOBJ gppdevDetached = NULL;

ULONG NTAPI PsGetCurrentProcessSessionId(VOID)
{
    return 0;
}

NTSTATUS NTAPI EngpUpdateMonitorDevices(PGRAPHICS_DEVICE pGraphicsDevice)
{
    (void)pGraphicsDevice;
    return STATUS_SUCCESS;
}

BOOLEAN NTAPI EngpReferenceMonitorDevice(
    PGRAPHICS_DEVICE pGraphicsDevice,
    ULONG iDevNum,
    PVIDEO_MONITOR_DEVICE pMonitor)
{
    (void)pGraphicsDevice;
    if (HasRealMonitor && iDevNum == 0)
    {
        pMonitor->pdo = &FakeMonitorPdo;
        pMonitor->flag = DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_ATTACHED;
        return TRUE;
    }
    return FALSE;
}

NTSTATUS NTAPI RegOpenKey(LPCWSTR pwszKeyName, PHKEY phkey)
{
    (void)pwszKeyName;
    *phkey = (HKEY)(ULONG_PTR)0x1234;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RegQueryValue(HKEY hkey, PCWSTR pwszValueName, ULONG ulType, PVOID pvData, PULONG pcbValue)
{
    static const WCHAR AdapterKey[] = L"\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Video\\{0000}\\0000";
    ULONG Bytes = sizeof(AdapterKey);

    (void)hkey;
    (void)pwszValueName;
    (void)ulType;
    if (pvData && pcbValue && *pcbValue >= Bytes)
    {
        memcpy(pvData, AdapterKey, Bytes);
        *pcbValue = Bytes;
        return STATUS_SUCCESS;
    }
    return STATUS_BUFFER_TOO_SMALL;
}

NTSTATUS NTAPI ZwClose(HANDLE Handle)
{
    (void)Handle;
    return STATUS_SUCCESS;
}

LONG_PTR FASTCALL ObfDereferenceObject(PVOID Object)
{
    if (Object == &FakeMonitorPdo)
        MonitorPdoDerefs++;
    return 0;
}

NTSTATUS NTAPI IoGetDeviceProperty(
    PDEVICE_OBJECT DeviceObject,
    DEVICE_REGISTRY_PROPERTY DeviceProperty,
    ULONG BufferLength,
    PVOID PropertyBuffer,
    PULONG ResultLength)
{
    static const WCHAR Desc[] = L"Real PnP Monitor";
    static const WCHAR HwId[] = L"MONITOR\\REAL0001";
    static const WCHAR DrvKey[] = L"{4d36e96e-e325-11ce-bfc1-08002be10318}\\0001";
    const WCHAR *Src = NULL;
    ULONG Bytes = 0;

    if (DeviceObject != &FakeMonitorPdo)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    if (DeviceProperty == DevicePropertyDeviceDescription)
    {
        Src = Desc;
        Bytes = sizeof(Desc);
    }
    else if (DeviceProperty == DevicePropertyHardwareID)
    {
        Src = HwId;
        Bytes = sizeof(HwId);
    }
    else if (DeviceProperty == DevicePropertyDriverKeyName)
    {
        Src = DrvKey;
        Bytes = sizeof(DrvKey);
    }
    else
    {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    if (ResultLength)
        *ResultLength = Bytes;
    if (!PropertyBuffer || BufferLength < Bytes)
        return STATUS_BUFFER_TOO_SMALL;
    memcpy(PropertyBuffer, Src, Bytes);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI IoGetDeviceInterfaces(
    const GUID *InterfaceClassGuid,
    PDEVICE_OBJECT PhysicalDeviceObject,
    ULONG Flags,
    PWSTR *SymbolicLinkList)
{
    static const WCHAR Link[] = L"\\\\?\\DISPLAY#REAL0001#1234#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}\0";
    PWSTR Buf;

    (void)InterfaceClassGuid;
    (void)Flags;
    if (PhysicalDeviceObject != &FakeMonitorPdo)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    Buf = ExAllocatePoolWithTag(PagedPool, sizeof(Link), 'tnoM');
    if (!Buf)
        return STATUS_INSUFFICIENT_RESOURCES;
    memcpy(Buf, Link, sizeof(Link));
    *SymbolicLinkList = Buf;
    return STATUS_SUCCESS;
}

int main(void)
{
    UNICODE_STRING Display1, Display2;
    DISPLAY_DEVICEW DispDev;
    NTSTATUS Status;

    AddMode(0, 1920, 1080);
    AddMode(1, 1280, 720);
    StartDesktop(1); /* DISPLAY1 attached, DISPLAY2 unattached */

    RtlInitUnicodeString(&Display1, L"\\\\.\\DISPLAY1");
    RtlInitUnicodeString(&Display2, L"\\\\.\\DISPLAY2");

    /* 1. Attached headless adapter, iDevNum=0, flags=0 */
    HasRealMonitor = FALSE;
    MonitorPdoDerefs = 0;
    RtlZeroMemory(&DispDev, sizeof(DispDev));
    DispDev.cb = sizeof(DispDev);
    Status = UserEnumDisplayDevices(&Display1, 0, &DispDev, 0);
    HOST_CHECK_MSG(Status == STATUS_SUCCESS, "headless DISPLAY1 monitor 0 must succeed (0x%x)", (unsigned)Status);
    HOST_CHECK_MSG(wcscmp(DispDev.DeviceName, L"\\\\.\\DISPLAY1\\Monitor0") == 0,
                   "DeviceName must be \\\\.\\DISPLAY1\\Monitor0");
    HOST_CHECK_MSG(wcscmp(DispDev.DeviceString, L"Generic Non-PnP Monitor") == 0,
                   "DeviceString must be Generic Non-PnP Monitor");
    HOST_CHECK_MSG(DispDev.StateFlags == (DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_ATTACHED),
                   "StateFlags must be ACTIVE | ATTACHED (got 0x%x)", (unsigned)DispDev.StateFlags);
    HOST_CHECK_MSG(DispDev.DeviceKey[0] == UNICODE_NULL,
                   "synthetic monitor must clear stale adapter DeviceKey");
    HOST_CHECK_MSG(wcscmp(DispDev.DeviceID,
                          L"MONITOR\\Default_Monitor\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0000") == 0,
                   "flags=0 synthetic monitor must report Default_Monitor DeviceID");
    HOST_CHECK_MSG(MonitorPdoDerefs == 0, "synthetic monitor has no PDO to dereference");

    /* 2. Attached headless adapter, iDevNum=0, flags=EDD_GET_DEVICE_INTERFACE_NAME */
    RtlZeroMemory(&DispDev, sizeof(DispDev));
    DispDev.cb = sizeof(DispDev);
    Status = UserEnumDisplayDevices(&Display1, 0, &DispDev, EDD_GET_DEVICE_INTERFACE_NAME);
    HOST_CHECK_MSG(Status == STATUS_SUCCESS, "headless DISPLAY1 interface-name query must succeed");
    HOST_CHECK_MSG(wcscmp(DispDev.DeviceID,
                          L"\\\\?\\DISPLAY#Default_Monitor#0000#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}") == 0,
                   "EDD_GET_DEVICE_INTERFACE_NAME must report synthetic display interface path");
    HOST_CHECK_MSG(DispDev.DeviceKey[0] == UNICODE_NULL,
                   "interface-name query must still clear stale adapter DeviceKey");

    /* 3. Attached headless adapter, iDevNum=1 must fail (only one synthetic monitor) */
    RtlZeroMemory(&DispDev, sizeof(DispDev));
    DispDev.cb = sizeof(DispDev);
    Status = UserEnumDisplayDevices(&Display1, 1, &DispDev, 0);
    HOST_CHECK_MSG(Status == STATUS_UNSUCCESSFUL, "headless DISPLAY1 monitor 1 must fail");

    /* 4. Unattached adapter, iDevNum=0 must fail */
    RtlZeroMemory(&DispDev, sizeof(DispDev));
    DispDev.cb = sizeof(DispDev);
    Status = UserEnumDisplayDevices(&Display2, 0, &DispDev, 0);
    HOST_CHECK_MSG(Status == STATUS_UNSUCCESSFUL, "unattached DISPLAY2 must not synthesize a monitor");

    /* 5. Real physical monitor PDO still takes normal PnP path and dereferences PDO */
    HasRealMonitor = TRUE;
    MonitorPdoDerefs = 0;
    RtlZeroMemory(&DispDev, sizeof(DispDev));
    DispDev.cb = sizeof(DispDev);
    Status = UserEnumDisplayDevices(&Display1, 0, &DispDev, 0);
    HOST_CHECK_MSG(Status == STATUS_SUCCESS, "real monitor PDO query must succeed");
    HOST_CHECK_MSG(wcscmp(DispDev.DeviceString, L"Real PnP Monitor") == 0,
                   "real monitor must preserve PnP DeviceString");
    HOST_CHECK_MSG(wcscmp(DispDev.DeviceID,
                          L"MONITOR\\REAL0001\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0001") == 0,
                   "real monitor must build PnP HardwareID\\DriverKey DeviceID");
    HOST_CHECK_MSG(MonitorPdoDerefs == 1, "real monitor PDO must be dereferenced once");

    return HOST_CHECK_DONE();
}
