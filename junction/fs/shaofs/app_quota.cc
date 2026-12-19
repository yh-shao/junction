#include "app_quota.h"
#include "fs.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>

extern "C" {
#include <runtime/timer.h>
}

namespace {

constexpr unsigned kSlots = SHAOFS_APP_QUOTA_MAX_PROCS;
constexpr uint64_t kWaitPollUs = 1000;
constexpr int64_t kBatchIops = 64;
constexpr int64_t kBatchBytes = 256 * 1024;

struct Tokens {
  int64_t iops;
  int64_t bytes;

  bool Covers(Tokens cost) const {
    return iops >= cost.iops && bytes >= cost.bytes;
  }

  void Debit(Tokens cost) {
    iops -= cost.iops;
    bytes -= cost.bytes;
  }
};

struct LocalEntry {
  pid_t pid;
  uint64_t slot_gen;
  uint64_t epoch;
  Tokens balance;
};

spinlock_t registry_lock = SPINLOCK_INITIALIZER;
LocalEntry local_entries[NCPU][kSlots];

// The registry owns PID bindings. Only ProcessFinish (last thread) removes
// them, so an issuing uthread can retain the slot across timer sleeps.
uproc_quota_slot *FindOrCreate(uproc_quota_control &control, pid_t pid) {
  unsigned home = static_cast<unsigned>(pid) % kSlots;
  auto &first = control.slots[home];
  if (likely(__atomic_load_n(&first.pid, __ATOMIC_ACQUIRE) == pid))
    return &first;

  SpinGuardNP registry(&registry_lock);
  uproc_quota_slot *available = nullptr;
  for (unsigned i = 0; i < kSlots; ++i) {
    auto &slot = control.slots[(home + i) % kSlots];
    if (slot.pid == pid) return &slot;
    if (!available && atomic64_read(&slot.state) == UPROC_QUOTA_SLOT_FREE)
      available = &slot;
  }
  if (!available) return nullptr;

  SpinGuard guard(&available->lock);
  // Both dimensions start zeroed and are cleared on the previous PID's exit.
  available->last_active_epoch = 0;
  available->priority = SCHED_PRIO_LC;
  ++available->slot_gen;
  atomic64_write(&available->state, UPROC_QUOTA_SLOT_ACTIVE);
  __atomic_store_n(&available->pid, pid, __ATOMIC_RELEASE);
  return available;
}

int64_t Batch(int64_t need, int64_t quota, int64_t minimum) {
  return need > 0 ? std::max({need, minimum, quota / 10}) : 0;
}

// The caller holds the source lock. Commit both dimensions or neither.
bool Pull(Tokens &local, Tokens need, Tokens batch, int64_t &iops,
          int64_t &bytes, Tokens reserve = {}) {
  Tokens available{std::max<int64_t>(iops - reserve.iops, 0),
                   std::max<int64_t>(bytes - reserve.bytes, 0)};
  if (!available.Covers(need)) return false;

  int64_t take_iops = std::min(batch.iops, available.iops);
  int64_t take_bytes = std::min(batch.bytes, available.bytes);
  iops -= take_iops;
  bytes -= take_bytes;
  local.iops += take_iops;
  local.bytes += take_bytes;
  return true;
}

bool RefillLocal(uproc_quota_control &control, uproc_quota_slot &slot,
                 Tokens &local, Tokens cost) {
  Tokens need{std::max<int64_t>(cost.iops - local.iops, 0),
              std::max<int64_t>(cost.bytes - local.bytes, 0)};
  Tokens batch{Batch(need.iops, slot.iops.quota, kBatchIops),
               Batch(need.bytes, slot.bytes.quota, kBatchBytes)};
  if (Pull(local, need, batch, slot.iops.bucket, slot.bytes.bucket)) return true;
  if (atomic64_read(&control.mode) != STORAGE_APP_QUOTA_MODE_ELASTIC)
    return false;

  Tokens reserve{};
  if (slot.priority == SCHED_PRIO_BE) {
    reserve.iops = static_cast<int64_t>(control.configured_iops_cap * VIP_RSV);
    reserve.bytes = static_cast<int64_t>(control.configured_bytes_cap * VIP_RSV);
  }
  auto &pool = control.global_pool;
  SpinGuard guard(&pool.lock);
  return Pull(local, need, batch, pool.iops, pool.bytes, reserve);
}

}  // namespace

int shaofs_app_quota_wait(pid_t pid, size_t bytes) {
  if (!bytes || !runtime_info) return 0;
  auto &control = runtime_info->uproc_quota;
  if (!atomic64_read(&control.enabled)) return 0;
  if (unlikely(bytes > INT64_MAX)) return -EOVERFLOW;

  const uint64_t sleep_us = std::min(control.refill_us, kWaitPollUs);
  uproc_quota_slot *slot;
  while (!(slot = FindOrCreate(control, pid))) timer_sleep(sleep_us);

  const unsigned index = slot - control.slots;
  const Tokens cost{static_cast<int64_t>((bytes - 1) / BLOCK_SIZE + 1),
                    static_cast<int64_t>(bytes)};

  uint64_t gen = 0;
  bool waiting = false;
  for (;;) {
    long observed;
    {
      kguard k;
      BUG_ON(k->curr_cpu >= NCPU);
      auto &local = local_entries[k->curr_cpu][index];
      if (!waiting) {
        gen = slot->slot_gen;
        // Count new requests once, including local hits.
        __atomic_fetch_add(&slot->iops.demand, cost.iops, __ATOMIC_RELAXED);
        __atomic_fetch_add(&slot->bytes.demand, cost.bytes, __ATOMIC_RELAXED);
        if (local.pid == pid && local.slot_gen == gen &&
            local.epoch == __atomic_load_n(&slot->iops.epoch, __ATOMIC_ACQUIRE) &&
            local.balance.Covers(cost)) {
          local.balance.Debit(cost);
          return 0;
        }
      }

      observed = atomic64_read(&control.wake_epoch);
      SpinGuard guard(&slot->lock);
      if (unlikely(slot->slot_gen != gen)) {
        if (waiting && atomic64_dec_and_test(&slot->waiting_count))
          atomic64_write(&slot->state, UPROC_QUOTA_SLOT_FREE);
        return -ESRCH;
      }

      // Refill may have run between the fast path and taking the slot lock.
      uint64_t epoch = __atomic_load_n(&slot->iops.epoch, __ATOMIC_RELAXED);
      if (local.pid != pid || local.slot_gen != gen || local.epoch != epoch)
        local = {pid, gen, epoch, {}};

      if (RefillLocal(control, *slot, local.balance, cost)) {
        if (waiting) atomic64_dec(&slot->waiting_count);
        local.balance.Debit(cost);
        return 0;
      }
      if (!waiting) {
        atomic64_inc(&slot->waiting_count);
        waiting = true;
      }
    }
    if (observed == atomic64_read(&control.wake_epoch)) timer_sleep(sleep_us);
  }
}

void shaofs_app_quota_on_proc_exit(pid_t pid) {
  if (!runtime_info) return;
  auto &control = runtime_info->uproc_quota;
  if (!atomic64_read(&control.enabled)) return;

  SpinGuardNP registry(&registry_lock);
  for (auto &slot : control.slots) {
    if (slot.pid != pid) continue;
    SpinGuard guard(&slot.lock);
    __atomic_store_n(&slot.pid, 0, __ATOMIC_RELEASE);
    ++slot.slot_gen;
    slot.iops = {};
    slot.bytes = {};
    atomic64_write(&slot.state, atomic64_read(&slot.waiting_count) ?
                   UPROC_QUOTA_SLOT_RETIRING : UPROC_QUOTA_SLOT_FREE);
    atomic64_inc(&control.wake_epoch);
    return;
  }
}
