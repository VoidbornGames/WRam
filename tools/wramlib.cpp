#include "wramlib.h"
#include <cstdarg>
#include <cstdlib>
#include <cstring>

#pragma comment(lib, "ntdll.lib")
#pragma comment(lib, "advapi32.lib")

std::wstring error_text(DWORD err)
{
    wchar_t *msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, err, 0, (LPWSTR)&msg, 0, nullptr);
    std::wstring s = msg ? msg : L"unknown error";
    LocalFree(msg);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r')) s.pop_back();
    return s;
}

void die(DWORD err, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fwprintf(stderr, L"error: ");
    vfwprintf(stderr, fmt, ap);
    va_end(ap);
    if (err) fwprintf(stderr, L": %ls (0x%lX)", error_text(err).c_str(), err);
    fwprintf(stderr, L"\n");
    fflush(stderr);
    ExitProcess(err ? err : 1);
}

Handle open_disk(const Disk &d, DWORD flags)
{
    return Handle(CreateFileW((L"\\\\.\\PhysicalDrive" + std::to_wstring(d.number)).c_str(),
                              GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, flags, nullptr));
}

bool read_stats(const Disk &d, WrStats &st)
{
    struct { SRB_IO_CONTROL hdr; WrStats st; } req = {};
    static_assert(sizeof(SRB_IO_CONTROL) == 28, "unexpected header layout");
    // The driver writes the reply right after the 28-byte header, so use raw bytes.
    uint8_t buf[sizeof(SRB_IO_CONTROL) + sizeof(WrStats)] = {};
    req.hdr.HeaderLength = sizeof(SRB_IO_CONTROL);
    memcpy(req.hdr.Signature, WRAM_IOCTL_SIGNATURE, 8);
    req.hdr.Timeout = 5;
    req.hdr.ControlCode = WRAM_IOCTL_STATS;
    req.hdr.Length = sizeof(WrStats);
    req.hdr.ReturnCode = 0xFFFFFFFF;
    memcpy(buf, &req.hdr, sizeof(req.hdr));

    Handle h(CreateFileW((L"\\\\.\\Scsi" + std::to_wstring(d.port) + L":").c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    DWORD got = 0;
    if (!h || !DeviceIoControl(h, IOCTL_SCSI_MINIPORT, buf, sizeof(buf), buf, sizeof(buf), &got, nullptr)) return false;
    memcpy(&req.hdr, buf, sizeof(req.hdr));
    if (got < sizeof(buf) || req.hdr.ReturnCode != 0) return false;
    memcpy(&st, buf + sizeof(SRB_IO_CONTROL), sizeof(st));
    return true;
}

DWORD attach_overflow(const Disk &d, const std::wstring &nt_path)
{
    SRB_IO_CONTROL hdr = {};
    WRAM_ATTACH req = {};
    std::vector<uint8_t> buf(sizeof(hdr) + sizeof(req));
    if (nt_path.size() >= 260) return 0xC0000106; // STATUS_NAME_TOO_LONG
    req.bytes = d.bytes;
    memcpy(req.path, nt_path.c_str(), (nt_path.size() + 1) * sizeof(wchar_t));
    hdr.HeaderLength = sizeof(hdr);
    memcpy(hdr.Signature, WRAM_IOCTL_SIGNATURE, 8);
    hdr.Timeout = 60;
    hdr.ControlCode = WRAM_IOCTL_ATTACH;
    hdr.Length = sizeof(req);
    hdr.ReturnCode = 0xC0000001;
    memcpy(buf.data(), &hdr, sizeof(hdr));
    memcpy(buf.data() + sizeof(hdr), &req, sizeof(req));
    Handle h(CreateFileW((L"\\\\.\\Scsi" + std::to_wstring(d.port) + L":").c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    DWORD got = 0, n = (DWORD)buf.size();
    if (!h || !DeviceIoControl(h, IOCTL_SCSI_MINIPORT, buf.data(), n, buf.data(), n, &got, nullptr)) return 0xC0000001;
    memcpy(&hdr, buf.data(), sizeof(hdr));
    return hdr.ReturnCode;
}

static bool descriptor_field(const uint8_t *buf, DWORD offset, const char *want)
{
    size_t n = strlen(want);
    return offset && offset + n <= 1024 && !memcmp(buf + offset, want, n);
}

bool find_disk(Disk &out)
{
    for (int i = 0; i < 128; i++) {
        Disk d;
        d.number = i;
        Handle h(CreateFileW((L"\\\\.\\PhysicalDrive" + std::to_wstring(i)).c_str(), 0,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
        if (!h) continue;
        STORAGE_PROPERTY_QUERY q = {StorageDeviceProperty, PropertyStandardQuery, {0}};
        alignas(8) uint8_t buf[1025] = {};
        DWORD got;
        if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf, 1024, &got, nullptr)) continue;
        auto *desc = (STORAGE_DEVICE_DESCRIPTOR *)buf;
        if (!descriptor_field(buf, desc->VendorIdOffset, "WRAM") ||
            !descriptor_field(buf, desc->ProductIdOffset, "COMPRESSED RAM")) continue;
        SCSI_ADDRESS addr = {};
        if (!DeviceIoControl(h, IOCTL_SCSI_GET_ADDRESS, nullptr, 0, &addr, sizeof(addr), &got, nullptr)) continue;
        d.port = addr.PortNumber;
        WrStats st;
        if (!read_stats(d, st)) continue;
        d.bytes = (uint64_t)st.disk_pages * WR_PAGE;
        out = d;
        return true;
    }
    return false;
}

std::wstring find_volume(const Disk &d)
{
    wchar_t name[MAX_PATH];
    std::wstring found;
    HANDLE f = FindFirstVolumeW(name, MAX_PATH);
    if (f == INVALID_HANDLE_VALUE) return found;
    do {
        std::wstring v = name;
        if (!v.empty() && v.back() == L'\\') v.pop_back();
        Handle h(CreateFileW(v.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
        STORAGE_DEVICE_NUMBER n = {};
        DWORD got;
        if (h && DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &n, sizeof(n), &got, nullptr) &&
            n.DeviceType == FILE_DEVICE_DISK && (int)n.DeviceNumber == d.number) { found = v; break; }
    } while (FindNextVolumeW(f, name, MAX_PATH));
    FindVolumeClose(f);
    return found;
}

std::vector<PageFile> page_files()
{
    struct Info { ULONG next, total, used, peak; UNICODE_STRING name; };
    std::vector<PageFile> v;
    std::vector<uint8_t> buf(65536);
    if (NtQuerySystemInformation((SYSTEM_INFORMATION_CLASS)18, buf.data(), (ULONG)buf.size(), nullptr) < 0) return v;
    for (auto *p = (Info *)buf.data();; p = (Info *)((uint8_t *)p + p->next)) {
        if (p->name.Length)
            v.push_back({std::wstring(p->name.Buffer, p->name.Length / 2),
                         (uint64_t)p->total * 4096, (uint64_t)p->used * 4096, (uint64_t)p->peak * 4096});
        if (!p->next) break;
    }
    return v;
}

bool page_file_on(const std::wstring &volume, PageFile *out)
{
    if (volume.size() < 5) return false;
    std::wstring guid = volume.substr(4); // Volume{...}
    wchar_t dev[MAX_PATH] = L"";
    QueryDosDeviceW(guid.c_str(), dev, MAX_PATH); // \Device\HarddiskVolumeN
    std::wstring devdir = std::wstring(dev) + L"\\";
    for (auto &p : page_files())
        if (p.name.find(guid) != std::wstring::npos || (dev[0] && !_wcsnicmp(p.name.c_str(), devdir.c_str(), devdir.size()))) {
            if (out) *out = p;
            return true;
        }
    return false;
}

void print_status()
{
    auto mb = [](uint64_t b) { return (double)b / 1048576.0; };
    Disk d;
    WrStats s;
    if (!find_disk(d) || !read_stats(d, s)) {
        wprintf(L"WRam disk:        not present\n");
    } else {
        int64_t held = s.pages_compressed + s.pages_raw + s.pages_same; // in RAM
        wprintf(L"WRam disk:        PhysicalDrive%d, %.0f MB, memory limit %.0f MB\n", d.number, mb(d.bytes), mb(s.limit_bytes));
        wprintf(L"Holding:          %.1f MB of data in %.1f MB of RAM", mb(held * 4096), mb(s.mem_bytes));
        if (s.mem_bytes) wprintf(L" (%.2f:1)", (double)held * 4096 / (double)s.mem_bytes);
        wprintf(L" + %.1f MB fixed\n", mb(s.meta_bytes));
        wprintf(L"Pages:            %lld compressed, %lld incompressible, %lld same-filled\n",
                s.pages_compressed, s.pages_raw, s.pages_same);
        wprintf(L"Page I/O:         %lld reads, %lld writes, %lld discards\n", s.reads, s.writes, s.discards);
        wprintf(L"Integrity:        %lld corrupt reads blocked, %lld bad encodings rejected\n", s.err_corrupt, s.err_verify);
        if (s.disk_bytes)
            wprintf(L"SSD overflow:     %.1f MB in use of %.0f, %lld page reads, %lld page writes, %lld errors\n",
                    mb(s.pages_disk * 4096), mb(s.disk_bytes), s.disk_reads, s.disk_writes, s.err_disk);
        else
            wprintf(L"SSD overflow:     none\n");
        wprintf(L"RAM ran out:      %lld times\n", s.err_nomem);
    }
    for (auto &p : page_files())
        wprintf(L"Pagefile:         %ls  %.0f MB, %.0f in use, %.0f peak\n", p.name.c_str(), mb(p.total), mb(p.used), mb(p.peak));
    fflush(stdout);
}
