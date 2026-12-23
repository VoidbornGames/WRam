/* Driver <-> wramctl interface: IOCTL_SCSI_MINIPORT sent to \\.\ScsiN: with an
 * SRB_IO_CONTROL header followed by a WRAM_STATS_REPLY. */
#ifndef WRAM_IOCTL_H
#define WRAM_IOCTL_H

#define WRAM_IOCTL_SIGNATURE "WRAMCTL1" /* exactly 8 bytes, no terminator sent */
#define WRAM_IOCTL_STATS 0x80570001u

/* SCSI INQUIRY strings: 8 and 16 characters, space padded. */
#define WRAM_VENDOR "WRAM    "
#define WRAM_PRODUCT "COMPRESSED RAM  "

/* Values under HKLM\SYSTEM\CurrentControlSet\Services\wram\Parameters.
 * Read once, when the device starts. */
#define WRAM_REG_DISK_MB L"DiskSizeMB"
#define WRAM_REG_LIMIT_MB L"MemLimitMB"
#define WRAM_REG_RESERVE_MB L"ReserveMB"

#endif
