/*
 * unlock.c - show the hidden Setup tabs on Lenovo Legion 5 Pro 16IAH7H
 * (Insyde H2O, J2CNxxWW).
 *
 * H2OFormBrowserDxe holds a table of { form set GUID, UINT32 visible } and
 * drops every tab whose flag is 0. This program finds that table in memory,
 * sets the flags, and starts the firmware's own SetupUtilityApp.
 *
 * Only RAM is modified. The flash is never written, and the patch is undone
 * when Setup returns or the machine resets. If the table does not look exactly
 * as expected, nothing is changed.
 */
#include <stdint.h>
#include <stddef.h>

#define EFIAPI __attribute__((ms_abi))
typedef uint64_t EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } EFI_GUID;

#define EFI_ERR(s)        ((int64_t)(s) < 0)
#define EFI_NOT_FOUND     0x800000000000000EULL
#define EFI_UNSUPPORTED   0x8000000000000003ULL

typedef struct { uint64_t sig; uint32_t rev, size, crc, res; } HDR;

typedef struct CONOUT {
    void *Reset;
    EFI_STATUS (EFIAPI *OutputString)(struct CONOUT *, const uint16_t *);
} CONOUT;

typedef struct { uint16_t scan, ch; } KEY;
typedef struct CONIN {
    EFI_STATUS (EFIAPI *Reset)(struct CONIN *, uint8_t);
    EFI_STATUS (EFIAPI *ReadKey)(struct CONIN *, KEY *);
    void *WaitForKey;
} CONIN;

/* Boot services: only the members used here are typed. Offsets are asserted. */
typedef struct {
    HDR hdr;
    void *RaiseTPL, *RestoreTPL;
    void *AllocatePages, *FreePages, *GetMemoryMap, *AllocatePool;
    EFI_STATUS (EFIAPI *FreePool)(void *);
    void *CreateEvent, *SetTimer;
    EFI_STATUS (EFIAPI *WaitForEvent)(uint64_t, void **, uint64_t *);
    void *SignalEvent, *CloseEvent, *CheckEvent;
    void *InstallProtocolInterface, *ReinstallProtocolInterface, *UninstallProtocolInterface;
    EFI_STATUS (EFIAPI *HandleProtocol)(EFI_HANDLE, const EFI_GUID *, void **);
    void *Reserved, *RegisterProtocolNotify, *LocateHandle, *LocateDevicePath, *InstallConfigurationTable;
    EFI_STATUS (EFIAPI *LoadImage)(uint8_t, EFI_HANDLE, void *, void *, uint64_t, EFI_HANDLE *);
    EFI_STATUS (EFIAPI *StartImage)(EFI_HANDLE, uint64_t *, uint16_t **);
    void *Exit;
    EFI_STATUS (EFIAPI *UnloadImage)(EFI_HANDLE);
    void *ExitBootServices, *GetNextMonotonicCount, *Stall;
    EFI_STATUS (EFIAPI *SetWatchdogTimer)(uint64_t, uint64_t, uint64_t, uint16_t *);
    void *ConnectController, *DisconnectController;
    void *OpenProtocol, *CloseProtocol, *OpenProtocolInformation, *ProtocolsPerHandle;
    EFI_STATUS (EFIAPI *LocateHandleBuffer)(uint32_t, const EFI_GUID *, void *, uint64_t *, EFI_HANDLE **);
} BS;
_Static_assert(offsetof(BS, HandleProtocol) == 0x98, "BS layout");
_Static_assert(offsetof(BS, LoadImage) == 0xC8, "BS layout");
_Static_assert(offsetof(BS, SetWatchdogTimer) == 0x100, "BS layout");
_Static_assert(offsetof(BS, LocateHandleBuffer) == 0x138, "BS layout");

typedef struct {
    HDR hdr;
    uint16_t *FirmwareVendor;
    uint32_t FirmwareRevision;
    EFI_HANDLE ConInHandle;
    CONIN *ConIn;
    EFI_HANDLE ConOutHandle;
    CONOUT *ConOut;
    EFI_HANDLE StdErrHandle;
    CONOUT *StdErr;
    void *RuntimeServices;
    BS *BootServices;
} ST;
_Static_assert(offsetof(ST, BootServices) == 0x60, "ST layout");

typedef struct {
    uint32_t Revision;
    EFI_HANDLE ParentHandle;
    ST *SystemTable;
    EFI_HANDLE DeviceHandle;
    void *FilePath, *Reserved;
    uint32_t LoadOptionsSize;
    void *LoadOptions;
    uint8_t *ImageBase;
    uint64_t ImageSize;
} LOADED_IMAGE;
_Static_assert(offsetof(LOADED_IMAGE, ImageBase) == 0x40, "LOADED_IMAGE layout");

typedef struct FV2 {
    void *GetVolumeAttributes, *SetVolumeAttributes;
    EFI_STATUS (EFIAPI *ReadFile)(struct FV2 *, const EFI_GUID *, void **, uint64_t *,
                                  uint8_t *, uint32_t *, uint32_t *);
} FV2;

typedef struct { EFI_GUID guid; uint32_t visible; } TAB;
_Static_assert(sizeof(TAB) == 0x14, "TAB layout");

static const EFI_GUID LoadedImageGuid = {0x5B1B31A1,0x9562,0x11D2,{0x8E,0x3F,0x00,0xA0,0xC9,0x69,0x72,0x3B}};
static const EFI_GUID DevicePathGuid  = {0x09576E91,0x6D3F,0x11D2,{0x8E,0x39,0x00,0xA0,0xC9,0x69,0x72,0x3B}};
static const EFI_GUID Fv2Guid         = {0x220E73B6,0x6BDB,0x4413,{0x84,0x05,0xB9,0x74,0xB1,0x08,0x61,0x9A}};

#ifndef SETUP_APP_GUID
#define SETUP_APP_GUID {0x3935B0A1,0xA182,0x4887,{0xBC,0x56,0x67,0x55,0x28,0xE7,0x88,0x77}}
#endif
static const EFI_GUID SetupAppGuid = SETUP_APP_GUID;

/* The table exactly as shipped. */
#define TABS 9
static const TAB Stock[TABS] = {
    {{0x4C622579,0xB559,0x4602,{0x93,0xE0,0x44,0x73,0x79,0x3E,0xA2,0x00}}, 1}, /* Home          */
    {{0x1D09183D,0x66A4,0x489D,{0x9F,0xCA,0xCA,0x8E,0x6F,0xEF,0xF9,0x71}}, 1}, /* Information   */
    {{0xF500784D,0x75B5,0x41FA,{0xB7,0xD5,0xD4,0x13,0x7D,0xAE,0xED,0xB8}}, 1}, /* Configuration */
    {{0xC1E0B01A,0x607E,0x4B75,{0xB8,0xBB,0x06,0x31,0xEC,0xFA,0xAC,0xF2}}, 0}, /* Main          */
    {{0xC6D4769E,0x7F48,0x4D2A,{0x98,0xE9,0x87,0xAD,0xCC,0xF3,0x5C,0xCC}}, 0}, /* Advanced      */
    {{0x5204F764,0xDF25,0x48A2,{0xB3,0x37,0x9E,0xC1,0x22,0xB8,0x5E,0x0D}}, 1}, /* Security      */
    {{0xA6712873,0x925F,0x46C6,{0x90,0xB4,0xA4,0x0F,0x86,0xA0,0x91,0x7B}}, 0}, /* Power         */
    {{0x2D068309,0x12AC,0x45AB,{0x96,0x00,0x91,0x87,0x51,0x3C,0xCD,0xD8}}, 1}, /* Boot          */
    {{0xB6936426,0xFB04,0x4A7B,{0xAA,0x51,0xFD,0x49,0x39,0x7C,0xDC,0x01}}, 1}, /* Exit          */
};

static ST *gST;
static BS *gBS;

static void print(const uint16_t *s) { gST->ConOut->OutputString(gST->ConOut, s); }

static void print_hex(uint64_t v)
{
    uint16_t b[19];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) {
        unsigned n = (v >> (60 - 4 * i)) & 15;
        b[2 + i] = n < 10 ? '0' + n : 'A' + n - 10;
    }
    b[18] = 0;
    print(b);
}

static uint16_t wait_key(void)
{
    KEY k = {0, 0};
    uint64_t idx;
    gST->ConIn->Reset(gST->ConIn, 0);
    do {
        if (EFI_ERR(gBS->WaitForEvent(1, &gST->ConIn->WaitForKey, &idx)))
            return 0;
    } while (EFI_ERR(gST->ConIn->ReadKey(gST->ConIn, &k)));
    return k.ch;
}

static EFI_STATUS fail(const uint16_t *msg, EFI_STATUS st)
{
    print(msg);
    print(u" Status ");
    print_hex(st);
    print(u"\r\nPress any key to go back.\r\n");
    wait_key();
    return st;
}

static int same(const void *a, const void *b, uint64_t n)
{
    const uint8_t *x = a, *y = b;
    while (n--)
        if (*x++ != *y++)
            return 0;
    return 1;
}

/* Find the stock table in all loaded images. *found counts the matches. */
static TAB *find_table(unsigned *found)
{
    EFI_HANDLE *h;
    uint64_t n;
    TAB *hit = NULL;

    *found = 0;
    if (EFI_ERR(gBS->LocateHandleBuffer(2, &LoadedImageGuid, NULL, &n, &h)))
        return NULL;
    for (uint64_t i = 0; i < n; i++) {
        LOADED_IMAGE *li;
        if (EFI_ERR(gBS->HandleProtocol(h[i], &LoadedImageGuid, (void **)&li)))
            continue;
        if (!li->ImageBase || li->ImageSize < sizeof(Stock))
            continue;
        /* Skip this program: it contains a copy of the table. */
        if ((uint8_t *)Stock >= li->ImageBase && (uint8_t *)Stock < li->ImageBase + li->ImageSize)
            continue;
        for (uint64_t o = 0; o <= li->ImageSize - sizeof(Stock); o += 4) {
            if (same(li->ImageBase + o, Stock, sizeof(Stock))) {
                hit = (TAB *)(li->ImageBase + o);
                ++*found;
            }
        }
    }
    gBS->FreePool(h);
    return hit;
}

/* Load SetupUtilityApp from whichever firmware volume contains it. */
static EFI_STATUS load_setup(EFI_HANDLE self, EFI_HANDLE *img)
{
    EFI_HANDLE *h;
    uint64_t n;
    EFI_STATUS st = gBS->LocateHandleBuffer(2, &Fv2Guid, NULL, &n, &h);

    if (EFI_ERR(st))
        return st;
    st = EFI_NOT_FOUND;
    for (uint64_t i = 0; i < n; i++) {
        FV2 *fv;
        uint8_t *dp, path[256], type;
        uint64_t size = 0, len = 0;
        uint32_t attr, auth;

        if (EFI_ERR(gBS->HandleProtocol(h[i], &Fv2Guid, (void **)&fv)))
            continue;
        if (EFI_ERR(fv->ReadFile(fv, &SetupAppGuid, NULL, &size, &type, &attr, &auth)))
            continue;
        if (EFI_ERR(gBS->HandleProtocol(h[i], &DevicePathGuid, (void **)&dp)))
            continue;
        while (dp[len] != 0x7F) {
            uint64_t l = dp[len + 2] | dp[len + 3] << 8;
            if (l < 4 || len + l > sizeof(path) - 24) {
                len = sizeof(path);
                break;
            }
            len += l;
        }
        if (len == sizeof(path))
            continue;
        for (uint64_t k = 0; k < len; k++)
            path[k] = dp[k];
        /* MEDIA_DEVICE_PATH / PIWG firmware file, then end of path */
        path[len++] = 4; path[len++] = 6; path[len++] = 20; path[len++] = 0;
        for (int k = 0; k < 16; k++)
            path[len++] = ((const uint8_t *)&SetupAppGuid)[k];
        path[len++] = 0x7F; path[len++] = 0xFF; path[len++] = 4; path[len++] = 0;

        st = gBS->LoadImage(0, self, path, NULL, 0, img);
        if (!EFI_ERR(st))
            break;
    }
    gBS->FreePool(h);
    return st;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE self, ST *st)
{
    EFI_HANDLE setup = NULL;
    EFI_STATUS rc;
    TAB *t;
    unsigned found;

    gST = st;
    gBS = st->BootServices;
    gBS->SetWatchdogTimer(0, 0, 0, NULL);

    print(u"\r\nLegion Setup unlock (RAM only, nothing is flashed)\r\n\r\n");

    t = find_table(&found);
    if (found != 1)
        return fail(found ? u"More than one tab table found; nothing changed."
                          : u"Tab table not found; this BIOS is different. Nothing changed.",
                    EFI_UNSUPPORTED);
    print(u"Tab table at ");
    print_hex((uint64_t)t);
    print(u"\r\n");

    rc = load_setup(self, &setup);
    if (EFI_ERR(rc))
        return fail(u"Could not load the firmware's Setup app; nothing changed.", rc);

    print(u"\r\nWrong Advanced settings can stop this laptop from booting.\r\n"
          u"Press Y to open Setup with all tabs, or any other key to cancel.\r\n");
    uint16_t c = wait_key();
    if (c != 'y' && c != 'Y') {
        gBS->UnloadImage(setup);
        return 0;
    }

    for (int i = 0; i < TABS; i++)
        ((volatile TAB *)t)[i].visible = 1;

    rc = gBS->StartImage(setup, NULL, NULL);

    for (int i = 0; i < TABS; i++)
        ((volatile TAB *)t)[i].visible = Stock[i].visible;

    if (EFI_ERR(rc))
        return fail(u"Setup returned an error.", rc);
    return 0;
}
