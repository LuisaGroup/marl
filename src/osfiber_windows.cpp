#ifdef _WIN32
#include "marl/debug.h"
#include "marl/osfiber_windows.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <Windows.h>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace marl {
namespace {

// Ownership of *thread fibers* - the fiber that is currently running on a thread,
// as opposed to a fiber created with CreateFiberEx() - is tracked here, keyed by
// the fiber pointer.
//
// Why adoption exists: a thread may already be a fiber when Scheduler::bind()
// runs (a GUI/COM apartment, another fiber runtime, or a host that called
// ConvertThreadToFiberEx() itself). ConvertThreadToFiberEx() then fails with
// ERROR_ALREADY_FIBER, so createFiberFromCurrentThread() adopts the running fiber
// (GetCurrentFiber()) instead. Such a fiber belongs to the host: converting it back
// with ConvertFiberToThread() deletes the current fiber together with its stack and
// would tear the host's fiber out from under it.
//
// Why ownership is reference counted: ConvertFiberToThread() may only run once
// nobody is using the fiber any more, and there can be more than one OSFiber
// holding the same thread fiber pointer - e.g. a thread that was converted by this
// runtime and then handed to a second createFiberFromCurrentThread() call, which
// adopts the fiber the first call created. With a plain set of converted pointers,
// the destruction of *any* of those OSFiber objects would convert the thread while
// the other one is still switching to and from the fiber, i.e. it would resume a
// deleted stack. Every owner therefore holds a reference; the last one out converts.
//
// Ownership rules:
//   * thread is not a fiber  -> convert it, become an owner (reference count 1).
//   * thread is a fiber that this runtime converted earlier -> adopt it and take an
//     additional reference (it is already owned here).
//   * thread is a fiber that is not owned here -> adopt it without taking a
//     reference; this runtime has no business converting it back.
//   * ~OSFiber() drops its reference and converts the thread only if it was the
//     last owner *and* it runs on the thread whose fiber it is.
//
// Record lifetimes (the map value is the owner count; 0 means "converted, but not
// yet converted back"):
//   * count > 0: the fiber is in use by that many OSFiber objects.
//   * count == 0: nobody uses the fiber any more, but the conversion is still
//     outstanding. There are two ways to get here:
//       - the last owner could not convert, because it was destroyed on a thread
//         that does not own the fiber (ConvertFiberToThread() only ever converts
//         the *calling* thread's fiber), or the conversion failed;
//       - the conversion succeeded, in which case the record is erased right away.
//     A zero-count record is kept on purpose: dropping it would lose the fact that
//     this runtime converted the thread, and the thread would stay a fiber forever
//     with nobody owning the responsibility to convert it back. A later
//     createFiberFromCurrentThread() on the owning thread adopts the fiber, takes
//     ownership of the zero-count record, and converts (and erases) it when that
//     last owner goes away.
//   * The record is only erased after ConvertFiberToThread() reported success.
//
// A zero-count record assumes that nobody else converted the thread back in the
// meantime: if the host called ConvertFiberToThread() itself *and* Windows later
// reused the same fiber-data address for a new conversion, a subsequent adoption on
// this thread would mistake the new fiber for the leftover one. That would require
// the host to revert a fiber this runtime converted (which the host must not do -
// marl is switching to and from it), so it is documented rather than defended
// against; there is no Win32 API to ask whether a fiber-data pointer is still live.
//
// Can the scheduler create overlapping owners at all? In the current tree, no:
// Fiber::createFromCurrentThread() is only called from Worker::start(), a thread can
// only have one live worker (Scheduler::bind() rejects a second binding on the same
// thread - "Scheduler already bound" - and multi-threaded workers never call
// bind()), and each worker destroys its main fiber on its own thread (the
// multi-threaded worker at the end of its thread body, the single-threaded one from
// Scheduler::unbind()). The reference count and the zero-count records cover what
// the scheduler does not guarantee: direct OSFiber use, destruction on a foreign
// thread, and release builds where Scheduler::bind()'s "already bound" assertion is
// compiled out.
//
// The map is only touched on bind()/unbind(), never on a fiber switch, and it is
// leaked on purpose so that fiber destruction stays valid during static destruction.
std::mutex& fiberOwnersMutex() {
  static auto* mutex = new std::mutex();
  return *mutex;
}

std::unordered_map<void*, size_t>& fiberOwners() {
  static auto* owners = new std::unordered_map<void*, size_t>();
  return *owners;
}

// Registers a fiber that this runtime just converted. Returns the new owner count.
size_t addFiberOwner(void* fiber) {
  std::lock_guard<std::mutex> lock(fiberOwnersMutex());
  auto& owners = fiberOwners()[fiber];
  if (owners == 0) {
    // A fresh conversion - or a leftover zero-count record for the same address
    // (the allocator reused the fiber data of a thread that was already converted
    // back, or of one whose conversion is still pending); either way this runtime
    // is now the owner.
    owners = 1;
  } else {
    // Only reachable if an OSFiber for this thread was leaked; the caller asserts.
    ++owners;
  }
  return owners;
}

// Takes an additional reference, but only if this runtime already owns `fiber`
// (count > 0) or still owes a conversion for it (count == 0).
void retainFiberOwnerIfOwned(void* fiber) {
  std::lock_guard<std::mutex> lock(fiberOwnersMutex());
  auto it = fiberOwners().find(fiber);
  if (it != fiberOwners().end()) {
    ++it->second;
  }
}

enum class FiberRef {
  NotOwned,    // a fiber owned by the host: leave it alone
  StillOwned,  // other OSFiber objects still use it
  ConvertNow,  // last owner, running on the thread that owns the fiber: convert
  Deferred,    // last owner, but not on that thread: keeps the record for later
};

// Drops one reference and reports what the caller has to do. The record is *not*
// erased here - the caller erases it once the conversion actually succeeded.
FiberRef releaseFiberOwner(void* fiber, bool isCurrentFiber) {
  std::lock_guard<std::mutex> lock(fiberOwnersMutex());
  auto it = fiberOwners().find(fiber);
  if (it == fiberOwners().end()) {
    return FiberRef::NotOwned;
  }
  if (it->second > 0) {
    --it->second;
  }
  if (it->second > 0) {
    return FiberRef::StillOwned;
  }
  // Last owner. ConvertFiberToThread() converts the fiber of the *calling* thread,
  // so it can only run where the fiber belongs.
  return isCurrentFiber ? FiberRef::ConvertNow : FiberRef::Deferred;
}

// Erases the record after the thread was converted back.
void forgetFiberOwner(void* fiber) {
  std::lock_guard<std::mutex> lock(fiberOwnersMutex());
  fiberOwners().erase(fiber);
}

}  // namespace

OSFiber::~OSFiber() {
  if (fiber == nullptr) {
    // Fiber creation failed (see createFiber()/createFiberFromCurrentThread()).
    return;
  }
  if (!isFiberFromThread) {
    // A fiber created with CreateFiberEx(). Deleting the fiber that is executing
    // this destructor would destroy the stack we are running on, so that is never
    // done - the fiber is leaked instead, which is the only safe option here.
    if (fiber == GetCurrentFiber()) {
      MARL_ASSERT(false,
                  "~OSFiber() must not delete the fiber that is executing it");
      return;
    }
    DeleteFiber(fiber);
    return;
  }
  switch (releaseFiberOwner(fiber, GetCurrentFiber() == fiber)) {
    case FiberRef::NotOwned:
      // The host created this fiber; this runtime only ever adopted it.
      break;
    case FiberRef::StillOwned:
      // Another OSFiber object is still using the fiber: converting the thread now
      // would delete the fiber under it.
      break;
    case FiberRef::ConvertNow:
      if (ConvertFiberToThread()) {
        // The thread is a plain thread again: nothing left to remember.
        forgetFiberOwner(fiber);
      } else {
        // Keep the zero-count record: the conversion is still outstanding, and a
        // later adoption on this thread retries it (see the comment above).
        MARL_WARN("ConvertFiberToThread() failed with error 0x%x; keeping the "
                  "ownership record for a later retry",
                  int(GetLastError()));
      }
      break;
    case FiberRef::Deferred:
      // This OSFiber was destroyed on a thread that does not own the fiber, so the
      // conversion cannot happen here. Keep the zero-count record so that a later
      // adoption on the owning thread can take ownership and convert the thread.
      MARL_WARN("~OSFiber() ran on a thread that does not own its fiber; keeping "
                "the ownership record for a later conversion");
      break;
  }
}

Allocator::unique_ptr<OSFiber> OSFiber::createFiberFromCurrentThread(
    Allocator* allocator) {
  auto out = allocator->make_unique<OSFiber>();
  out->isFiberFromThread = true;
  if (IsThreadAFiber()) {
    // The thread is already a fiber: ConvertThreadToFiberEx() cannot be called
    // again (it fails with ERROR_ALREADY_FIBER), so adopt the fiber that is
    // already running. If this runtime converted the thread - now or earlier, even
    // if the record is waiting at owner count 0 - the fiber is already owned here
    // and this OSFiber becomes an owner; a host fiber is adopted without taking
    // ownership, so it is never converted back.
    // Note that an adopted fiber keeps the FIBER_FLAG_FLOAT_SWITCH setting it was
    // created with; marl cannot change that.
    out->fiber = GetCurrentFiber();
    MARL_ASSERT(out->fiber != nullptr,
                "GetCurrentFiber() returned nullptr on a fiber thread");
    if (out->fiber != nullptr) {
      retainFiberOwnerIfOwned(out->fiber);
    }
    return out;
  }
  out->fiber = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
  MARL_ASSERT(out->fiber != nullptr,
              "ConvertThreadToFiberEx() failed with error 0x%x",
              int(GetLastError()));
  if (out->fiber != nullptr) {
    // This runtime converted the thread, so it is also the one that has to convert
    // it back - once the last owner is gone.
    const auto owners = addFiberOwner(out->fiber);
    // ConvertThreadToFiberEx() only succeeds on a thread that is not a fiber, so no
    // other OSFiber can be using this thread's fiber. A higher count means an
    // OSFiber for this thread was leaked (which also leaks the whole thread fiber).
    MARL_ASSERT(owners == 1, "thread fiber %p already has %d owners", out->fiber,
                int(owners));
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
  if (to == nullptr || to->fiber == nullptr) {
    MARL_ASSERT(false, "SwitchToFiber() called with a null fiber");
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
