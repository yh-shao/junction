#include "app_quota.h"
#include "utili.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

extern "C" {
#include <iokernel/quota.h>
#include <runtime/timer.h>
}

static constexpr size_t kAppQuotaMaxApps = 256;
static constexpr uint64_t kAppQuotaIdleEpochs = 2;
static constexpr uint64_t kAppQuotaWaitPollUs = 1000;
static constexpr int64_t kAppQuotaLocalBatchIops = 64;
static constexpr int64_t kAppQuotaLocalBatchBytes = 256 * 1024;

struct AppQuotaEntry {
    bool used;
    pid_t pid;
    int64_t iops_tokens;
    int64_t bytes_tokens;
    uint64_t last_seen_epoch;
    uint64_t demand_iops;
    uint64_t demand_bytes;
};

struct AppQuotaLocalEntry {
    bool used;
    pid_t pid;
    int64_t iops_tokens;
    int64_t bytes_tokens;
    uint64_t expires_us;
    uint64_t pending_iops;
    uint64_t pending_bytes;
};

static spinlock_t app_quota_lock = SPINLOCK_INITIALIZER;
static AppQuotaEntry app_quota_entries[kAppQuotaMaxApps];
static bool app_quota_initialized;
static uint64_t app_quota_epoch;
static uint64_t app_quota_epoch_deadline_us;
static AppQuotaLocalEntry app_quota_local_entries[NCPU][kAppQuotaMaxApps];

static inline int64_t app_quota_rate_to_epoch(uint64_t rate, uint64_t refill_us)
{
    if (refill_us == 0) refill_us = QUOTA_DEFAULT_REFILL_US;
    uint64_t whole = rate / TO_US;
    uint64_t rem = rate % TO_US;
    uint64_t quota;

    if (whole > (uint64_t)INT64_MAX / refill_us) return INT64_MAX;
    quota = whole * refill_us;
    quota += (rem * refill_us + TO_US - 1) / TO_US;
    if (quota == 0) quota = 1;
    if (quota > (uint64_t)INT64_MAX) return INT64_MAX;
    return (int64_t)quota;
}

static inline uint64_t app_quota_refill_us()
{
    uint64_t refill_us = storage_app_quota_refill_us();
    return refill_us ? refill_us : QUOTA_DEFAULT_REFILL_US;
}

static void app_quota_init_locked(uint64_t now_us)
{
    if (app_quota_initialized) return;
    std::memset(app_quota_entries, 0, sizeof(app_quota_entries));
    app_quota_epoch = 1;
    app_quota_epoch_deadline_us = now_us;
    app_quota_initialized = true;
}

static AppQuotaEntry* app_quota_lookup_locked(pid_t pid, bool* created)
{
    AppQuotaEntry* free_entry = nullptr;
    if (created) *created = false;

    for (size_t i = 0; i < kAppQuotaMaxApps; i++)
    {
        AppQuotaEntry& e = app_quota_entries[i];
        if (e.used && e.pid == pid) return &e;
        if (!e.used && free_entry == nullptr) free_entry = &e;
    }

    if (free_entry == nullptr)
    {
        uint64_t oldest_epoch = UINT64_MAX;
        for (size_t i = 0; i < kAppQuotaMaxApps; i++)
        {
            AppQuotaEntry& e = app_quota_entries[i];
            if (e.last_seen_epoch < oldest_epoch)
            {
                oldest_epoch = e.last_seen_epoch;
                free_entry = &e;
            }
        }
    }

    if (free_entry == nullptr) return nullptr;
    *free_entry = {};
    free_entry->used = true;
    free_entry->pid = pid;
    free_entry->last_seen_epoch = app_quota_epoch;
    if (created) *created = true;
    return free_entry;
}

static size_t app_quota_active_count_locked(uint64_t epoch)
{
    size_t active = 0;
    for (size_t i = 0; i < kAppQuotaMaxApps; i++)
    {
        AppQuotaEntry& e = app_quota_entries[i];
        if (!e.used) continue;
        if (epoch > e.last_seen_epoch + kAppQuotaIdleEpochs)
        {
            e.used = false;
            continue;
        }
        active++;
    }
    return active ? active : 1;
}

static void app_quota_account_locked(AppQuotaEntry* e, uint64_t commands, uint64_t bytes)
{
    if (e == nullptr) return;
    uint64_t iops_cost = commands ? commands : 1;
    uint64_t bytes_cost = bytes;

    if (e->demand_iops <= UINT64_MAX - iops_cost) e->demand_iops += iops_cost;
    else e->demand_iops = UINT64_MAX;

    if (e->demand_bytes <= UINT64_MAX - bytes_cost) e->demand_bytes += bytes_cost;
    else e->demand_bytes = UINT64_MAX;
}

static unsigned int app_quota_local_core()
{
    kguard k;
    if (unlikely(k->curr_cpu >= NCPU)) return 0;
    return k->curr_cpu;
}

static AppQuotaLocalEntry* app_quota_local_lookup(unsigned int core, pid_t pid, bool create)
{
    AppQuotaLocalEntry* free_entry = nullptr;

    for (size_t i = 0; i < kAppQuotaMaxApps; i++)
    {
        AppQuotaLocalEntry& e = app_quota_local_entries[core][i];
        if (e.used && e.pid == pid) return &e;
        if (!e.used && free_entry == nullptr) free_entry = &e;
    }

    if (!create || free_entry == nullptr) return nullptr;
    *free_entry = {};
    free_entry->used = true;
    free_entry->pid = pid;
    return free_entry;
}

static void app_quota_local_account(AppQuotaLocalEntry* e, uint32_t commands, size_t bytes)
{
    if (e == nullptr) return;
    uint64_t iops_cost = commands ? commands : 1;

    if (e->pending_iops <= UINT64_MAX - iops_cost) e->pending_iops += iops_cost;
    else e->pending_iops = UINT64_MAX;

    if (e->pending_bytes <= UINT64_MAX - bytes) e->pending_bytes += bytes;
    else e->pending_bytes = UINT64_MAX;
}

static bool app_quota_local_try_consume(unsigned int core, pid_t pid, uint32_t commands,
                                        size_t bytes, uint64_t now_us)
{
    AppQuotaLocalEntry* e = app_quota_local_lookup(core, pid, false);
    if (e == nullptr) return false;
    if (now_us >= e->expires_us) return false;
    if (bytes > (size_t)INT64_MAX) return false;
    if (commands == 0) commands = 1;

    int64_t iops_cost = (int64_t)commands;
    int64_t byte_cost = (int64_t)bytes;
    if (e->iops_tokens < iops_cost || e->bytes_tokens < byte_cost) return false;

    e->iops_tokens -= iops_cost;
    e->bytes_tokens -= byte_cost;
    app_quota_local_account(e, commands, bytes);
    return true;
}

static void app_quota_local_flush_locked(AppQuotaEntry* global, AppQuotaLocalEntry* local)
{
    if (global == nullptr || local == nullptr) return;
    if (local->pending_iops != 0 || local->pending_bytes != 0)
    {
        app_quota_account_locked(global, local->pending_iops, local->pending_bytes);
        local->pending_iops = 0;
        local->pending_bytes = 0;
    }
}

static int64_t app_quota_elastic_tokens(uint64_t demand, int64_t old_tokens,
                                        int64_t equal_share, int64_t* assigned,
                                        size_t* borrowers)
{
    if (demand == 0)
    {
        (*assigned)++;
        return 1;
    }

    if (old_tokens > 0 && demand < (uint64_t)equal_share)
    {
        int64_t tokens = (int64_t)std::max<uint64_t>(demand, 1);
        *assigned += tokens;
        return tokens;
    }

    (*borrowers)++;
    *assigned += equal_share;
    return equal_share;
}

static void app_quota_refill_iops_locked(AppQuotaEntry** active, size_t active_nr, int64_t total_quota)
{
    if (active_nr == 0) return;
    if (total_quota < 1) total_quota = 1;

    if (storage_app_quota_mode() == STORAGE_QUOTA_MODE_HARD_CAP)
    {
        for (size_t i = 0; i < active_nr; i++) active[i]->iops_tokens = total_quota;
        return;
    }

    int64_t equal_share = std::max<int64_t>(total_quota / (int64_t)active_nr, 1);
    int64_t assigned = 0;
    size_t borrowers = 0;

    for (size_t i = 0; i < active_nr; i++)
        active[i]->iops_tokens = app_quota_elastic_tokens(active[i]->demand_iops,
                                                          active[i]->iops_tokens,
                                                          equal_share,
                                                          &assigned, &borrowers);

    int64_t spare = total_quota > assigned ? total_quota - assigned : 0;
    if (spare == 0 || borrowers == 0) return;

    int64_t share = std::max<int64_t>(spare / (int64_t)borrowers, 1);
    for (size_t i = 0; i < active_nr && spare > 0; i++)
    {
        AppQuotaEntry* e = active[i];
        if (e->demand_iops == 0 || e->iops_tokens < equal_share) continue;
        int64_t grant = std::min<int64_t>(share, spare);
        e->iops_tokens += grant;
        spare -= grant;
    }
}

static void app_quota_refill_bytes_locked(AppQuotaEntry** active, size_t active_nr, int64_t total_quota)
{
    if (active_nr == 0) return;
    if (total_quota < 1) total_quota = 1;

    if (storage_app_quota_mode() == STORAGE_QUOTA_MODE_HARD_CAP)
    {
        for (size_t i = 0; i < active_nr; i++) active[i]->bytes_tokens = total_quota;
        return;
    }

    int64_t equal_share = std::max<int64_t>(total_quota / (int64_t)active_nr, 1);
    int64_t assigned = 0;
    size_t borrowers = 0;

    for (size_t i = 0; i < active_nr; i++)
        active[i]->bytes_tokens = app_quota_elastic_tokens(active[i]->demand_bytes,
                                                           active[i]->bytes_tokens,
                                                           equal_share,
                                                           &assigned, &borrowers);

    int64_t spare = total_quota > assigned ? total_quota - assigned : 0;
    if (spare == 0 || borrowers == 0) return;

    int64_t share = std::max<int64_t>(spare / (int64_t)borrowers, 1);
    for (size_t i = 0; i < active_nr && spare > 0; i++)
    {
        AppQuotaEntry* e = active[i];
        if (e->demand_bytes == 0 || e->bytes_tokens < equal_share) continue;
        int64_t grant = std::min<int64_t>(share, spare);
        e->bytes_tokens += grant;
        spare -= grant;
    }
}

static void app_quota_refill_locked(uint64_t now_us)
{
    app_quota_init_locked(now_us);
    if (now_us < app_quota_epoch_deadline_us) return;

    uint64_t refill_us = app_quota_refill_us();
    if (refill_us == 0) refill_us = QUOTA_DEFAULT_REFILL_US;
    uint64_t elapsed_epochs = (now_us - app_quota_epoch_deadline_us) / refill_us + 1;
    app_quota_epoch += elapsed_epochs;
    app_quota_epoch_deadline_us += elapsed_epochs * refill_us;

    (void)app_quota_active_count_locked(app_quota_epoch);
    AppQuotaEntry* active[kAppQuotaMaxApps];
    size_t active_nr = 0;
    for (size_t i = 0; i < kAppQuotaMaxApps; i++)
        if (app_quota_entries[i].used) active[active_nr++] = &app_quota_entries[i];
    if (active_nr == 0) return;

    int64_t iops_quota = app_quota_rate_to_epoch(storage_app_quota_iops(), refill_us);
    int64_t bytes_quota = app_quota_rate_to_epoch(storage_app_quota_bytes(), refill_us);

    app_quota_refill_iops_locked(active, active_nr, iops_quota);
    app_quota_refill_bytes_locked(active, active_nr, bytes_quota);
    for (size_t i = 0; i < active_nr; i++)
    {
        active[i]->demand_iops = 0;
        active[i]->demand_bytes = 0;
    }
}

static bool app_quota_try_grant_locked(AppQuotaEntry* e, uint32_t commands, size_t bytes,
                                       int64_t* extra_iops, int64_t* extra_bytes)
{
    if (extra_iops != nullptr) *extra_iops = 0;
    if (extra_bytes != nullptr) *extra_bytes = 0;
    if (e == nullptr) return true;
    e->last_seen_epoch = app_quota_epoch;

    if (bytes > (size_t)INT64_MAX) return false;
    if (commands == 0) commands = 1;
    int64_t byte_cost = (int64_t)bytes;
    int64_t iops_cost = (int64_t)commands;
    if (e->iops_tokens < iops_cost || e->bytes_tokens < byte_cost) return false;

    int64_t grant_iops = std::max<int64_t>(iops_cost, kAppQuotaLocalBatchIops);
    int64_t grant_bytes = std::max<int64_t>(byte_cost, kAppQuotaLocalBatchBytes);
    grant_iops = std::min<int64_t>(grant_iops, e->iops_tokens);
    grant_bytes = std::min<int64_t>(grant_bytes, e->bytes_tokens);
    if (grant_iops < iops_cost) grant_iops = iops_cost;
    if (grant_bytes < byte_cost) grant_bytes = byte_cost;

    e->iops_tokens -= grant_iops;
    e->bytes_tokens -= grant_bytes;
    if (extra_iops != nullptr) *extra_iops = grant_iops - iops_cost;
    if (extra_bytes != nullptr) *extra_bytes = grant_bytes - byte_cost;
    return true;
}

int shaofs_app_quota_wait(pid_t pid, ShaoFSAppQuotaOp op, uint32_t commands, size_t bytes)
{
    (void)op;
    if (!storage_app_quota_enabled()) return 0;
    if (bytes == 0) return 0;
    if (commands == 0) commands = 1;
    if (bytes > (size_t)INT64_MAX) return -EOVERFLOW;

    uint64_t sleep_us = app_quota_refill_us();
    if (sleep_us > kAppQuotaWaitPollUs) sleep_us = kAppQuotaWaitPollUs;
    if (sleep_us == 0) sleep_us = kAppQuotaWaitPollUs;

    bool accounted = false;
    for (;;)
    {
        uint64_t now_us = microtime();
        unsigned int core = app_quota_local_core();
        if (app_quota_local_try_consume(core, pid, commands, bytes, now_us)) return 0;

        spin_lock_np(&app_quota_lock);
        app_quota_init_locked(now_us);
        bool created = false;
        AppQuotaEntry* e = app_quota_lookup_locked(pid, &created);
        (void)created;
        if (e != nullptr) e->last_seen_epoch = app_quota_epoch;
        AppQuotaLocalEntry* local = app_quota_local_lookup(core, pid, true);
        app_quota_local_flush_locked(e, local);
        if (!accounted)
        {
            app_quota_account_locked(e, commands, bytes);
            accounted = true;
        }
        app_quota_refill_locked(now_us);
        int64_t extra_iops = 0;
        int64_t extra_bytes = 0;
        bool ok = app_quota_try_grant_locked(e, commands, bytes, &extra_iops, &extra_bytes);
        if (ok && local != nullptr)
        {
            local->used = true;
            local->pid = pid;
            local->iops_tokens = extra_iops;
            local->bytes_tokens = extra_bytes;
            local->expires_us = now_us + app_quota_refill_us();
        }
        spin_unlock_np(&app_quota_lock);
        if (ok) return 0;
        timer_sleep(sleep_us);
    }
}
