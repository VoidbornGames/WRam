/* The few OS services the store needs, for the kernel and for user-mode tests.
 *
 * Every public store call runs between WpEnter and WpLeave. In the kernel that
 * means DISPATCH_LEVEL, which pins the thread to one CPU (so the per-CPU
 * scratch buffers are private) and lets locks skip IRQL bookkeeping. */
#ifndef WRAM_PORT_H
#define WRAM_PORT_H

#ifdef _KERNEL_MODE

#include <ntifs.h>
#include <stdint.h>
#include <string.h>

typedef KSPIN_LOCK WpLock;
typedef KEVENT WpMutex; /* may be held across a wait for I/O */
typedef struct { KIRQL irql; uint32_t cpu; } WpCtx;

#define WP_TAG 'maRW'

static __inline void *WpAlloc(size_t n) { return ExAllocatePool2(POOL_FLAG_NON_PAGED, n, WP_TAG); }
static __inline void WpFree(void *p) { if (p) ExFreePoolWithTag(p, WP_TAG); }
static __inline uint32_t WpMaxCpus(void) { return KeQueryMaximumProcessorCountEx(ALL_PROCESSOR_GROUPS); }
static __inline WpCtx WpEnter(void)
{
    WpCtx c;
    KeRaiseIrql(DISPATCH_LEVEL, &c.irql);
    c.cpu = KeGetCurrentProcessorNumberEx(NULL);
    return c;
}
static __inline void WpLeave(WpCtx c) { KeLowerIrql(c.irql); }
static __inline void WpLockInit(WpLock *l) { KeInitializeSpinLock(l); }
static __inline void WpAcquire(WpLock *l) { KeAcquireSpinLockAtDpcLevel(l); }
static __inline void WpRelease(WpLock *l) { KeReleaseSpinLockFromDpcLevel(l); }
static __inline void WpMutexInit(WpMutex *m) { KeInitializeEvent(m, SynchronizationEvent, TRUE); }
static __inline void WpMutexTake(WpMutex *m) { KeWaitForSingleObject(m, Executive, KernelMode, FALSE, NULL); }
static __inline void WpMutexGive(WpMutex *m) { KeSetEvent(m, IO_NO_INCREMENT, FALSE); }

/* Our own bookkeeping is damaged. Continuing could hand out wrong data. */
static __inline void WpFatal(uint64_t why, uint64_t a, uint64_t b)
{
    KeBugCheckEx(0x5752414D /* 'WRAM' */, (ULONG_PTR)why, (ULONG_PTR)a, (ULONG_PTR)b, 0);
}

#else

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef SRWLOCK WpLock;
typedef SRWLOCK WpMutex;
typedef struct { uint32_t cpu; } WpCtx;

/* Provided by the test program. */
extern __declspec(thread) uint32_t g_wp_cpu;
void *WpAlloc(size_t n); /* zeroed; may return NULL */
void WpFree(void *p);
uint32_t WpMaxCpus(void);
void WpFatal(uint64_t why, uint64_t a, uint64_t b);

static __inline WpCtx WpEnter(void) { WpCtx c; c.cpu = g_wp_cpu; return c; }
static __inline void WpLeave(WpCtx c) { (void)c; }
static __inline void WpLockInit(WpLock *l) { InitializeSRWLock(l); }
static __inline void WpAcquire(WpLock *l) { AcquireSRWLockExclusive(l); }
static __inline void WpRelease(WpLock *l) { ReleaseSRWLockExclusive(l); }
static __inline void WpMutexInit(WpMutex *m) { InitializeSRWLock(m); }
static __inline void WpMutexTake(WpMutex *m) { AcquireSRWLockExclusive(m); }
static __inline void WpMutexGive(WpMutex *m) { ReleaseSRWLockExclusive(m); }

#endif

#define WpAdd(p, v) InterlockedAdd64((volatile LONG64 *)(p), (LONG64)(v))

#endif
