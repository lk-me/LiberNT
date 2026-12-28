/*
 * PROJECT:     LiberNT host-native tests
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Verify DwmDxSweepSurfaces releases idle DX readback staging textures and pixel buffers
 * COPYRIGHT:   Copyright 2026 LiberNT
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <ntstatus.h>
#define WIN32_NO_STATUS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdlib.h>
#include <string.h>
#undef __null

#include "base/system/dwm/dxreadback.cpp"
typedef struct _IRP *PIRP;
typedef struct _KDPC *PRKDPC;
typedef struct _KTIMER *PKTIMER;
#include <hostrt.h>

static int ReleasedTextures;
static int FreedPixelBuffers;
static BYTE DummyPixels[64];

struct FakeTexture
{
    void **Vtbl;
    LONG RefCount;
};

static ULONG FakeAddRef(FakeTexture *Self) { return ++Self->RefCount; }
static ULONG FakeRelease(FakeTexture *Self)
{
    HOST_CHECK(Self->RefCount > 0);
    if (--Self->RefCount == 0)
        ReleasedTextures++;
    return Self->RefCount;
}

static void *FakeTexVtbl[8] = {
    NULL,
    (void *)FakeAddRef,
    (void *)FakeRelease,
};

extern "C" {
HANDLE WINAPI GetProcessHeap(void) { return (HANDLE)0x100; }
LPVOID WINAPI HeapAlloc(HANDLE Heap, DWORD Flags, SIZE_T Bytes)
{
    (void)Heap;
    void *Ptr = malloc(Bytes ? Bytes : 1);
    if (Ptr && (Flags & HEAP_ZERO_MEMORY))
        memset(Ptr, 0, Bytes);
    return Ptr;
}
BOOL WINAPI HeapFree(HANDLE Heap, DWORD Flags, LPVOID Mem)
{
    (void)Heap; (void)Flags;
    if (Mem != NULL)
    {
        FreedPixelBuffers++;
        if (Mem != DummyPixels)
            free(Mem);
    }
    return TRUE;
}
void DwmDxConvertRow(ULONG Format, const BYTE *Source, BYTE *Destination, ULONG Width)
{
    (void)Format; (void)Source; (void)Destination; (void)Width;
}
BOOL WINAPI CloseHandle(HANDLE Object) { (void)Object; return TRUE; }
HMODULE WINAPI LoadLibraryW(LPCWSTR Name) { (void)Name; return NULL; }
FARPROC WINAPI GetProcAddress(HMODULE Mod, LPCSTR Name) { (void)Mod; (void)Name; return NULL; }
}

static FakeTexture TexOpened1, TexStaging1;
static FakeTexture TexOpened2, TexStaging2;

static void SeedSlot(ULONG Slot, FakeTexture *Opened, FakeTexture *Staging, ULONG Share, ULONG Gen, ULONGLONG UpdateId)
{
    ReadbackSurface *S = &g_ReadbackSurfaces[Slot];
    memset(S, 0, sizeof(*S));
    Opened->Vtbl = FakeTexVtbl;
    Opened->RefCount = 1;
    Staging->Vtbl = FakeTexVtbl;
    Staging->RefCount = 1;
    S->Share = Share;
    S->Generation = Gen;
    S->UpdateId = UpdateId;
    S->Opened = reinterpret_cast<ID3D11Texture2D *>(Opened);
    S->Staging = reinterpret_cast<ID3D11Texture2D *>(Staging);
    S->Pixels = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 64);
    S->Width = 4;
    S->Height = 4;
    S->Format = DWM_DX_FORMAT_B8G8R8A8_UNORM;
}

int main(void)
{
    DWM_WIN ActiveWin;
    ULONG Pitch = 0;

    DwmDxReadbackCleanup();
    ReleasedTextures = 0;
    FreedPixelBuffers = 0;

    /* Sync frame counter to frame 1 */
    DwmDxSweepSurfaces(NULL, 0);

    /* Seed slot 5 (stays idle) and slot 7 (refreshed via DwmDxReadbackSurface at frame 40) */
    SeedSlot(5, &TexOpened1, &TexStaging1, 0x501, 1, 1);
    SeedSlot(7, &TexOpened2, &TexStaging2, 0x701, 1, 1);

    /* Refresh both slots on frame 1 so LastSeenFrame == 1 when tracking is present */
    memset(&ActiveWin, 0, sizeof(ActiveWin));
    ActiveWin.SurfaceId = 5;
    ActiveWin.DxGlobalShare = 0x501;
    ActiveWin.DxGeneration = 1;
    ActiveWin.DxUpdateId = 1;
    ActiveWin.DxWidth = 4;
    ActiveWin.DxHeight = 4;
    ActiveWin.DxFormat = DWM_DX_FORMAT_B8G8R8A8_UNORM;
    HOST_CHECK(DwmDxReadbackSurface(&ActiveWin, &Pitch) != NULL);

    ActiveWin.SurfaceId = 7;
    ActiveWin.DxGlobalShare = 0x701;
    HOST_CHECK(DwmDxReadbackSurface(&ActiveWin, &Pitch) != NULL);

    /* Advance 39 frames (frame 40): neither slot is stale; refresh slot 7 */
    for (int f = 0; f < 39; ++f)
        DwmDxSweepSurfaces(NULL, 0);
    HOST_CHECK(g_ReadbackSurfaces[5].Staging != NULL);
    HOST_CHECK(g_ReadbackSurfaces[7].Staging != NULL);
    HOST_CHECK(DwmDxReadbackSurface(&ActiveWin, &Pitch) != NULL);

    /* Advance 24 more frames (frame 64): slot 5 age=63 (<64, still kept), slot 7 age=24 (kept) */
    for (int f = 0; f < 24; ++f)
        DwmDxSweepSurfaces(NULL, 0);
    HOST_CHECK_MSG(g_ReadbackSurfaces[5].Staging != NULL, "slot 5 evicted early at age 63");
    HOST_CHECK_MSG(g_ReadbackSurfaces[7].Staging != NULL, "active slot 7 evicted early");

    /* Frame 65: slot 5 age=64 -> must be swept; slot 7 age=25 -> must remain */
    DwmDxSweepSurfaces(NULL, 0);
    HOST_CHECK_MSG(g_ReadbackSurfaces[5].Opened == NULL &&
                   g_ReadbackSurfaces[5].Staging == NULL &&
                   g_ReadbackSurfaces[5].Pixels == NULL,
                   "idle slot 5 must be released at age 64");
    HOST_CHECK_MSG(ReleasedTextures == 2 && FreedPixelBuffers == 1,
                   "expected 2 released textures and 1 freed pixel buffer, got %d / %d",
                   ReleasedTextures, FreedPixelBuffers);
    HOST_CHECK_MSG(g_ReadbackSurfaces[7].Staging != NULL,
                   "recently active slot 7 must remain cached");

    /* Advance 39 more frames (frame 104): slot 7 age=64 -> must now be swept too */
    for (int f = 0; f < 39; ++f)
        DwmDxSweepSurfaces(NULL, 0);
    HOST_CHECK_MSG(g_ReadbackSurfaces[7].Opened == NULL &&
                   g_ReadbackSurfaces[7].Staging == NULL &&
                   g_ReadbackSurfaces[7].Pixels == NULL,
                   "slot 7 must be released after 64 idle frames");
    HOST_CHECK_MSG(ReleasedTextures == 4 && FreedPixelBuffers == 2,
                   "expected 4 released textures and 2 freed pixel buffers, got %d / %d",
                   ReleasedTextures, FreedPixelBuffers);

    DwmDxReadbackCleanup();
    return HOST_CHECK_DONE();
}
