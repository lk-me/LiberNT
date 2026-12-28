/*
 * PROJECT:     LiberNT host-native tests
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     SetDIBitsToDevice copies caller BITMAPINFO before updating biSizeImage
 *              instead of writing into caller-owned (potentially read-only) memory
 * COPYRIGHT:   Copyright 2026 LiberNT
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned Checks, Failures;
#define CHECK_MSG(cond, fmt, ...) do { \
    Checks++; \
    if (!(cond)) { \
        Failures++; \
        printf("%s:%d: check failed: %s: " fmt "\n", __FILE__, __LINE__, #cond, ##__VA_ARGS__); \
    } \
} while (0)

typedef int BOOL;
typedef int INT;
typedef unsigned int UINT;
typedef uint8_t BYTE, *LPBYTE;
typedef uint16_t WORD;
typedef uint32_t DWORD, ULONG;
typedef int32_t LONG, NTSTATUS;
typedef uintptr_t ULONG_PTR;
typedef void VOID, *PVOID, *HANDLE, *HDC;
typedef const void *LPCVOID;

#define WINAPI
#define CONST const
#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_INTEGER_OVERFLOW ((NTSTATUS)0xC0000095)
#define NT_SUCCESS(s) ((s) >= 0)

#define BI_RGB 0
#define BI_RLE8 1
#define BI_RLE4 2
#define DIB_RGB_COLORS 0
#define DIB_PAL_COLORS 1

#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_INVALID_PARAMETER 87

#define GDILoObjType_LO_DC_TYPE 1
#define GDILoObjType_LO_METADC16_TYPE 2
#define LDC_STARTPAGE 1
#define LDC_SAPCALLBACK 2
#define LDC_KILL_DOCUMENT 4

#define max(a, b) ((a) > (b) ? (a) : (b))
#define DPRINT(...) ((void)0)
#define DPRINT1(...) ((void)0)
#define HANDLE_METADC(...) ((void)0)
#define GDI_HANDLE_GET_TYPE(h) GDILoObjType_LO_DC_TYPE
#define WIDTH_BYTES_ALIGN32(cx, bpp) (((((cx) * (bpp)) + 31) & ~31) >> 3)
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))

#define _SEH2_TRY do {
#define _SEH2_EXCEPT(x) } while (0); if (0) {
#define _SEH2_END }

typedef struct tagBITMAPINFOHEADER {
    DWORD biSize;
    LONG  biWidth;
    LONG  biHeight;
    WORD  biPlanes;
    WORD  biBitCount;
    DWORD biCompression;
    DWORD biSizeImage;
    LONG  biXPelsPerMeter;
    LONG  biYPelsPerMeter;
    DWORD biClrUsed;
    DWORD biClrImportant;
} BITMAPINFOHEADER;

typedef struct tagRGBQUAD {
    BYTE rgbBlue;
    BYTE rgbGreen;
    BYTE rgbRed;
    BYTE rgbReserved;
} RGBQUAD;

typedef struct tagBITMAPINFO {
    BITMAPINFOHEADER bmiHeader;
    RGBQUAD          bmiColors[1];
} BITMAPINFO, *PBITMAPINFO, *LPBITMAPINFO;

typedef struct _DC_ATTR { int Dummy; } DC_ATTR, *PDC_ATTR;
typedef struct _LDC { DWORD Flags; } LDC, *PLDC;

static const ULONG gajBitsPerFormat[] = { 0, 1, 4, 8, 16, 24, 32 };

/* Mock harness state */
static DC_ATTR MockDcAttr;
static DWORD LastError;
static int LiveAllocs;
static int TotalAllocs;
static int FailAllocAfter; /* >0: fail on the Nth allocation */
static const void *ForbiddenFreePtr;
static int ForbiddenFreeHit;

static BOOL MockReturnDistinctCopy;
static UINT MockConvertedSize;

static int NtGdiCalls;
static const BITMAPINFO *CapturedBmiPtr;
static BITMAPINFOHEADER CapturedHeader;
static UINT CapturedConvertedSize;

static void ResetMock(void)
{
    LastError = 0;
    LiveAllocs = 0;
    TotalAllocs = 0;
    FailAllocAfter = 0;
    ForbiddenFreePtr = NULL;
    ForbiddenFreeHit = 0;
    MockReturnDistinctCopy = FALSE;
    MockConvertedSize = sizeof(BITMAPINFOHEADER);
    NtGdiCalls = 0;
    CapturedBmiPtr = NULL;
    memset(&CapturedHeader, 0, sizeof(CapturedHeader));
    CapturedConvertedSize = 0;
}

static void SetLastError(DWORD err) { LastError = err; }
static HANDLE GetProcessHeap(void) { return (HANDLE)(uintptr_t)0x1; }
static HANDLE RtlGetProcessHeap(void) { return (HANDLE)(uintptr_t)0x1; }

static PVOID RtlAllocateHeap(HANDLE Heap, ULONG Flags, size_t Size)
{
    void *p;
    (void)Heap;
    (void)Flags;
    TotalAllocs++;
    if (FailAllocAfter > 0 && TotalAllocs == FailAllocAfter)
        return NULL;
    p = calloc(1, Size ? Size : 1);
    if (p)
        LiveAllocs++;
    return p;
}

static BOOL RtlFreeHeap(HANDLE Heap, ULONG Flags, PVOID Ptr)
{
    (void)Heap;
    (void)Flags;
    if (!Ptr)
        return TRUE;
    if (Ptr == ForbiddenFreePtr)
    {
        ForbiddenFreeHit++;
        return FALSE;
    }
    LiveAllocs--;
    free(Ptr);
    return TRUE;
}

static NTSTATUS RtlULongMult(ULONG a, ULONG b, ULONG *res)
{
    uint64_t p = (uint64_t)a * (uint64_t)b;
    if (p > 0xFFFFFFFFULL)
        return STATUS_INTEGER_OVERFLOW;
    *res = (ULONG)p;
    return STATUS_SUCCESS;
}

static PDC_ATTR GdiGetDcAttr(HDC hdc) { (void)hdc; return &MockDcAttr; }
static PLDC GdiGetLDC(HDC hdc) { (void)hdc; return NULL; }
static int StartPage(HDC hdc) { (void)hdc; return 1; }
static void GdiSAPCallback(PLDC pldc) { (void)pldc; }

static ULONG BitmapFormat(WORD BitCount, DWORD Compression)
{
    (void)Compression;
    switch (BitCount)
    {
        case 1: return 1;
        case 4: return 2;
        case 8: return 3;
        case 16: return 4;
        case 24: return 5;
        case 32: return 6;
        default: return 0;
    }
}

static UINT DIB_BitmapMaxBitsSize(LPBITMAPINFO lpbmi, UINT ScanLines)
{
    ULONG stride = WIDTH_BYTES_ALIGN32((ULONG)lpbmi->bmiHeader.biWidth, lpbmi->bmiHeader.biBitCount);
    return stride * ScanLines;
}

static PBITMAPINFO ConvertBitmapInfo(CONST BITMAPINFO *lpbmi, UINT ColorUse, UINT *ConvertedInfoSize, BOOL AlwaysAlloc)
{
    (void)ColorUse;
    (void)AlwaysAlloc;
    *ConvertedInfoSize = MockConvertedSize;
    if (MockReturnDistinctCopy)
    {
        PBITMAPINFO copy = RtlAllocateHeap(RtlGetProcessHeap(), 0, MockConvertedSize);
        if (copy)
            memcpy(copy, lpbmi, MockConvertedSize);
        return copy;
    }
    return (PBITMAPINFO)lpbmi;
}

static INT NtGdiSetDIBitsToDeviceInternal(
    HDC hdc, INT XDest, INT YDest, DWORD Width, DWORD Height,
    INT XSrc, INT YSrc, DWORD StartScan, DWORD ScanLines,
    LPBYTE Bits, LPBITMAPINFO bmi, DWORD ColorUse,
    UINT cjMaxBits, UINT cjMaxInfo, BOOL bTransformCoordinates, HANDLE hcmXform)
{
    (void)hdc; (void)XDest; (void)YDest; (void)Width; (void)Height;
    (void)XSrc; (void)YSrc; (void)StartScan; (void)Bits; (void)ColorUse;
    (void)cjMaxBits; (void)bTransformCoordinates; (void)hcmXform;
    NtGdiCalls++;
    CapturedBmiPtr = bmi;
    CapturedConvertedSize = cjMaxInfo;
    if (bmi && cjMaxInfo >= sizeof(BITMAPINFOHEADER))
        CapturedHeader = bmi->bmiHeader;
    return (INT)ScanLines;
}

#include "set_dibits_code.h"

static BITMAPINFO MakeRgb32Bmi(LONG Width, LONG Height, DWORD SizeImage)
{
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = Width;
    bmi.bmiHeader.biHeight = Height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    bmi.bmiHeader.biSizeImage = SizeImage;
    return bmi;
}

int main(void)
{
    static const BYTE Pixels[64] = { 0 };
    BITMAPINFO CallerBmi, OrigBmi;
    INT Res;

    /* 1. BI_RGB with biSizeImage == 0, ConvertBitmapInfo returns lpbmi directly:
     *    must NOT mutate caller BITMAPINFO; must pass heap copy with biSizeImage == cjBits and free it. */
    ResetMock();
    CallerBmi = MakeRgb32Bmi(4, 4, 0);
    OrigBmi = CallerBmi;
    ForbiddenFreePtr = &CallerBmi;
    MockConvertedSize = sizeof(BITMAPINFOHEADER);

    Res = SetDIBitsToDevice((HDC)(uintptr_t)0x10, 0, 0, 4, 4, 0, 0, 0, 4, Pixels, &CallerBmi, DIB_RGB_COLORS);
    CHECK_MSG(Res == 4, "normal SetDIBitsToDevice must return 4 scanlines (got %d)", Res);
    CHECK_MSG(memcmp(&CallerBmi, &OrigBmi, sizeof(CallerBmi)) == 0,
              "caller BITMAPINFO must remain untouched (biSizeImage=%u)", CallerBmi.bmiHeader.biSizeImage);
    CHECK_MSG(NtGdiCalls == 1 && CapturedBmiPtr != &CallerBmi,
              "NtGdiSetDIBitsToDeviceInternal must receive a writable heap copy, not caller lpbmi");
    CHECK_MSG(CapturedHeader.biSizeImage == 64 && CapturedConvertedSize == sizeof(BITMAPINFOHEADER),
              "kernel copy must have biSizeImage == 64 (got %u, size %u)",
              CapturedHeader.biSizeImage, CapturedConvertedSize);
    CHECK_MSG(LiveAllocs == 0 && ForbiddenFreeHit == 0,
              "all temporary heap copies must be freed cleanly without freeing caller lpbmi");

    /* 2. ConvertedInfoSize < sizeof(BITMAPINFOHEADER) when pConvertedInfo == lpbmi:
     *    must reject with ERROR_INVALID_PARAMETER, not mutate or leak. */
    ResetMock();
    CallerBmi = MakeRgb32Bmi(4, 4, 0);
    OrigBmi = CallerBmi;
    ForbiddenFreePtr = &CallerBmi;
    MockConvertedSize = sizeof(BITMAPINFOHEADER) - 4;

    Res = SetDIBitsToDevice((HDC)(uintptr_t)0x10, 0, 0, 4, 4, 0, 0, 0, 4, Pixels, &CallerBmi, DIB_RGB_COLORS);
    CHECK_MSG(Res == 0 && LastError == ERROR_INVALID_PARAMETER,
              "short ConvertedInfoSize must return 0 and set ERROR_INVALID_PARAMETER (res=%d err=%u)",
              Res, LastError);
    CHECK_MSG(NtGdiCalls == 0, "short ConvertedInfoSize must not call NtGdiSetDIBitsToDeviceInternal");
    CHECK_MSG(memcmp(&CallerBmi, &OrigBmi, sizeof(CallerBmi)) == 0,
              "short ConvertedInfoSize must not mutate caller BITMAPINFO");
    CHECK_MSG(LiveAllocs == 0 && ForbiddenFreeHit == 0,
              "short ConvertedInfoSize must free pvSafeBits and never free caller lpbmi");

    /* 3. OOM when allocating pCopy (2nd heap allocation after pvSafeBits):
     *    must return 0, set ERROR_NOT_ENOUGH_MEMORY, free pvSafeBits, and not mutate caller lpbmi. */
    ResetMock();
    CallerBmi = MakeRgb32Bmi(4, 4, 0);
    OrigBmi = CallerBmi;
    ForbiddenFreePtr = &CallerBmi;
    MockConvertedSize = sizeof(BITMAPINFOHEADER);
    FailAllocAfter = 2; /* 1st = pvSafeBits, 2nd = pCopy */

    Res = SetDIBitsToDevice((HDC)(uintptr_t)0x10, 0, 0, 4, 4, 0, 0, 0, 4, Pixels, &CallerBmi, DIB_RGB_COLORS);
    CHECK_MSG(Res == 0 && LastError == ERROR_NOT_ENOUGH_MEMORY,
              "OOM copying BITMAPINFO must return 0 and ERROR_NOT_ENOUGH_MEMORY (res=%d err=%u)",
              Res, LastError);
    CHECK_MSG(NtGdiCalls == 0, "OOM must not call NtGdiSetDIBitsToDeviceInternal");
    CHECK_MSG(memcmp(&CallerBmi, &OrigBmi, sizeof(CallerBmi)) == 0,
              "OOM must leave caller BITMAPINFO untouched");
    CHECK_MSG(LiveAllocs == 0 && ForbiddenFreeHit == 0,
              "OOM must clean up pvSafeBits and never free caller lpbmi");

    /* 4. ConvertBitmapInfo already allocated a distinct copy: update it in place without a 2nd copy */
    ResetMock();
    CallerBmi = MakeRgb32Bmi(4, 4, 0);
    OrigBmi = CallerBmi;
    ForbiddenFreePtr = &CallerBmi;
    MockReturnDistinctCopy = TRUE;
    MockConvertedSize = sizeof(BITMAPINFOHEADER);

    Res = SetDIBitsToDevice((HDC)(uintptr_t)0x10, 0, 0, 4, 4, 0, 0, 0, 4, Pixels, &CallerBmi, DIB_RGB_COLORS);
    CHECK_MSG(Res == 4 && CapturedHeader.biSizeImage == 64 && CapturedBmiPtr != &CallerBmi,
              "already-copied BITMAPINFO must be updated to biSizeImage=64");
    CHECK_MSG(TotalAllocs == 2 && LiveAllocs == 0 && ForbiddenFreeHit == 0,
              "already-copied path must not allocate a redundant copy (allocs=%d live=%d)",
              TotalAllocs, LiveAllocs);

    /* 5. Caller BITMAPINFO already has biSizeImage >= cjBits: pass through without copying */
    ResetMock();
    CallerBmi = MakeRgb32Bmi(4, 4, 64);
    OrigBmi = CallerBmi;
    ForbiddenFreePtr = &CallerBmi;
    MockConvertedSize = sizeof(BITMAPINFOHEADER);

    Res = SetDIBitsToDevice((HDC)(uintptr_t)0x10, 0, 0, 4, 4, 0, 0, 0, 4, Pixels, &CallerBmi, DIB_RGB_COLORS);
    CHECK_MSG(Res == 4 && CapturedBmiPtr == &CallerBmi && CapturedHeader.biSizeImage == 64,
              "sufficient biSizeImage should pass caller pointer directly");
    CHECK_MSG(TotalAllocs == 1 && LiveAllocs == 0 && ForbiddenFreeHit == 0,
              "sufficient biSizeImage should only allocate pvSafeBits (allocs=%d live=%d)",
              TotalAllocs, LiveAllocs);

    printf("%u checks, %u failures\n", Checks, Failures);
    return Failures != 0;
}
