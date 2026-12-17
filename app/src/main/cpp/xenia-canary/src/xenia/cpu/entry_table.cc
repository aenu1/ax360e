/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/cpu/entry_table.h"

#include "xenia/base/profiling.h"
#include "xenia/base/threading.h"

namespace xe {
namespace cpu {

EntryTable::EntryTable() = default;

EntryTable::~EntryTable() {
  auto global_lock = global_critical_region_.Acquire();
  for (auto it : map_.Values()) {
    Entry* entry = it;
    delete entry;
  }
}

Entry* EntryTable::Get(uint32_t address) {
  auto global_lock = global_critical_region_.Acquire();
  uint32_t idx = map_.IndexForKey(address);
  if (idx == map_.size() || *map_.KeyAt(idx) != address) {
    return nullptr;
  }
  Entry* entry = *map_.ValueAt(idx);
  if (entry) {
    // TODO(benvanik): wait if needed?
    if (entry->status != Entry::STATUS_READY) {
      entry = nullptr;
    }
  }
  return entry;
}

Entry::Status EntryTable::GetOrCreate(uint32_t address, Entry** out_entry) {
  // TODO(benvanik): replace with a map with wait-free for find.
  // https://github.com/facebook/folly/blob/master/folly/AtomicHashMap.h

  auto global_lock = global_critical_region_.Acquire();

  uint32_t idx = map_.IndexForKey(address);

  Entry* entry = idx != map_.size() && *map_.KeyAt(idx) == address
                     ? *map_.ValueAt(idx)
                     : nullptr;
  Entry::Status status;
  if (entry) {
    // If we aren't ready yet spin and wait.
    if (entry->status == Entry::STATUS_COMPILING) {
      // chrispy: i think this is dead code, if we are compiling we're holding
      // the global lock, arent we? so we wouldnt be executing here
      // 不是死代码：建条目的线程放手之后才去生成，生成的途中还要一次又一次
      // 地拿全局锁（查模块、登记结果）。等的人不能攥着这把锁空转——一放手
      // 又马上抢回去，生成的线程就永远排不上，两边一起卡死在这儿（两条
      // 线程同时第一次调同一个导出时会碰上）。前几圈只让出一下，多数时候
      // 马上就好；之后真的睡一会儿，把锁让出去。
      uint32_t spins = 0;
      do {
        global_lock.unlock();
        if (++spins < 16) {
          xe::threading::MaybeYield();
        } else {
          xe::threading::Sleep(std::chrono::milliseconds(1));
        }
        global_lock.lock();
      } while (entry->status == Entry::STATUS_COMPILING);
    }
    status = entry->status;
  } else {
    // Create and return for initialization.
    entry = new Entry();
    entry->address = address;
    entry->end_address = 0;
    entry->status = Entry::STATUS_COMPILING;
    entry->function = 0;
    map_.InsertAt(address, entry, idx);
    // map_[address] = entry;
    status = Entry::STATUS_NEW;
  }
  global_lock.unlock();
  *out_entry = entry;
  return status;
}

void EntryTable::MarkReady(Entry* entry, Function* function,
                           uint32_t end_address) {
  auto global_lock = global_critical_region_.Acquire();
  entry->function = function;
  entry->end_address = end_address;
  entry->status = Entry::STATUS_READY;
}

void EntryTable::MarkFailed(Entry* entry) {
  auto global_lock = global_critical_region_.Acquire();
  entry->status = Entry::STATUS_FAILED;
}

void EntryTable::Delete(uint32_t address) {
  auto global_lock = global_critical_region_.Acquire();
  // doesnt this leak memory by not deleting the entry?
  uint32_t idx = map_.IndexForKey(address);
  if (idx != map_.size() && *map_.KeyAt(idx) == address) {
    map_.EraseAt(idx);
  }
}

std::vector<Function*> EntryTable::FindWithAddress(uint32_t address) {
  auto global_lock = global_critical_region_.Acquire();
  std::vector<Function*> fns;
  for (auto& it : map_.Values()) {
    Entry* entry = it;
    if (address >= entry->address && address <= entry->end_address) {
      if (entry->status == Entry::STATUS_READY) {
        fns.push_back(entry->function);
      }
    }
  }
  return fns;
}
}  // namespace cpu
}  // namespace xe
