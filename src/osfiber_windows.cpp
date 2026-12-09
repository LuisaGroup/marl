#ifdef _WIN32
#include "marl/debug.h"
#include "marl/osfiber_windows.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <Windows.h>
#include <memory>
#include <mutex>
#include <unordered_set>

namespace marl {
namespace {

// Threads that *this* runtime converted into a fiber with ConvertThreadToFiberEx()
// are tracked here, keyed by the fiber pointer that call returned.
//
// A thread may already be a fiber when Scheduler::bind() runs: a GUI/COM
// apartment, another fiber runtime, or a host that called ConvertThreadToFiberEx()
// itself. Such a fiber belongs to the host, so OSFiber only adopts it
// (GetCurrentFiber()) and must never call ConvertFiberToThread() on it -
// ConvertFiberToThread() deletes the current fiber together with its stack, i.e.
// it would tear the host's fiber out from under it on Scheduler::unbind(),
// after which the host's SwitchToFiber()/stack resume reads freed memory.
//
// OSFiber::isFiberFromThread cannot express the difference between "converted by
// this runtime" and "adopted from the host" (its layout is declared in
// osfiber_windows.h, which is owned by another change), so the distinction is
// kept here. The set is only touched on bind()/unbind(), never on a fiber switch,
// and is leaked on purpose so that fiber destruction stays valid during static
// destruction.
std::mutex& convertedFiberMutex() {
  static auto* mutex = new std::mutex();
  return *mutex;
}

std::unordered_set<void*>& convertedFibers() {
  static auto* fibers = new std::unordered_set<void*>();
  return *fibers;
}

// Records that this runtime performed the thread -> fiber conversion of `fiber`.
void addConvertedFiber(void* fiber) {
  std::lock_guard<std::mutex> lock(convertedFiberMutex());
  convertedFibers().insert(fiber);
}

// Returns true (and forgets the entry) if this runtime performed the conversion
// of `fiber`, i.e. if it is this runtime's job to convert the thread back.
bool takeConvertedFiber(void* fiber) {
  std::lock_guard<std::mutex> lock(convertedFiberMutex());
  return convertedFibers().erase(fiber) != 0;
}

}  // namespace

OSFiber::~OSFiber() {
  if (fiber == nullptr) {
    return;
  }
  if (isFiberFromThread) {
    // Only revert a conversion that this runtime performed. An adopted host
    // fiber must be left alone (see the comment above).
    if (takeConvertedFiber(fiber)) {
      if (!ConvertFiberToThread()) {
        MARL_ASSERT(false, "ConvertFiberToThread() failed with error 0x%x",
                    int(GetLastError()));
      }
    }
  } else if (fiber != GetCurrentFiber()) {
    DeleteFiber(fiber);
  } else {
    // DeleteFiber() on the currently running fiber destroys the stack this
    // destructor is executing on.
    MARL_ASSERT(false,
                "~OSFiber() must not run on the fiber it is destroying");
  }
}

Allocator::unique_ptr<OSFiber> OSFiber::createFiberFromCurrentThread(
    Allocator* allocator) {
  auto out = allocator->make_unique<OSFiber>();
  out->isFiberFromThread = true;
  if (IsThreadAFiber()) {
    // The thread is already a fiber: ConvertThreadToFiberEx() cannot be called
    // again (it fails with ERROR_ALREADY_FIBER), so adopt the fiber that is
    // already running. Note that an adopted fiber keeps the FIBER_FLAG_FLOAT_SWITCH
    // setting it was created with; marl cannot change that.
    out->fiber = GetCurrentFiber();
    MARL_ASSERT(out->fiber != nullptr,
                "GetCurrentFiber() returned nullptr on a fiber thread");
    return out;
  }
  out->fiber = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
  MARL_ASSERT(out->fiber != nullptr,
              "ConvertThreadToFiberEx() failed with error 0x%x",
              int(GetLastError()));
  if (out->fiber != nullptr) {
    // Remember that it was this runtime that converted the thread, so that the
    // destructor knows it may convert it back.
    addConvertedFiber(out->fiber);
  }
  return out;
}

Allocator::unique_ptr<OSFiber> OSFiber::createFiber(
    Allocator* allocator,
    size_t stackSize,
    const marl::function<void()>& func) {
  auto out = allocator->make_unique<OSFiber>();
  // stackSize is rounded up to the system's allocation granularity (typically
  // 64 KB).
  // Only commit a small part of the stack up-front and let Windows commit the
  // rest on demand (using the stack guard page) as the fiber actually uses it.
  // Committing stackSize up-front would commit (nearly) the whole stack for
  // every fiber, even when it only ever uses a few pages.
  constexpr size_t maxCommitSize = 64 * 1024;
  auto commitSize = stackSize < maxCommitSize ? stackSize : maxCommitSize;
  out->fiber = CreateFiberEx(commitSize, stackSize, FIBER_FLAG_FLOAT_SWITCH,
                             &OSFiber::run, out.get());
  out->target = func;
  MARL_ASSERT(out->fiber != nullptr, "CreateFiberEx() failed with error 0x%x",
              int(GetLastError()));
  return out;
}

void OSFiber::switchTo(OSFiber* to) {
  // A fiber whose creation failed has no switch target: fail closed instead of
  // calling SwitchToFiber() with a null pointer.
  MARL_ASSERT(to != nullptr && to->fiber != nullptr,
              "SwitchToFiber() called with a null fiber");
  if (to == nullptr || to->fiber == nullptr) {
    return;
  }
  SwitchToFiber(to->fiber);
}

void __stdcall OSFiber::run(void* self) {
  marl::function<void()> func;
  marl::swap(func, reinterpret_cast<OSFiber*>(self)->target);
  func();
}
}  // namespace marl
#endif
