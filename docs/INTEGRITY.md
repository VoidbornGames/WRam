# Data integrity

The rule: **WRam may fail, but it must never return wrong data.** A failed read
ends in a crashed program or, if it hits kernel memory, a blue screen. Both are
better than silent corruption.

## What protects each page

| Threat | Defence |
|---|---|
| Compressor bug, or RAM damaged during the write | Every page is read back from its final location, decompressed and compared with the original **before** the write is acknowledged. If the compressed form fails, the page is stored uncompressed and checked again. If that fails too, the write is refused. |
| Stored data damaged later (bad RAM, a stray write by another driver) | A 64-bit XXH64 checksum of the uncompressed page, kept apart from the data and checked on every read. |
| Right data returned for the wrong page | The page number seeds the checksum, and each storage slot records which page owns it. |
| Damaged page table entry | The checksum also covers the reference to the data. Pages never written have a check value too, so a wiped entry cannot pass for a page of zeros. |
| Windows changes a page while it is being written | Each write first takes a private snapshot. The checksum, the compressor and the comparison all use that one snapshot. |
| Damaged compressed data crashing the decompressor | Every read and write in the decompressor is bounds-checked. This is fuzzed under AddressSanitizer. |
| Two CPUs using the same page | A new copy is completed first, then swapped in under a lock. Readers copy data out under the same lock. |
| Out of memory | The page goes to the overflow file. It has a fixed place there, so there is always room. |
| Damaged data in the overflow file | The checksum stays in RAM and is checked on every read, exactly as for pages in RAM. |
| Reading a page while it is rewritten in the file | File access is serialised per page. |
| The overflow file overwriting your own files | It is opened the way Windows opens its pagefile, and all access goes through NTFS, which confines it to that file. |
| Other users reading swapped memory | Only SYSTEM and administrators may read the overflow file. |
| A slow drive and a disk reset | A reset completes only once no older request can still touch its buffer. |
| WRam's own allocator records damaged | The machine is stopped (bugcheck `0x5752414D`) rather than risk overwriting another page. |
| Sleep, driver stop | Memory is released only when the device is removed, never on a power change. |
| Removing WRam while Windows is swapping to it | `wramctl uninstall` refuses until after a reboot. |
| Files saved to the disk by mistake | The volume has no drive letter and is labelled `WRAM-VOLATILE`. |
| Formatting the wrong disk | A disk is touched only if its identity strings match, our driver answers behind it, **and** its first 1 MB is all zeros. |

## What it cannot protect against

- **Data that was already wrong when Windows handed it over.** Without ECC
  memory, a bit can flip in a program's own memory before WRam sees it, or after
  WRam returns it.
- **Checksum collisions.** Random damage has about a 1 in 2^64 chance of matching.
- **A failing overflow drive.** If a page cannot be read back, the program that
  owns it crashes, as with a normal pagefile.
- **Hibernation and Fast Startup.** Not shown to work: in the one test that got as
  far as resuming, Windows started afresh and the session was lost. `wramctl
  install` turns both off. Sleep has not been tested.
- **Loss of power.** The contents are RAM and vanish. That is harmless for swap,
  which is why WRam should hold nothing else.

## How it is tested

CI runs all of this on every push:

- **Engine tests**, in user mode and again under AddressSanitizer: a randomised
  model check, damaged and garbage input to the decompressor, single-bit flips in
  data and page table, forced allocation failures, a source buffer that changes
  mid-write, and eight threads sharing pages, with and without overflow.
- **`raw`**: the real driver, with random reads, writes and trims from eight
  threads. Every byte is checked. Driver Verifier watches it run: IRQL and lock
  use on Server 2022, IRQL and memory allocation on Server 2025.
- **`overflow`**: the same with little RAM allowed, so that most of the disk lives
  in the overflow file.
- **`swap`**: a program commits more memory than the machine has, then keeps
  rewriting and checking all of it while Windows swaps to WRam.
- **`swap-tight`**: the same with less RAM allowed than the data needs, so that WRam
  overflows while Windows is swapping to it.
- **Windows 10 VM**: installing, a restart, a shutdown and uninstalling, with heavy
  swapping and a check of all data after each start. The full Driver Verifier has
  also been run there, but is not part of every run.
