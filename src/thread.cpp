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

#include "marl/thread.h"

#include "marl/debug.h"
#include "marl/defer.h"
#include "marl/trace.h"

#include <algorithm>  // std::sort
#include <array>
namespace marl { using std::sort; }

#include <cstdarg>
#include <cstdio>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <windows.h>
#undef max
#elif defined(__APPLE__)
#include <mach/thread_act.h>
#include <pthread.h>
#include <unistd.h>
#include <thread>
#elif defined(__FreeBSD__)
#include <pthread.h>
#include <pthread_np.h>
#include <unistd.h>
#include <thread>
#else
#include <pthread.h>
#include <unistd.h>
#include <thread>
#endif

namespace {

struct CoreHasher {
  inline uint64_t operator()(const marl::Thread::Core& core) const {
    return core.pthread.index;
  }
};

}  // anonymous namespace

namespace marl {

#if defined(_WIN32)
static constexpr size_t MaxCoreCount =
    marl::numeric_limits<decltype(Thread::Core::windows.index)>::max() + 1ULL;
static constexpr size_t MaxGroupCount =
    marl::numeric_limits<decltype(Thread::Core::windows.group)>::max() + 1ULL;
static_assert(sizeof(KAFFINITY) * 8ULL <= MaxCoreCount,
              "Thread::Core::windows.index is too small");

namespace {
#define CHECK_WIN32(expr)                                    \
  do {                                                       \
    auto res = expr;                                         \
    (void)res;                                               \
    MARL_ASSERT(res == TRUE, #expr " failed with error: %d", \
                (int)GetLastError());                        \
  } while (false)

struct ProcessorGroup {
  unsigned int count;  // number of logical processors in this group.
  KAFFINITY affinity;  // affinity mask.
};

struct ProcessorGroups {
  marl::array<ProcessorGroup, MaxGroupCount> groups;
  size_t count;
};

const ProcessorGroups& getProcessorGroups() {
  static ProcessorGroups groups = [] {
    ProcessorGroups out = {};

    // GetLogicalProcessorInformationEx() returns a variable length list of
    // SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX records - neither the record count
    // nor their total size can be assumed, and each record is only `Size` bytes
    // long (not sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)). Query the
    // required size first, then walk the returned buffer by `Size`.
    DWORD size = 0;
    if (!GetLogicalProcessorInformationEx(RelationGroup, nullptr, &size)) {
      auto err = GetLastError();
      MARL_ASSERT(err == ERROR_INSUFFICIENT_BUFFER,
                  "GetLogicalProcessorInformationEx() failed with error: %d",
                  (int)err);
      if (err != ERROR_INSUFFICIENT_BUFFER) {
        return out;
      }
    }
    MARL_ASSERT(size > 0, "GetLogicalProcessorInformationEx() returned no data");
    if (size == 0) {
      return out;
    }

    // The required size can still grow between the two calls, so retry a bounded
    // number of times on ERROR_INSUFFICIENT_BUFFER (which updates `size`).
    for (int attempt = 0; attempt < 8; attempt++) {
      // uint64_t (rather than uint8_t) so that the buffer stays aligned for
      // SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX.
      auto buffer = Allocator::Default->make_unique_n<uint64_t>(
          (size + sizeof(uint64_t) - 1) / sizeof(uint64_t));
      auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
          buffer.get());
      if (!GetLogicalProcessorInformationEx(RelationGroup, info, &size)) {
        auto err = GetLastError();
        MARL_ASSERT(err == ERROR_INSUFFICIENT_BUFFER,
                    "GetLogicalProcessorInformationEx() failed with error: %d",
                    (int)err);
        if (err != ERROR_INSUFFICIENT_BUFFER) {
          break;
        }
        continue;
      }

      for (DWORD offset = 0; offset < size;) {
        auto* record = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
            reinterpret_cast<uint8_t*>(info) + offset);
        if (record->Size < sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX) ||
            record->Size > size - offset) {
          MARL_ASSERT(false, "Malformed SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX");
          break;
        }
        if (record->Relationship == RelationGroup) {
          auto groupCount = record->Group.ActiveGroupCount;
          for (WORD groupIdx = 0; groupIdx < groupCount; groupIdx++) {
            MARL_ASSERT(out.count < MaxGroupCount, "Group index overflow");
            if (out.count >= MaxGroupCount) {
              break;
            }
            auto const& groupInfo = record->Group.GroupInfo[groupIdx];
            out.groups[out.count++] = ProcessorGroup{
                groupInfo.ActiveProcessorCount, groupInfo.ActiveProcessorMask};
          }
        }
        offset += record->Size;
      }
      return out;
    }
    return out;
  }();
  return groups;
}
}  // namespace
#endif  // defined(_WIN32)

////////////////////////////////////////////////////////////////////////////////
// Thread::Affinty
////////////////////////////////////////////////////////////////////////////////

Thread::Affinity::Affinity(Allocator* allocator) : cores(allocator) {}
Thread::Affinity::Affinity(Affinity&& other) : cores(std::move(other.cores)) {}
Thread::Affinity::Affinity(const Affinity& other, Allocator* allocator)
    : cores(other.cores, allocator) {}

Thread::Affinity::Affinity(std::initializer_list<Core> list,
                           Allocator* allocator)
    : cores(allocator) {
  cores.reserve(list.size());
  for (auto core : list) {
    cores.push_back(core);
  }
}

Thread::Affinity::Affinity(const containers::vector<Core, 32>& coreList,
                           Allocator* allocator)
    : cores(coreList, allocator) {}

Thread::Affinity Thread::Affinity::all(
    Allocator* allocator /* = Allocator::Default */) {
  Thread::Affinity affinity(allocator);

#if defined(_WIN32)
  const auto& groups = getProcessorGroups();
  for (size_t groupIdx = 0; groupIdx < groups.count; groupIdx++) {
    const auto& group = groups.groups[groupIdx];
    Core core = {};
    core.windows.group = static_cast<decltype(Core::windows.group)>(groupIdx);
    // ActiveProcessorCount is only the number of enabled bits in
    // ActiveProcessorMask - it is not the index of the highest enabled core, as
    // the mask can have holes (e.g. some logical processors of the group are
    // offline). Enumerate the enabled bits of the full KAFFINITY mask instead.
    KAFFINITY mask = group.affinity;
    for (size_t coreIdx = 0; mask != 0; coreIdx++, mask >>= 1) {
      if ((mask & 1) == 0) {
        continue;
      }
      core.windows.index = static_cast<decltype(Core::windows.index)>(coreIdx);
      affinity.cores.emplace_back(std::move(core));
    }
  }
#elif defined(__linux__) && !defined(__ANDROID__)
  auto thread = pthread_self();
  cpu_set_t cpuset;
  CPU_ZERO(&cpuset);
  if (pthread_getaffinity_np(thread, sizeof(cpu_set_t), &cpuset) == 0) {
    // CPU_COUNT() only tells how many cores are allowed - not which ones - so
    // every possible core index has to be tested with CPU_ISSET().
    for (int i = 0; i < CPU_SETSIZE; i++) {
      if (CPU_ISSET(i, &cpuset)) {
        Core core;
        core.pthread.index = static_cast<uint16_t>(i);
        affinity.cores.emplace_back(std::move(core));
      }
    }
  }
#elif defined(__FreeBSD__)
  auto thread = pthread_self();
  cpuset_t cpuset;
  CPU_ZERO(&cpuset);
  if (pthread_getaffinity_np(thread, sizeof(cpuset_t), &cpuset) == 0) {
    // CPU_COUNT() only tells how many cores are allowed - not which ones - so
    // every possible core index has to be tested with CPU_ISSET().
    for (int i = 0; i < CPU_SETSIZE; i++) {
      if (CPU_ISSET(i, &cpuset)) {
        Core core;
        core.pthread.index = static_cast<uint16_t>(i);
        affinity.cores.emplace_back(std::move(core));
      }
    }
  }
#else
  static_assert(!supported,
                "marl::Thread::Affinity::supported is true, but "
                "Thread::Affinity::all() is not implemented for this platform");
#endif

  return affinity;
}

marl::shared_ptr<Thread::Affinity::Policy> Thread::Affinity::Policy::anyOf(
    Affinity&& affinity,
    Allocator* allocator /* = Allocator::Default */) {
  struct Policy : public Thread::Affinity::Policy {
    Affinity affinity;
    Policy(Affinity&& affinity) : affinity(std::move(affinity)) {}

    Affinity get(uint32_t threadId, Allocator* allocator) const override {
#if defined(_WIN32)
      auto count = affinity.count();
      if (count == 0) {
        return Affinity(affinity, allocator);
      }
      auto group = affinity[threadId % affinity.count()].windows.group;
      Affinity out(allocator);
      out.cores.reserve(count);
      for (auto core : affinity.cores) {
        if (core.windows.group == group) {
          out.cores.push_back(core);
        }
      }
      return out;
#else
      return Affinity(affinity, allocator);
#endif
    }
  };

  return allocator->make_shared<Policy>(std::move(affinity));
}

marl::shared_ptr<Thread::Affinity::Policy> Thread::Affinity::Policy::oneOf(
    Affinity&& affinity,
    Allocator* allocator /* = Allocator::Default */) {
  struct Policy : public Thread::Affinity::Policy {
    Affinity affinity;
    Policy(Affinity&& affinity) : affinity(std::move(affinity)) {}

    Affinity get(uint32_t threadId, Allocator* allocator) const override {
      auto count = affinity.count();
      if (count == 0) {
        return Affinity(affinity, allocator);
      }
      return Affinity({affinity[threadId % affinity.count()]}, allocator);
    }
  };

  return allocator->make_shared<Policy>(std::move(affinity));
}

size_t Thread::Affinity::count() const {
  return cores.size();
}

Thread::Core Thread::Affinity::operator[](size_t index) const {
  return cores[index];
}

Thread::Affinity& Thread::Affinity::add(const Thread::Affinity& other) {
  containers::unordered_set<Core, CoreHasher> set(cores.allocator);
  for (auto core : cores) {
    set.emplace(core);
  }
  for (auto core : other.cores) {
    if (set.count(core) == 0) {
      cores.push_back(core);
    }
  }
  marl::sort(cores.begin(), cores.end());
  return *this;
}

Thread::Affinity& Thread::Affinity::remove(const Thread::Affinity& other) {
  containers::unordered_set<Core, CoreHasher> set(cores.allocator);
  for (auto core : other.cores) {
    set.emplace(core);
  }
  for (size_t i = 0; i < cores.size();) {
    if (set.count(cores[i]) != 0) {
      // Replace the removed core with the last one. Don't advance `i`: the core
      // that was just moved into this slot still has to be inspected.
      cores[i] = cores.back();
      cores.resize(cores.size() - 1);
    } else {
      i++;
    }
  }
  marl::sort(cores.begin(), cores.end());
  return *this;
}

#if defined(_WIN32)

class Thread::Impl {
 public:
  Impl(Func&& func) : func(std::move(func)) {}
  static DWORD WINAPI run(void* self) {
    reinterpret_cast<Impl*>(self)->func();
    return 0;
  }

  // release() waits for the thread to finish, closes its handle, frees this Impl
  // and nulls `impl`. It is shared by join(), ~Thread() and operator=() so that no
  // path can free the Impl (and the Func it is executing) while the thread is still
  // running, and no path can leak the thread HANDLE.
  //
  // A thread cannot wait for itself: if this Impl's thread is the calling thread
  // (e.g. a thread destroys or replaces its own marl::Thread), the wait is skipped,
  // the handle is closed and the Impl is deliberately leaked - freeing it would
  // destroy the Func that the calling thread is still executing. This mirrors the
  // POSIX side, where std::thread cannot join itself either.
  //
  // A matching thread id alone does not prove a self-join: Windows recycles thread
  // ids once a thread has terminated, so the calling thread can legitimately have the
  // id of the *already exited* thread owned by this Impl. Probing the handle with a
  // zero timeout tells the two cases apart - WAIT_OBJECT_0 means the owned thread has
  // finished, so it cannot be the calling thread and waiting, closing and deleting it
  // is safe; WAIT_TIMEOUT means the owned thread is still running, and since a live
  // thread id is unique within the process it must be the calling thread.
  // (WAIT_FAILED also keeps the leaking path: without a usable handle a self-join
  // cannot be ruled out, and leaking is the safe direction.)
  static bool isCallingThread(const Impl* self) {
    if (self->id == 0 || self->id != GetCurrentThreadId()) {
      return false;
    }
    if (self->handle == nullptr) {
      return true;  // no handle to probe - keep the conservative behavior.
    }
    return WaitForSingleObject(self->handle, 0) != WAIT_OBJECT_0;
  }

  static void release(Impl*& impl) {
    if (impl == nullptr) {
      return;
    }
    Impl* const self = impl;
    impl = nullptr;  // the Thread owns nothing from here on, whatever happens below.
    // An id match on a completed thread is id reuse, not a self-join, so this has to
    // be decided before the handle is closed below.
    const bool isSelf = isCallingThread(self);
    if (self->handle != nullptr) {
      if (!isSelf) {
        WaitForSingleObject(self->handle, INFINITE);
      }
      CloseHandle(self->handle);
      self->handle = nullptr;
    }
    if (isSelf) {
      // marl::warn() rather than MARL_WARN(): this is a real (if deliberate) leak
      // and it must be reported in release builds too.
      marl::warn(
          "WARNING: marl::Thread: joining the calling thread itself is impossible "
          "- detaching it and leaking its state\n");
      return;
    }
    delete self;
  }

  Func func;
  HANDLE handle = nullptr;
  DWORD id = 0;  // thread id of `handle`, used to detect self-joins.
};

Thread::Thread(Affinity&& affinity, Func&& func) {
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  MARL_ASSERT(size > 0,
              "InitializeProcThreadAttributeList() did not give a size");

  auto buffer = Allocator::Default->make_unique_n<uint8_t>(size);
  LPPROC_THREAD_ATTRIBUTE_LIST attributes =
      reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.get());
  CHECK_WIN32(InitializeProcThreadAttributeList(attributes, 1, 0, &size));
  defer(DeleteProcThreadAttributeList(attributes));

  GROUP_AFFINITY groupAffinity = {};

  auto count = affinity.count();
  if (count > 0) {
    groupAffinity.Group = affinity[0].windows.group;
    for (size_t i = 0; i < count; i++) {
      auto core = affinity[i];
      MARL_ASSERT(groupAffinity.Group == core.windows.group,
                  "Cannot create thread that uses multiple affinity groups");
      groupAffinity.Mask |= (1ULL << core.windows.index);
    }
    CHECK_WIN32(UpdateProcThreadAttribute(
        attributes, 0, PROC_THREAD_ATTRIBUTE_GROUP_AFFINITY, &groupAffinity,
        sizeof(groupAffinity), nullptr, nullptr));
  }

  impl = new Impl(std::move(func));
  impl->handle = CreateRemoteThreadEx(GetCurrentProcess(), nullptr, 0, &Impl::run,
                                      impl, 0, attributes, &impl->id);
  if (impl->handle == nullptr) {
    // CreateRemoteThreadEx() failed: nothing will ever run impl->func, so release
    // it and leave the Thread in the default (unjoinable) state.
    auto err = GetLastError();
    delete impl;
    impl = nullptr;
    // Report the failure in *every* build: MARL_FATAL() expands to nothing when
    // MARL_DEBUG_ENABLED is 0, and a Thread that silently never runs its function is
    // much harder to diagnose than one log line.
#if MARL_DEBUG_ENABLED
    MARL_FATAL("CreateRemoteThreadEx() failed with error: %d", (int)err);
#else
    marl::warn("WARNING: marl::Thread: CreateRemoteThreadEx() failed with error: %d\n",
               (int)err);
#endif
  }
}

void Thread::setName(const char* fmt, ...) {
  static auto setThreadDescription =
      reinterpret_cast<HRESULT(WINAPI*)(HANDLE, PCWSTR)>(GetProcAddress(
          GetModuleHandle(TEXT("kernelbase.dll")), "SetThreadDescription"));
  if (setThreadDescription == nullptr) {
    return;
  }

  char name[1024];
  va_list vararg;
  va_start(vararg, fmt);
  auto length = vsnprintf(name, sizeof(name), fmt, vararg);
  va_end(vararg);
  if (length < 0) {
    // Encoding error: the contents of `name` are unspecified.
    name[0] = '\0';
  }

  // Convert the UTF-8 name to UTF-16. mbstowcs() would depend on the C locale
  // (which cannot represent non-ASCII names) and leaves the output buffer in an
  // unspecified state on invalid input, which used to feed uninitialised data to
  // SetThreadDescription().
  DWORD flags = MB_ERR_INVALID_CHARS;
  auto wlength = MultiByteToWideChar(CP_UTF8, flags, name, -1, nullptr, 0);
  if (wlength <= 0) {
    // Not valid UTF-8 (e.g. a Latin-1 encoded name): retry with a lossy
    // conversion so the name is still displayed, with invalid bytes replaced.
    flags = 0;
    wlength = MultiByteToWideChar(CP_UTF8, flags, name, -1, nullptr, 0);
  }

  wchar_t wname[1024];
  if (wlength > 0 &&
      static_cast<size_t>(wlength) <= sizeof(wname) / sizeof(wname[0]) &&
      MultiByteToWideChar(CP_UTF8, flags, name, -1, wname, wlength) == wlength) {
    setThreadDescription(GetCurrentThread(), wname);
  }
  MARL_NAME_THREAD("%s", name);
}

unsigned int Thread::numLogicalCPUs() {
  unsigned int count = 0;
  const auto& groups = getProcessorGroups();
  for (size_t groupIdx = 0; groupIdx < groups.count; groupIdx++) {
    const auto& group = groups.groups[groupIdx];
    count += group.count;
  }
  return count;
}

#else

class Thread::Impl {
 public:
  Impl(Affinity&& affinity, Thread::Func&& f)
      : affinity(std::move(affinity)), func(std::move(f)), thread([this] {
          setAffinity();
          func();
        }) {}

  Affinity affinity;
  Func func;
  std::thread thread;

  // release() joins the thread, frees this Impl and nulls `impl`. It is shared by
  // join(), ~Thread() and operator=() so that no path can delete a std::thread that
  // is still joinable (which calls std::terminate) or free the Impl while the thread
  // is still running.
  //
  // A thread cannot join itself (std::thread would throw
  // resource_deadlock_would_occur): if this Impl's thread is the calling thread, it
  // is detached and the Impl is deliberately leaked instead - freeing it would
  // destroy the Func that the calling thread is still executing. This mirrors the
  // Windows side, which skips the wait for a self-join. Unlike Windows thread ids, a
  // std::thread::id is not recycled while the std::thread that owns it is still
  // joinable here, so an id match cannot be an id-reuse false positive.
  static void release(Impl*& impl) {
    if (impl == nullptr) {
      return;
    }
    Impl* const self = impl;
    impl = nullptr;  // the Thread owns nothing from here on, whatever happens below.
    if (self->thread.get_id() == std::this_thread::get_id()) {
      self->thread.detach();
      // marl::warn() rather than MARL_WARN(): this is a real (if deliberate) leak
      // and it must be reported in release builds too.
      marl::warn(
          "WARNING: marl::Thread: joining the calling thread itself is impossible "
          "- detaching it and leaking its state\n");
      return;
    }
    if (self->thread.joinable()) {
      self->thread.join();
    }
    delete self;
  }

  void setAffinity() {
    auto count = affinity.count();
    if (count == 0) {
      return;
    }

#if defined(__linux__) && !defined(__ANDROID__)
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    for (size_t i = 0; i < count; i++) {
      CPU_SET(affinity[i].pthread.index, &cpuset);
    }
    auto thread = pthread_self();
    pthread_setaffinity_np(thread, sizeof(cpu_set_t), &cpuset);
#elif defined(__FreeBSD__)
    cpuset_t cpuset;
    CPU_ZERO(&cpuset);
    for (size_t i = 0; i < count; i++) {
      CPU_SET(affinity[i].pthread.index, &cpuset);
    }
    auto thread = pthread_self();
    pthread_setaffinity_np(thread, sizeof(cpuset_t), &cpuset);
#else
    MARL_ASSERT(!marl::Thread::Affinity::supported,
                "Attempting to use thread affinity on a unsupported platform");
#endif
  }
};

Thread::Thread(Affinity&& affinity, Func&& func)
    : impl(new Thread::Impl(std::move(affinity), std::move(func))) {}

void Thread::setName(const char* fmt, ...) {
  char name[1024];
  va_list vararg;
  va_start(vararg, fmt);
  vsnprintf(name, sizeof(name), fmt, vararg);
  va_end(vararg);

#if defined(__APPLE__)
  pthread_setname_np(name);
#elif defined(__FreeBSD__)
  pthread_set_name_np(pthread_self(), name);
#elif !defined(__Fuchsia__)
  pthread_setname_np(pthread_self(), name);
#endif

  MARL_NAME_THREAD("%s", name);
}

unsigned int Thread::numLogicalCPUs() {
  return static_cast<unsigned int>(sysconf(_SC_NPROCESSORS_ONLN));
}

#endif  // OS

Thread::~Thread() {
  if (impl != nullptr) {
    // Destroying a Thread that still owns a thread joins it here: freeing the Impl
    // under a running thread would destroy the Func it is executing. This can block
    // until the thread completes. (POSIX semantics: a joinable thread must be joined
    // before it is destroyed; Windows has no such rule, so both platforms now join.)
    MARL_WARN("Thread destroyed without join() - joining it now");
  }
  Impl::release(impl);
}

void Thread::join() {
  MARL_ASSERT(impl != nullptr, "join() called on unjoinable thread");
  Impl::release(impl);
}

Thread::Thread(Thread&& rhs) : impl(rhs.impl) {
  rhs.impl = nullptr;
}

Thread& Thread::operator=(Thread&& rhs) {
  if (this == &rhs) {
    // Self move-assignment must leave the object untouched.
    return *this;
  }
  // Replacing the currently owned thread joins it first (see Impl::release()), so
  // this assignment may block until that thread completes - the same contract as
  // ~Thread().
  Impl::release(impl);
  impl = rhs.impl;
  rhs.impl = nullptr;
  return *this;
}

}  // namespace marl
