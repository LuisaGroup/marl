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

// The Trace API produces a trace event file that can be consumed with Chrome's
// about:tracing viewer.
// Documentation can be found at:
//   https://www.chromium.org/developers/how-tos/trace-event-profiling-tool
//   https://docs.google.com/document/d/1CvAClvFfyA5R-PhYUmn5OOQtYMH4h6I0nSsKchNAySU/edit

#include "marl/trace.h"

#include "marl/defer.h"
#include "marl/scheduler.h"
#include "marl/thread.h"

#if MARL_TRACE_ENABLED

#include <atomic>
#include <cstdlib>  // std::atexit
#include <fstream>

namespace {

// isTraceWriter is true on the trace writer thread only. The writer thread calls
// Thread::setName(), which expands to MARL_NAME_THREAD() -> Trace::get(); letting
// that re-enter get() would make the writer block on the get() initialisation
// guard (or, worse, reach the post-shutdown branch below and join itself), so
// the writer is excluded from tracing up front.
static thread_local bool isTraceWriter = false;

// Chrome traces can choke or error on very large trace files.
// Limit the number of events created to this number.
static constexpr int MaxEvents = 100000;

uint64_t threadFiberID(uint32_t threadID, uint32_t fiberID) {
  return static_cast<uint64_t>(threadID) * 31 + static_cast<uint64_t>(fiberID);
}

}  // anonymous namespace

#if defined(MARL_TRACE_TEST_HOOKS)
// Test-only interleaving hooks (see .kimix_cache/review/marl_misc/
// p_trace_forced_race.cpp). They make the shutdown/construction interleaving
// deterministic instead of timing dependent. They are *only* compiled in when
// MARL_TRACE_TEST_HOOKS is defined, which never happens in a normal build.
extern "C" {
void (*marl_trace_test_constructed_hook)(void) = nullptr;
void (*marl_trace_test_atexit_hook)(void) = nullptr;
}
#define MARL_TRACE_TEST_HOOK(hook) \
  do {                             \
    if (hook) {                    \
      hook();                      \
    }                              \
  } while (false)
#else
#define MARL_TRACE_TEST_HOOK(hook) \
  do {                             \
  } while (false)
#endif

namespace marl {

std::atomic<Trace*> Trace::instance = {nullptr};
std::atomic<bool> Trace::shutdownRequested = {false};

Trace* Trace::get() {
  // The trace writer thread must never trace itself: Thread::setName() inside
  // the writer would otherwise re-enter this function (see isTraceWriter).
  if (isTraceWriter) {
    return nullptr;
  }

  // Once shutdown has begun, never hand out (and never re-create) an instance:
  // a caller that arrives during/after process shutdown must see nullptr so
  // that all the MARL_* macros become no-ops instead of touching a torn-down
  // writer.
  if (shutdownRequested.load(std::memory_order_acquire)) {
    return nullptr;
  }

  // The Trace is intentionally heap allocated and *never destroyed*, instead of
  // being a function-local static: the MARL_NAME_THREAD() / MARL_*_EVENT()
  // macros are called by worker threads (Thread::setName()) and by the trace
  // writer thread itself, so a caller can race with composition and with
  // shutdown. A function-local static would either re-enter an already
  // destroyed object or be re-initialised after its destruction (both UB, both
  // observed as heap corruption / access violations at process exit). The magic
  // static below is initialised exactly once and never re-initialised, because
  // the early return above rejects every call once shutdown has started.
  //
  // The constructor spawns the writer thread, so the pointer is published with
  // release ordering: shutdownAtExit() acquires it.
  static Trace* const trace = [] {
    auto newTrace = new Trace();
    // Test hook: runs *before* the instance is published, i.e. while
    // shutdownAtExit() would still observe a null instance.
    MARL_TRACE_TEST_HOOK(marl_trace_test_constructed_hook);
    instance.store(newTrace, std::memory_order_release);
    return newTrace;
  }();

  // Re-check: shutdown may have started while this Trace was being constructed,
  // in which case it either saw the instance published above (and shut it down),
  // or it did not, and this construction lost the race. Shut the writer down
  // here in that case -- it must not outlive the process into CRT teardown.
  // shutdown() is idempotent and blocking, so both orders are safe and no caller
  // of this function can return while the writer thread is still running.
  if (shutdownRequested.load(std::memory_order_acquire)) {
    trace->shutdown();
    return nullptr;
  }
  return trace;
}

Trace::Trace() {
  std::atexit(&Trace::shutdownAtExit);
  nameThread("main");
  thread = std::thread([&] {
    isTraceWriter = true;  // must precede Thread::setName() (see get())
    Thread::setName("Trace worker");

    auto out = std::fstream("chrome.trace", std::ios_base::out);

    out << "[" << std::endl;
    defer(out << std::endl << "]" << std::endl);

    auto first = true;
    for (int i = 0; i < MaxEvents; i++) {
      auto event = take();
      if (event->type() == Event::Type::Shutdown) {
        return;
      }
      if (!first) {
        out << "," << std::endl;
      };
      first = false;
      out << "{" << std::endl;
      event->write(out);
      out << "}";
    }

    stopped = true;

    while (take()->type() != Event::Type::Shutdown) {
    }
  });
}

Trace::~Trace() {
  // Not reached for the process-wide instance (it is leaked on purpose, see
  // shutdownAtExit()). Kept so that a Trace that is not owned by Trace::get()
  // still stops and joins its writer thread.
  shutdown();
}

void Trace::shutdown() {
  // std::call_once: exactly one caller performs the shutdown, and every other
  // caller *blocks until it is complete*. The blocking part matters: the atexit
  // handler and a Trace construction that lost the race may both end up here,
  // and neither of them may return (and let the CRT tear down) while the writer
  // thread is still running.
  //
  // Invariant: this is never called *on* the writer thread. Trace::get() returns
  // nullptr for it (isTraceWriter), so the writer never holds a Trace pointer,
  // and joining it from itself would deadlock (or throw).
  std::call_once(shutdownOnce, [this] {
    // Stop accepting events first: producers check `stopped` on entry, so the
    // window in which a late producer can enqueue into a queue that nobody
    // drains any more is as small as possible (the event would be leaked, not
    // corrupted -- the queue outlives the writer because the Trace shell is
    // never freed).
    stopped.store(true);
    // put() does not check `stopped`: the Shutdown event must always be queued
    // so that the writer flushes the file and returns.
    put(new Shutdown());
    if (thread.joinable()) {
      thread.join();
    }
  });
}

void Trace::shutdownAtExit() {
  // Runs from std::atexit(), i.e. after main() has returned and therefore after
  // the Scheduler has joined its worker threads.

  // Publish the shutdown *before* loading the instance: a Trace construction
  // that is in flight either publishes itself before the load below (and is shut
  // down here) or observes shutdownRequested afterwards and shuts itself down in
  // Trace::get(). Either way the writer thread is joined before the CRT starts
  // tearing down.
  shutdownRequested.store(true, std::memory_order_release);

  auto trace = instance.load(std::memory_order_acquire);
  // Test hook: runs *after* shutdownRequested has been published and the
  // instance has been loaded, so a test can hold the exiting thread here while
  // a construction that lost the race shuts its own writer down.
  MARL_TRACE_TEST_HOOK(marl_trace_test_atexit_hook);
  if (trace != nullptr) {
    trace->shutdown();  // queue Shutdown, flush() and join the writer thread
  }

  // The Trace shell is deliberately leaked: deleting it here would be a
  // use-after-free for any thread that obtained the pointer from Trace::get()
  // before shutdownRequested was set and is still touching its members. Its
  // remaining queued events (and the std::thread handle, which is already
  // joined) are leaked with it, at process exit, on purpose.
}

void Trace::nameThread(const char* fmt, ...) {
  if (stopped) {
    return;
  }
  auto event = new NameThreadEvent();

  va_list vararg;
  va_start(vararg, fmt);
  vsnprintf(event->name, Trace::MaxEventNameLength, fmt, vararg);
  va_end(vararg);

  put(event);
}

void Trace::beginEvent(const char* fmt, ...) {
  if (stopped) {
    return;
  }
  auto event = new BeginEvent();

  va_list vararg;
  va_start(vararg, fmt);
  vsnprintf(event->name, Trace::MaxEventNameLength, fmt, vararg);
  va_end(vararg);

  event->timestamp = timestamp();
  put(event);
}

void Trace::endEvent() {
  if (stopped) {
    return;
  }
  auto event = new EndEvent();
  event->timestamp = timestamp();
  put(event);
}

void Trace::beginAsyncEvent(uint32_t id, const char* fmt, ...) {
  if (stopped) {
    return;
  }
  auto event = new AsyncStartEvent();

  va_list vararg;
  va_start(vararg, fmt);
  vsnprintf(event->name, Trace::MaxEventNameLength, fmt, vararg);
  va_end(vararg);

  event->timestamp = timestamp();
  event->id = id;
  put(event);
}

void Trace::endAsyncEvent(uint32_t id, const char* fmt, ...) {
  if (stopped) {
    return;
  }
  auto event = new AsyncEndEvent();

  va_list vararg;
  va_start(vararg, fmt);
  vsnprintf(event->name, Trace::MaxEventNameLength, fmt, vararg);
  va_end(vararg);

  event->timestamp = timestamp();
  event->id = id;
  put(event);
}

uint64_t Trace::timestamp() {
  auto now = std::chrono::high_resolution_clock::now();
  auto diff =
      std::chrono::duration_cast<std::chrono::microseconds>(now - createdAt);
  return static_cast<uint64_t>(diff.count());
}

void Trace::put(Event* event) {
  auto idx = eventQueueWriteIdx++ % eventQueues.size();
  auto& queue = eventQueues[idx];
  std::unique_lock<std::mutex> lock(queue.mutex);
  auto notify = queue.data.size() == 0;
  queue.data.push(std::unique_ptr<Event>(event));
  lock.unlock();
  if (notify) {
    queue.condition.notify_one();
  }
}

std::unique_ptr<Trace::Event> Trace::take() {
  auto idx = eventQueueReadIdx++ % eventQueues.size();
  auto& queue = eventQueues[idx];
  std::unique_lock<std::mutex> lock(queue.mutex);
  queue.condition.wait(lock, [&queue] { return queue.data.size() > 0; });
  auto event = std::move(queue.data.front());
  queue.data.pop();
  return event;
}

#define QUOTE(x) "\"" << x << "\""
#define INDENT "  "

Trace::Event::Event()
    : threadID(static_cast<uint32_t>(
          std::hash<std::thread::id>()(std::this_thread::get_id()))) {
  if (auto fiber = Scheduler::Fiber::current()) {
    fiberID = fiber->id;
  }
}

void Trace::Event::write(std::ostream& out) const {
  out << INDENT << QUOTE("name") << ": " << QUOTE(name) << "," << std::endl;
  if (categories != nullptr) {
    out << INDENT << QUOTE("cat") << ": "
        << "\"";
    auto first = true;
    // categories is a null-terminated array of C strings: iterate over the
    // const char* elements and dereference the element to test for the
    // terminator.
    for (auto category = categories; *category != nullptr; ++category) {
      if (!first) {
        out << ",";
      }
      first = false;
      out << *category;
    }
    out << "\"," << std::endl;
  }
  if (fiberID != 0) {
    out << INDENT << QUOTE("args") << ": "
        << "{" << std::endl
        << INDENT << INDENT << QUOTE("fiber") << ": " << fiberID << std::endl
        << INDENT << "}," << std::endl;
  }
  if (threadID != 0) {
    out << INDENT << QUOTE("tid") << ": " << threadFiberID(threadID, fiberID)
        << "," << std::endl;
  }
  out << INDENT << QUOTE("ph") << ": " << QUOTE(static_cast<char>(type()))
      << "," << std::endl
      << INDENT << QUOTE("pid") << ": " << processID << "," << std::endl
      << INDENT << QUOTE("ts") << ": " << timestamp << std::endl;
}

void Trace::NameThreadEvent::write(std::ostream& out) const {
  out << INDENT << QUOTE("name") << ": " << QUOTE("thread_name") << ","
      << std::endl
      << INDENT << QUOTE("ph") << ": " << QUOTE("M") << "," << std::endl
      << INDENT << QUOTE("pid") << ": " << processID << "," << std::endl
      << INDENT << QUOTE("tid") << ": " << threadFiberID(threadID, fiberID)
      << "," << std::endl
      << INDENT << QUOTE("args") << ": {" << QUOTE("name") << ": "
      << QUOTE(name) << "}" << std::endl;
}

void Trace::AsyncEvent::write(std::ostream& out) const {
  out << INDENT << QUOTE("id") << ": " << QUOTE(id) << "," << std::endl
      << INDENT << QUOTE("cat") << ": " << QUOTE("async") << "," << std::endl;
  Event::write(out);
}

}  // namespace marl

#endif  // MARL_TRACE_ENABLED