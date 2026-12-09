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

#ifndef marl_pool_h
#define marl_pool_h

#include "conditionvariable.h"
#include "debug.h"
#include "memory.h"
#include "mutex.h"

#include <atomic>

namespace marl {

// PoolPolicy controls whether pool items are constructed and destructed each
// time they are borrowed from and returned to a pool, or whether they persist
// constructed for the lifetime of the pool.
enum class PoolPolicy {
  // Call the Pool items constructor on borrow(), and destruct the item
  // when the item is returned.
  Reconstruct,

  // Construct and destruct all items once for the lifetime of the Pool.
  // Items will keep their state between loans.
  Preserve,
};

////////////////////////////////////////////////////////////////////////////////
// Pool<T>
////////////////////////////////////////////////////////////////////////////////

// Pool is the abstract base class for BoundedPool<> and UnboundedPool<>.
template <typename T>
class Pool {
 protected:
  struct Item;
  class Storage;

 public:
  // A Loan is returned by the pool's borrow() function.
  // Loans track the number of references to the loaned item, and return the
  // item to the pool when the final Loan reference is dropped.
  class Loan {
   public:
    MARL_NO_EXPORT inline Loan() = default;
    MARL_NO_EXPORT inline Loan(Item*, const marl::shared_ptr<Storage>&);
    MARL_NO_EXPORT inline Loan(const Loan&);
    MARL_NO_EXPORT inline Loan(Loan&&);
    MARL_NO_EXPORT inline ~Loan();
    MARL_NO_EXPORT inline Loan& operator=(const Loan&);
    MARL_NO_EXPORT inline Loan& operator=(Loan&&);
    MARL_NO_EXPORT inline T& operator*();
    MARL_NO_EXPORT inline T* operator->() const;
    MARL_NO_EXPORT inline T* get() const;
    MARL_NO_EXPORT inline void reset();

   private:
    Item* item = nullptr;
    marl::shared_ptr<Storage> storage;
  };

 protected:
  Pool() = default;

  // The shared storage between the pool and all loans.
  class Storage {
   public:
    virtual ~Storage() = default;
    virtual void return_(Item*) = 0;
  };

  // The backing data of a single item in the pool.
  struct Item {
    // get() returns a pointer to the item's data.
    MARL_NO_EXPORT inline T* get();

    // construct() calls the constructor on the item's data.
    MARL_NO_EXPORT inline void construct();

    // destruct() calls the destructor on the item's data.
    MARL_NO_EXPORT inline void destruct();

    using Data = typename aligned_storage<sizeof(T), alignof(T)>::type;
    Data data;
    std::atomic<int> refcount = {0};
    Item* next = nullptr;  // pointer to the next free item in the pool.
  };
};

// Loan<T> is an alias to Pool<T>::Loan.
template <typename T>
using Loan = typename Pool<T>::Loan;

////////////////////////////////////////////////////////////////////////////////
// Pool<T>::Item
////////////////////////////////////////////////////////////////////////////////
template <typename T>
T* Pool<T>::Item::get() {
  return reinterpret_cast<T*>(&data);
}

template <typename T>
void Pool<T>::Item::construct() {
  new (&data) T;
}

template <typename T>
void Pool<T>::Item::destruct() {
  get()->~T();
}

////////////////////////////////////////////////////////////////////////////////
// Pool<T>::Loan
////////////////////////////////////////////////////////////////////////////////
template <typename T>
Pool<T>::Loan::Loan(Item* item, const marl::shared_ptr<Storage>& storage)
    : item(item), storage(storage) {
  item->refcount++;
}

template <typename T>
Pool<T>::Loan::Loan(const Loan& other)
    : item(other.item), storage(other.storage) {
  if (item != nullptr) {
    item->refcount++;
  }
}

template <typename T>
Pool<T>::Loan::Loan(Loan&& other) : item(other.item), storage(other.storage) {
  other.item = nullptr;
  other.storage = nullptr;
}

template <typename T>
Pool<T>::Loan::~Loan() {
  reset();
}

template <typename T>
void Pool<T>::Loan::reset() {
  if (item != nullptr) {
    auto refs = --item->refcount;
    MARL_ASSERT(refs >= 0, "reset() called on zero-ref pool item");
    if (refs == 0) {
      storage->return_(item);
    }
    item = nullptr;
    storage = nullptr;
  }
}

template <typename T>
typename Pool<T>::Loan& Pool<T>::Loan::operator=(const Loan& rhs) {
  if (this == &rhs) {
    return *this;
  }
  reset();
  if (rhs.item != nullptr) {
    item = rhs.item;
    storage = rhs.storage;
    rhs.item->refcount++;
  }
  return *this;
}

template <typename T>
typename Pool<T>::Loan& Pool<T>::Loan::operator=(Loan&& rhs) {
  if (this == &rhs) {
    return *this;
  }
  reset();
  marl::swap(item, rhs.item);
  marl::swap(storage, rhs.storage);
  return *this;
}

template <typename T>
T& Pool<T>::Loan::operator*() {
  return *item->get();
}

template <typename T>
T* Pool<T>::Loan::operator->() const {
  return item->get();
}

template <typename T>
T* Pool<T>::Loan::get() const {
  return item ? item->get() : nullptr;
}

////////////////////////////////////////////////////////////////////////////////
// BoundedPool<T, N, POLICY>
////////////////////////////////////////////////////////////////////////////////

// BoundedPool<T, N, POLICY> is a pool of items of type T, with a maximum
// capacity of N items.
// BoundedPool<> is initially populated with N default-constructed items.
// POLICY controls whether pool items are constructed and destructed each
// time they are borrowed from and returned to the pool.
template <typename T, int N, PoolPolicy POLICY = PoolPolicy::Reconstruct>
class BoundedPool : public Pool<T> {
 public:
  using Item = typename Pool<T>::Item;
  using Loan = typename Pool<T>::Loan;

  MARL_NO_EXPORT inline BoundedPool(Allocator* allocator = Allocator::Default);

  // borrow() borrows a single item from the pool, blocking until an item is
  // returned if the pool is empty.
  MARL_NO_EXPORT inline Loan borrow() const;

  // borrow() borrows count items from the pool, blocking until there are at
  // least count items in the pool. The function f() is called with each
  // borrowed item.
  // F must be a function with the signature: void(T&&)
  template <typename F>
  MARL_NO_EXPORT inline void borrow(size_t count, const F& f) const;

  // tryBorrow() attempts to borrow a single item from the pool without
  // blocking.
  // The boolean of the returned pair is true on success, or false if the pool
  // is empty.
  MARL_NO_EXPORT inline marl::pair<Loan, bool> tryBorrow() const;

 private:
  class Storage : public Pool<T>::Storage {
   public:
    MARL_NO_EXPORT inline Storage(Allocator* allocator);
    MARL_NO_EXPORT inline ~Storage();
    MARL_NO_EXPORT inline void return_(Item*) override;

    // pushFree() pushes an item onto the free list.
    // The mutex must be held by the caller.
    MARL_NO_EXPORT inline void pushFree(Item*);

    // returnUnused() returns a chain of items that were detached from the free
    // list but never handed out to a borrower, and wakes every waiter.
    MARL_NO_EXPORT inline void returnUnused(Item*);

    Item items[N];
    marl::mutex mutex;
    ConditionVariable returned;
    Item* free = nullptr;
    size_t freeCount = 0;  // Number of items in the free list, guarded by mutex.
  };
  marl::shared_ptr<Storage> storage;
};

template <typename T, int N, PoolPolicy POLICY>
BoundedPool<T, N, POLICY>::Storage::Storage(Allocator* allocator)
    : returned(allocator) {
  for (int i = 0; i < N; i++) {
    if (POLICY == PoolPolicy::Preserve) {
      items[i].construct();
    }
    items[i].next = this->free;
    this->free = &items[i];
  }
  freeCount = static_cast<size_t>(N);
}

template <typename T, int N, PoolPolicy POLICY>
BoundedPool<T, N, POLICY>::Storage::~Storage() {
  if (POLICY == PoolPolicy::Preserve) {
    for (int i = 0; i < N; i++) {
      items[i].destruct();
    }
  }
}

template <typename T, int N, PoolPolicy POLICY>
BoundedPool<T, N, POLICY>::BoundedPool(
    Allocator* allocator /* = Allocator::Default */)
    : storage(allocator->make_shared<Storage>(allocator)) {}

template <typename T, int N, PoolPolicy POLICY>
typename BoundedPool<T, N, POLICY>::Loan BoundedPool<T, N, POLICY>::borrow()
    const {
  Loan out;
  borrow(1, [&](Loan&& loan) { out = std::move(loan); });
  return out;
}

template <typename T, int N, PoolPolicy POLICY>
template <typename F>
void BoundedPool<T, N, POLICY>::borrow(size_t n, const F& f) const {
  if (n == 0) {
    return;
  }
  // A bounded pool only ever owns N items, so a request for more than N can
  // never be satisfied. borrow() returns void and this header is usable with
  // exceptions disabled, so there is no way to report the impossible request:
  // this is a deliberate fail-fast policy. It aborts with a diagnostic in BOTH
  // debug and release builds (marl::fatal() is unconditional, unlike MARL_ASSERT)
  // instead of blocking forever in returned.wait() below, which is what this
  // used to do. Callers must never request more items than the pool owns.
  if (n > static_cast<size_t>(N)) {
    marl::fatal(
        "BoundedPool::borrow() count (%zu) exceeds the pool capacity (%d)\n", n,
        int(N));
    return;  // marl::fatal() is not declared [[noreturn]].
  }
  // Keep the storage alive: as no lock is held across f(), the callback is free
  // to drop the last reference to the pool that owns this storage.
  auto storage = this->storage;
  Item* batch = nullptr;
  {
    // Detach the whole batch in a single critical section. Acquiring all n
    // items all-or-nothing is what makes a borrower that needs several items
    // unable to deadlock against another borrower (hold-and-wait): while it
    // waits it holds nothing at all. The predicate is on the free count rather
    // than on free != nullptr for the same reason.
    marl::lock lock(storage->mutex);
    storage->returned.wait(lock, [&] { return storage->freeCount >= n; });
    for (size_t i = 0; i < n; i++) {
      MARL_ASSERT(storage->free != nullptr,
                  "BoundedPool free list out of sync with freeCount");
      auto item = storage->free;
      storage->free = item->next;
      item->next = batch;
      batch = item;
    }
    storage->freeCount -= n;
  }
  // Returns whatever is still detached but not yet handed out, in case an item
  // constructor or the callback throws. (marl is built with exceptions
  // disabled, but this header may be instantiated by code that is not.)
  struct PutBack {
    Storage* storage;
    Item* items;
    ~PutBack() {
      if (items != nullptr) {
        storage->returnUnused(items);
      }
    }
  } putBack{storage.get(), batch};
  // From here on no lock is held, so nothing below can self-deadlock on the
  // storage mutex: dropping a Loan (which returns its item to this pool),
  // constructing an item and invoking the callback each take that mutex on their
  // own, and the callback may therefore drop loans or borrow from this same pool
  // re-entrantly.
  //
  // That is a *lock* guarantee, not a resource guarantee: this call has already
  // reserved all n items, so a re-entrant borrow is only satisfiable out of
  // whatever is still free. Asking for more than that blocks on this pool until
  // enough items come back - forever if the asking callback is itself the only
  // holder of the missing items. A callback must not reserve items it then
  // re-borrows.
  while (batch != nullptr) {
    auto item = batch;
    if (POLICY == PoolPolicy::Reconstruct) {
      item->construct();
    }
    batch = item->next;
    putBack.items = batch;
    f(std::move(Loan(item, storage)));
  }
}

template <typename T, int N, PoolPolicy POLICY>
marl::pair<typename BoundedPool<T, N, POLICY>::Loan, bool>
BoundedPool<T, N, POLICY>::tryBorrow() const {
  Item* item = nullptr;
  {
    marl::lock lock(storage->mutex);
    if (storage->free == nullptr) {
      return marl::make_pair(Loan(), false);
    }
    item = storage->free;
    storage->free = storage->free->next;
    storage->freeCount--;
  }
  if (POLICY == PoolPolicy::Reconstruct) {
    item->construct();
  }
  return marl::make_pair(Loan(item, storage), true);
}

template <typename T, int N, PoolPolicy POLICY>
void BoundedPool<T, N, POLICY>::Storage::pushFree(Item* item) {
  // freeCount must mirror the free list: more than N entries means an item was
  // returned twice (or was never taken from the list in the first place).
  MARL_ASSERT(freeCount < static_cast<size_t>(N),
              "BoundedPool free count overflow (%zu of %d) - item returned twice?",
              freeCount, int(N));
  item->next = free;
  free = item;
  freeCount++;
}

template <typename T, int N, PoolPolicy POLICY>
void BoundedPool<T, N, POLICY>::Storage::returnUnused(Item* chain) {
  {
    marl::lock lock(mutex);
    while (chain != nullptr) {
      auto item = chain;
      chain = item->next;
      pushFree(item);
    }
  }
  returned.notify_all();
}

template <typename T, int N, PoolPolicy POLICY>
void BoundedPool<T, N, POLICY>::Storage::return_(Item* item) {
  if (POLICY == PoolPolicy::Reconstruct) {
    item->destruct();
  }
  {
    marl::lock lock(mutex);
    pushFree(item);
  }
  // notify_all(): borrowers can wait for different counts (borrow(n)), and a
  // waiter whose predicate is still false consumes the notification, so
  // notify_one() could leave a satisfiable borrower asleep forever.
  returned.notify_all();
}

////////////////////////////////////////////////////////////////////////////////
// UnboundedPool
////////////////////////////////////////////////////////////////////////////////

// UnboundedPool<T, POLICY> is a pool of items of type T.
// UnboundedPool<> will automatically allocate more items if the pool becomes
// empty.
// POLICY controls whether pool items are constructed and destructed each
// time they are borrowed from and returned to the pool.
template <typename T, PoolPolicy POLICY = PoolPolicy::Reconstruct>
class UnboundedPool : public Pool<T> {
 public:
  using Item = typename Pool<T>::Item;
  using Loan = typename Pool<T>::Loan;

  MARL_NO_EXPORT inline UnboundedPool(
      Allocator* allocator = Allocator::Default);

  // borrow() borrows a single item from the pool, automatically allocating
  // more items if the pool is empty.
  // This function does not block.
  MARL_NO_EXPORT inline Loan borrow() const;

  // borrow() borrows count items from the pool, calling the function f() with
  // each borrowed item.
  // F must be a function with the signature: void(T&&)
  // This function does not block.
  template <typename F>
  MARL_NO_EXPORT inline void borrow(size_t n, const F& f) const;

 private:
  class Storage : public Pool<T>::Storage {
   public:
    MARL_NO_EXPORT inline Storage(Allocator* allocator);
    MARL_NO_EXPORT inline ~Storage();
    MARL_NO_EXPORT inline void return_(Item*) override;

    Allocator* allocator;
    marl::mutex mutex;
    containers::vector<Item*, 4> items;
    Item* free = nullptr;
  };

  Allocator* allocator;
  marl::shared_ptr<Storage> storage;
};

template <typename T, PoolPolicy POLICY>
UnboundedPool<T, POLICY>::Storage::Storage(Allocator* allocator)
    : allocator(allocator), items(allocator) {}

template <typename T, PoolPolicy POLICY>
UnboundedPool<T, POLICY>::Storage::~Storage() {
  for (auto item : items) {
    if (POLICY == PoolPolicy::Preserve) {
      item->destruct();
    }
    allocator->destroy(item);
  }
}

template <typename T, PoolPolicy POLICY>
UnboundedPool<T, POLICY>::UnboundedPool(
    Allocator* allocator /* = Allocator::Default */)
    : allocator(allocator),
      storage(allocator->make_shared<Storage>(allocator)) {}

template <typename T, PoolPolicy POLICY>
Loan<T> UnboundedPool<T, POLICY>::borrow() const {
  Loan out;
  borrow(1, [&](Loan&& loan) { out = std::move(loan); });
  return out;
}

template <typename T, PoolPolicy POLICY>
template <typename F>
inline void UnboundedPool<T, POLICY>::borrow(size_t n, const F& f) const {
  if (n == 0) {
    return;
  }
  // Keep the storage alive: no lock is held across f(), so the callback is free
  // to drop the last reference to the pool that owns it.
  auto storage = this->storage;
  // This pool can always allocate another item, so borrowing one item at a time
  // can never deadlock another borrower (no hold-and-wait) and it keeps the
  // pool's high-water mark at the number of concurrently live loans, exactly as
  // before. Each item is detached under the mutex and handed out after the mutex
  // is released: constructing an item, invoking the callback and dropping a Loan
  // (which returns the item to this same pool) all happen unlocked, so they can
  // no longer self-deadlock on the storage mutex.
  for (size_t i = 0; i < n; i++) {
    Item* item = nullptr;
    {
      marl::lock lock(storage->mutex);
      if (storage->free == nullptr) {
        auto count = std::max<size_t>(storage->items.size(), 32);
        for (size_t j = 0; j < count; j++) {
          auto allocated = allocator->create<Item>();
          if (POLICY == PoolPolicy::Preserve) {
            allocated->construct();
          }
          storage->items.push_back(allocated);
          allocated->next = storage->free;
          storage->free = allocated;
        }
      }
      item = storage->free;
      storage->free = item->next;
    }
    if (POLICY == PoolPolicy::Reconstruct) {
      item->construct();
    }
    f(std::move(Loan(item, storage)));
  }
}

template <typename T, PoolPolicy POLICY>
void UnboundedPool<T, POLICY>::Storage::return_(Item* item) {
  if (POLICY == PoolPolicy::Reconstruct) {
    item->destruct();
  }
  marl::lock lock(mutex);
  item->next = free;
  free = item;
}

}  // namespace marl

#endif  // marl_pool_h
