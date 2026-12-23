# WRam

[![CI](https://github.com/VoidbornGames/WRam/actions/workflows/ci.yml/badge.svg)](https://github.com/VoidbornGames/WRam/actions/workflows/ci.yml)

Compressed RAM swap for Windows, in the spirit of Linux's zram.

WRam adds a virtual disk whose contents live compressed in RAM, then has Windows
put a pagefile on it. When memory runs short, Windows swaps to compressed RAM.
What does not fit in RAM overflows to a file on a drive you choose.

> **Status: experimental, not ready for a PC you rely on.** WRam is a test-signed
> kernel driver, tested only on Windows Server virtual machines. It has not been
> tested on Windows 10 or 11, or on physical hardware.
>
> **Slow drives:** if programs actively use far more memory than you have, Windows
> can become unresponsive for many minutes while it swaps to a slow drive. CI
> machines did this with and without WRam. WRam reduces such swapping but cannot
> prevent it. Put the overflow file on an SSD.

## Measured result

From CI, before the overflow file was added, on a 16 GB Windows Server 2022 VM running a program that used 17.9 GB
and kept rewriting and checking all of it:

| | |
|---|---|
| Swapped data held by WRam | 8,178 MB |
| RAM that took | 2,898 MB (**2.82:1**), plus 34 MB fixed |
| Page checks | 204.8 million, **no corruption** |
| Compression speed, one thread | about 3 µs to store a 4 KB page, 1.5 µs to load |

The test data is synthetic: one page in eight is random and does not compress.
Your ratio depends on what your programs keep in memory.

## Do you need it?

Windows 10 and 11 already compress memory, and that is often enough. WRam differs
in two ways:

- It **raises the commit limit**, the total memory Windows will promise to
  programs. Windows' own compression does not, so programs can fail to allocate
  memory while compressed RAM still has room.
- Its size and memory use are fixed by you, and you can see what it is doing.

Do not run both. Windows would hand WRam data that is already compressed, which
gains nothing. The installation steps turn the built-in one off.

## Install

You need 64-bit Windows 10 2004 or later, and administrator rights.

1. Get `wram-x64` from [Releases](https://github.com/VoidbornGames/WRam/releases),
   or from the latest [CI run](https://github.com/VoidbornGames/WRam/actions)
   (requires a GitHub sign-in). Extract it and open PowerShell **as
   administrator** in that folder.

2. Allow test-signed drivers. This needs Secure Boot turned off in your firmware
   settings.

   ```powershell
   bcdedit /set testsigning on
   ```

   > This lowers your PC's security: Windows will load any test-signed driver
   > whose certificate you trust. Some games' anti-cheat will refuse to run. If
   > you use BitLocker, have your recovery key ready before changing Secure Boot.

3. Turn off Windows' own memory compression, then reboot.

   ```powershell
   Disable-MMAgent -MemoryCompression
   ```

   Wait a minute before you reboot, or Windows may forget it. Afterwards, this
   must say `False`:

   ```powershell
   (Get-MMAgent).MemoryCompression
   ```

4. Trust the certificate this build was signed with. Its private key was deleted
   when the build finished, so nothing else can be signed with it.

   ```powershell
   Import-Certificate -FilePath .\wram-test.cer -CertStoreLocation Cert:\LocalMachine\Root
   ```
   ```powershell
   Import-Certificate -FilePath .\wram-test.cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher
   ```

5. Install.

   ```powershell
   .\wramctl.exe install --overflow E:
   ```

   `--overflow` picks the drive for what does not fit in RAM. Leave it out to use
   the drive that holds your Windows pagefile. The file is as large as the WRam
   disk.

   This also turns off hibernation and Fast Startup, which are not safe with WRam
   yet: Windows may start afresh and lose your open work. Uninstalling turns them
   back on. Sleep has not been tested, so shut down instead at first.

Swapping starts at once and again at every boot.

**Keep the normal Windows pagefile**, on the same drive as the overflow file. It
can be small. Windows keeps such drives ready for swapping, which the overflow
file relies on. Windows does not favour WRam over other pagefiles: it uses them
side by side, so the smaller the normal one, the more goes to WRam.

### If Windows does not start

Turn off test signing. Windows then refuses to load WRam's driver and starts
without it. **Keep these steps somewhere other than this PC.**

1. Interrupt the start three times in a row with the power button. Windows then
   shows its recovery screen.
2. Choose **Troubleshoot > Advanced options > Command Prompt**.
3. Run this, then restart:

   ```
   bcdedit /set {default} testsigning off
   ```

Once Windows is running, `wramctl uninstall` removes the rest.

## Use

| Command | What it does |
|---|---|
| `wramctl status` | Compression ratio, RAM and overflow used, integrity counters, pagefiles |
| `wramctl install --disk 8192 --limit 4096` | Choose the swap size and the most RAM it may use, in MB. On an existing install, applies after a reboot |
| `wramctl install --overflow E:` | Choose the drive for the overflow file |
| `wramctl uninstall` | Remove it. If swap is in use, this takes a reboot and a second run |
| `wramctl lite` | Driverless mode, see below |

By default the disk is half the size of your RAM, and WRam may fill half of that
with compressed data before it overflows.

## Limits of Windows, and the workarounds

| Limit | Workaround |
|---|---|
| **No compressed swap device exists** | Our own StorPort virtual disk driver |
| **Pagefiles are opened early in boot**, before the disk has a volume | A boot service creates the pagefile on the running system with `NtCreatePagingFile`. No reboot is needed |
| **Kernel drivers must be signed** | Test signing, as above. For normal use with Secure Boot on, the driver has to be [signed by Microsoft](https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/code-signing-attestation), which requires registering a company and an EV certificate |
| **No driver allowed at all** (Secure Boot, anti-cheat, work PC) | `wramctl lite` |
| **Swapping out needs memory just when there is none**, and Windows freezes if it cannot swap | A reserve is set aside at install (64 MB by default). Beyond that, pages go to the overflow file, which has a fixed place for every page and so can never be full |
| **Pagefiles cannot be removed while in use** | `uninstall` waits for a reboot instead of pulling memory out from under programs |
| **Windows does not say when a pagefile page is freed** | **None.** RAM used by WRam stays at its peak until pages are overwritten or you reboot. Guessing which pages are free would risk corrupting data. Use `--limit` to cap it |
| **Overflow is not compressed on disk yet** | Each page takes 4 KB, and pages are not moved out of RAM once stored. Packing them, and moving the least used ones out, is planned |

### Driverless mode

```powershell
.\wramctl.exe lite --service
```

This needs no driver, no test signing and no Secure Boot change. It relies on
Windows' own memory compression, so leave that **on**. When free RAM drops below
20%, it moves idle programs' memory out early so that Windows can compress it.
Active programs are left alone. It does not raise the commit limit, and an idle
program may take a moment to wake up. CI does not test this mode yet.

## Data integrity

**WRam may fail, but it must never return wrong data.** Every page is
decompressed and compared before a write is accepted, and checked against a
64-bit checksum on every read. If anything is wrong, the read fails instead of
returning bad data. This covers the overflow file too. A failed read can crash a program or Windows, by design.

[docs/INTEGRITY.md](docs/INTEGRITY.md) lists what is covered, what is not, and how
it is tested.

## Build

Needs Visual Studio 2022 or later with C++, plus the Windows Driver Kit for the
driver.

```powershell
.\build.ps1
```

Add `-SkipDriver` to build only the tools and tests. Results go to `out\`. Do not
run `tests\kernel.ps1` on your own PC: it deliberately exhausts memory, and is
meant for throwaway machines.

| Folder | Contents |
|---|---|
| `core/` | Compression, checksums and storage. The same code runs in the driver and in the tests |
| `driver/` | The virtual disk driver |
| `tools/` | `wramctl` and the boot service |
| `tests/` | Engine tests, and data verification against the real driver |

Pushing a tag such as `v0.1.0` publishes a release once every test passes.
