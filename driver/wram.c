/* WRam: a StorPort virtual miniport exposing one disk whose sectors live
 * compressed in non-paged memory.
 *
 * Because it is meant to hold a pagefile, the I/O path must never page fault or
 * wait: all of its code and data are non-paged, and each request is finished
 * inside HwStartIo. */
#include "../core/wram_core.h"
#include <storport.h>
#include <ntddscsi.h>
#include "../common/wram_ioctl.h"

#define SECTOR WR_PAGE /* 4K native, so one sector is exactly one stored page */
#define MAX_TRANSFER (256u * 1024u) /* bounds the time one request spends in a DPC */
#define MAX_UNMAP_SECTORS 16384u
#define MB (1024ull * 1024ull)

typedef struct { WrStore *store; uint64_t sectors; } Adapter;

static WCHAR g_params_path[260];

DRIVER_INITIALIZE DriverEntry;

/* ---- completion helpers ------------------------------------------------ */

static UCHAR fail(PSCSI_REQUEST_BLOCK srb, UCHAR key, UCHAR asc, UCHAR ascq)
{
    srb->DataTransferLength = 0;
    srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
    if (srb->SenseInfoBuffer && srb->SenseInfoBufferLength >= sizeof(SENSE_DATA)) {
        PSENSE_DATA sd = (PSENSE_DATA)srb->SenseInfoBuffer;
        RtlZeroMemory(sd, sizeof(*sd));
        sd->ErrorCode = SCSI_SENSE_ERRORCODE_FIXED_CURRENT;
        sd->Valid = 1;
        sd->SenseKey = key;
        sd->AdditionalSenseLength = sizeof(SENSE_DATA) - RTL_SIZEOF_THROUGH_FIELD(SENSE_DATA, AdditionalSenseLength);
        sd->AdditionalSenseCode = asc;
        sd->AdditionalSenseCodeQualifier = ascq;
        return SRB_STATUS_ERROR | SRB_STATUS_AUTOSENSE_VALID;
    }
    return SRB_STATUS_ERROR;
}

static UCHAR bad_command(PSCSI_REQUEST_BLOCK srb) { return fail(srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_COMMAND, 0); }
static UCHAR bad_cdb(PSCSI_REQUEST_BLOCK srb) { return fail(srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_INVALID_CDB, 0); }
static UCHAR bad_lba(PSCSI_REQUEST_BLOCK srb) { return fail(srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_BLOCK, 0); }

/* Returns a small response, cut to what the caller asked for. */
static UCHAR reply(PSCSI_REQUEST_BLOCK srb, const void *data, ULONG len, ULONG alloc)
{
    if (len > alloc) len = alloc;
    if (len > srb->DataTransferLength) len = srb->DataTransferLength;
    if (len) {
        if (!srb->DataBuffer) return SRB_STATUS_INVALID_REQUEST;
        RtlCopyMemory(srb->DataBuffer, data, len);
    }
    srb->DataTransferLength = len;
    return SRB_STATUS_SUCCESS;
}

static ULONG be16(const UCHAR *p) { return (ULONG)p[0] << 8 | p[1]; }
static ULONG be32(const UCHAR *p) { return (ULONG)p[0] << 24 | (ULONG)p[1] << 16 | (ULONG)p[2] << 8 | p[3]; }
static uint64_t be64(const UCHAR *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static void put32(UCHAR *p, ULONG v) { p[0] = (UCHAR)(v >> 24); p[1] = (UCHAR)(v >> 16); p[2] = (UCHAR)(v >> 8); p[3] = (UCHAR)v; }
static void put64(UCHAR *p, uint64_t v) { put32(p, (ULONG)(v >> 32)); put32(p + 4, (ULONG)v); }

/* ---- SCSI commands ----------------------------------------------------- */

static UCHAR inquiry(PSCSI_REQUEST_BLOCK srb)
{
    const UCHAR *cdb = srb->Cdb;
    ULONG alloc = be16(cdb + 3);
    UCHAR b[64] = {0}; /* byte 0 = 0: a connected direct-access device */

    if (!(cdb[1] & 1)) {
        if (cdb[2]) return bad_cdb(srb);
        b[2] = 6;      /* SPC-4 */
        b[3] = 2;
        b[4] = 36 - 5;
        b[7] = 2;      /* command queueing */
        RtlCopyMemory(b + 8, WRAM_VENDOR, 8);
        RtlCopyMemory(b + 16, WRAM_PRODUCT, 16);
        RtlCopyMemory(b + 32, "1.0 ", 4);
        return reply(srb, b, 36, alloc);
    }
    b[1] = cdb[2];
    switch (cdb[2]) {
    case 0x00: { static const UCHAR pages[] = {0x00, 0x80, 0x83, 0xB0, 0xB1, 0xB2};
        b[3] = sizeof(pages);
        RtlCopyMemory(b + 4, pages, sizeof(pages));
        return reply(srb, b, 4 + sizeof(pages), alloc); }
    case 0x80: /* serial number */
        b[3] = 8;
        RtlCopyMemory(b + 4, "WRAM0001", 8);
        return reply(srb, b, 12, alloc);
    case 0x83: /* device id: T10 vendor id, ASCII */
        b[3] = 4 + 16;
        b[4] = 2; b[5] = 1; b[7] = 16;
        RtlCopyMemory(b + 8, WRAM_VENDOR "WRAM0001", 16);
        return reply(srb, b, 24, alloc);
    case 0xB0: /* block limits */
        b[3] = 0x3C;
        put32(b + 8, MAX_TRANSFER / SECTOR);
        put32(b + 12, MAX_TRANSFER / SECTOR);
        put32(b + 20, MAX_UNMAP_SECTORS);
        put32(b + 24, 1); /* one descriptor per UNMAP */
        put32(b + 28, 1); /* unmap granularity */
        return reply(srb, b, 64, alloc);
    case 0xB1: /* characteristics: non-rotating */
        b[3] = 0x3C; b[5] = 1;
        return reply(srb, b, 64, alloc);
    case 0xB2: /* thin provisioned, UNMAP supported, unmapped sectors read zero */
        b[3] = 4; b[5] = 0x80 | 0x04; b[6] = 2;
        return reply(srb, b, 8, alloc);
    default:
        return bad_cdb(srb);
    }
}

static UCHAR read_capacity(Adapter *a, PSCSI_REQUEST_BLOCK srb, BOOLEAN sixteen)
{
    UCHAR b[32] = {0};
    uint64_t last = a->sectors - 1;
    if (!sixteen) {
        put32(b, last > 0xFFFFFFFFull ? 0xFFFFFFFF : (ULONG)last);
        put32(b + 4, SECTOR);
        return reply(srb, b, 8, 8);
    }
    put64(b, last);
    put32(b + 8, SECTOR);
    b[14] = 0xC0; /* thin provisioned, unmapped sectors read zero */
    return reply(srb, b, 32, be32(srb->Cdb + 10));
}

static UCHAR mode_sense(PSCSI_REQUEST_BLOCK srb, BOOLEAN ten)
{
    UCHAR b[8 + 20] = {0};
    UCHAR page = srb->Cdb[2] & 0x3F;
    ULONG hdr = ten ? 8 : 4, len = hdr;
    if (page == 0x08 || page == 0x3F) { /* caching page, all zero: no write cache */
        b[hdr] = 0x08; b[hdr + 1] = 0x12;
        len += 20;
    } else if (page != 0x1C && page != 0) {
        return bad_cdb(srb);
    }
    if (ten) b[1] = (UCHAR)(len - 2); else b[0] = (UCHAR)(len - 1);
    return reply(srb, b, len, ten ? be16(srb->Cdb + 7) : srb->Cdb[4]);
}

static UCHAR transfer(PVOID ext, PSCSI_REQUEST_BLOCK srb, uint64_t lba, ULONG count, BOOLEAN write)
{
    Adapter *a = ext;
    PUCHAR buf = NULL;
    ULONG i;

    if (lba >= a->sectors || count > a->sectors - lba) return bad_lba(srb);
    if (count == 0) { srb->DataTransferLength = 0; return SRB_STATUS_SUCCESS; }
    /* A length that disagrees with the CDB must never become a short copy. */
    if (count > MAX_TRANSFER / SECTOR || srb->DataTransferLength != count * SECTOR) return bad_cdb(srb);
    if (StorPortGetSystemAddress(ext, srb, (PVOID *)&buf) != STOR_STATUS_SUCCESS || !buf) {
        srb->DataTransferLength = 0;
        return SRB_STATUS_BUSY; /* mapping resources are short: have it retried */
    }
    for (i = 0; i < count; i++, buf += SECTOR) {
        WrStatus r = write ? WrWrite(a->store, lba + i, buf) : WrRead(a->store, lba + i, buf);
        if (r == WR_OK) continue;
        /* "Space allocation failed": a full thin-provisioned disk. Windows
         * reports it at once and keeps the page in RAM. */
        if (r == WR_ENOMEM) return fail(srb, SCSI_SENSE_DATA_PROTECT, 0x27, 0x07);
        /* Never return data that failed verification. */
        return fail(srb, SCSI_SENSE_MEDIUM_ERROR, write ? 0x0C : 0x11, 0);
    }
    return SRB_STATUS_SUCCESS;
}

static UCHAR unmap(Adapter *a, PSCSI_REQUEST_BLOCK srb)
{
    const UCHAR *p = srb->DataBuffer;
    ULONG len = srb->DataTransferLength, desc, count;
    uint64_t lba;

    if (be16(srb->Cdb + 7) == 0) return SRB_STATUS_SUCCESS;
    if (!p || len < 8) return bad_cdb(srb);
    desc = be16(p + 2);
    if (desc > len - 8) return bad_cdb(srb);
    if (desc < 16) return SRB_STATUS_SUCCESS;
    if (desc >= 32) return bad_cdb(srb); /* we advertise one descriptor */
    lba = be64(p + 8);
    count = be32(p + 16);
    if (count > MAX_UNMAP_SECTORS) return bad_cdb(srb);
    if (WrDiscard(a->store, lba, count) != WR_OK) return bad_lba(srb);
    return SRB_STATUS_SUCCESS;
}

static UCHAR execute_scsi(PVOID ext, PSCSI_REQUEST_BLOCK srb)
{
    Adapter *a = ext;
    const UCHAR *c = srb->Cdb;

    if (srb->PathId || srb->TargetId || srb->Lun) return SRB_STATUS_NO_DEVICE;
    srb->ScsiStatus = SCSISTAT_GOOD;

    switch (c[0]) {
    case SCSIOP_READ: return transfer(ext, srb, be32(c + 2), be16(c + 7), FALSE);
    case SCSIOP_WRITE: return transfer(ext, srb, be32(c + 2), be16(c + 7), TRUE);
    case SCSIOP_READ12: return transfer(ext, srb, be32(c + 2), be32(c + 6), FALSE);
    case SCSIOP_WRITE12: return transfer(ext, srb, be32(c + 2), be32(c + 6), TRUE);
    case SCSIOP_READ16: return transfer(ext, srb, be64(c + 2), be32(c + 10), FALSE);
    case SCSIOP_WRITE16: return transfer(ext, srb, be64(c + 2), be32(c + 10), TRUE);
    case SCSIOP_UNMAP: return unmap(a, srb);
    case SCSIOP_INQUIRY: return inquiry(srb);
    case SCSIOP_READ_CAPACITY: return read_capacity(a, srb, FALSE);
    case SCSIOP_READ_CAPACITY16:
        return (c[1] & 0x1F) == 0x10 ? read_capacity(a, srb, TRUE) : bad_cdb(srb);
    case SCSIOP_MODE_SENSE: return mode_sense(srb, FALSE);
    case SCSIOP_MODE_SENSE10: return mode_sense(srb, TRUE);
    case SCSIOP_REPORT_LUNS: { UCHAR b[16] = {0};
        b[3] = 8;
        return reply(srb, b, sizeof(b), be32(c + 6)); }
    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_START_STOP_UNIT:
    case SCSIOP_MEDIUM_REMOVAL:
    case SCSIOP_SYNCHRONIZE_CACHE:   /* nothing is cached: a completed write */
    case SCSIOP_SYNCHRONIZE_CACHE16: /* is already in its final place */
        srb->DataTransferLength = 0;
        return SRB_STATUS_SUCCESS;
    default:
        return bad_command(srb);
    }
}

static UCHAR io_control(Adapter *a, PSCSI_REQUEST_BLOCK srb)
{
    PSRB_IO_CONTROL ioc = (PSRB_IO_CONTROL)srb->DataBuffer;
    WrStats st;
    if (!ioc || srb->DataTransferLength < sizeof(*ioc) + sizeof(st) ||
        ioc->HeaderLength != sizeof(*ioc) || ioc->Length < sizeof(st) ||
        ioc->ControlCode != WRAM_IOCTL_STATS || memcmp(ioc->Signature, WRAM_IOCTL_SIGNATURE, 8))
        return SRB_STATUS_INVALID_REQUEST;
    WrGetStats(a->store, &st);
    RtlCopyMemory(ioc + 1, &st, sizeof(st));
    ioc->ReturnCode = 0;
    srb->DataTransferLength = sizeof(*ioc) + sizeof(st);
    return SRB_STATUS_SUCCESS;
}

/* ---- StorPort callbacks ------------------------------------------------ */

static BOOLEAN HwStartIo(PVOID ext, PSCSI_REQUEST_BLOCK srb)
{
    Adapter *a = ext;
    UCHAR status;
    switch (srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI: status = execute_scsi(ext, srb); break;
    case SRB_FUNCTION_IO_CONTROL: status = io_control(a, srb); break;
    case SRB_FUNCTION_RESET_LOGICAL_UNIT: /* requests finish inside HwStartIo, */
    case SRB_FUNCTION_RESET_DEVICE:       /* so there is never one to abort */
    case SRB_FUNCTION_RESET_BUS:
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
    case SRB_FUNCTION_PNP:
    case SRB_FUNCTION_POWER: status = SRB_STATUS_SUCCESS; break;
    default: status = SRB_STATUS_INVALID_REQUEST; break;
    }
    srb->SrbStatus = status;
    StorPortNotification(RequestComplete, ext, srb);
    return TRUE;
}

static ULONG read_param(PCWSTR name, ULONG fallback)
{
    RTL_QUERY_REGISTRY_TABLE q[2] = {0};
    ULONG v = fallback;
    q[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
    q[0].Name = (PWSTR)name;
    q[0].EntryContext = &v;
    q[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    if (!NT_SUCCESS(RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, g_params_path, q, NULL, NULL))) return fallback;
    return v;
}

static ULONG HwFindAdapter(PVOID ext, PVOID ctx, PVOID bus, PVOID lower, PCHAR args,
                           PPORT_CONFIGURATION_INFORMATION cfg, PBOOLEAN again)
{
    Adapter *a = ext;
    uint64_t disk, limit, reserve;
    UNREFERENCED_PARAMETER(ctx); UNREFERENCED_PARAMETER(bus);
    UNREFERENCED_PARAMETER(lower); UNREFERENCED_PARAMETER(args);

    *again = FALSE;
    cfg->VirtualDevice = TRUE;
    cfg->MaximumTransferLength = MAX_TRANSFER;
    cfg->NumberOfPhysicalBreaks = MAX_TRANSFER / PAGE_SIZE + 1;
    cfg->AlignmentMask = FILE_LONG_ALIGNMENT;
    cfg->NumberOfBuses = 1;
    cfg->MaximumNumberOfTargets = 1;
    cfg->MaximumNumberOfLogicalUnits = 1;
    cfg->ScatterGather = TRUE;
    cfg->Master = TRUE;
    cfg->CachesData = FALSE;
    cfg->ResetTargetSupported = TRUE;
    cfg->SynchronizationModel = StorSynchronizeFullDuplex;

    /* A restart of a device that kept its extension must keep its contents. */
    if (a->store) return SP_RETURN_FOUND;

    disk = (uint64_t)read_param(WRAM_REG_DISK_MB, 1024) * MB;
    limit = (uint64_t)read_param(WRAM_REG_LIMIT_MB, 512) * MB;
    reserve = (uint64_t)read_param(WRAM_REG_RESERVE_MB, 32) * MB;
    if (WrCreate(&a->store, disk / SECTOR, limit, reserve) != WR_OK) return SP_RETURN_ERROR;
    a->sectors = disk / SECTOR;
    return SP_RETURN_FOUND;
}

static BOOLEAN HwInitialize(PVOID ext) { UNREFERENCED_PARAMETER(ext); return TRUE; }
static BOOLEAN HwResetBus(PVOID ext, ULONG path) { UNREFERENCED_PARAMETER(ext); UNREFERENCED_PARAMETER(path); return TRUE; }

static SCSI_ADAPTER_CONTROL_STATUS HwAdapterControl(PVOID ext, SCSI_ADAPTER_CONTROL_TYPE type, PVOID params)
{
    UNREFERENCED_PARAMETER(ext);
    switch (type) {
    case ScsiQuerySupportedControlTypes: {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST l = params;
        ULONG i;
        for (i = 0; i < l->MaxControlType; i++)
            l->SupportedTypeList[i] = i == ScsiQuerySupportedControlTypes || i == ScsiStopAdapter || i == ScsiRestartAdapter;
        return ScsiAdapterControlSuccess; }
    case ScsiStopAdapter:
        /* Also sent on the way into sleep and hibernation, when the pagefile is
         * live. The store is only released in HwFreeAdapterResources. */
    case ScsiRestartAdapter:
        return ScsiAdapterControlSuccess;
    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

static VOID HwFreeAdapterResources(PVOID ext)
{
    Adapter *a = ext;
    WrDestroy(a->store);
    a->store = NULL;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    VIRTUAL_HW_INITIALIZATION_DATA hw = {0};
    static const WCHAR suffix[] = L"\\Parameters";

    if (reg->Length + sizeof(suffix) > sizeof(g_params_path)) return STATUS_NAME_TOO_LONG;
    RtlCopyMemory(g_params_path, reg->Buffer, reg->Length);
    RtlCopyMemory((PUCHAR)g_params_path + reg->Length, suffix, sizeof(suffix));

    hw.HwInitializationDataSize = sizeof(hw);
    hw.AdapterInterfaceType = Internal;
    hw.HwInitialize = HwInitialize;
    hw.HwStartIo = HwStartIo;
    hw.HwFindAdapter = HwFindAdapter;
    hw.HwResetBus = HwResetBus;
    hw.HwAdapterControl = HwAdapterControl;
    hw.HwFreeAdapterResources = HwFreeAdapterResources;
    hw.DeviceExtensionSize = sizeof(Adapter);
    hw.MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    hw.TaggedQueuing = TRUE;
    hw.AutoRequestSense = TRUE;
    hw.MultipleRequestPerLu = TRUE;
    return StorPortInitialize(drv, reg, (PHW_INITIALIZATION_DATA)&hw, NULL);
}
