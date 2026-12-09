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

#ifndef marl_future_h
#define marl_future_h

#include <optional>
#include <chrono>
#include "conditionvariable.h"
#include "containers.h"
#include "export.h"
#include "memory.h"

#ifdef MARL_USE_SYSTEM_STL
#include <optional>
#else
#include <EASTL/optional.h>
#endif

namespace marl {

#ifdef MARL_USE_SYSTEM_STL
using std::optional;
using std::shared_ptr;
using std::is_constructible_v;
#else
using eastl::optional;
using eastl::shared_ptr;
using eastl::is_constructible_v;
#endif

// Future is a synchronization primitive used to block until a signal is raised.
template <typename T>
class Future {
 public:
  Future(Allocator* allocator = Allocator::Default);
  template <typename... Args>
    requires(marl::is_constructible_v<T, Args && ...>)
  void signal(Args&&...) const;

  // clear() clears the signaled state.
  void clear() const;

  // wait() blocks until the event is signaled.
  // The returned reference points to the object that was published by the
  // signal() call that satisfied this wait(). It stays valid until the last
  // Future sharing the same state is destroyed, even if the state is cleared or
  // signalled again in the meantime.
  [[nodiscard]] T& wait() const;

  // test() returns true if the event is signaled, otherwise false.
  // If the event is signalled and was constructed with the Auto Mode
  // then the signalled state will be automatically cleared upon returning.
  [[nodiscard]] bool test() const;

  // isSignalled() returns true if the event is signaled, otherwise false.
  // Unlike test() the signal is not automatically cleared when the event was
  // constructed with the Auto Mode.
  // Note: No lock is held after bool() returns, so the event state may
  // immediately change after returning. Use with caution.
  [[nodiscard]] bool isSignalled() const;

 private:
  struct Shared {
    [[nodiscard]] Shared(Allocator* allocator);
    template <typename... Args>
    void signal(Args&&... args);
    T& wait();
    void clear();

    // Result is a published result of this future. The objects live in `retired`
    // for as long as the Future state lives, which is what allows wait() to hand
    // out a raw reference: replacing the current result cannot destroy an object
    // that an earlier wait() may still be referencing.
    using Result = Allocator::unique_ptr<T>;

    marl::mutex mutex;
    ConditionVariable cv;
    Allocator* const allocator;
    // retired holds every result that has been published by this future, in the
    // order they were published. Results are never released before the Future
    // state is destroyed: a T& returned by an earlier wait() stays valid.
    containers::vector<Result, 1> retired;
    // result points to the current result (owned by `retired`), or nullptr if
    // the future has not been signalled or has been cleared.
    T* result = nullptr;
  };

  // Note: not const so that Future remains copy / move assignable.
  marl::shared_ptr<Shared> shared;
};
template <typename T>
inline Future<T>::Shared::Shared(Allocator* allocator)
    : cv(allocator), allocator(allocator), retired(allocator) {}

template <typename T>
inline T& Future<T>::Shared::wait() {
  marl::lock lock(mutex);
  cv.wait(lock, [&] { return result != nullptr; });
  return *result;
}

template <typename T>
inline Future<T>::Future(Allocator* allocator /* = Allocator::Default */)
    : shared(allocator->make_shared<Shared>(allocator)) {}

template <typename T>
template <typename... Args>
  requires(marl::is_constructible_v<T, Args && ...>)
inline void Future<T>::signal(Args&&... args) const {
  shared->signal(std::forward<Args>(args)...);
}

template <typename T>
template <typename... Args>
inline void Future<T>::Shared::signal(Args&&... args) {
  // Construct the new result before taking the lock: this runs user code (a
  // constructor of T) which must not be able to re-enter this state.
  auto next = allocator->make_unique<T>(std::forward<Args>(args)...);
  marl::lock lock(mutex);
  retired.emplace_back(std::move(next));
  result = retired.back().get();
  cv.notify_all();
}

template <typename T>
inline void Future<T>::Shared::clear() {
  marl::lock lock(mutex);
  // The result object is deliberately not destroyed here: it is retained by
  // `retired` until this state is destroyed, so that a reference returned by an
  // earlier wait() cannot dangle.
  result = nullptr;
}

template <typename T>
inline void Future<T>::clear() const {
  shared->clear();
}

template <typename T>
inline T& Future<T>::wait() const {
  return shared->wait();
}

template <typename T>
inline bool Future<T>::test() const {
  marl::lock lock(shared->mutex);
  return shared->result != nullptr;
}

template <typename T>
inline bool Future<T>::isSignalled() const {
  marl::lock lock(shared->mutex);
  return shared->result != nullptr;
}

}  // namespace marl

#endif  // marl_event_h
