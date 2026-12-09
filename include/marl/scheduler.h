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

#ifndef marl_scheduler_h
#define marl_scheduler_h

#include "containers.h"
#include "debug.h"
#include "deprecated.h"
#include "export.h"
#include "memory.h"
#include "mutex.h"
#include "sanitizers.h"
#include "task.h"
#include "thread.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>     // uintptr_t
#include <functional>  // std::hash<std::thread::id>

#include <thread>


namespace marl {

class OSFiber;

// Scheduler asynchronously processes Tasks.
// A scheduler can be bound to one or more threads using the bind() method.
// Once bound to a thread, that thread can call marl::schedule() to enqueue
// work tasks to be executed asynchronously.
// Scheduler are initially constructed in single-threaded mode.
// Call setWorkerThreadCount() to spawn dedicated worker threads.
class Scheduler {
  class Worker;

 public:
  // TimePoint is a *monotonic* time point: it is used for all the scheduler
  // timeouts, so that a wall-clock adjustment (NTP step, DST, manual change)
  // cannot make a timeout fire early or never fire at all.
  using TimePoint = std::chrono::steady_clock::time_point;
  using Predicate = marl::function<bool()>;
  using ThreadInitializer = marl::function<void(int workerId)>;

  // Config holds scheduler configuration settings that can be passed to the
  // Scheduler constructor.
  struct Config {
    static constexpr size_t DefaultFiberStackSize = 1024 * 1024;

    // Per-worker-thread settings.
    struct WorkerThread {
      // Total number of dedicated worker threads to spawn for the scheduler.
      int count = 0;

      // Initializer function to call after thread creation and before any work
      // is run by the thread.
      ThreadInitializer initializer;

      // Thread affinity policy to use for worker threads.
      marl::shared_ptr<Thread::Affinity::Policy> affinityPolicy;
    };

    WorkerThread workerThread;

    // Memory allocator to use for the scheduler and internal allocations.
    Allocator* allocator = Allocator::Default;

    // Size of each fiber stack. This may be rounded up to the nearest
    // allocation granularity for the given platform.
    size_t fiberStackSize = DefaultFiberStackSize;

    // allCores() returns a Config with a worker thread for each of the logical
    // cpus available to the process.
    MARL_EXPORT
    static Config allCores();

    // Fluent setters that return this Config so set calls can be chained.
    MARL_NO_EXPORT inline Config& setAllocator(Allocator*);
    MARL_NO_EXPORT inline Config& setFiberStackSize(size_t);
    MARL_NO_EXPORT inline Config& setWorkerThreadCount(int);
    MARL_NO_EXPORT inline Config& setWorkerThreadInitializer(
        const ThreadInitializer&);
    MARL_NO_EXPORT inline Config& setWorkerThreadAffinityPolicy(
        const marl::shared_ptr<Thread::Affinity::Policy>&);
  };

  // Constructor.
  MARL_EXPORT
  Scheduler(const Config&);

  // Destructor.
  // Blocks until the scheduler is unbound from all threads before returning.
  MARL_EXPORT
  ~Scheduler();

  // get() returns the scheduler bound to the current thread.
  MARL_EXPORT
  static Scheduler* get();

  // bind() binds this scheduler to the current thread.
  // There must be no existing scheduler bound to the thread prior to calling.
  MARL_EXPORT
  void bind();

  // unbind() unbinds the scheduler currently bound to the current thread.
  // There must be an existing scheduler bound to the thread prior to calling.
  // unbind() flushes any enqueued tasks on the single-threaded worker before
  // returning.
  MARL_EXPORT
  static void unbind();

  // enqueue() queues the task for asynchronous execution.
  MARL_EXPORT
  void enqueue(Task&& task);

  // config() returns the Config that was used to build the scheduler.
  MARL_EXPORT
  const Config& config() const;

  // Fibers expose methods to perform cooperative multitasking and are
  // automatically created by the Scheduler.
  //
  // The currently executing Fiber can be obtained by calling Fiber::current().
  //
  // When execution becomes blocked, yield() can be called to suspend execution
  // of the fiber and start executing other pending work. Once the block has
  // been lifted, schedule() can be called to reschedule the Fiber on the same
  // thread that previously executed it.
  class Fiber {
   public:
    // current() returns the currently executing fiber, or nullptr if called
    // without a bound scheduler.
    MARL_EXPORT
    static Fiber* current();

    // wait() suspends execution of this Fiber until the Fiber is woken up with
    // a call to notify() and the predicate pred returns true.
    // If the predicate pred does not return true when notify() is called, then
    // the Fiber is automatically re-suspended, and will need to be woken with
    // another call to notify().
    // While the Fiber is suspended, the scheduler thread may continue executing
    // other tasks.
    // lock must be locked before calling, and is unlocked by wait() just before
    // the Fiber is suspended, and re-locked before the fiber is resumed. lock
    // will be locked before wait() returns.
    // pred will be always be called with the lock held.
    // wait() must only be called on the currently executing fiber.
    MARL_EXPORT
    void wait(marl::lock& lock, const Predicate& pred);

    // wait() suspends execution of this Fiber until the Fiber is woken up with
    // a call to notify() and the predicate pred returns true, or sometime after
    // the timeout is reached.
    // If the predicate pred does not return true when notify() is called, then
    // the Fiber is automatically re-suspended, and will need to be woken with
    // another call to notify() or will be woken sometime after the timeout is
    // reached.
    // While the Fiber is suspended, the scheduler thread may continue executing
    // other tasks.
    // lock must be locked before calling, and is unlocked by wait() just before
    // the Fiber is suspended, and re-locked before the fiber is resumed. lock
    // will be locked before wait() returns.
    // pred will be always be called with the lock held.
    // wait() must only be called on the currently executing fiber.
    template <typename Clock, typename Duration>
    MARL_NO_EXPORT inline bool wait(
        marl::lock& lock,
        const std::chrono::time_point<Clock, Duration>& timeout,
        const Predicate& pred);

    // wait() suspends execution of this Fiber until the Fiber is woken up with
    // a call to notify().
    // While the Fiber is suspended, the scheduler thread may continue executing
    // other tasks.
    // wait() must only be called on the currently executing fiber.
    //
    // Warning: Unlike wait() overloads that take a lock and predicate, this
    // form of wait() offers no safety for notify() signals that occur before
    // the fiber is suspended, when signalling between different threads. In
    // this scenario you may deadlock. For this reason, it is only ever
    // recommended to use this overload if you can guarantee that the calls to
    // wait() and notify() are made by the same thread.
    //
    // Use with extreme caution.
    MARL_NO_EXPORT inline void wait();

    // wait() suspends execution of this Fiber until the Fiber is woken up with
    // a call to notify(), or sometime after the timeout is reached.
    // While the Fiber is suspended, the scheduler thread may continue executing
    // other tasks.
    // wait() must only be called on the currently executing fiber.
    //
    // Warning: Unlike wait() overloads that take a lock and predicate, this
    // form of wait() offers no safety for notify() signals that occur before
    // the fiber is suspended, when signalling between different threads. For
    // this reason, it is only ever recommended to use this overload if you can
    // guarantee that the calls to wait() and notify() are made by the same
    // thread.
    //
    // Use with extreme caution.
    template <typename Clock, typename Duration>
    MARL_NO_EXPORT inline bool wait(
        const std::chrono::time_point<Clock, Duration>& timeout);

    // notify() reschedules the suspended Fiber for execution.
    // notify() is usually only called when the predicate for one or more wait()
    // calls will likely return true.
    // notify() returns true if the Fiber was woken by this call, or false if the
    // Fiber was already running or already queued for execution.
    MARL_EXPORT
    bool notify();

    // id is the thread-unique identifier of the Fiber.
    uint32_t const id;

   private:
    friend class Allocator;
    friend class Scheduler;

    enum class State {
      // Idle: the Fiber is currently unused, and sits in Worker::idleFibers,
      // ready to be recycled.
      Idle,

      // Yielded: the Fiber is currently blocked on a wait() call with no
      // timeout.
      Yielded,

      // Waiting: the Fiber is currently blocked on a wait() call with a
      // timeout. The fiber is stilling in the Worker::Work::waiting queue.
      Waiting,

      // Queued: the Fiber is currently queued for execution in the
      // Worker::Work::fibers queue.
      Queued,

      // Running: the Fiber is currently executing.
      Running,
    };

    Fiber(Allocator::unique_ptr<OSFiber>&&, uint32_t id);

    // switchTo() switches execution to the given fiber.
    // switchTo() must only be called on the currently executing fiber.
    void switchTo(Fiber*);

    // create() constructs and returns a new fiber with the given identifier,
    // stack size and func that will be executed when switched to.
    static Allocator::unique_ptr<Fiber> create(
        Allocator* allocator,
        uint32_t id,
        size_t stackSize,
        const marl::function<void()>& func);

    // createFromCurrentThread() constructs and returns a new fiber with the
    // given identifier for the current thread.
    static Allocator::unique_ptr<Fiber> createFromCurrentThread(
        Allocator* allocator,
        uint32_t id);

    // toString() returns a string representation of the given State.
    // Used for debugging.
    static const char* toString(State state);

#ifdef SKR_PROFILE_ENABLE
    skr::String name;
#endif
    Allocator::unique_ptr<OSFiber> const impl;
    Worker* const worker;
    State state = State::Running;  // Guarded by Worker's work.mutex.
  };

 private:
  Scheduler(const Scheduler&) = delete;
  Scheduler(Scheduler&&) = delete;
  Scheduler& operator=(const Scheduler&) = delete;
  Scheduler& operator=(Scheduler&&) = delete;

  // Maximum number of worker threads.
  static constexpr size_t MaxWorkerThreads = 256;

  // PointerHash hashes both raw pointers (WaitingFibers::fibers) and
  // std::thread::id (SingleThreadedWorkers::byTid), for which the name is
  // historical.
  struct PointerHash {
    using is_transparent = void;
    size_t operator()(const void* ptr) const noexcept {
      static_assert(sizeof(ptr) == sizeof(uintptr_t), "pointer size unexpected");
      return std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(ptr));
    }
    size_t operator()(const std::thread::id& id) const noexcept {
      // std::thread::id is an opaque class with an unspecified representation,
      // so reinterpreting it as an integer - as this used to do - is both a
      // strict aliasing violation and a dependency on that representation.
      // std::hash<std::thread::id> is the portable way to turn an id into a
      // size_t, and is guaranteed to be provided for the key type.
      return std::hash<std::thread::id>{}(id);
    }
  };

  // WaitingFibers holds all the fibers waiting on a timeout.
  struct WaitingFibers {
    inline WaitingFibers(Allocator*);

    // operator bool() returns true iff there are any wait fibers.
    inline operator bool() const;

    // take() returns the next fiber that has exceeded its timeout, or nullptr
    // if there are no fibers that have yet exceeded their timeouts.
    inline Fiber* take(const TimePoint& timeout);

    // next() returns the timepoint of the next fiber to timeout.
    // next() can only be called if operator bool() returns true.
    inline TimePoint next() const;

    // add() adds another fiber and timeout to the list of waiting fibers.
    inline void add(const TimePoint& timeout, Fiber* fiber);

    // erase() removes the fiber from the waiting list.
    inline void erase(Fiber* fiber);

    // contains() returns true if fiber is waiting.
    inline bool contains(Fiber* fiber) const;

   private:
    struct Timeout {
      TimePoint timepoint;
      Fiber* fiber;
      inline bool operator<(const Timeout&) const;
    };
    containers::set<Timeout, std::less<Timeout>> timeouts;
    containers::unordered_map<Fiber*, TimePoint, PointerHash> fibers;
  };

  // TODO: Implement a queue that recycles elements to reduce number of
  // heap allocations.
  using TaskQueue = containers::deque<Task>;
  using FiberQueue = containers::deque<Fiber*>;
  // FiberStack is a LIFO stack of recyclable fibers. Unlike a hash set, it does
  // not allocate or free on every fiber suspend / resume.
  using FiberStack = containers::vector<Fiber*, 16>;

  // Workers execute Tasks on a single thread.
  // Once a task is started, it may yield to other tasks on the same Worker.
  // Tasks are always resumed by the same Worker.
  class Worker {
   public:
    enum class Mode {
      // Worker will spawn a background thread to process tasks.
      MultiThreaded,

      // Worker will execute tasks whenever it yields.
      SingleThreaded,
    };

    Worker(Scheduler* scheduler, Mode mode, uint32_t id);

    // start() begins execution of the worker.
    void start() MARL_EXCLUDES(work.mutex);

    // stop() ceases execution of the worker, blocking until all pending
    // tasks have fully finished.
    void stop() MARL_EXCLUDES(work.mutex);

    // signalShutdown() asks the worker to finish all pending tasks and to exit,
    // without blocking. Use join() to wait for the worker to exit.
    void signalShutdown() MARL_EXCLUDES(work.mutex);

    // join() blocks until a worker that has been signalled with
    // signalShutdown() has exited. Does nothing for a single threaded worker,
    // which is run to completion by signalShutdown().
    void join() MARL_EXCLUDES(work.mutex);

    // wait() suspends execution of the current task until the predicate pred
    // returns true or the optional timeout is reached.
    // See Fiber::wait() for more information.
    MARL_EXPORT
    bool wait(marl::lock& lock, const TimePoint* timeout, const Predicate& pred)
        MARL_EXCLUDES(work.mutex);

    // wait() suspends execution of the current task until the fiber is
    // notified, or the optional timeout is reached.
    // See Fiber::wait() for more information.
    MARL_EXPORT
    bool wait(const TimePoint* timeout) MARL_EXCLUDES(work.mutex);

    // suspend() suspends the currently executing Fiber until the fiber is
    // woken with a call to enqueue(Fiber*), or automatically sometime after the
    // optional timeout.
    void suspend(const TimePoint* timeout) MARL_REQUIRES(work.mutex);

    // enqueue(Fiber*) enqueues resuming of a suspended fiber.
    // Returns true if the fiber was queued by this call, or false if the fiber
    // was already running or already queued.
    bool enqueue(Fiber* fiber) MARL_EXCLUDES(work.mutex);

    // enqueue(Task&&) enqueues a new, unstarted task.
    void enqueue(Task&& task) MARL_EXCLUDES(work.mutex);

    // tryLock() attempts to lock the worker for task enqueuing.
    // If the lock was successful then true is returned, and the caller must
    // call enqueueAndUnlock().
    bool tryLock() MARL_EXCLUDES(work.mutex) MARL_TRY_ACQUIRE(true, work.mutex);

    // tryEnqueue() attempts to enqueue the task onto this worker without
    // blocking. Returns false if the worker is busy enqueuing on another thread,
    // or if the worker has been asked to shut down (see signalShutdown()): a
    // worker that has been asked to shut down may already have drained its queue
    // and exited, so it must not be given any more work.
    // The task is only consumed when true is returned.
    bool tryEnqueue(Task&& task) MARL_EXCLUDES(work.mutex);

    // isShuttingDown() returns true if this worker has been asked to shut down.
    bool isShuttingDown() const { return shutdown.load(); }

    // enqueueAndUnlock() enqueues the task and unlocks the worker.
    // Must only be called after a call to tryLock() which returned true.
    // _Releases_lock_(work.mutex)
    void enqueueAndUnlock(Task&& task) MARL_REQUIRES(work.mutex) MARL_RELEASE(work.mutex);

    // runUntilShutdown() processes all tasks and fibers until there are no more
    // and shutdown is true, upon runUntilShutdown() returns.
    void runUntilShutdown() MARL_REQUIRES(work.mutex);

    // steal() attempts to steal a Task from the worker for another worker.
    // Returns true if a task was taken and assigned to out, otherwise false.
    bool steal(Task& out) MARL_EXCLUDES(work.mutex);

    // getCurrent() returns the Worker currently bound to the current
    // thread.
    static inline Worker* getCurrent();

    // getCurrentFiber() returns the Fiber currently being executed.
    inline Fiber* getCurrentFiber() const;

    // Unique identifier of the Worker.
    const uint32_t id;

   private:
    // run() is the task processing function for the worker.
    // run() processes tasks until stop() is called.
    void run() MARL_REQUIRES(work.mutex);

    // createWorkerFiber() creates a new fiber that when executed calls
    // run().
    Fiber* createWorkerFiber() MARL_REQUIRES(work.mutex);

    // containsIdleFiber() returns true if the given fiber is in idleFibers.
    inline bool containsIdleFiber(Fiber*) const;

    // switchToFiber() switches execution to the given fiber. The fiber
    // must belong to this worker.
    void switchToFiber(Fiber*) MARL_REQUIRES(work.mutex);

    // runUntilIdle() executes all pending tasks and then returns.
    void runUntilIdle() MARL_REQUIRES(work.mutex);

    // waitForWork() blocks until new work is available, potentially calling
    // spinForWork().
    // Returns true if the caller is the fiber that is suspending (see suspend())
    // and its own timeout expired while waiting: the fiber is then immediately
    // runnable again and there is nothing to switch to.
    bool waitForWork() MARL_REQUIRES(work.mutex);

    // spinForWork() attempts to steal work from another Worker, and keeps
    // the thread awake for a short duration. This reduces overheads of
    // frequently putting the thread to sleep and re-waking.
    void spinForWork();

    // enqueueFiberTimeouts() enqueues all the fibers that have finished
    // waiting.
    // Returns true if the current fiber was one of them (see waitForWork()).
    bool enqueueFiberTimeouts() MARL_REQUIRES(work.mutex);

    inline void changeFiberState(Fiber* fiber,
                                 Fiber::State from,
                                 Fiber::State to) const MARL_REQUIRES(work.mutex);

    inline void setFiberState(Fiber* fiber, Fiber::State to) const
        MARL_REQUIRES(work.mutex);

    // Work holds tasks and fibers that are enqueued on the Worker.
    struct Work {
      inline Work(Allocator*);

      std::atomic<uint64_t> num = {0};  // tasks.size() + fibers.size()
      MARL_GUARDED_BY(mutex) uint64_t numBlockedFibers = 0;
      MARL_GUARDED_BY(mutex) TaskQueue tasks;
      MARL_GUARDED_BY(mutex) FiberQueue fibers;
      MARL_GUARDED_BY(mutex) WaitingFibers waiting;
      MARL_GUARDED_BY(mutex) bool notifyAdded = true;
      std::condition_variable added;
      marl::mutex mutex;

      template <typename F>
      inline void wait(F&&) MARL_REQUIRES(mutex);
    };

    // mix64() is the splitmix64 finalizer (Steele/Lea/Flood, "Fast Splittable
    // Pseudorandom Number Generators"): a bijective 64-bit mixer with a full
    // avalanche, so that every input bit affects every output bit. It is used to
    // turn the weak per-worker entropy below into an independent RNG seed.
    static inline uint64_t mix64(uint64_t z) {
      z += 0x9e3779b97f4a7c15ull;
      z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
      z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
      return z ^ (z >> 31);
    }

    // makeRngSeed() returns a non-zero, well mixed seed for the work-stealing RNG
    // of a worker (see FastRnd). The workers are created back to back by the
    // Scheduler constructor, so the clock on its own can hand the same seed to
    // several of them - they would then pick the same steal victim in lockstep,
    // which concentrates the steal attempts on one victim queue instead of
    // spreading them. The worker id and the address of the Worker (which also
    // differs between library instances in one process) are folded in as well, and
    // the result is passed through splitmix64 so that a one-bit difference in any
    // of them changes the whole state.
    static inline uint64_t makeRngSeed(uint32_t workerId, const void* self) {
      const auto ticks = static_cast<uint64_t>(
          std::chrono::steady_clock::now().time_since_epoch().count());
      uint64_t h = reinterpret_cast<uintptr_t>(self);
      h ^= (static_cast<uint64_t>(workerId) + 1) * 0x9e3779b97f4a7c15ull;
      h ^= ticks;
      h = mix64(h);
      // xorshift has a fixed point at zero (it would return 0 forever), so the
      // seed must never be zero. A zero mix is unreachable in practice, but the
      // fallback keeps the invariant unconditional.
      return h != 0 ? h : 0x9e3779b97f4a7c15ull;
    }

    // https://en.wikipedia.org/wiki/Xorshift
    class FastRnd {
     public:
      // The state must be seeded explicitly: it must be non-zero and different
      // for every worker (see makeRngSeed()).
      inline explicit FastRnd(uint64_t seed) : x(seed) {
        MARL_ASSERT(x != 0, "FastRnd state must be non-zero");
      }
      inline uint64_t operator()() {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return x;
      }

     private:
      uint64_t x;
    };

    // The current worker bound to the current thread.
    static thread_local Worker* current;

    Mode const mode;
    Scheduler* const scheduler;
    Allocator::unique_ptr<Fiber> mainFiber;
    Fiber* currentFiber = nullptr;
    Thread thread;
    Work work;
    FiberStack idleFibers;  // Fibers that have completed which can be reused.
    containers::vector<Allocator::unique_ptr<Fiber>, 16>
        workerFibers;  // All fibers created by this worker.
    // The RNG used to pick steal victims is seeded from the worker id, the address
    // of this Worker and the clock - see makeRngSeed().
    FastRnd rng{makeRngSeed(id, this)};
    std::atomic<bool> shutdown = {false};
  };

  // stealWork() attempts to steal a task from the worker with the given id.
  // Returns true if a task was stolen and assigned to out, otherwise false.
  bool stealWork(Worker* thief, uint64_t from, Task& out);

  // onBeginSpinning() is called when a Worker calls spinForWork().
  // The scheduler will prioritize this worker for new tasks to try to prevent
  // it going to sleep.
  void onBeginSpinning(int workerId);

  // setConfigDefaults() returns a copy of the given config with defaults
  // applied and values clamped to what the Scheduler supports.
  static Config setConfigDefaults(const Config&);

  // setBound() sets the scheduler bound to the current thread.
  static void setBound(Scheduler* scheduler);

  // The scheduler currently bound to the current thread.
  static thread_local Scheduler* bound;

  // The immutable configuration used to build the scheduler.
  const Config cfg;

  // Cache line size used to give each of the cross-thread scheduler counters a
  // cache line of its own. A literal 64 is used rather than
  // std::hardware_destructive_interference_size because MSVC does not provide the
  // latter and because GCC/Clang make it depend on -march, so the value - and
  // therefore the layout - could differ between the TUs that include this header.
  // 64 bytes is correct for x86-64, AArch64 and the 64-bit RISC-V/PPC targets.
  //
  // Note: the padding below changes sizeof(Scheduler) (about +650 bytes) and the
  // offsets of the members that follow it, i.e. the class ABI. marl is linked
  // statically next to its consumers, so any build that mixes a patched header
  // with objects compiled against the old one must be rebuilt from scratch.
  static constexpr size_t CacheLineSize = 64;

  // A worker that is spinning for work publishes its id in one of these slots so
  // that enqueue() can prefer it. Each slot gets its own cache line: the
  // publishing worker stores to it, while every enqueue() that takes the hint
  // invalidates it - with all eight slots on one line (as before) those two
  // access patterns fight each other, and the losers also used to share the line
  // with the cursors below.
  struct alignas(CacheLineSize) SpinningWorkerSlot {
    std::atomic<int> value = {-1};
  };

  // Hot, cross-thread scheduler state. Every one of these is written by
  // enqueue() / onBeginSpinning() from arbitrary threads while other threads are
  // reading them (workerThreads[] is read on every enqueue()), so each is placed
  // on its own cache line. In the previous layout all four fields were packed
  // into the same 64 byte line, so one task submission on one core invalidated
  // the line for every other core - classic false sharing that made the
  // submission path scale with the cache coherence protocol instead of with the
  // cores.
  alignas(CacheLineSize) marl::array<SpinningWorkerSlot, 8> spinningWorkers;
  alignas(CacheLineSize) std::atomic<unsigned int> nextSpinningWorkerIdx = {
      0x8000000};

  alignas(CacheLineSize) std::atomic<unsigned int> nextEnqueueIndex = {0};
  alignas(CacheLineSize) marl::array<Worker*, MaxWorkerThreads> workerThreads;

  struct SingleThreadedWorkers {
    inline SingleThreadedWorkers(Allocator*);

    using WorkerByTid =
        containers::unordered_map<std::thread::id,
                                  Allocator::unique_ptr<Worker>,
                                  PointerHash>;
    marl::mutex mutex;
    MARL_GUARDED_BY(mutex) std::condition_variable unbind;
    MARL_GUARDED_BY(mutex) WorkerByTid byTid;
  };
  SingleThreadedWorkers singleThreadedWorkers;
};

////////////////////////////////////////////////////////////////////////////////
// Scheduler::Config
////////////////////////////////////////////////////////////////////////////////
Scheduler::Config& Scheduler::Config::setAllocator(Allocator* alloc) {
  allocator = alloc;
  return *this;
}

Scheduler::Config& Scheduler::Config::setFiberStackSize(size_t size) {
  fiberStackSize = size;
  return *this;
}

Scheduler::Config& Scheduler::Config::setWorkerThreadCount(int count) {
  workerThread.count = count;
  return *this;
}

Scheduler::Config& Scheduler::Config::setWorkerThreadInitializer(
    const ThreadInitializer& initializer) {
  workerThread.initializer = initializer;
  return *this;
}

Scheduler::Config& Scheduler::Config::setWorkerThreadAffinityPolicy(
    const marl::shared_ptr<Thread::Affinity::Policy>& policy) {
  workerThread.affinityPolicy = policy;
  return *this;
}

////////////////////////////////////////////////////////////////////////////////
// Scheduler::Fiber
////////////////////////////////////////////////////////////////////////////////
template <typename Clock, typename Duration>
bool Scheduler::Fiber::wait(
    marl::lock& lock,
    const std::chrono::time_point<Clock, Duration>& timeout,
    const Predicate& pred) {
  // Note: std::chrono::time_point_cast() cannot be used here: it requires both
  // time_points to use the same clock, so it would only accept timeouts of the
  // scheduler's own (monotonic) clock. Convert the timeout as a duration
  // instead, which also converts between the caller's clock (which may be any
  // clock, e.g. a system_clock time_point or a steady one) and TimePoint.
  auto tp = TimePoint::clock::now() +
            std::chrono::duration_cast<typename TimePoint::duration>(
                timeout - Clock::now());
  return worker->wait(lock, &tp, pred);
}

void Scheduler::Fiber::wait() {
  worker->wait(nullptr);
}

template <typename Clock, typename Duration>
bool Scheduler::Fiber::wait(
    const std::chrono::time_point<Clock, Duration>& timeout) {
  // See the note about time_point_cast() above.
  auto tp = TimePoint::clock::now() +
            std::chrono::duration_cast<typename TimePoint::duration>(
                timeout - Clock::now());
  return worker->wait(&tp);
}

Scheduler::Worker* Scheduler::Worker::getCurrent() {
  MSAN_UNPOISON(&current, sizeof(Worker*));
  return Worker::current;
}

Scheduler::Fiber* Scheduler::Worker::getCurrentFiber() const {
  return currentFiber;
}

// schedule() schedules the task T to be asynchronously called using the
// currently bound scheduler.
inline void schedule(Task&& t) {
  MARL_ASSERT_HAS_BOUND_SCHEDULER("marl::schedule");
  auto scheduler = Scheduler::get();
  scheduler->enqueue(std::move(t));
}

// schedule() schedules the function f to be asynchronously called using the
// currently bound scheduler.
template <typename Function>
inline void schedule(Function&& f) {
  MARL_ASSERT_HAS_BOUND_SCHEDULER("marl::schedule");
  auto scheduler = Scheduler::get();
  scheduler->enqueue(Task(std::forward<Function>(f)));
}

}  // namespace marl

#endif  // marl_scheduler_h
