/* nvme64.h - minimal NVMe over PCIe driver for the x86_64 NexOS kernel.
 *
 * Freestanding: no libc, no STL, no exceptions.  All helpers are private
 * to nvme64.cpp; this header only exports the four extern "C" entry points.
 *
 * The driver owns one or two NVMe controllers found on PCI bus 0.  It polls
 * completion queues (phase bit) and never programs MSI/MSI-X, so it works in
 * the kernel's interrupt-free environment.
 *
 * Integration: add nvme64.cpp to the link line, call nvme64_init() once
 * during kernel boot after paging is up, optionally call nvme64_selftest()
 * from a debug boot path.  nvme64_read/write operate on controller 0 only.
 */
#ifndef NVME64_H
#define NVME64_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Scan PCI bus 0 for class 0x010802 controllers and initialise up to
 * NVME64_MAX_CTRLRS of them.  Idempotent: later calls return the cached
 * count.  Returns the number of controllers successfully brought up
 * (0 is normal on machine/qemu configurations without an NVMe device). */
int nvme64_init(void);

/* Read/write 'n' logical blocks starting at LBA on controller 0.
 * block size comes from Identify Namespace (usually 512).
 * 'buf' must be at least n*block_size bytes.
 * For transfers larger than one 4 KiB page, 'buf' must be 4 KiB aligned.
 * Returns 0 on success, negative errno-like code on failure:
 *   -1 no ready controller / bad argument, -2 buffer misaligned,
 *   -3 CID mismatch, -4 NVMe status error, -5 transfer too large,
 *   -6 timeout, -7 queue full. */
int nvme64_read(uint64_t lba, void *buf, uint32_t n);
int nvme64_write(uint64_t lba, const void *buf, uint32_t n);

/* Serial (COM1) dump: BDF, BAR0, VS version, namespace geometry, and a
 * write-then-read round trip on the last LBA (so a sanity check does not
 * trash a partition table at LBA 0). */
void nvme64_selftest(void);

#ifdef __cplusplus
}
#endif

#endif /* NVME64_H */
