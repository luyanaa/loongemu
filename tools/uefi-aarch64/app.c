/* Minimal AArch64 UEFI application: prints via ConOut, then returns. */
typedef unsigned short CHAR16;
typedef unsigned long long UINT64;
typedef unsigned int UINT32;
typedef unsigned long UINTN;
typedef void *EFI_HANDLE;

typedef struct SIMPLE_TEXT_OUTPUT_PROTOCOL SIMPLE_TEXT_OUTPUT_PROTOCOL;
struct SIMPLE_TEXT_OUTPUT_PROTOCOL {
    UINT64 (*Reset)(SIMPLE_TEXT_OUTPUT_PROTOCOL *, int ExtendedVerification);
    UINT64 (*OutputString)(SIMPLE_TEXT_OUTPUT_PROTOCOL *, CHAR16 *String);
};

typedef struct {
    UINT64 Signature;          /* EFI_TABLE_HEADER */
    UINT32 Revision;
    UINT32 HeaderSize;
    UINT32 CRC32;
    UINT32 Reserved;
    CHAR16 *FirmwareVendor;
    UINT32 FirmwareRevision;
    UINT32 __pad;
    EFI_HANDLE ConsoleInHandle;
    void *ConIn;
    EFI_HANDLE ConsoleOutHandle;
    SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;
    EFI_HANDLE StandardErrorHandle;
    void *StdErr;
} EFI_SYSTEM_TABLE;

typedef unsigned long long EFI_STATUS;
#define EFI_SUCCESS ((EFI_STATUS)0)

static const CHAR16 msg[] = u"LATA-UEFI: hello from a bare AArch64 UEFI app\r\n";

#define PL011_DR ((volatile unsigned int *)0x9000000ull)

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
    /* early marker straight to PL011: proves the image actually ran */
    PL011_DR[0] = (unsigned int)'R';
    (void)ImageHandle;
    if (SystemTable != (void *)0 && SystemTable->ConOut != (void *)0) {
        SystemTable->ConOut->OutputString(SystemTable->ConOut,
                                          (CHAR16 *)msg);
    }
    return EFI_SUCCESS;
}
