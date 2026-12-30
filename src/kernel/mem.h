/*
 * MIT License with Commons Clause
 *
 * Copyright (c) 2026 Jeff Curless
 *
 * Required Notice: Copyright (c) 2026 Jeff Curless.
 *
 * This software is licensed under the MIT License, subject to the Commons Clause
 * License Condition v1.0. You may use, copy, modify, and distribute this software,
 * but you may not sell the software itself, offer it as a paid service, or use it
 * in a product or service whose value derives substantially from the software
 * without prior written permission from the copyright holder.
 */

#ifndef KERNEL_MEM_H
#define KERNEL_MEM_H

#include <stdint.h>
#include <stddef.h>

/*
 * Kernel heap size.
 *
 * Holds every thread stack (MAX_THREADS x DEFAULT_STACK_SIZE = 64 KB at
 * peak with 32 threads) plus kernel object allocations.  src/CMakeLists.txt
 * sets it per variant (PICOOS_HEAP_KB): 128 KB on RP2350, 96 KB on RP2040,
 * 64 KB on pico_w + Display Pack 2, where the framebuffer and the WiFi/BT
 * stack leave little SRAM, and 8 KB more in builds with the access point, for
 * the WiFi console's buffers.  The default here is for builds that do not go
 * through that file (the host unit tests).
 */
#ifndef HEAP_SIZE
#define HEAP_SIZE (64u * 1024u)
#endif

/* -------------------------------------------------------------------------
 * Memory manager API
 * ------------------------------------------------------------------------- */

/*
 * kmem_init — initialise the kernel heap.
 *             Must be called once before any kmalloc/kfree calls.
 *             Prefixed with 'k' to avoid collision with lwIP's mem_init.
 */
void kmem_init(void);

/*
 * kmalloc — allocate at least `size` bytes from the kernel heap.
 *           Returns NULL if size is 0 or no free block is big enough.
 *           The memory is 8-byte aligned and not cleared.  No owner is
 *           recorded: what a thread does not free is lost when it ends.
 */
void *kmalloc(size_t size);

/*
 * kfree — release a block previously returned by kmalloc.
 *         Adjacent free blocks are coalesced immediately.  NULL is
 *         ignored.  Any thread may free a block, but only once.
 *         Pass only pointers that kmalloc returned.  An address outside
 *         the heap is ignored; a wrong address inside it is not detected
 *         and corrupts the heap.
 */
void kfree(void *ptr);

/*
 * kmem_stats — fill in heap usage statistics.  Any pointer may be NULL.
 *   *used       — total bytes currently allocated (including headers)
 *   *free_bytes — total free bytes (including headers of free blocks)
 *   *largest    — largest single kmalloc() that would succeed now
 */
void kmem_stats(uint32_t *used, uint32_t *free_bytes, uint32_t *largest);

#endif /* KERNEL_MEM_H */
