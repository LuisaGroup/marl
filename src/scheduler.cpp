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

#include "marl/osfiber.h"  // Must come first. See osfiber_ucontext.h.

#include "marl/scheduler.h"

#include "marl/debug.h"
#include "marl/thread.h"
#include "marl/trace.h"

#if defined(_WIN32)
#include <intrin.h>  // __nop()
#endif

// Enable to trace scheduler events.
#define ENABLE_TRACE_EVENTS 0

// Enable to print verbose debug logging.
#define ENABLE_DEBUG_LOGGING 0

#if ENABLE_TRACE_EVENTS
#define TRACE(...) MARL_SCOPED_EVENT(__VA_ARGS__)
#else
#define TRACE(...)
#endif

#if ENABLE_DEBUG_LOGGING
#define DBG_LOG(msg, ...) \
  printf("%.3x " msg "\n", (int)threadID() & 0xfff, __VA_ARGS__)
#else
#define DBG_LOG(msg, ...)
#endif

#define ASSERT_FIBER_STATE(FIBER, STATE)                                   \
  MARL_ASSERT(FIBER->state == STATE,                                       \
              "fiber %d was in state %s, but expected %s", (int)FIBER->id, \
              Fiber::toString(FIBER->state), Fiber::toString(STATE))

namespace {

#if ENABLE_DEBUG_LOGGING
// threadID() returns a uint64_t representing the currently executing thread.
// threadID() is only intended to be used for debugging purposes.
inline uint64_t threadID() {
  auto id = std::this_thread::get_id();
  return std::hash<std::thread::id>()(id);
}
#endif

inline void nop() {
#if defined(_WIN32)
  __nop();
#else
  __asm__ __volatile__("nop");
#endif
}

// spinPause() emits the architecture's spin-wait hint. Unlike nop() it tells the
// processor that this thread is spinning, so it stops speculating deeper, frees
// its issue slots for a sibling SMT thread and saves power.
inline void spinPause() {
#if defined(_MSC_VER)
#if defined(_M_ARM64) || defined(_M_ARM)
  __yield();
#else
  _mm_pause();
#endif
#elif defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
  __asm__ __volatile__("yield");
#else
  nop();
#endif
}

}  // anonymous namespace

namespace marl {

////////////////////////////////////////////////////////////////////////////////
// Scheduler
////////////////////////////////////////////////////////////////////////////////
thread_local Scheduler* Scheduler::bound = nullptr;

// setConfigDefaults() returns a copy of the given config with defaults applied
// and the values clamped to what the Scheduler supports.
Scheduler::Config Scheduler::setConfigDefaults(const Scheduler::Config& cfgIn) {
  Scheduler::Config cfg{cfgIn};
  // workerThreads is a fixed size array of MaxWorkerThreads entries, so the
  // requested worker thread count must be clamped to that (e.g. a >256 core
  // machine with Config::allCores()).
  if (cfg.workerThread.count < 0) {
    cfg.workerThread.count = 0;
  } else if (cfg.workerThread.count > int(MaxWorkerThreads)) {
    cfg.workerThread.count = int(MaxWorkerThreads);
  }
  if (cfg.workerThread.count > 0 && !cfg.workerThread.affinityPolicy) {
    cfg.workerThread.affinityPolicy = marl::Thread::Affinity::Policy::anyOf(
        marl::Thread::Affinity::all(cfg.allocator), cfg.allocator);
  }
  return cfg;
}

Scheduler* Scheduler::get() {
  MSAN_UNPOISON(&bound, sizeof(Scheduler*));
  return bound;
}

void Scheduler::setBound(Scheduler* scheduler) {
    bound = scheduler;
}

void Scheduler::bind() {
  MARL_ASSERT(get() == nullptr, "Scheduler already bound");
  setBound(this);
  {
    marl::lock lock(singleThreadedWorkers.mutex);
    auto worker = cfg.allocator->make_unique<Worker>(
        this, Worker::Mode::SingleThreaded, -1);
    worker->start();
    auto tid = std::this_thread::get_id();
    singleThreadedWorkers.byTid.emplace(tid, std::move(worker));
  }
}

void Scheduler::unbind() {
  MARL_ASSERT(get() != nullptr, "No scheduler bound");
  auto worker = Worker::getCurrent();
  worker->stop();
  {
    marl::lock lock(get()->singleThreadedWorkers.mutex);
    auto tid = std::this_thread::get_id();
    // auto it = get()->singleThreadedWorkers.byTid.find(tid);
    // MARL_ASSERT(it != get()->singleThreadedWorkers.byTid.end(),
    //            "singleThreadedWorker not found");
    // MARL_ASSERT(it->second.get() == worker, "worker is not bound?");
    
    // CHERRY-PICKED FROM: 40ce132, Cache workers in variable to speedup access
    auto& workers = get()->singleThreadedWorkers.byTid;
    auto it = workers.find(tid);
    MARL_ASSERT(it != workers.end(), "singleThreadedWorker not found");
    MARL_ASSERT(it->second.get() == worker, "worker is not bound?");
    workers.erase(it);
    if (workers.empty()) { 
    // CHERRY-PICKED END

    // get()->singleThreadedWorkers.byTid.erase(it);
    // if (get()->singleThreadedWorkers.byTid.empty()) {
      
      get()->singleThreadedWorkers.unbind.notify_one();
    }
  }
  setBound(nullptr);
}

Scheduler::Scheduler(const Config& config)
    : cfg(setConfigDefaults(config)),
      workerThreads{},
      singleThreadedWorkers(config.allocator) {
  for (size_t i = 0; i < spinningWorkers.size(); i++) {
    // SpinningWorkerSlot's default member initializer already clears each slot;
    // this is kept explicit so that a change to that initializer cannot leave a
    // stale spin hint behind.
    spinningWorkers[i].value.store(-1, std::memory_order_relaxed);
  }
  for (int i = 0; i < cfg.workerThread.count; i++) {
    workerThreads[i] =
        cfg.allocator->create<Worker>(this, Worker::Mode::MultiThreaded, i);
  }
  for (int i = 0; i < cfg.workerThread.count; i++) {
    workerThreads[i]->start();
  }
}

Scheduler::~Scheduler() {
  {
    // Wait until all the single threaded workers have been unbound.
    marl::lock lock(singleThreadedWorkers.mutex);
    lock.wait(singleThreadedWorkers.unbind,
              [this]() MARL_REQUIRES(singleThreadedWorkers.mutex) {
                return singleThreadedWorkers.byTid.empty();
              });
  }

  // Release all worker threads.
  // This will wait for all in-flight tasks to complete before returning.
  // Shut down in two phases: first ask *all* the workers to finish, then join
  // them all. Stopping the workers one-by-one would let the workers that are
  // still running enqueue() tasks onto a worker that has already exited
  // (enqueue() routes tasks over all the workers), silently dropping those
  // tasks - and deadlocking any fiber that waits for one of them.
  for (int i = cfg.workerThread.count - 1; i >= 0; i--) {
    workerThreads[i]->signalShutdown();
  }
  for (int i = cfg.workerThread.count - 1; i >= 0; i--) {
    workerThreads[i]->join();
  }
  for (int i = cfg.workerThread.count - 1; i >= 0; i--) {
    cfg.allocator->destroy(workerThreads[i]);
  }
}

void Scheduler::enqueue(Task&& task) {
  if (task.is(Task::Flags::SameThread)) {
    Worker::getCurrent()->enqueue(std::move(task));
    return;
  }
  if (cfg.workerThread.count > 0) {
    // Number of consecutive attempts that failed to place the task on any
    // worker. Used to back off (see the end of the loop) instead of hammering
    // the same contended cache lines and worker mutexes.
    unsigned int failedAttempts = 0;
    while (true) {
      // Prioritize workers that have recently started spinning.
      // The cursor is a pure round-robin hint, hence the relaxed orderings: it
      // orders no other memory.
      auto i = (nextSpinningWorkerIdx.fetch_sub(1, std::memory_order_relaxed) -
                1) %
               spinningWorkers.size();
      auto& hint = spinningWorkers[i].value;
      // Read the hint with a plain load first: the common case for coarse tasks
      // is that no worker is spinning, and then enqueue() must not take
      // exclusive ownership of this cache line just to store -1 back into it.
      // The compare-exchange preserves the "at most one enqueue() consumes the
      // hint" semantics of the exchange() this replaces.
      int spinning = hint.load(std::memory_order_relaxed);
      if (spinning >= 0 &&
          !hint.compare_exchange_strong(spinning, -1,
                                        std::memory_order_relaxed,
                                        std::memory_order_relaxed)) {
        // Another enqueue() took (or replaced) the hint first.
        spinning = -1;
      }

      unsigned int idx;
      if (spinning < 0) {
        // If a spinning worker couldn't be found, round-robin the
        // workers.
        idx = nextEnqueueIndex.fetch_add(1, std::memory_order_relaxed) %
              static_cast<unsigned int>(cfg.workerThread.count);
      } else {
        // onBeginSpinning() only ever publishes multi-threaded worker ids, so
        // the hint is in [0, workerThread.count).
        idx = static_cast<unsigned int>(spinning);
      }

      auto worker = workerThreads[idx];
      if (worker->isShuttingDown()) {
        // The worker has been asked to finish (see ~Scheduler()) and may already
        // have drained its queue and exited, so it must not be given new work.
        // Hand the task to the currently running worker instead: a worker keeps
        // draining its own queue until it exits.
        if (auto current = Worker::getCurrent()) {
          current->enqueue(std::move(task));
          return;
        }
        // No worker is bound to this thread - enqueue onto the worker anyway
        // (the worker will run the task if it has not exited yet).
        worker->enqueue(std::move(task));
        return;
      }
      if (worker->tryEnqueue(std::move(task))) {
        return;
      }
      // The chosen worker was busy enqueuing on another thread (or is shutting
      // down, which is re-checked above on the next round), so try again. Back
      // off first: retrying immediately only re-runs the same atomic RMWs and
      // try_lock()es against the thread that is currently holding the worker
      // lock. This delays the retry but does not change which worker the task is
      // routed to, nor the shutdown handling above.
      if (++failedAttempts > 4) {
        if (failedAttempts < 64) {
          spinPause();
        } else {
          // Contended for a long time: let the thread that holds the worker
          // lock run before trying again.
          std::this_thread::yield();
        }
      }
    }
  } else {
    if (auto worker = Worker::getCurrent()) {
      worker->enqueue(std::move(task));
    } else {
      MARL_FATAL(
          "singleThreadedWorker not found. Did you forget to call "
          "marl::Scheduler::bind()?");
    }
  }
}

const Scheduler::Config& Scheduler::config() const {
  return cfg;
}

bool Scheduler::stealWork(Worker* thief, uint64_t from, Task& out) {
  if (cfg.workerThread.count > 0) {
    auto thread = workerThreads[from % cfg.workerThread.count];
    if (thread != thief) {
      if (thread->steal(out)) {
        return true;
      }
    }
  }
  return false;
}

void Scheduler::onBeginSpinning(int workerId) {
  // See Scheduler::enqueue(): both the cursor and the slot are write-only hints
  // for the enqueue path, so relaxed orderings are sufficient.
  auto idx = nextSpinningWorkerIdx.fetch_add(1, std::memory_order_relaxed) %
             spinningWorkers.size();
  spinningWorkers[idx].value.store(workerId, std::memory_order_relaxed);
}

////////////////////////////////////////////////////////////////////////////////
// Scheduler::Config
////////////////////////////////////////////////////////////////////////////////
Scheduler::Config Scheduler::Config::allCores() {
  return Config().setWorkerThreadCount(Thread::numLogicalCPUs());
}

////////////////////////////////////////////////////////////////////////////////
// Scheduler::Fiber
////////////////////////////////////////////////////////////////////////////////
Scheduler::Fiber::Fiber(Allocator::unique_ptr<OSFiber>&& impl, uint32_t id)
    : id(id), impl(std::move(impl)), worker(Worker::getCurrent()) {
  MARL_ASSERT(worker != nullptr, "No Scheduler::Worker bound");
#ifdef SKR_PROFILE_ENABLE
  // Note: the fiber `id` (not the OSFiber address) is used so that the profile
  // name is stable across a worker's fiber recycling and unique per thread.
  name = skr::format(u8"fiber {}", (uint64_t)id);
#endif
}

Scheduler::Fiber* Scheduler::Fiber::current() {
  auto worker = Worker::getCurrent();
  return worker != nullptr ? worker->getCurrentFiber() : nullptr;
}

bool Scheduler::Fiber::notify() {
  return worker->enqueue(this);
}

void Scheduler::Fiber::wait(marl::lock& lock, const Predicate& pred) {
  MARL_ASSERT(worker == Worker::getCurrent(),
              "Scheduler::Fiber::wait() must only be called on the currently "
              "executing fiber");
  worker->wait(lock, nullptr, pred);
}

void Scheduler::Fiber::switchTo(Fiber* to) {
  MARL_ASSERT(worker == Worker::getCurrent(),
              "Scheduler::Fiber::switchTo() must only be called on the "
              "currently executing fiber");
  if (to != this) {
#ifdef SKR_PROFILE_ENABLE
    // Leave the current fiber (this). Note that after impl->switchTo() returns,
    // execution continues in the fiber that was switched *to*, so the code below
    // the switch must use this->id / this->name: `to` belongs to the suspended
    // frame and describes the fiber that was resumed earlier on this stack.
    if (id) SkrFiberLeave;
#endif
    impl->switchTo(to->impl.get());
#ifdef SKR_PROFILE_ENABLE
    // We are back: re-enter the fiber that resumes here (this), not `to`.
    if (id) SkrFiberEnter(name.c_str());
#endif
  }
}

Allocator::unique_ptr<Scheduler::Fiber> Scheduler::Fiber::create(
    Allocator* allocator,
    uint32_t id,
    size_t stackSize,
    const marl::function<void()>& func) {
  return allocator->make_unique<Fiber>(
      OSFiber::createFiber(allocator, stackSize, func), id);
}

Allocator::unique_ptr<Scheduler::Fiber>
Scheduler::Fiber::createFromCurrentThread(Allocator* allocator, uint32_t id) {
  return allocator->make_unique<Fiber>(
      OSFiber::createFiberFromCurrentThread(allocator), id);
}

const char* Scheduler::Fiber::toString(State state) {
  switch (state) {
    case State::Idle:
      return "Idle";
    case State::Yielded:
      return "Yielded";
    case State::Queued:
      return "Queued";
    case State::Running:
      return "Running";
    case State::Waiting:
      return "Waiting";
  }
  MARL_ASSERT(false, "bad fiber state");
  return "<unknown>";
}

////////////////////////////////////////////////////////////////////////////////
// Scheduler::WaitingFibers
////////////////////////////////////////////////////////////////////////////////
Scheduler::WaitingFibers::WaitingFibers(Allocator* allocator)
    : timeouts(allocator), fibers(allocator) {}

Scheduler::WaitingFibers::operator bool() const {
  return !fibers.empty();
}

Scheduler::Fiber* Scheduler::WaitingFibers::take(const TimePoint& timeout) {
  if (!*this) {
    return nullptr;
  }
  auto it = timeouts.begin();
  if (timeout < it->timepoint) {
    return nullptr;
  }
  auto fiber = it->fiber;
  timeouts.erase(it);
  auto deleted = fibers.erase(fiber) != 0;
  (void)deleted;
  MARL_ASSERT(deleted, "WaitingFibers::take() maps out of sync");
  return fiber;
}

Scheduler::TimePoint Scheduler::WaitingFibers::next() const {
  MARL_ASSERT(*this,
              "WaitingFibers::next() called when there' no waiting fibers");
  return timeouts.begin()->timepoint;
}

void Scheduler::WaitingFibers::add(const TimePoint& timeout, Fiber* fiber) {
  timeouts.emplace(Timeout{timeout, fiber});
  bool added = fibers.emplace(fiber, timeout).second;
  (void)added;
  MARL_ASSERT(added, "WaitingFibers::add() fiber already waiting");
}

void Scheduler::WaitingFibers::erase(Fiber* fiber) {
  auto it = fibers.find(fiber);
  if (it != fibers.end()) {
    auto timeout = it->second;
    auto erased = timeouts.erase(Timeout{timeout, fiber}) != 0;
    (void)erased;
    MARL_ASSERT(erased, "WaitingFibers::erase() maps out of sync");
    fibers.erase(it);
  }
}

bool Scheduler::WaitingFibers::contains(Fiber* fiber) const {
  return fibers.count(fiber) != 0;
}

bool Scheduler::WaitingFibers::Timeout::operator<(const Timeout& o) const {
  if (timepoint != o.timepoint) {
    return timepoint < o.timepoint;
  }
  return fiber < o.fiber;
}

////////////////////////////////////////////////////////////////////////////////
// Scheduler::Worker
////////////////////////////////////////////////////////////////////////////////
thread_local Scheduler::Worker* Scheduler::Worker::current = nullptr;

Scheduler::Worker::Worker(Scheduler* scheduler, Mode mode, uint32_t id)
    : id(id),
      mode(mode),
      scheduler(scheduler),
      work(scheduler->cfg.allocator),
      idleFibers(scheduler->cfg.allocator) {}

void Scheduler::Worker::start() {
  switch (mode) {
    case Mode::MultiThreaded: {
      auto allocator = scheduler->cfg.allocator;
      auto& affinityPolicy = scheduler->cfg.workerThread.affinityPolicy;
      auto affinity = affinityPolicy->get(id, allocator);
      thread = Thread(std::move(affinity), [=, this] {
        Thread::setName("Thread<%.2d>", static_cast<int>(id));

        if (auto const& initFunc = scheduler->cfg.workerThread.initializer) {
          initFunc(static_cast<int>(id));
        }

        Scheduler::setBound(scheduler);
        Worker::current = this;
        mainFiber = Fiber::createFromCurrentThread(scheduler->cfg.allocator, 1);
        currentFiber = mainFiber.get();
        {
          marl::lock lock(work.mutex);
          run();
        }
        mainFiber.reset();
        Worker::current = nullptr;
      });
      break;
    }
    case Mode::SingleThreaded: {
      Worker::current = this;
      mainFiber = Fiber::createFromCurrentThread(scheduler->cfg.allocator, 0);
      currentFiber = mainFiber.get();
      break;
    }
    default:
      MARL_ASSERT(false, "Unknown mode: %d", int(mode));
  }
}

void Scheduler::Worker::stop() {
  signalShutdown();
  join();
}

void Scheduler::Worker::signalShutdown() {
  switch (mode) {
    case Mode::MultiThreaded: {
      enqueue(Task([this] {
        shutdown = true;
      }, Task::Flags::SameThread));
      break;
    }
    case Mode::SingleThreaded: {
      marl::lock lock(work.mutex);
      shutdown = true;
      runUntilShutdown();
      Worker::current = nullptr;
      break;
    }
    default:
      MARL_ASSERT(false, "Unknown mode: %d", int(mode));
  }
}

void Scheduler::Worker::join() {
  switch (mode) {
    case Mode::MultiThreaded: {
      thread.join();
      break;
    }
    case Mode::SingleThreaded: {
      // signalShutdown() already ran the single threaded worker to completion.
      break;
    }
    default:
      MARL_ASSERT(false, "Unknown mode: %d", int(mode));
  }
}

bool Scheduler::Worker::wait(const TimePoint* timeout) {
  DBG_LOG("%d: WAIT(%d)", (int)id, (int)currentFiber->id);
  {
    marl::lock lock(work.mutex);
    suspend(timeout);
  }
  return timeout == nullptr || TimePoint::clock::now() < *timeout;
}

bool Scheduler::Worker::wait(lock& waitLock,
                             const TimePoint* timeout,
                             const Predicate& pred) {
  DBG_LOG("%d: WAIT(%d)", (int)id, (int)currentFiber->id);
  while (!pred()) {
    // Lock the work mutex to call suspend().
    work.mutex.lock();

    // Unlock the wait mutex with the work mutex lock held.
    // Order is important here as we need to ensure that the fiber is not
    // enqueued (via Fiber::notify()) between the waitLock.unlock() and fiber
    // switch, otherwise the Fiber::notify() call may be ignored and the fiber
    // is never woken.
    waitLock.unlock_no_tsa();

    // suspend the fiber.
    suspend(timeout);

    // Fiber resumed. We don't need the work mutex locked any more.
    work.mutex.unlock();

    // Re-lock to either return due to timeout, or call pred().
    waitLock.lock_no_tsa();

    // Check timeout. Note that pred() is re-checked (just like
    // std::condition_variable::wait_until()): the predicate may have become true
    // after the deadline but before this fiber was resumed.
    if (timeout != nullptr && TimePoint::clock::now() >= *timeout) {
      return pred();
    }

    // Spurious wake up. Spin again.
  }
  return true;
}

void Scheduler::Worker::suspend(const TimePoint* timeout) {
  // Current fiber is yielding as it is blocked.
  if (timeout != nullptr) {
    changeFiberState(currentFiber, Fiber::State::Running,
                     Fiber::State::Waiting);
    work.waiting.add(*timeout, currentFiber);
  } else {
    changeFiberState(currentFiber, Fiber::State::Running,
                     Fiber::State::Yielded);
  }

  // Count this fiber as blocked *before* looking for work: from this point on
  // the fiber is suspended, so a shutdown must not consider the worker as having
  // nothing left to do (waitForWork() would otherwise wake up on
  // `shutdown && numBlockedFibers == 0` without any work and switch to - or
  // create - another fiber, just to have that fiber block again).
  work.numBlockedFibers++;

  // First wait until there's something else this worker can do.
  if (waitForWork()) {
    // Our own timeout expired while we were looking for work, so there is
    // nothing to switch to: resume this fiber instead of doing a pointless
    // switch to (and from) itself. enqueueFiberTimeouts() already moved this
    // fiber back to the Running state.
    work.numBlockedFibers--;
    return;
  }

  if (!work.fibers.empty()) {
    // There's another fiber that has become unblocked, resume that.
    work.num--;
    auto to = containers::take(work.fibers);
    ASSERT_FIBER_STATE(to, Fiber::State::Queued);
    switchToFiber(to);
  } else if (idleFibers.size() > 0) {
    // There's an old fiber we can reuse, resume that.
    auto to = containers::take(idleFibers);
    ASSERT_FIBER_STATE(to, Fiber::State::Idle);
    switchToFiber(to);
  } else {
    // Tasks to process and no existing fibers to resume.
    // Spawn a new fiber.
    switchToFiber(createWorkerFiber());
  }

  work.numBlockedFibers--;

  setFiberState(currentFiber, Fiber::State::Running);
}

bool Scheduler::Worker::tryLock() {
  return work.mutex.try_lock();
}

bool Scheduler::Worker::tryEnqueue(Task&& task) {
  if (!tryLock()) {
    return false;  // Another thread is enqueuing onto this worker.
  }
  if (shutdown) {
    // The worker has been asked to finish and may already have drained its queue
    // and exited. Refuse the task so that the caller can route it elsewhere.
    work.mutex.unlock();
    return false;
  }
  enqueueAndUnlock(std::move(task));
  return true;
}

bool Scheduler::Worker::containsIdleFiber(Fiber* fiber) const {
  return std::find(idleFibers.begin(), idleFibers.end(), fiber) !=
         idleFibers.end();
}

bool Scheduler::Worker::enqueue(Fiber* fiber) {
  bool notify = false;
  {
    marl::lock lock(work.mutex);
    DBG_LOG("%d: ENQUEUE(%d %s)", (int)id, (int)fiber->id,
            Fiber::toString(fiber->state));
    switch (fiber->state) {
      case Fiber::State::Running:
      case Fiber::State::Queued:
        return false;  // Nothing to do here - task is already queued or running.
      case Fiber::State::Waiting:
        work.waiting.erase(fiber);
        break;
      case Fiber::State::Idle:
      case Fiber::State::Yielded:
        break;
    }
    notify = work.notifyAdded;
    work.fibers.push_back(fiber);
    MARL_ASSERT(!work.waiting.contains(fiber),
                "fiber is unexpectedly in the waiting list");
    setFiberState(fiber, Fiber::State::Queued);
    work.num++;
  }

  if (notify) {
    work.added.notify_one();
  }
  return true;
}

void Scheduler::Worker::enqueue(Task&& task) {
  work.mutex.lock();
  enqueueAndUnlock(std::move(task));
}

void Scheduler::Worker::enqueueAndUnlock(Task&& task) {
  auto notify = work.notifyAdded;
  work.tasks.push_back(std::move(task));
  work.num++;
  work.mutex.unlock();
  if (notify) {
    work.added.notify_one();
  }
}

bool Scheduler::Worker::steal(Task& out) {
  if (work.num.load() == 0) {
    return false;
  }
  if (!work.mutex.try_lock()) {
    return false;
  }
  if (work.tasks.empty() || work.tasks.front().is(Task::Flags::SameThread)) {
    work.mutex.unlock();
    return false;
  }
  work.num--;
  out = containers::take(work.tasks);
  work.mutex.unlock();
  return true;
}

void Scheduler::Worker::run() {
#ifdef SKR_PROFILE_ENABLE
  // Enter worker fiber.
  if (auto fiber = Fiber::current(); fiber != nullptr && fiber->id) {
    SkrFiberEnter(fiber->name.c_str());
  }
#endif
  if (mode == Mode::MultiThreaded) {
    MARL_NAME_THREAD("Thread<%.2d> Fiber<%.2d>", int(id), Fiber::current()->id);
    // This is the entry point for a multi-threaded worker.
    // Start with a regular condition-variable wait for work. This avoids
    // starting the thread with a spinForWork().
    work.wait([this]() MARL_REQUIRES(work.mutex) {
      return work.num > 0 || work.waiting || shutdown;
    });
  }
  ASSERT_FIBER_STATE(currentFiber, Fiber::State::Running);
  runUntilShutdown();

  switchToFiber(mainFiber.get());
}

void Scheduler::Worker::runUntilShutdown() {
  while (!shutdown || work.num > 0 || work.numBlockedFibers > 0U) {
    waitForWork();
    runUntilIdle();
  }
}

bool Scheduler::Worker::waitForWork() {
  MARL_ASSERT(work.num == work.fibers.size() + work.tasks.size(),
              "work.num out of sync");
  if (work.num > 0) {
    return false;
  }

  if (mode == Mode::MultiThreaded) {
    scheduler->onBeginSpinning(id);
    work.mutex.unlock();
    spinForWork();
    work.mutex.lock();
  }

  work.wait([this]() MARL_REQUIRES(work.mutex) {
    return work.num > 0 || (shutdown && work.numBlockedFibers == 0U);
  });
  if (work.waiting) {
    return enqueueFiberTimeouts();
  }
  return false;
}

bool Scheduler::Worker::enqueueFiberTimeouts() {
  bool selfRunnable = false;
  auto now = TimePoint::clock::now();
  while (auto fiber = work.waiting.take(now)) {
    if (fiber == currentFiber) {
      // The timeout of the fiber that is suspending (see suspend()) has already
      // expired, so this fiber is immediately runnable again. Do not queue it:
      // suspend() resumes it directly, which avoids a pointless context switch
      // to itself (and a detour through an idle fiber).
      DBG_LOG("%d: TIMEOUT(%d) self", (int)id, (int)fiber->id);
      selfRunnable = true;
      changeFiberState(fiber, Fiber::State::Waiting, Fiber::State::Running);
      continue;
    }
    changeFiberState(fiber, Fiber::State::Waiting, Fiber::State::Queued);
    DBG_LOG("%d: TIMEOUT(%d)", (int)id, (int)fiber->id);
    work.fibers.push_back(fiber);
    work.num++;
  }
  return selfRunnable;
}

void Scheduler::Worker::changeFiberState(Fiber* fiber,
                                         Fiber::State from,
                                         Fiber::State to) const {
  (void)from;  // Unusued parameter when ENABLE_DEBUG_LOGGING is disabled.
  DBG_LOG("%d: CHANGE_FIBER_STATE(%d %s -> %s)", (int)id, (int)fiber->id,
          Fiber::toString(from), Fiber::toString(to));
  ASSERT_FIBER_STATE(fiber, from);
  fiber->state = to;
}

void Scheduler::Worker::setFiberState(Fiber* fiber, Fiber::State to) const {
  DBG_LOG("%d: SET_FIBER_STATE(%d %s -> %s)", (int)id, (int)fiber->id,
          Fiber::toString(fiber->state), Fiber::toString(to));
  fiber->state = to;
}

void Scheduler::Worker::spinForWork() {
  TRACE("SPIN");
  Task stolen;

  constexpr auto duration = std::chrono::milliseconds(1);
  auto start = TimePoint::clock::now();
  while (TimePoint::clock::now() - start < duration) {
    for (int i = 0; i < 256; i++)  // Empirically picked magic number!
    {
      // Yield the pipeline to a sibling SMT thread while spinning instead of
      // burning 32 nop() instructions per poll. The overall spin duration is
      // unchanged: it is bounded by the deadline above. The counter is polled
      // with a relaxed load as this loop only needs to eventually observe new
      // work (it is re-checked with the queue lock held afterwards).
      spinPause();
      if (work.num.load(std::memory_order_relaxed) > 0) {
        return;
      }
    }

    if (scheduler->stealWork(this, rng(), stolen)) {
      marl::lock lock(work.mutex);
      work.tasks.emplace_back(std::move(stolen));
      work.num++;
      return;
    }

    std::this_thread::yield();
  }
}

void Scheduler::Worker::runUntilIdle() {
  ASSERT_FIBER_STATE(currentFiber, Fiber::State::Running);
  MARL_ASSERT(work.num == work.fibers.size() + work.tasks.size(),
              "work.num out of sync");
  while (!work.fibers.empty() || !work.tasks.empty()) {
    // Note: we cannot take and store on the stack more than a single fiber
    // or task at a time, as the Fiber may yield and these items may get
    // held on suspended fiber stack.

    while (!work.fibers.empty()) {
      work.num--;
      auto fiber = containers::take(work.fibers);
      // Sanity checks,
      MARL_ASSERT(!containsIdleFiber(fiber), "dequeued fiber is idle");
      MARL_ASSERT(fiber != currentFiber, "dequeued fiber is currently running");
      ASSERT_FIBER_STATE(fiber, Fiber::State::Queued);

      changeFiberState(currentFiber, Fiber::State::Running, Fiber::State::Idle);
      MARL_ASSERT(!containsIdleFiber(currentFiber), "fiber already idle");
      idleFibers.push_back(currentFiber);

      switchToFiber(fiber);
      changeFiberState(currentFiber, Fiber::State::Idle, Fiber::State::Running);
    }

    if (!work.tasks.empty()) {
      work.num--;
      auto task = containers::take(work.tasks);
      work.mutex.unlock();

      // Run the task.
      task();

      // eastl::function<> can carry arguments with complex destructors.
      // Ensure these are destructed outside of the lock.
      task = Task();

      work.mutex.lock();
    }
  }
}

Scheduler::Fiber* Scheduler::Worker::createWorkerFiber() {
  // Fiber::id is documented to be a thread-unique identifier: the worker's main
  // fiber (id 0 for a single threaded worker, 1 for a multi threaded one) is not
  // part of workerFibers, so the worker fibers are numbered above it. Numbering
  // them from 1 collided with the main fiber of a multi threaded worker.
  auto fiberId =
      static_cast<uint32_t>(workerFibers.size() + mainFiber->id + 1);
  DBG_LOG("%d: CREATE(%d)", (int)id, (int)fiberId);
  auto fiber = Fiber::create(scheduler->cfg.allocator, fiberId,
                             scheduler->cfg.fiberStackSize,
                             [&]() MARL_REQUIRES(work.mutex) { run(); });
  auto ptr = fiber.get();
  workerFibers.emplace_back(std::move(fiber));
  return ptr;
}

void Scheduler::Worker::switchToFiber(Fiber* to) {
  DBG_LOG("%d: SWITCH(%d -> %d)", (int)id, (int)currentFiber->id, (int)to->id);
  MARL_ASSERT(to == mainFiber.get() || !containsIdleFiber(to),
              "switching to idle fiber");
  if (to == currentFiber) {
    // Switching to the running fiber is a no-op: this happens when a fiber that
    // is looking for work (see suspend()) is notified, or when the main fiber of
    // a worker returns from run(). Fiber::switchTo() already guards against it,
    // but skipping the call also skips the currentFiber bookkeeping.
    return;
  }
  auto from = currentFiber;
  currentFiber = to;
  from->switchTo(to);
}

////////////////////////////////////////////////////////////////////////////////
// Scheduler::Worker::Work
////////////////////////////////////////////////////////////////////////////////
Scheduler::Worker::Work::Work(Allocator* allocator)
    : tasks(allocator), fibers(allocator), waiting(allocator) {}

template <typename F>
void Scheduler::Worker::Work::wait(F&& f) {
  notifyAdded = true;
  if (waiting) {
    mutex.wait_until_locked(added, waiting.next(), f);
  } else {
    mutex.wait_locked(added, f);
  }
  notifyAdded = false;
}

////////////////////////////////////////////////////////////////////////////////
// Scheduler::Worker::Work
////////////////////////////////////////////////////////////////////////////////
Scheduler::SingleThreadedWorkers::SingleThreadedWorkers(Allocator* allocator)
    : byTid(allocator) {}

}  // namespace marl
