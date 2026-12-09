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

#ifndef marl_event_h
#define marl_event_h

#include "conditionvariable.h"
#include "containers.h"
#include "export.h"
#include "memory.h"

#include <algorithm>  // std::reverse
#include <chrono>

namespace marl {

// Event is a synchronization primitive used to block until a signal is raised.
class Event {
 public:
  enum class Mode : uint8_t {
    // The event signal will be automatically reset when a call to wait()
    // returns.
    // A single call to signal() will only unblock a single (possibly
    // future) call to wait().
    Auto,

    // While the event is in the signaled state, any calls to wait() will
    // unblock without automatically reseting the signaled state.
    // The signaled state can be reset with a call to clear().
    Manual
  };

  MARL_NO_EXPORT inline Event(Mode mode = Mode::Auto,
                              bool initialState = false,
                              Allocator* allocator = Allocator::Default);
  
  MARL_NO_EXPORT inline Event(std::nullptr_t) {}

  MARL_NO_EXPORT inline Event(const Event&) = default;
  MARL_NO_EXPORT inline Event(Event&&) = default;
  MARL_NO_EXPORT inline Event& operator=(const Event& other) { shared = other.shared; return *this; }
  MARL_NO_EXPORT inline explicit operator bool() const { return (bool)shared; }
  MARL_NO_EXPORT inline bool operator==(const Event& other) const { return shared == other.shared; }
  MARL_NO_EXPORT inline size_t hash() const { return std::hash<void*>{}(shared.get()); }


  // signal() signals the event, possibly unblocking a call to wait().
  MARL_NO_EXPORT inline void signal() const;

  // clear() clears the signaled state.
  MARL_NO_EXPORT inline void clear() const;

  // wait() blocks until the event is signaled.
  // If the event was constructed with the Auto Mode, then only one
  // call to wait() will unblock before returning, upon which the signalled
  // state will be automatically cleared.
  MARL_NO_EXPORT inline void wait() const;

  // wait_for() blocks until the event is signaled, or the timeout has been
  // reached.
  // If the timeout was reached, then wait_for() return false.
  // If the event is signalled and event was constructed with the Auto Mode,
  // then only one call to wait() will unblock before returning, upon which the
  // signalled state will be automatically cleared.
  template <typename Rep, typename Period>
  MARL_NO_EXPORT inline bool wait_for(
      const std::chrono::duration<Rep, Period>& duration) const;

  // wait_until() blocks until the event is signaled, or the timeout has been
  // reached.
  // If the timeout was reached, then wait_for() return false.
  // If the event is signalled and event was constructed with the Auto Mode,
  // then only one call to wait() will unblock before returning, upon which the
  // signalled state will be automatically cleared.
  template <typename Clock, typename Duration>
  MARL_NO_EXPORT inline bool wait_until(
      const std::chrono::time_point<Clock, Duration>& timeout) const;

  // test() returns true if the event is signaled, otherwise false.
  // If the event is signalled and was constructed with the Auto Mode
  // then the signalled state will be automatically cleared upon returning.
  MARL_NO_EXPORT inline bool test() const;

  // isSignalled() returns true if the event is signaled, otherwise false.
  // Unlike test() the signal is not automatically cleared when the event was
  // constructed with the Auto Mode.
  // Note: No lock is held after bool() returns, so the event state may
  // immediately change after returning. Use with caution.
  MARL_NO_EXPORT inline bool isSignalled() const;

  // any returns an event that is automatically signalled whenever any of the
  // events in the list are signalled.
  template <typename Iterator>
  MARL_NO_EXPORT inline static Event any(Mode mode,
                                         const Iterator& begin,
                                         const Iterator& end);

  // any returns an event that is automatically signalled whenever any of the
  // events in the list are signalled.
  // This overload defaults to using the Auto mode.
  template <typename Iterator>
  MARL_NO_EXPORT inline static Event any(const Iterator& begin,
                                         const Iterator& end);

 private:
  friend class WeakEvent;
  struct Shared {
    MARL_NO_EXPORT inline Shared(Allocator* allocator,
                                 Mode mode,
                                 bool initialState);
    MARL_NO_EXPORT inline void signal();
    MARL_NO_EXPORT inline void wait();

    template <typename Rep, typename Period>
    MARL_NO_EXPORT inline bool wait_for(
        const std::chrono::duration<Rep, Period>& duration);

    template <typename Clock, typename Duration>
    MARL_NO_EXPORT inline bool wait_until(
        const std::chrono::time_point<Clock, Duration>& timeout);

    // Deps is the stack of dependents that signal() still has to signal.
    using Deps = containers::vector<marl::shared_ptr<Shared>, 4>;

    // signalSelfLocked() marks this event as signalled and wakes its waiters.
    // Returns true if the event transitioned from the unsignalled to the
    // signalled state; false if it was already signalled.
    // mutex must be held.
    MARL_NO_EXPORT inline bool signalSelfLocked();

    // addDependentLocked() registers a dependent event (see Event::any()).
    // mutex must be held.
    MARL_NO_EXPORT inline void addDependentLocked(
        const marl::shared_ptr<Shared>& dependent);

    // pruneDepsLocked() removes the dependents that have been destroyed since
    // the last scan. mutex must be held.
    MARL_NO_EXPORT inline void pruneDepsLocked();

    // snapshotDepsLocked() prunes the destroyed dependents and pushes the live
    // ones onto out. mutex must be held.
    MARL_NO_EXPORT inline void snapshotDepsLocked(Deps& out);

    marl::mutex mutex;
    ConditionVariable cv;
    // deps holds the dependents of this event (see Event::any()).
    // Weak references are used on purpose: an event must not keep the events
    // that depend on it alive. An any() event is typically short lived, while
    // the events it depends on may live for the lifetime of the process, so
    // strong references would leak every any() event ever created.
    containers::vector<marl::weak_ptr<Shared>, 1> deps;
    // liveDeps is the number of entries in deps that were alive when the list
    // was last scanned. It is used to amortize the pruning of dependents: deps
    // is only rescanned once it has grown to at least twice this size, which
    // keeps the total pruning cost linear in the number of registrations.
    size_t liveDeps = 0;
    const Mode mode;
    bool signalled;
  };
  MARL_NO_EXPORT inline Event(marl::shared_ptr<Shared> shared)
   : shared(std::move(shared)) {}
  marl::shared_ptr<Shared> shared;
};

class WeakEvent
{
  public:
    MARL_NO_EXPORT inline WeakEvent() = default;
    MARL_NO_EXPORT inline WeakEvent(const Event& event) { shared = event.shared; }
    MARL_NO_EXPORT inline WeakEvent(const WeakEvent& other) { shared = other.shared; }
    MARL_NO_EXPORT inline WeakEvent(WeakEvent&& other) { shared = std::move(other.shared); }
    MARL_NO_EXPORT inline WeakEvent& operator=(const WeakEvent& other) { shared = other.shared; return *this; }
    MARL_NO_EXPORT inline WeakEvent& operator=(WeakEvent&& other) { shared = std::move(other.shared); return *this; }
    MARL_NO_EXPORT inline bool expired() const { return shared.expired(); }
    MARL_NO_EXPORT inline bool operator==(const WeakEvent& other) const { return shared.lock() == other.shared.lock(); }
    Event lock() const { return Event(shared.lock()); }
  private:
  marl::weak_ptr<Event::Shared> shared;
};

Event::Shared::Shared(Allocator* allocator, Mode mode, bool initialState)
    : cv(allocator), mode(mode), signalled(initialState) {}

bool Event::Shared::signalSelfLocked() {
  if (signalled) {
    return false;
  }
  signalled = true;
  if (mode == Mode::Auto) {
    cv.notify_one();
  } else {
    cv.notify_all();
  }
  return true;
}

void Event::Shared::pruneDepsLocked() {
  size_t live = 0;
  for (size_t i = 0; i < deps.size(); i++) {
    if (deps[i].expired()) {
      continue;
    }
    if (live != i) {
      deps[live] = std::move(deps[i]);
    }
    live++;
  }
  while (deps.size() > live) {
    deps.pop_back();
  }
  liveDeps = live;
}

void Event::Shared::addDependentLocked(
    const marl::shared_ptr<Shared>& dependent) {
  // Prune once the list has at least doubled since the last scan. Pruning on
  // every registration would make registering n dependents cost O(n^2), while
  // never pruning would make repeated any() calls on long lived events grow the
  // list (and the memory it holds) without bound.
  if (deps.size() >= 8 && deps.size() >= liveDeps * 2) {
    pruneDepsLocked();
  }
  deps.emplace_back(marl::weak_ptr<Shared>(dependent));
}

void Event::Shared::snapshotDepsLocked(Deps& out) {
  // Take a strong reference on every live dependent, pruning the entries of the
  // dependents that have already been destroyed.
  const size_t base = out.size();
  size_t live = 0;
  for (size_t i = 0; i < deps.size(); i++) {
    auto dependent = deps[i].lock();
    if (dependent == nullptr) {
      continue;
    }
    if (live != i) {
      deps[live] = std::move(deps[i]);
    }
    live++;
    out.emplace_back(std::move(dependent));
  }
  while (deps.size() > live) {
    deps.pop_back();
  }
  liveDeps = live;
  // Reverse the snapshot so that popping the stack signals the dependents in
  // registration order, which is the order the former recursive implementation
  // used.
  std::reverse(out.begin() + base, out.end());
}

void Event::Shared::signal() {
  // The dependents are signalled iteratively, and outside of this event's mutex:
  // - An any() chain can be arbitrarily long, and recursing through it would
  //   consume the (usually small) fiber stack.
  // - Holding this event's mutex while acquiring the mutex of a dependent nests
  //   one lock inside the other, so two dependency graphs that are signalled
  //   concurrently in opposite orders can deadlock.
  Deps pending;
  {
    marl::lock lock(mutex);
    if (!signalSelfLocked()) {
      return;
    }
    if (deps.size() > 0) {
      // Fast path for events that nothing depends on (latches, wait groups,
      // plain events, ...): skip the snapshot entirely.
      snapshotDepsLocked(pending);
    }
  }
  while (pending.size() > 0) {
    auto dependent = containers::take(pending);
    marl::lock lock(dependent->mutex);
    if (!dependent->signalSelfLocked()) {
      continue;
    }
    if (dependent->deps.size() > 0) {
      dependent->snapshotDepsLocked(pending);
    }
  }
}

void Event::Shared::wait() {
  marl::lock lock(mutex);
  cv.wait(lock, [&] { return signalled; });
  if (mode == Mode::Auto) {
    signalled = false;
  }
}

template <typename Rep, typename Period>
bool Event::Shared::wait_for(
    const std::chrono::duration<Rep, Period>& duration) {
  marl::lock lock(mutex);
  if (!cv.wait_for(lock, duration, [&] { return signalled; })) {
    return false;
  }
  if (mode == Mode::Auto) {
    signalled = false;
  }
  return true;
}

template <typename Clock, typename Duration>
bool Event::Shared::wait_until(
    const std::chrono::time_point<Clock, Duration>& timeout) {
  marl::lock lock(mutex);
  if (!cv.wait_until(lock, timeout, [&] { return signalled; })) {
    return false;
  }
  if (mode == Mode::Auto) {
    signalled = false;
  }
  return true;
}

Event::Event(Mode mode /* = Mode::Auto */,
             bool initialState /* = false */,
             Allocator* allocator /* = Allocator::Default */)
    : shared(allocator->make_shared<Shared>(allocator, mode, initialState)) {}

void Event::signal() const {
  shared->signal();
}

void Event::clear() const {
  marl::lock lock(shared->mutex);
  shared->signalled = false;
}

void Event::wait() const {
  shared->wait();
}

template <typename Rep, typename Period>
bool Event::wait_for(const std::chrono::duration<Rep, Period>& duration) const {
  return shared->wait_for(duration);
}

template <typename Clock, typename Duration>
bool Event::wait_until(
    const std::chrono::time_point<Clock, Duration>& timeout) const {
  return shared->wait_until(timeout);
}

bool Event::test() const {
  marl::lock lock(shared->mutex);
  if (!shared->signalled) {
    return false;
  }
  if (shared->mode == Mode::Auto) {
    shared->signalled = false;
  }
  return true;
}

bool Event::isSignalled() const {
  marl::lock lock(shared->mutex);
  return shared->signalled;
}

template <typename Iterator>
Event Event::any(Mode mode, const Iterator& begin, const Iterator& end) {
  Event any(mode, false);
  bool signalled = false;
  for (auto it = begin; it != end; it++) {
    auto source = it->shared;
    {
      marl::lock lock(source->mutex);
      signalled = signalled || source->signalled;
      // Only a weak reference is kept to the dependent event (see Shared::deps).
      source->addDependentLocked(any.shared);
    }
  }
  if (signalled) {
    // Signal outside of the mutex of the source events: signal() acquires the
    // mutex of the dependents, and nesting those inside the mutex of a source is
    // what allows concurrently signalled dependency graphs to deadlock.
    any.signal();
  }
  return any;
}

template <typename Iterator>
Event Event::any(const Iterator& begin, const Iterator& end) {
  return any(Mode::Auto, begin, end);
}

}  // namespace marl

#endif  // marl_event_h
