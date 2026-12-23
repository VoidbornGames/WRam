// Shared by wramctl and wramtest: locating the WRam disk and reading its state.
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <winioctl.h>
#include <ntddscsi.h>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include "../core/wram_core.h"
#include "../common/wram_ioctl.h"

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE x) : h(x) {}
    Handle(Handle &&o) noexcept : h(o.h) { o.h = INVALID_HANDLE_VALUE; }
    Handle &operator=(Handle &&o) noexcept { std::swap(h, o.h); return *this; }
    ~Handle() { if (*this) CloseHandle(h); }
    explicit operator bool() const { return h && h != INVALID_HANDLE_VALUE; }
    operator HANDLE() const { return h; }
};

struct PageFile { std::wstring name; uint64_t total, used, peak; };

struct Disk {
    int number = -1; // \\.\PhysicalDriveN
    int port = -1;   // \\.\ScsiN:
    uint64_t bytes = 0;
};

[[noreturn]] void die(DWORD err, const wchar_t *fmt, ...);
std::wstring error_text(DWORD err);

// Accepts a disk only if its INQUIRY strings match and our driver answers the
// stats request behind it, so no other disk can ever be mistaken for it.
bool find_disk(Disk &d);
bool read_stats(const Disk &d, WrStats &st);
DWORD attach_overflow(const Disk &d, const std::wstring &nt_path); // NTSTATUS
Handle open_disk(const Disk &d, DWORD flags = 0);

// "\\?\Volume{guid}" (no trailing backslash) of the volume on that disk, or "".
std::wstring find_volume(const Disk &d);

std::vector<PageFile> page_files();
bool page_file_on(const std::wstring &volume, PageFile *out = nullptr);
void print_status();
