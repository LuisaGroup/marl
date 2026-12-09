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

#ifndef marl_blocking_call_h
#define marl_blocking_call_h

#include "export.h"
#include "scheduler.h"
#include "waitgroup.h"

#include <memory>       // std::addressof
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

namespace marl {
namespace detail {

// BlockingCallStorage holds the result of a call made on another thread.
//
// The return value is constructed in-place (via std::optional::emplace) instead
// of default-constructing it and assigning to it afterwards: a default
// constructed result is not required, and neither is copy-assignability.
// Reference return types are stored as a pointer.
template <typename RETURN_TYPE>
class BlockingCallStorage {
 public:
  template <typename V>
  MARL_NO_EXPORT inline void emplace(V&& value) {
    result.emplace(std::forward<V>(value));
  }

  MARL_NO_EXPORT inline RETURN_TYPE get() { return std::move(*result); }

 private:
  std::optional<RETURN_TYPE> result;
};

template <typename RETURN_TYPE>
class BlockingCallStorage<RETURN_TYPE&> {
 public:
  MARL_NO_EXPORT inline void emplace(RETURN_TYPE& value) {
    result = std::addressof(value);
  }

  MARL_NO_EXPORT inline RETURN_TYPE& get() { return *result; }

 private:
  RETURN_TYPE* result = nullptr;
};

template <typename RETURN_TYPE>
class OnNewThread {
 public:
  template <typename F, typename... Args>
  MARL_NO_EXPORT inline static RETURN_TYPE call(F&& f, Args&&... args) {
    BlockingCallStorage<RETURN_TYPE> result;
    WaitGroup wg(1);
    auto scheduler = Scheduler::get();
    auto thread = std::thread(
        [&, wg](auto&&... a) {
          if (scheduler != nullptr) {
            scheduler->bind();
          }
          result.emplace(f(std::forward<decltype(a)>(a)...));
          if (scheduler != nullptr) {
            Scheduler::unbind();
          }
          wg.done();
        },
        std::forward<Args>(args)...);
    wg.wait();
    thread.join();
    return result.get();
  }
};

template <>
class OnNewThread<void> {
 public:
  template <typename F, typename... Args>
  MARL_NO_EXPORT inline static void call(F&& f, Args&&... args) {
    WaitGroup wg(1);
    auto scheduler = Scheduler::get();
    auto thread = std::thread(
        [&, wg](auto&&... a) {
          if (scheduler != nullptr) {
            scheduler->bind();
          }
          f(std::forward<decltype(a)>(a)...);
          if (scheduler != nullptr) {
            Scheduler::unbind();
          }
          wg.done();
        },
        std::forward<Args>(args)...);
    wg.wait();
    thread.join();
  }
};

}  // namespace detail

// blocking_call() calls the function F on a new thread, yielding this fiber
// to execute other tasks until F has returned.
//
// Example:
//
//  void runABlockingFunctionOnATask()
//  {
//      // Schedule a task that calls a blocking, non-yielding function.
//      marl::schedule([=] {
//          // call_blocking_function() may block indefinitely.
//          // Ensure this call does not block other tasks from running.
//          auto result = marl::blocking_call(call_blocking_function);
//          // call_blocking_function() has now returned.
//          // result holds the return value of the blocking function call.
//      });
//  }
//
// Note that, exactly like std::thread, arguments are decay-copied into the
// spawned thread, and are passed on to F as rvalues. Use std::ref() to pass a
// reference. The return type may be void, a reference, or any type that is
// movable or copyable (it is *not* required to be default constructible).
template <typename F, typename... Args>
MARL_NO_EXPORT auto inline blocking_call(F&& f, Args&&... args)
    -> std::invoke_result_t<F, Args...> {
  return detail::OnNewThread<std::invoke_result_t<F, Args...>>::call(
      std::forward<F>(f), std::forward<Args>(args)...);
}

}  // namespace marl

#endif  // marl_blocking_call_h
