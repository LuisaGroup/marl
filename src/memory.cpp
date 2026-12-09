// Copyright 2019 The Marl Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "marl/memory.h"

#include "marl/debug.h"
#include "marl/sanitizers.h"

#ifndef MARL_USE_SYSTEM_STL
#include <EASTL/allocator.h>
#endif
#include <cstring>


#if defined(__linux__) || defined(__FreeBSD__) || defined(__APPLE__) || \
    defined(__EMSCRIPTEN__)
#include <sys/mman.h>
#include <unistd.h>
namespace marl::detail {
// This was a static in pageSize(), but due to the following TSAN false-positive
// bug, this has been moved out to a global.
// https://gcc.gnu.org/bugzilla/show_bug.cgi?id=68338
const size_t kPageSize = sysconf(_SC_PAGESIZE);
inline size_t pageSize() {
  return kPageSize;
}
inline void* allocatePages(size_t count) {
  if (count > SIZE_MAX / pageSize()) {
    MARL_ASSERT(false, "Requested page count %d overflows", int(count));
    return nullptr;
  }
  auto mapping = mmap(nullptr, count * pageSize(), PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  MARL_ASSERT(mapping != MAP_FAILED, "Failed to allocate %d pages", int(count));
  if (mapping == MAP_FAILED) {
    return nullptr;
  }
  return mapping;
}
inline void freePages(void* ptr, size_t count) {
  if (ptr == nullptr) {
    return;
  }
  if (count > SIZE_MAX / pageSize()) {
    MARL_ASSERT(false, "Requested page count %d overflows", int(count));
    return;
  }
  auto res = munmap(ptr, count * pageSize());
  (void)res;
  MARL_ASSERT(res == 0, "Failed to free %d pages at %p", int(count), ptr);
}
// protectPage() returns false if the page could not be protected.
inline bool protectPage(void* addr) {
  if (addr == nullptr) {
    return false;
  }
  auto res = mprotect(addr, pageSize(), PROT_NONE);
  MARL_ASSERT(res == 0, "Failed to protect page at %p", addr);
  return res == 0;
}
}  // namespace marl::detail
#elif defined(__Fuchsia__)
#include <unistd.h>
#include <zircon/process.h>
#include <zircon/syscalls.h>
namespace marl::detail {
// This was a static in pageSize(), but due to the following TSAN false-positive
// bug, this has been moved out to a global.
// https://gcc.gnu.org/bugzilla/show_bug.cgi?id=68338
const size_t kPageSize = sysconf(_SC_PAGESIZE);
inline size_t pageSize() {
  return kPageSize;
}
inline void* allocatePages(size_t count) {
  if (count > SIZE_MAX / kPageSize) {
    MARL_ASSERT(false, "Requested page count %d overflows", int(count));
    return nullptr;
  }
  auto length = count * kPageSize;
  zx_handle_t vmo;
  if (zx_vmo_create(length, 0, &vmo) != ZX_OK) {
    return nullptr;
  }
  zx_vaddr_t reservation;
  zx_status_t status =
      zx_vmar_map(zx_vmar_root_self(), ZX_VM_PERM_READ | ZX_VM_PERM_WRITE, 0,
                  vmo, 0, length, &reservation);
  zx_handle_close(vmo);
  (void)status;
  MARL_ASSERT(status == ZX_OK, "Failed to allocate %d pages", int(count));
  if (status != ZX_OK) {
    return nullptr;
  }
  return reinterpret_cast<void*>(reservation);
}
inline void freePages(void* ptr, size_t count) {
  if (ptr == nullptr) {
    return;
  }
  auto length = count * kPageSize;
  zx_status_t status = zx_vmar_unmap(zx_vmar_root_self(),
                                     reinterpret_cast<zx_vaddr_t>(ptr), length);
  (void)status;
  MARL_ASSERT(status == ZX_OK, "Failed to free %d pages at %p", int(count),
              ptr);
}
// protectPage() returns false if the page could not be protected.
inline bool protectPage(void* addr) {
  if (addr == nullptr) {
    return false;
  }
  zx_status_t status = zx_vmar_protect(
      zx_vmar_root_self(), 0, reinterpret_cast<zx_vaddr_t>(addr), kPageSize);
  (void)status;
  MARL_ASSERT(status == ZX_OK, "Failed to protect page at %p", addr);
  return status == ZX_OK;
}
}  // namespace marl::detail
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN 1
#include <Windows.h>
namespace marl::detail {
inline size_t pageSize() {
  static auto size = [] {
    SYSTEM_INFO systemInfo = {};
    GetSystemInfo(&systemInfo);
    return systemInfo.dwPageSize;
  }();
  return size;
}
inline void* allocatePages(size_t count) {
  if (count > SIZE_MAX / pageSize()) {
    MARL_ASSERT(false, "Requested page count %d overflows", int(count));
    return nullptr;
  }
  auto mapping = VirtualAlloc(nullptr, count * pageSize(),
                              MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  MARL_ASSERT(mapping != nullptr, "Failed to allocate %d pages", int(count));
  return mapping;
}
inline void freePages(void* ptr, size_t count) {
  (void)count;
  if (ptr == nullptr) {
    return;
  }
  auto res = VirtualFree(ptr, 0, MEM_RELEASE);
  (void)res;
  MARL_ASSERT(res != 0, "Failed to free %d pages at %p", int(count), ptr);
}
// protectPage() returns false if the page could not be protected.
inline bool protectPage(void* addr) {
  if (addr == nullptr) {
    return false;
  }
  DWORD oldVal = 0;
  auto res = VirtualProtect(addr, pageSize(), PAGE_NOACCESS, &oldVal);
  (void)res;
  MARL_ASSERT(res != 0, "Failed to protect page at %p", addr);
  return res != 0;
}
}  // namespace marl::detail
#else
#error "Page based allocation not implemented for this platform"
#endif

namespace marl::detail {

// alignedSize() returns `size` rounded up to a multiple of `alignment` (with a
// minimum of one alignment unit), or 0 if the rounded size would overflow.
// A zero-sized request is rounded up to `alignment` because aligned_alloc() is
// allowed to return nullptr for a zero size, which would look like an
// allocation failure.
inline size_t alignedSize(size_t size, size_t alignment) {
  const auto remainder = size % alignment;
  const auto padding = remainder == 0 ? size_t(0) : alignment - remainder;
  if (size > SIZE_MAX - padding) {
    return 0;
  }
  const auto aligned = size + padding;
  return aligned == 0 ? alignment : aligned;
}

// numPagesFor() returns the number of pages needed to hold `size` bytes, without
// overflowing for sizes close to SIZE_MAX. A zero-sized request still needs one
// page: with zero pages the low and the high guard would be the same page, and
// the returned block would be inaccessible.
inline size_t numPagesFor(size_t size) {
  return size == 0 ? size_t(1)
                   : size / pageSize() + (size % pageSize() == 0 ? 0 : 1);
}

// pagedMalloc() allocates size bytes of uninitialized storage with the
// specified minimum byte alignment using OS specific page mapping calls.
// If guardLow is true then reads or writes to the page below the returned
// address will cause a page fault.
// If guardHigh is true then reads or writes to the page above the allocated
// block will cause a page fault.
// The pointer returned must be freed with pagedFree().
// Returns nullptr if the mapping could not be made or a guard page could not be
// protected.
void* pagedMalloc(size_t alignment,
                  size_t size,
                  bool guardLow,
                  bool guardHigh) {
  // Every mapping is page granular, so any alignment up to (and including) one
  // page is satisfied by the mapping itself.
  MARL_ASSERT(alignment <= pageSize(),
              "alignment (0x%x) must not be greater than the page size (0x%x)",
              int(alignment), int(pageSize()));
  (void)alignment;
  auto numRequestedPages = numPagesFor(size);
  auto numGuardPages = size_t(guardLow ? 1 : 0) + size_t(guardHigh ? 1 : 0);
  if (numRequestedPages > SIZE_MAX - numGuardPages) {
    MARL_ASSERT(false, "Requested page count overflows");
    return nullptr;
  }
  auto numTotalPages = numRequestedPages + numGuardPages;
  auto mapping = reinterpret_cast<uint8_t*>(allocatePages(numTotalPages));
  if (mapping == nullptr) {
    // Nothing was mapped: there is nothing to protect, and no pointer arithmetic
    // may be performed on a null pointer.
    return nullptr;
  }
  auto mem = mapping;
  if (guardLow) {
    if (!protectPage(mem)) {
      // Undo the mapping instead of returning a block without its guard page.
      freePages(mapping, numTotalPages);
      return nullptr;
    }
    mem += pageSize();
  }
  if (guardHigh) {
    if (!protectPage(mem + numRequestedPages * pageSize())) {
      // Undo the mapping instead of returning a block without its guard page.
      freePages(mapping, numTotalPages);
      return nullptr;
    }
  }
  return mem;
}

// pagedFree() frees the memory allocated with pagedMalloc().
void pagedFree(void* ptr,
               size_t alignment,
               size_t size,
               bool guardLow,
               bool guardHigh) {
  MARL_ASSERT(alignment <= pageSize(),
              "alignment (0x%x) must not be greater than the page size (0x%x)",
              int(alignment), int(pageSize()));
  (void)alignment;
  if (ptr == nullptr) {
    // pagedMalloc() returns nullptr when the allocation failed.
    return;
  }
  auto numRequestedPages = numPagesFor(size);
  auto numTotalPages = numRequestedPages + (guardLow ? size_t(1) : size_t(0)) +
                       (guardHigh ? size_t(1) : size_t(0));
  if (guardLow) {
    ptr = reinterpret_cast<uint8_t*>(ptr) - pageSize();
  }
  freePages(ptr, numTotalPages);
}

}  // namespace marl::detail

namespace marl {
marl::Allocation Allocator::allocate(const marl::Allocation::Request& request) {
  // A zero alignment is the default request and means "no alignment
  // requirement". Normalize it to 1 so that neither the alignment checks nor the
  // platform allocation calls below can fail on (or divide by) zero.
  const auto alignment = request.alignment == 0 ? size_t(1) : request.alignment;

  void* ptr = nullptr;

  if (request.useGuards) {
    ptr = detail::pagedMalloc(alignment, request.size, true, true);
  } else {
#ifdef MARL_USE_SYSTEM_STL
#ifdef _WIN32
    ptr = _aligned_malloc(request.size == 0 ? alignment : request.size,
                          alignment);
#else
    // aligned_alloc() (C11 7.22.3.1) requires the size to be an integral
    // multiple of the alignment, and rejects an alignment of 0.
    auto size = detail::alignedSize(request.size, alignment);
    ptr = size == 0 ? nullptr : ::aligned_alloc(alignment, size);
#endif
#else
    ptr = eastl::GetDefaultAllocator()->allocate(
        request.size == 0 ? alignment : request.size, alignment, 0u);
#endif
  }

  MARL_ASSERT(ptr != nullptr, "Allocation failed");
  MARL_ASSERT(reinterpret_cast<uintptr_t>(ptr) % alignment == 0,
              "Allocation gave incorrect alignment");

  marl::Allocation allocation;
  allocation.ptr = ptr;
  allocation.request = request;
  return allocation;
}

void Allocator::free(const marl::Allocation& allocation) {
  if (allocation.ptr == nullptr) {
    // allocate() failed, or the caller passed a default-constructed Allocation.
    return;
  }
  if (allocation.request.useGuards) {
    detail::pagedFree(allocation.ptr, allocation.request.alignment,
                      allocation.request.size, true, true);
  } else {
#ifdef MARL_USE_SYSTEM_STL
#ifdef _WIN32
      _aligned_free(allocation.ptr);
#else
      ::free(allocation.ptr);
#endif
#else
    eastl::GetDefaultAllocator()->deallocate(allocation.ptr, allocation.request.size);
#endif
  }
}
static Allocator alloc;
Allocator* Allocator::Default = &alloc;

size_t pageSize() {
  return detail::pageSize();
}

}  // namespace marl
