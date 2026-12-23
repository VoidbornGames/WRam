// wramctl: installs WRam, turns its disk into a pagefile, and reports status.
// The same executable runs as the boot service (WRamSvc).
#include "wramlib.h"
#include <objbase.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <psapi.h>
#include <sddl.h>
#include <algorithm>
#include <map>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "newdev.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "advapi32.lib")

static const wchar_t SVC[] = L"WRamSvc";
static const wchar_t HWID[] = L"Root\\WRam\0"; // REG_MULTI_SZ: two terminators
static const wchar_t DRV_KEY[] = L"SYSTEM\\CurrentControlSet\\Services\\wram\\Parameters";
static const wchar_t SVC_KEY[] = L"SYSTEM\\CurrentControlSet\\Services\\WRamSvc\\Parameters";
static const GUID SCSI_CLASS = {0x4D36E97B, 0xE325, 0x11CE, {0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18}};

static bool enable_privilege(const wchar_t *name)
{
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return false;
    Handle token(t);
    TOKEN_PRIVILEGES tp = {1, {{{0}, SE_PRIVILEGE_ENABLED}}};
    return LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid) &&
           AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
}

static void set_dword(const wchar_t *key, const wchar_t *name, DWORD v)
{
    LSTATUS e = RegSetKeyValueW(HKEY_LOCAL_MACHINE, key, name, REG_DWORD, &v, sizeof(v));
    if (e) die(e, L"cannot write %ls", name);
}

static DWORD get_dword(const wchar_t *key, const wchar_t *name, DWORD fallback)
{
    DWORD v, n = sizeof(v);
    return RegGetValueW(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_DWORD, nullptr, &v, &n) ? fallback : v;
}

// ---- disk -> volume -> pagefile ------------------------------------------

// Lays down one GPT partition. Windows forgets the disk at every boot, so this
// runs each time, on a disk that is all zeros.
static DWORD partition(const Disk &d)
{
    Handle h = open_disk(d);
    if (!h) return GetLastError();
    DWORD got;

    // Refuse to touch a disk that holds anything, even though it is ours.
    std::vector<uint8_t> head(1 << 20);
    if (!ReadFile(h, head.data(), (DWORD)head.size(), &got, nullptr)) return GetLastError();
    if (std::any_of(head.begin(), head.end(), [](uint8_t b) { return b != 0; })) return ERROR_DISK_CORRUPT;

    // Server editions bring new disks up offline.
    SET_DISK_ATTRIBUTES at = {};
    at.Version = sizeof(at);
    at.AttributesMask = DISK_ATTRIBUTE_OFFLINE | DISK_ATTRIBUTE_READ_ONLY;
    if (!DeviceIoControl(h, IOCTL_DISK_SET_DISK_ATTRIBUTES, &at, sizeof(at), nullptr, 0, &got, nullptr)) return GetLastError();

    CREATE_DISK cd = {};
    cd.PartitionStyle = PARTITION_STYLE_GPT;
    cd.Gpt.MaxPartitionCount = 128;
    if (FAILED(CoCreateGuid(&cd.Gpt.DiskId))) return ERROR_GEN_FAILURE;
    if (!DeviceIoControl(h, IOCTL_DISK_CREATE_DISK, &cd, sizeof(cd), nullptr, 0, &got, nullptr)) return GetLastError();
    DeviceIoControl(h, IOCTL_DISK_UPDATE_PROPERTIES, nullptr, 0, nullptr, 0, &got, nullptr);

    DRIVE_LAYOUT_INFORMATION_EX lay = {};
    lay.PartitionStyle = PARTITION_STYLE_GPT;
    lay.PartitionCount = 1;
    lay.Gpt.DiskId = cd.Gpt.DiskId;
    lay.Gpt.MaxPartitionCount = 128;
    auto &p = lay.PartitionEntry[0];
    p.PartitionStyle = PARTITION_STYLE_GPT;
    p.StartingOffset.QuadPart = 1 << 20;
    p.PartitionLength.QuadPart = (LONGLONG)(d.bytes - (2 << 20)) & ~0xFFFFFll;
    p.PartitionNumber = 1;
    p.RewritePartition = TRUE;
    static const GUID basic = {0xEBD0A0A2, 0xB9E5, 0x4433, {0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7}};
    p.Gpt.PartitionType = basic;
    if (FAILED(CoCreateGuid(&p.Gpt.PartitionId))) return ERROR_GEN_FAILURE;
    // No drive letter: nobody should save files here, they vanish at reboot.
    p.Gpt.Attributes = GPT_BASIC_DATA_ATTRIBUTE_NO_DRIVE_LETTER;
    wcscpy_s(p.Gpt.Name, L"WRam volatile swap");
    if (!DeviceIoControl(h, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, &lay, sizeof(lay), nullptr, 0, &got, nullptr)) return GetLastError();
    DeviceIoControl(h, IOCTL_DISK_UPDATE_PROPERTIES, nullptr, 0, nullptr, 0, &got, nullptr);
    return 0;
}

static bool g_format_ok;
static BOOLEAN CALLBACK format_cb(int cmd, DWORD, void *arg)
{
    if (cmd == 11) g_format_ok = arg && *(BOOLEAN *)arg; // done, with the result
    return TRUE;
}

static bool format_volume(const std::wstring &vol)
{
    typedef void(WINAPI * FormatEx)(const wchar_t *, int, const wchar_t *, const wchar_t *, BOOL, DWORD, void *);
    HMODULE m = LoadLibraryExW(L"fmifs.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    FormatEx fn = m ? (FormatEx)GetProcAddress(m, "FormatEx") : nullptr;
    if (!fn) return false;
    g_format_ok = false;
    fn(vol.c_str(), 12 /* fixed media */, L"NTFS", L"WRAM-VOLATILE", TRUE, 4096, (void *)format_cb);
    return g_format_ok;
}

// Creates the pagefile on the running system. Windows reads its own pagefile
// list before our disk exists, so the setting in Control Panel cannot be used.
static DWORD create_pagefile(const std::wstring &vol)
{
    typedef NTSTATUS(NTAPI * Create)(UNICODE_STRING *, LARGE_INTEGER *, LARGE_INTEGER *, ULONG);
    auto fn = (Create)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreatePagingFile");
    if (!fn) return ERROR_PROC_NOT_FOUND;
    if (!enable_privilege(L"SeCreatePagefilePrivilege")) return ERROR_PRIVILEGE_NOT_HELD;

    ULARGE_INTEGER avail;
    if (!GetDiskFreeSpaceExW((vol + L"\\").c_str(), &avail, nullptr, nullptr)) return GetLastError();
    if (avail.QuadPart < (32ull << 20)) return ERROR_DISK_FULL;
    LARGE_INTEGER size;
    size.QuadPart = (LONGLONG)((avail.QuadPart - (8ull << 20)) & ~0xFFFFFull);

    std::wstring path = L"\\??\\" + vol.substr(4) + L"\\pagefile.sys";
    UNICODE_STRING us;
    RtlInitUnicodeString(&us, path.c_str());
    LARGE_INTEGER max = size;
    NTSTATUS st = fn(&us, &size, &max, 0);
    if (st < 0) {
        fwprintf(stderr, L"NtCreatePagingFile(%ls, %lld MB): NTSTATUS 0x%08lX\n", path.c_str(), size.QuadPart >> 20, st);
        return RtlNtStatusToDosError(st);
    }
    return 0;
}

static std::wstring overflow_drive() // "E:", or "" if not configured
{
    wchar_t v[8] = L"";
    DWORD n = sizeof(v);
    // Not under SVC_KEY: that is deleted with the service, one reboot before the
    // file itself can be.
    return RegGetValueW(HKEY_LOCAL_MACHINE, DRV_KEY, L"OverflowDrive", RRF_RT_REG_SZ, nullptr, v, &n) ? L"" : v;
}

static std::wstring overflow_file(const std::wstring &drive) { return drive + L"\\wram-overflow.sys"; }

// Drives that hold a Windows pagefile. Windows keeps those disks and their
// drivers ready for swapping at all times, which the overflow file relies on.
static std::vector<std::wstring> pagefile_drives()
{
    std::vector<std::wstring> v;
    for (auto &p : page_files())
        if (p.name.size() > 6 && p.name.compare(0, 4, L"\\??\\") == 0 && p.name[5] == L':')
            v.push_back(std::wstring(1, (wchar_t)towupper(p.name[4])) + L":");
    return v;
}

// Creates the overflow file and hands it to the driver.
static DWORD start_overflow(const Disk &d)
{
    WrStats st;
    if (!read_stats(d, st)) return ERROR_DEV_NOT_EXIST;
    if (st.disk_bytes) return 0;
    std::wstring drive = overflow_drive(), file = overflow_file(drive);
    if (drive.empty()) { fwprintf(stderr, L"no overflow drive is configured\n"); return ERROR_NOT_READY; }
    auto ok = pagefile_drives();
    if (std::find(ok.begin(), ok.end(), drive) == ok.end()) {
        fwprintf(stderr, L"%ls no longer has a Windows pagefile\n", drive.c_str());
        return ERROR_NOT_READY;
    }

    // It will hold programs' memory, so only SYSTEM and administrators may read
    // it. Always start from a new file, never one somebody else left there.
    if (!DeleteFileW(file.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) return GetLastError();
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, FALSE};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1,
                                                              &sa.lpSecurityDescriptor, nullptr)) return GetLastError();
    {
        Handle h(CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, &sa, CREATE_NEW,
                             FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM, nullptr));
        DWORD e = GetLastError(), got;
        LocalFree(sa.lpSecurityDescriptor);
        if (!h) return e;
        USHORT none = COMPRESSION_FORMAT_NONE; // the folder may be set to compress new files
        DeviceIoControl(h, FSCTL_SET_COMPRESSION, &none, sizeof(none), nullptr, 0, &got, nullptr);
    }
    DWORD nt = attach_overflow(d, L"\\??\\" + file);
    if (nt) {
        fwprintf(stderr, L"the driver could not use %ls: NTSTATUS 0x%08lX\n", file.c_str(), nt);
        DeleteFileW(file.c_str());
        return RtlNtStatusToDosError((NTSTATUS)nt);
    }
    return 0;
}

// Safe to repeat: every step is skipped if already done.
static DWORD start_swap(DWORD wait_ms)
{
    Disk d;
    ULONGLONG until = GetTickCount64() + wait_ms;
    while (!find_disk(d)) {
        if (GetTickCount64() >= until) return ERROR_DEV_NOT_EXIST;
        Sleep(250);
    }
    std::wstring vol = find_volume(d);
    if (vol.empty()) {
        DWORD e = partition(d);
        if (e) { fwprintf(stderr, L"partitioning failed\n"); return e; }
        for (int i = 0; i < 80 && (vol = find_volume(d)).empty(); i++) Sleep(250);
        if (vol.empty()) return ERROR_UNRECOGNIZED_VOLUME;
    }
    if (page_file_on(vol)) return 0;

    // Never swap without overflow: running out of room would freeze Windows.
    DWORD oe = start_overflow(d);
    if (oe) return oe;

    wchar_t fs[32] = L"";
    if (!GetVolumeInformationW((vol + L"\\").c_str(), nullptr, 0, nullptr, nullptr, nullptr, fs, 32) || _wcsicmp(fs, L"NTFS")) {
        if (!format_volume(vol)) { fwprintf(stderr, L"formatting %ls failed\n", vol.c_str()); return ERROR_UNRECOGNIZED_VOLUME; }
    }
    return create_pagefile(vol);
}

// ---- driverless mode -----------------------------------------------------

struct Proc { std::wstring name; DWORD pid; uint64_t cpu, ws; };

static std::vector<Proc> processes()
{
    std::vector<Proc> v;
    std::vector<uint8_t> buf(1 << 20);
    ULONG need = 0;
    NTSTATUS st;
    while ((st = NtQuerySystemInformation(SystemProcessInformation, buf.data(), (ULONG)buf.size(), &need)) == (NTSTATUS)0xC0000004)
        buf.resize(need + (1 << 18));
    if (st < 0) return v;
    for (auto *p = (SYSTEM_PROCESS_INFORMATION *)buf.data();; p = (SYSTEM_PROCESS_INFORMATION *)((uint8_t *)p + p->NextEntryOffset)) {
        Proc r;
        if (p->ImageName.Buffer) r.name.assign(p->ImageName.Buffer, p->ImageName.Length / 2);
        r.pid = (DWORD)(ULONG_PTR)p->UniqueProcessId;
        // winternl.h leaves UserTime and KernelTime (offsets 40 and 48) unnamed.
        uint64_t t[2];
        memcpy(t, (uint8_t *)p + 40, sizeof(t));
        r.cpu = t[0] + t[1];
        r.ws = p->WorkingSetSize;
        v.push_back(r);
        if (!p->NextEntryOffset) break;
    }
    return v;
}

// Runs a program from System32 without a window. Returns its exit code, or -1.
static int run_system(const std::wstring &program, const std::wstring &arguments)
{
    wchar_t dir[MAX_PATH];
    if (!GetSystemDirectoryW(dir, MAX_PATH)) return -1;
    std::wstring cmd = L"\"" + std::wstring(dir) + L"\\" + program + L"\" " + arguments;
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return -1;
    CloseHandle(pi.hThread);
    Handle process(pi.hProcess);
    DWORD code;
    if (WaitForSingleObject(process, 30000) != WAIT_OBJECT_0 || !GetExitCodeProcess(process, &code)) return -1;
    return (int)code;
}

// Asks Windows whether its own memory compression is on. The setting has no
// documented C API, and the "Memory Compression" process says little: it can be
// missing or empty while the feature is on. Returns 1, 0, or -1 if unknown.
static int native_compression()
{
    int code = run_system(L"WindowsPowerShell\\v1.0\\powershell.exe",
                          L"-NoProfile -NonInteractive -Command \"try { exit 10 + [int](Get-MMAgent -ErrorAction Stop).MemoryCompression } catch { exit 1 }\"");
    return code == 11 ? 1 : code == 10 ? 0 : -1;
}

// Hibernation, which Fast Startup is built on, has not been shown to work with
// WRam: in the one test that got as far as resuming, the session was lost.
static bool hibernation_on()
{
    // HibernateEnabled is missing until somebody changes the setting; until then
    // the default counts. If both are missing, assume the unsafe answer.
    static const wchar_t KEY[] = L"SYSTEM\\CurrentControlSet\\Control\\Power";
    return get_dword(KEY, L"HibernateEnabled", get_dword(KEY, L"HibernateEnabledDefault", 1)) != 0;
}

static void hibernation_off()
{
    if (!hibernation_on()) return;
    if (run_system(L"powercfg.exe", L"/hibernate off") != 0 || hibernation_on())
        die(0, L"cannot turn off hibernation. Run \"powercfg /hibernate off\" and try again");
    set_dword(DRV_KEY, L"RestoreHibernation", 1);
    wprintf(L"Turned off hibernation and Fast Startup, which are not safe with WRam yet.\n"
            L"Uninstalling WRam turns them back on.\n\n");
}

static uint64_t native_compression_bytes() // RAM its store uses now
{
    for (auto &p : processes()) if (p.name == L"Memory Compression") return p.ws;
    return 0;
}

// Windows compresses memory by itself, but only once pages leave a working set,
// which it puts off for long-idle programs. Under pressure, push idle programs'
// pages out so that they get compressed. Active programs are left alone.
static size_t trim_idle(std::map<DWORD, Proc> &last, std::map<DWORD, ULONGLONG> &trimmed)
{
    size_t count = 0;
    ULONGLONG now = GetTickCount64();
    std::map<DWORD, Proc> cur;
    for (auto &p : processes()) {
        cur[p.pid] = p;
        auto prev = last.find(p.pid);
        if (prev == last.end() || prev->second.name != p.name || p.cpu - prev->second.cpu > 20 * 10000) continue; // >20 ms CPU
        if (p.pid <= 4 || p.pid == GetCurrentProcessId() || p.ws < (32u << 20) || p.name == L"Memory Compression") continue;
        auto t = trimmed.find(p.pid);
        if (t != trimmed.end() && now - t->second < 10 * 60 * 1000) continue;
        Handle h(OpenProcess(PROCESS_SET_QUOTA | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid));
        if (h && K32EmptyWorkingSet(h)) { trimmed[p.pid] = now; count++; }
    }
    for (auto it = trimmed.begin(); it != trimmed.end();) it = cur.count(it->first) ? std::next(it) : trimmed.erase(it);
    last.swap(cur);
    return count;
}

static void lite_loop(DWORD min_avail_pct, HANDLE stop, bool verbose)
{
    std::map<DWORD, Proc> last;
    std::map<DWORD, ULONGLONG> trimmed;
    enable_privilege(L"SeDebugPrivilege");
    do {
        MEMORYSTATUSEX m = {sizeof(m)};
        GlobalMemoryStatusEx(&m);
        if (100 * m.ullAvailPhys / m.ullTotalPhys < min_avail_pct) {
            size_t n = trim_idle(last, trimmed);
            if (verbose && n) {
                wprintf(L"trimmed %zu idle programs, compression store now %.0f MB\n", n, native_compression_bytes() / 1048576.0);
                fflush(stdout);
            }
        } else {
            last.clear();
        }
    } while (WaitForSingleObject(stop, 10000) == WAIT_TIMEOUT);
}

// ---- service -------------------------------------------------------------

static SERVICE_STATUS_HANDLE g_ssh;
static HANDLE g_stop;

static void report(DWORD state, DWORD err = 0, DWORD hint = 0)
{
    static DWORD checkpoint;
    SERVICE_STATUS s = {SERVICE_WIN32_OWN_PROCESS, state,
                        state == SERVICE_RUNNING ? (DWORD)(SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0,
                        err, 0, state == SERVICE_START_PENDING ? ++checkpoint : 0, hint};
    SetServiceStatus(g_ssh, &s);
}

static DWORD WINAPI svc_control(DWORD c, DWORD, void *, void *)
{
    if (c == SERVICE_CONTROL_STOP || c == SERVICE_CONTROL_SHUTDOWN) SetEvent(g_stop);
    return NO_ERROR;
}

static void WINAPI svc_main(DWORD, LPWSTR *)
{
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_ssh = RegisterServiceCtrlHandlerExW(SVC, svc_control, nullptr);
    if (!g_ssh || !g_stop) return;
    DWORD e = 0;
    if (get_dword(SVC_KEY, L"Lite", 0)) {
        report(SERVICE_RUNNING);
        lite_loop(get_dword(SVC_KEY, L"MinAvailPercent", 20), g_stop, false);
    } else {
        report(SERVICE_START_PENDING, 0, 120000);
        e = start_swap(60000);
        report(SERVICE_RUNNING); // done; the pagefile lives on without us
    }
    report(SERVICE_STOPPED, e);
}

static void install_service()
{
    wchar_t self[MAX_PATH], dir[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    ExpandEnvironmentStringsW(L"%ProgramFiles%\\WRam", dir, MAX_PATH);
    CreateDirectoryW(dir, nullptr);
    std::wstring target = std::wstring(dir) + L"\\wramctl.exe";
    if (_wcsicmp(self, target.c_str()) && !CopyFileW(self, target.c_str(), FALSE)) die(GetLastError(), L"cannot copy to %ls", target.c_str());

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) die(GetLastError(), L"cannot open the service manager");
    std::wstring cmd = L"\"" + target + L"\" service";
    SC_HANDLE s = CreateServiceW(scm, SVC, L"WRam compressed memory", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                                 SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!s && GetLastError() != ERROR_SERVICE_EXISTS) die(GetLastError(), L"cannot create the service");
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(scm);
}

static void remove_service()
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    SC_HANDLE s = scm ? OpenServiceW(scm, SVC, SERVICE_STOP | DELETE) : nullptr;
    if (s) {
        SERVICE_STATUS st;
        ControlService(s, SERVICE_CONTROL_STOP, &st);
        DeleteService(s);
        CloseServiceHandle(s);
    }
    if (scm) CloseServiceHandle(scm);
}

// ---- device installation -------------------------------------------------

// Calls fn for each installed WRam device node.
template <class F> static int each_device(F fn)
{
    int n = 0;
    HDEVINFO set = SetupDiGetClassDevsW(&SCSI_CLASS, nullptr, nullptr, 0);
    if (set == INVALID_HANDLE_VALUE) return 0;
    SP_DEVINFO_DATA dev = {sizeof(dev)};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dev); i++) {
        wchar_t id[512] = L"";
        if (SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, nullptr, (BYTE *)id, sizeof(id) - 4, nullptr) &&
            !_wcsicmp(id, HWID)) { n++; fn(set, dev); }
    }
    SetupDiDestroyDeviceInfoList(set);
    return n;
}

static void create_device()
{
    HDEVINFO set = SetupDiCreateDeviceInfoList(&SCSI_CLASS, nullptr);
    SP_DEVINFO_DATA dev = {sizeof(dev)};
    if (set == INVALID_HANDLE_VALUE ||
        !SetupDiCreateDeviceInfoW(set, L"WRam", &SCSI_CLASS, nullptr, nullptr, DICD_GENERATE_ID, &dev) ||
        !SetupDiSetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, (const BYTE *)HWID, sizeof(HWID)) ||
        !SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dev))
        die(GetLastError(), L"cannot create the device node");
    SetupDiDestroyDeviceInfoList(set);
}

static bool remove_devices()
{
    bool reboot = false;
    each_device([&](HDEVINFO set, SP_DEVINFO_DATA &dev) {
        wchar_t inf[MAX_PATH] = L"";
        DEVPROPTYPE type;
        SetupDiGetDevicePropertyW(set, &dev, &DEVPKEY_Device_DriverInfPath, &type, (BYTE *)inf, sizeof(inf) - 2, nullptr, 0);
        BOOL need = FALSE;
        if (!DiUninstallDevice(nullptr, set, &dev, 0, &need)) die(GetLastError(), L"cannot remove the device");
        if (need) reboot = true;
        if (inf[0]) SetupUninstallOEMInfW(inf, SUOI_FORCEDELETE, nullptr);
    });
    return reboot;
}

static void explain_device_problem()
{
    each_device([](HDEVINFO, SP_DEVINFO_DATA &dev) {
        ULONG status = 0, problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) != CR_SUCCESS || !problem) return;
        fwprintf(stderr, L"The device reports problem code %lu.\n", problem);
        if (problem == CM_PROB_UNSIGNED_DRIVER)
            fwprintf(stderr, L"Windows refused the driver's signature. Test builds need test signing\n"
                             L"(and Secure Boot off); see the README. \"wramctl lite\" works without either.\n");
        if (problem == CM_PROB_FAILED_START)
            fwprintf(stderr, L"The driver could not start. The usual cause is not enough free RAM for\n"
                             L"the configured disk and reserve: try smaller values.\n");
    });
}

// ---- commands ------------------------------------------------------------

struct Options {
    DWORD disk = 0, limit = 0, reserve = 64, min_avail = 20;
    bool no_swap = false, service = false;
    std::wstring inf, overflow;
};

static DWORD ram_mb()
{
    MEMORYSTATUSEX m = {sizeof(m)};
    GlobalMemoryStatusEx(&m);
    return (DWORD)(m.ullTotalPhys >> 20);
}

static void cmd_install(Options o)
{
    if (!o.disk) o.disk = ram_mb() / 2;
    if (!o.limit) o.limit = o.disk / 2;
    if (o.disk < 64) die(0, L"--disk must be at least 64 MB");
    if ((uint64_t)o.limit * 10 > (uint64_t)ram_mb() * 8) die(0, L"the memory limit (%lu MB) must stay below 80%% of RAM", o.limit);
    if (o.reserve > o.limit) die(0, L"--reserve must not exceed the memory limit");

    auto drives = pagefile_drives();
    if (drives.empty())
        die(0, L"Windows has no normal pagefile. WRam needs one, however small, on the drive\n"
               L"that will hold its overflow file. Add it in System Properties and reboot");
    if (o.overflow.empty()) o.overflow = drives[0];
    if (std::find(drives.begin(), drives.end(), o.overflow) == drives.end())
        die(0, L"%ls has no Windows pagefile. The overflow file must share a drive with one, because\n"
               L"Windows keeps such drives ready for swapping. Usable now: %ls", o.overflow.c_str(), drives[0].c_str());
    ULARGE_INTEGER avail = {};
    GetDiskFreeSpaceExW((o.overflow + L"\\").c_str(), &avail, nullptr, nullptr);
    if (GetFileAttributesW(overflow_file(o.overflow).c_str()) == INVALID_FILE_ATTRIBUTES &&
        (avail.QuadPart >> 20) < (uint64_t)o.disk + 2048)
        die(0, L"%ls needs %lu MB free for the overflow file, plus 2 GB to spare", o.overflow.c_str(), o.disk);
    LSTATUS re = RegSetKeyValueW(HKEY_LOCAL_MACHINE, DRV_KEY, L"OverflowDrive", REG_SZ, o.overflow.c_str(),
                                 (DWORD)(o.overflow.size() + 1) * sizeof(wchar_t));
    if (re) die(re, L"cannot save the settings");

    if (!o.no_swap) hibernation_off();
    set_dword(DRV_KEY, WRAM_REG_DISK_MB, o.disk);
    set_dword(DRV_KEY, WRAM_REG_LIMIT_MB, o.limit);
    set_dword(DRV_KEY, WRAM_REG_RESERVE_MB, o.reserve);

    if (each_device([](HDEVINFO, SP_DEVINFO_DATA &) {})) {
        if (!o.no_swap) {
            set_dword(SVC_KEY, L"Lite", 0);
            install_service();
        }
        wprintf(L"WRam is already installed. The new settings (%lu MB disk, %lu MB limit) apply after a reboot.\n", o.disk, o.limit);
        return;
    }

    if (o.inf.empty()) {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        o.inf = self;
        o.inf = o.inf.substr(0, o.inf.find_last_of(L'\\') + 1) + L"wram.inf";
    }
    wchar_t full[MAX_PATH];
    if (!GetFullPathNameW(o.inf.c_str(), MAX_PATH, full, nullptr) || GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES)
        die(GetLastError(), L"cannot find %ls", o.inf.c_str());

    create_device();
    BOOL reboot = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, HWID, full, INSTALLFLAG_FORCE | INSTALLFLAG_NONINTERACTIVE, &reboot)) {
        DWORD e = GetLastError();
        explain_device_problem();
        remove_devices();
        die(e, L"driver installation failed");
    }
    Disk d;
    for (int i = 0; i < 60 && !find_disk(d); i++) Sleep(250);
    if (d.number < 0) {
        explain_device_problem();
        die(reboot ? ERROR_SUCCESS_REBOOT_REQUIRED : ERROR_DEV_NOT_EXIST, L"the WRam disk did not appear");
    }
    if (o.no_swap) {
        DWORD oe = start_overflow(d);
        if (oe) die(oe, L"cannot start the overflow file");
        return;
    }

    set_dword(SVC_KEY, L"Lite", 0);
    install_service();
    DWORD e = start_swap(10000);
    if (e) die(e, L"cannot start swapping");
    if (native_compression() == 1)
        wprintf(L"Note: Windows' own memory compression is on, so WRam would receive data that is\n"
                L"already compressed. Turn it off with: Disable-MMAgent -MemoryCompression (then reboot).\n\n");
    print_status();
}

static void cmd_uninstall()
{
    remove_service();
    Disk d;
    if (find_disk(d) && page_file_on(find_volume(d))) {
        // Windows cannot drop a pagefile it is using. Pulling the disk out from
        // under it would destroy programs' memory.
        wprintf(L"The WRam pagefile is in use. It will not come back after a reboot;\n"
                L"reboot, then run \"wramctl uninstall\" again to remove the driver.\n");
        ExitProcess(ERROR_SUCCESS_REBOOT_REQUIRED);
    }
    std::wstring drive = overflow_drive();
    bool restore = get_dword(DRV_KEY, L"RestoreHibernation", 0) != 0;
    bool reboot = remove_devices();
    if (restore && run_system(L"powercfg.exe", L"/hibernate on") == 0) {
        set_dword(DRV_KEY, L"RestoreHibernation", 0);
        wprintf(L"Turned hibernation and Fast Startup back on.\n");
    }
    if (!drive.empty() && !DeleteFileW(overflow_file(drive).c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
        wprintf(L"Delete %ls yourself after a reboot.\n", overflow_file(drive).c_str());
    wprintf(reboot ? L"Removed; reboot to finish.\n" : L"Removed.\n");
}

static void cmd_lite(const Options &o)
{
    if (native_compression() == 0)
        die(0, L"Windows memory compression is off. Turn it on with: Enable-MMAgent -MemoryCompression (then reboot)");
    if (o.service) {
        set_dword(SVC_KEY, L"Lite", 1);
        set_dword(SVC_KEY, L"MinAvailPercent", o.min_avail);
        install_service();
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        SC_HANDLE s = scm ? OpenServiceW(scm, SVC, SERVICE_START) : nullptr;
        if (!s || (!StartServiceW(s, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING))
            die(GetLastError(), L"cannot start the service");
        wprintf(L"Running in the background, now and after every boot.\n");
        return;
    }
    wprintf(L"Watching: idle programs are compressed when free RAM drops below %lu%%. Ctrl+C stops.\n", o.min_avail);
    lite_loop(o.min_avail, CreateEventW(nullptr, TRUE, FALSE, nullptr), true);
}

static int usage()
{
    fputws(L"wramctl - compressed RAM swap for Windows (run as administrator)\n\n"
           L"  install [--disk MB] [--limit MB] [--reserve MB] [--inf PATH] [--no-swap]\n"
           L"      Install the driver, start swapping to compressed RAM, and do so at every boot.\n"
           L"      --disk     swap space to offer          (default: half of RAM)\n"
           L"      --limit    most RAM it may ever use     (default: half of --disk)\n"
           L"      --overflow drive for what does not fit in RAM, such as E:\n"
           L"                 (default: the drive with the Windows pagefile)\n"
           L"      --reserve  RAM set aside for emergencies (default: 64)\n"
           L"      --no-swap  only create the disk\n"
           L"  start        Create the pagefile now (the boot service does this)\n"
           L"  status       Show compression, integrity and pagefile figures\n"
           L"  uninstall    Remove everything (needs a reboot if swap is in use)\n"
           L"  lite [--min-avail PERCENT] [--service]\n"
           L"      No driver: under memory pressure, move idle programs into Windows' own\n"
           L"      compressed store. Works with Secure Boot on.\n", stdout);
    return 2;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 2) return usage();
    std::wstring cmd = argv[1];
    if (cmd == L"service") {
        SERVICE_TABLE_ENTRYW t[] = {{(LPWSTR)SVC, svc_main}, {nullptr, nullptr}};
        return StartServiceCtrlDispatcherW(t) ? 0 : (int)GetLastError();
    }

    Options o;
    for (int i = 2; i < argc; i++) {
        std::wstring a = argv[i];
        auto number = [&]() -> DWORD {
            wchar_t *end = nullptr;
            unsigned long v = i + 1 < argc ? wcstoul(argv[++i], &end, 10) : 0;
            if (!end || *end || !v) die(0, L"%ls needs a positive number", a.c_str());
            return v;
        };
        if (a == L"--disk") o.disk = number();
        else if (a == L"--limit") o.limit = number();
        else if (a == L"--reserve") o.reserve = number();
        else if (a == L"--min-avail") o.min_avail = number();
        else if (a == L"--no-swap") o.no_swap = true;
        else if (a == L"--service") o.service = true;
        else if (a == L"--inf" && i + 1 < argc) o.inf = argv[++i];
        else if (a == L"--overflow" && i + 1 < argc) {
            o.overflow = argv[++i];
            while (!o.overflow.empty() && o.overflow.back() == L'\\') o.overflow.pop_back();
            if (o.overflow.size() == 1) o.overflow += L':';
            if (o.overflow.size() != 2 || !iswalpha(o.overflow[0]) || o.overflow[1] != L':') die(0, L"--overflow needs a drive such as E:");
            o.overflow[0] = (wchar_t)towupper(o.overflow[0]);
        }
        else return usage();
    }

    BOOL admin = FALSE;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID sid;
    if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &sid)) {
        CheckTokenMembership(nullptr, sid, &admin);
        FreeSid(sid);
    }
    if (!admin) die(ERROR_ACCESS_DENIED, L"wramctl must run as administrator");

    if (cmd == L"install") cmd_install(o);
    else if (cmd == L"start") { DWORD e = start_swap(10000); if (e) die(e, L"cannot start swapping"); print_status(); }
    else if (cmd == L"status") {
        print_status();
        Disk d;
        if (find_disk(d) && hibernation_on())
            wprintf(L"WARNING: hibernation is on, which is not safe with WRam yet: you could lose open work.\n"
                    L"         Turn it off with: powercfg /hibernate off\n");
        int on = native_compression();
        wprintf(L"Windows' own memory compression: %ls\n", on == 1 ? L"on" : on == 0 ? L"off" : L"unknown");
    }
    else if (cmd == L"uninstall") cmd_uninstall();
    else if (cmd == L"lite") cmd_lite(o);
    else return usage();
    return 0;
}
