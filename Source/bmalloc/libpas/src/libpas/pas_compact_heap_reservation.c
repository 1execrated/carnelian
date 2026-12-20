/*
 * Copyright (c) 2018-2021 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#include "pas_config.h"

#if LIBPAS_ENABLED

#include "pas_compact_heap_reservation.h"

#include "pas_heap_lock.h"
#include "pas_page_malloc.h"

#if PAS_PLATFORM(PLAYSTATION)
#include <memory-extra.h>
#endif

#if PAS_OS(WINDOWS)
#include <windows.h>

/* Defined in pas_page_malloc.c (non-static since the compact-heap tracer extension):
   the large VirtualAlloc tracer, opt-in via WEBKIT_TRACE_DIR, threshold 256 kb since
   the tracing commit. The compact heap path calls VirtualAlloc directly, so without
   these calls the reservation and its handout commits are invisible to
   largevirtualalloc.txt. */
void pas_trace_large_virtual_alloc(DWORD allocation_type, SIZE_T size, LPVOID requested, void* result);

/*
 * Windows commits the whole mapping when the compact heap reservation is created:
 * pas_page_malloc_try_map_pages does MEM_COMMIT | MEM_RESERVE in one call, so the 128 mb reservation costs 128 mb of
 * commit charge the moment the heap activates, in every process, and the pages are never written (M:/plan/issues.md
 * 41: 225.1 mb of committed private regions in the shell with 0.2 mb written). POSIX pays nothing for the same
 * reservation because mmap there is lazy and MAP_NORESERVE.
 *
 * The incremental commit that fixes this already exists twenty lines below, for PLAYSTATION, and cannot run here.
 * These two call it with VirtualAlloc instead: reserve the range, then commit exactly the part being handed out.
 */
static pas_aligned_allocation_result try_reserve_compact_heap_range(size_t size)
{
    pas_aligned_allocation_result result;
    void* reserved;

    pas_zero_memory(&result, sizeof(result));
    reserved = VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_READWRITE);
    pas_trace_large_virtual_alloc(MEM_RESERVE, size, NULL, reserved);
    if (!reserved)
        return result;
    result.result = reserved;
    result.result_size = size;
    result.zero_mode = pas_zero_mode_is_all_zero;
    return result;
}

static bool try_commit_compact_heap_range(uintptr_t start, uintptr_t end)
{
    if (end <= start)
        return true;
    void* commitResult = VirtualAlloc((void*)start, end - start, MEM_COMMIT, PAGE_READWRITE);
    pas_trace_large_virtual_alloc(MEM_COMMIT, end - start, (void*)start, commitResult);
    return !!commitResult;
}
#endif

size_t pas_compact_heap_reservation_size =
    (size_t)1 << PAS_COMPACT_PTR_BITS << PAS_INTERNAL_MIN_ALIGN_SHIFT;
size_t pas_compact_heap_reservation_guard_size = 16;
uintptr_t pas_compact_heap_reservation_base = 0;
size_t pas_compact_heap_reservation_available_size = 0;
size_t pas_compact_heap_reservation_bump = 0;
/* single-front allocator: nothing is ever handed out from the top, so top_bump stays at
   available_size and the enumerator's bump <= top_bump <= available_size invariant holds.
   pas_root.c and pas_enumerator.c still read the symbol, it must exist. */
size_t pas_compact_heap_reservation_top_bump = 0;

#if PAS_PLATFORM(PLAYSTATION) || PAS_OS(WINDOWS)
uintptr_t pas_compact_heap_reservation_committed = 0;
#endif

pas_aligned_allocation_result pas_compact_heap_reservation_try_allocate(size_t size, size_t alignment)
{
    pas_aligned_allocation_result result;
    uintptr_t reservation_end;
    uintptr_t padding_start;
    uintptr_t allocation_start;
    uintptr_t allocation_end;

    // PAS_INTERNAL_MIN_ALIGN is the alignment used to compact pointers, so we
    // have to align to at least that alignment.
    PAS_ASSERT(alignment >= PAS_INTERNAL_MIN_ALIGN);
    
    pas_heap_lock_assert_held();
    
    if (!pas_compact_heap_reservation_base) {
        pas_aligned_allocation_result page_result;

#if PAS_PLATFORM(PLAYSTATION)
        pas_zero_memory(&page_result, sizeof(pas_aligned_allocation_result));

        page_result.result = memory_extra_vss_reserve(pas_compact_heap_reservation_size, pas_page_malloc_alignment());
        PAS_ASSERT(page_result.result);
#elif PAS_OS(WINDOWS)
        page_result = try_reserve_compact_heap_range(pas_compact_heap_reservation_size);
        PAS_ASSERT(!page_result.left_padding_size);
        PAS_ASSERT(!page_result.right_padding_size);
        PAS_ASSERT(page_result.result);
        PAS_ASSERT(page_result.result_size == pas_compact_heap_reservation_size);
#else
        page_result = pas_page_malloc_try_allocate_without_deallocating_padding(
            pas_compact_heap_reservation_size, pas_alignment_create_trivial(), false);
        PAS_ASSERT(!page_result.left_padding_size);
        PAS_ASSERT(!page_result.right_padding_size);
        PAS_ASSERT(page_result.result);
        PAS_ASSERT(page_result.result_size == pas_compact_heap_reservation_size);
#endif

        pas_compact_heap_reservation_base =
            (uintptr_t)page_result.result - pas_compact_heap_reservation_guard_size;
        pas_compact_heap_reservation_available_size =
            pas_compact_heap_reservation_size - pas_compact_heap_reservation_guard_size;
        pas_compact_heap_reservation_bump = pas_compact_heap_reservation_guard_size;
        pas_compact_heap_reservation_top_bump = pas_compact_heap_reservation_available_size;
    }

    reservation_end = pas_compact_heap_reservation_base + pas_compact_heap_reservation_available_size;
    padding_start = pas_compact_heap_reservation_base + pas_compact_heap_reservation_bump;
    allocation_start = pas_round_up_to_power_of_2(padding_start, alignment);

    if (allocation_start > reservation_end
        || allocation_start < padding_start
        || reservation_end - allocation_start < size)
        return pas_aligned_allocation_result_create_empty();

    allocation_end = allocation_start + size;

    pas_compact_heap_reservation_bump = allocation_end - pas_compact_heap_reservation_base;

#if PAS_PLATFORM(PLAYSTATION) || PAS_OS(WINDOWS)
    if (pas_compact_heap_reservation_committed < allocation_end && size > 0) {
        uintptr_t need_commit_start;
        uintptr_t need_commit_end;
        bool success;
        uintptr_t page_size;

        if (!pas_compact_heap_reservation_committed)
            pas_compact_heap_reservation_committed = pas_compact_heap_reservation_base + pas_compact_heap_reservation_guard_size;

        page_size = pas_page_malloc_alignment();

        need_commit_start = pas_round_down_to_power_of_2(allocation_start, page_size);
        need_commit_end = pas_round_up_to_power_of_2(allocation_end, page_size);

        if (need_commit_start < pas_compact_heap_reservation_committed)
            need_commit_start = pas_compact_heap_reservation_committed;

        PAS_ASSERT(need_commit_start < need_commit_end);

#if PAS_OS(WINDOWS)
        success = try_commit_compact_heap_range(need_commit_start, need_commit_end);
#else
        success = memory_extra_vss_commit((void*)need_commit_start, need_commit_end - need_commit_start, true, -1);
#endif
        PAS_ASSERT(success);

        pas_compact_heap_reservation_committed = need_commit_end;
    }
#endif

    result.left_padding = (void*)padding_start;
    result.left_padding_size = allocation_start - padding_start;
    result.result = (void*)allocation_start;
    result.result_size = allocation_end - allocation_start;
    result.right_padding = (void*)allocation_end;
    result.right_padding_size = 0;
    result.zero_mode = pas_zero_mode_is_all_zero;

    return result;
}

#endif /* LIBPAS_ENABLED */
