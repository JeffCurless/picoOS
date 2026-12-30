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

#include "mem.h"
#include "sync.h"   /* spinlock_t, spinlock_irq_acquire/release */

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* -------------------------------------------------------------------------
 * Heap allocator
 *
 * Design: first-fit, with immediate coalescing on free.
 *
 * Each allocation is preceded by a heap_block header.  Blocks form a simple
 * singly-linked list from the start of the heap to the end.  There is no
 * footer (boundary tag) to find the previous block by, so kfree() walks the list
 * from the start to merge with it.
 *
 * Layout inside heap_memory:
 *
 *   [ heap_block | payload ... | heap_block | payload ... | ... ]
 *
 * heap_block.size is the size of the *payload* only (does not include the
 * header itself).
 *
 * Alignment: all allocations are rounded up to an 8-byte boundary so that
 * the payload is suitable for any fundamental C type.
 * ------------------------------------------------------------------------- */

#define ALIGN8(x)       (((x) + 7u) & ~7u)
#define SPLIT_THRESHOLD 32u   /* minimum leftover size to create a new block */
#define HEADER_SIZE     ALIGN8(sizeof(struct heap_block))

struct heap_block {
    uint32_t          size;   /* payload size in bytes (NOT including header) */
    bool              free;
    struct heap_block *next;  /* next block in the list (NULL = last block)   */
};

/* The heap lives in BSS so the linker accounts for it at link time. */
static uint8_t heap_memory[HEAP_SIZE] __attribute__((aligned(8)));

/* Head of the free-block list. */
static struct heap_block *heap_head = NULL;

/* SMP-safe spinlock protecting the heap free list. */
static spinlock_t heap_lock = {0};

/* -------------------------------------------------------------------------
 * kmem_init
 * ------------------------------------------------------------------------- */
void kmem_init(void)
{
    memset(heap_memory, 0, sizeof(heap_memory));

    heap_head       = (struct heap_block *)heap_memory;
    heap_head->size = HEAP_SIZE - (uint32_t)HEADER_SIZE;
    heap_head->free = true;
    heap_head->next = NULL;

    spinlock_init(&heap_lock);   /* claim RP2040 HW spinlock for SMP-safe heap */
}

/* -------------------------------------------------------------------------
 * kmalloc
 * ------------------------------------------------------------------------- */
void *kmalloc(size_t size)
{
    /* Over HEAP_SIZE can never fit, and near SIZE_MAX ALIGN8() would wrap
     * to 0 and hand out a zero-byte block. */
    if (size == 0 || size > HEAP_SIZE) {
        return NULL;
    }

    /* Round the requested size up to an 8-byte boundary. */
    uint32_t aligned_size = (uint32_t)ALIGN8(size);

    uint32_t irq_save = spinlock_irq_acquire(&heap_lock);
    void *result = NULL;

    /* First-fit search. */
    struct heap_block *blk = heap_head;
    while (blk != NULL) {
        if (blk->free && blk->size >= aligned_size) {
            /* Found a suitable block.  Split it if the remainder is large
             * enough to form a useful block (header + SPLIT_THRESHOLD bytes). */
            uint32_t leftover = blk->size - aligned_size;

            if (leftover >= HEADER_SIZE + SPLIT_THRESHOLD) {
                /* Carve out a new free block from the remainder. */
                struct heap_block *new_blk =
                    (struct heap_block *)((uint8_t *)blk + HEADER_SIZE + aligned_size);
                new_blk->size = leftover - (uint32_t)HEADER_SIZE;
                new_blk->free = true;
                new_blk->next = blk->next;

                blk->size = aligned_size;
                blk->next = new_blk;
            }

            blk->free = false;
            result = (uint8_t *)blk + HEADER_SIZE;
            break;
        }
        blk = blk->next;
    }

    spinlock_irq_release(&heap_lock, irq_save);
    return result;   /* NULL if no suitable block was found */
}

/* -------------------------------------------------------------------------
 * kfree
 * ------------------------------------------------------------------------- */
void kfree(void *ptr)
{
    if (ptr == NULL) {
        return;
    }

    /* Ignore memory that is not from the heap: freeing it would link it in. */
    uintptr_t addr  = (uintptr_t)ptr;
    uintptr_t start = (uintptr_t)heap_memory;
    if (addr < start + HEADER_SIZE || addr >= start + HEAP_SIZE) {
        return;
    }

    /* Recover the block header. */
    struct heap_block *blk =
        (struct heap_block *)((uint8_t *)ptr - HEADER_SIZE);

    uint32_t irq_save = spinlock_irq_acquire(&heap_lock);

    blk->free = true;

    /* Coalesce forward: merge all consecutive free blocks that follow blk. */
    while (blk->next != NULL && blk->next->free) {
        struct heap_block *next = blk->next;
        blk->size += (uint32_t)HEADER_SIZE + next->size;
        blk->next  = next->next;
    }

    /* Coalesce backward: if the predecessor block is free, merge blk into it.
     * The list is singly-linked so we walk from heap_head to find the
     * predecessor.  This is O(n) but only paid on free, not on alloc. */
    struct heap_block *prev = NULL;
    struct heap_block *cur  = heap_head;
    while (cur != NULL && cur != blk) {
        prev = cur;
        cur  = cur->next;
    }
    if (prev != NULL && prev->free) {
        prev->size += (uint32_t)HEADER_SIZE + blk->size;
        prev->next  = blk->next;
    }

    spinlock_irq_release(&heap_lock, irq_save);
}

/* -------------------------------------------------------------------------
 * kmem_stats
 * ------------------------------------------------------------------------- */
void kmem_stats(uint32_t *used, uint32_t *free_bytes, uint32_t *largest)
{
    uint32_t total_used    = 0;
    uint32_t total_free    = 0;
    uint32_t largest_free  = 0;

    uint32_t irq_save = spinlock_irq_acquire(&heap_lock);
    struct heap_block *blk = heap_head;
    while (blk != NULL) {
        uint32_t block_total = (uint32_t)HEADER_SIZE + blk->size;
        if (blk->free) {
            total_free += block_total;
            if (blk->size > largest_free) {
                largest_free = blk->size;
            }
        } else {
            total_used += block_total;
        }
        blk = blk->next;
    }

    spinlock_irq_release(&heap_lock, irq_save);

    if (used        != NULL) { *used        = total_used;   }
    if (free_bytes  != NULL) { *free_bytes  = total_free;   }
    if (largest     != NULL) { *largest     = largest_free; }
}
