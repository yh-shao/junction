#include "storage_volume.h"
#include "utili.h"

#include <algorithm>
#include <cstring>

struct ShaoFSVolumeState {
    bool initialized;
    bool v2;
    uint32_t disk_count;
    ShaoFSDiskEntry disks[SHAOFS_MAX_DISKS];
    uint32_t runtime_dev_id[SHAOFS_MAX_DISKS];
    uint32_t native_block_size[SHAOFS_MAX_DISKS];
    uint32_t native_blocks_per_fs_block[SHAOFS_MAX_DISKS];
};

static ShaoFSVolumeState g_volume;
static uint32_t g_primary_runtime_dev_id;

static uint32_t runtime_dev_for_disk(uint32_t disk_id)
{
    return disk_id < SHAOFS_MAX_DISKS ? g_volume.runtime_dev_id[disk_id] : disk_id;
}

static uint64_t to_native_lba(uint32_t disk_id, BlockID local_lba)
{
    return local_lba * g_volume.native_blocks_per_fs_block[disk_id];
}

static uint32_t to_native_count(uint32_t disk_id, uint32_t block_count)
{
    return block_count * g_volume.native_blocks_per_fs_block[disk_id];
}

static bool init_disk_native_geometry(uint32_t disk_id, uint64_t formatted_fs_blocks)
{
    uint32_t runtime_dev_id = runtime_dev_for_disk(disk_id);
    uint32_t native_size = storage_dev_block_size(runtime_dev_id);
    if (native_size == 0 || BLOCK_SIZE % native_size != 0)
    {
        log_err("[shaofs_volume] disk %u unsupported native block size %u", disk_id, native_size);
        return false;
    }

    uint32_t sectors_per_fs_block = BLOCK_SIZE / native_size;
    uint64_t runtime_fs_blocks = storage_dev_num_blocks(runtime_dev_id) / sectors_per_fs_block;
    if (runtime_fs_blocks < formatted_fs_blocks)
    {
        log_err("[shaofs_volume] disk %u runtime_dev=%u capacity mismatch: formatted=%lu fs_blocks runtime=%lu fs_blocks native_size=%u",
                disk_id, runtime_dev_id, formatted_fs_blocks, runtime_fs_blocks, native_size);
        return false;
    }

    g_volume.native_block_size[disk_id] = native_size;
    g_volume.native_blocks_per_fs_block[disk_id] = sectors_per_fs_block;
    return true;
}

static bool same_pci_addr(const char* a, const char* b)
{
    if (a == nullptr || b == nullptr) return false;
    return strncmp(a, b, SHAOFS_DISK_NAME_LEN) == 0 && a[SHAOFS_DISK_NAME_LEN - 1] == '\0';
}

static bool find_runtime_dev_for_pci(const char* pci_addr, uint32_t* runtime_dev_id)
{
    if (pci_addr == nullptr || pci_addr[0] == '\0' || runtime_dev_id == nullptr)
        return false;

    unsigned int dev_count = storage_dev_count();
    for (uint32_t i = 0; i < dev_count; i++)
    {
        const char* runtime_pci = storage_dev_pci_addr(i);
        if (same_pci_addr(runtime_pci, pci_addr))
        {
            *runtime_dev_id = i;
            return true;
        }
    }
    return false;
}

static bool looks_like_primary_superblock(const SuperBlock& candidate, uint32_t runtime_dev_id)
{
    if (candidate.magic_number != FSMAGIC || candidate.block_size != BLOCK_SIZE)
        return false;

    if (candidate.format_version == 0 || candidate.disk_count == 0)
        return true;

    if (candidate.format_version != SHAOFS_FORMAT_VERSION ||
        candidate.disk_count > SHAOFS_MAX_DISKS ||
        candidate.primary_disk_id != 0 ||
        candidate.disk_table_entry_size != sizeof(ShaoFSDiskEntry))
        return false;

    const char* formatted_primary = candidate.disks[0].pci_addr;
    if (formatted_primary[0] == '\0')
        return true;

    return same_pci_addr(storage_dev_pci_addr(runtime_dev_id), formatted_primary);
}

bool shaofs_read_primary_superblock(SuperBlock* superblock)
{
    if (superblock == nullptr)
        return false;

    SuperBlock v1_fallback;
    uint32_t v1_fallback_dev = 0;
    bool have_v1_fallback = false;
    unsigned int dev_count = storage_dev_count();

    for (uint32_t runtime_dev_id = 0; runtime_dev_id < dev_count; runtime_dev_id++)
    {
        SuperBlock candidate;
        memset(&candidate, 0, sizeof(candidate));
        if (storage_read_obj_dev(runtime_dev_id, &candidate, sizeof(candidate), SUPERBLOCK_LOCATION, 0) != 0)
        {
            log_warn("[shaofs_volume] failed to read superblock from runtime dev %u", runtime_dev_id);
            continue;
        }
        if (!looks_like_primary_superblock(candidate, runtime_dev_id))
            continue;

        if (candidate.format_version == SHAOFS_FORMAT_VERSION && candidate.disk_count > 0)
        {
            *superblock = candidate;
            g_primary_runtime_dev_id = runtime_dev_id;
            log_info("[shaofs_volume] primary v2 superblock found on runtime dev %u pci=%s",
                     runtime_dev_id, storage_dev_pci_addr(runtime_dev_id));
            return true;
        }

        if (!have_v1_fallback)
        {
            v1_fallback = candidate;
            v1_fallback_dev = runtime_dev_id;
            have_v1_fallback = true;
        }
    }

    if (have_v1_fallback)
    {
        *superblock = v1_fallback;
        g_primary_runtime_dev_id = v1_fallback_dev;
        log_info("[shaofs_volume] primary v1 superblock found on runtime dev %u pci=%s",
                 v1_fallback_dev, storage_dev_pci_addr(v1_fallback_dev));
        return true;
    }

    log_err("[shaofs_volume] no primary ShaoFS superblock found across %u runtime storage device(s)",
            dev_count);
    return false;
}


static bool init_v1_single_disk(const SuperBlock& superblock)
{
    memset(&g_volume, 0, sizeof(g_volume));
    g_volume.initialized = true;
    g_volume.v2 = false;
    g_volume.disk_count = 1;
    g_volume.runtime_dev_id[0] = g_primary_runtime_dev_id;
    g_volume.disks[0].disk_id = 0;
    g_volume.disks[0].local_blocknum = storage_dev_num_blocks(g_primary_runtime_dev_id);
    g_volume.disks[0].local_group_start = superblock.group_blockstart;
    g_volume.disks[0].group_start = 0;
    g_volume.disks[0].group_count = superblock.group_num;
    g_volume.disks[0].journal_local_start = superblock.journal_blockstart;

    if (storage_dev_count() < 1 || !init_disk_native_geometry(0, superblock.total_blocknum))
        return false;
    return true;
}

static bool validate_secondary_disk_header(const SuperBlock& superblock, uint32_t disk_id)
{
    alignas(BLOCK_SIZE) char block[BLOCK_SIZE];
    uint32_t runtime_dev_id = runtime_dev_for_disk(disk_id);
    if (storage_read_dev(runtime_dev_id, block, 0, to_native_count(disk_id, 1)) != 0)
    {
        log_err("[shaofs_volume] failed to read disk header for disk %u", disk_id);
        return false;
    }

    const ShaoFSDiskHeader* hdr = reinterpret_cast<const ShaoFSDiskHeader*>(block);
    if (hdr->magic_number != superblock.magic_number ||
        hdr->format_version != SHAOFS_FORMAT_VERSION ||
        hdr->disk_id != disk_id ||
        hdr->disk_count != superblock.disk_count ||
        hdr->local_blocknum != superblock.disks[disk_id].local_blocknum ||
        memcmp(hdr->fs_uuid, superblock.fs_uuid, SHAOFS_UUID_BYTES) != 0)
    {
        log_err("[shaofs_volume] disk %u header mismatch", disk_id);
        return false;
    }
    return true;
}

bool shaofs_volume_init_from_superblock(const SuperBlock& superblock)
{
    if (superblock.magic_number != FSMAGIC)
    {
        log_err("[shaofs_volume] bad superblock magic 0x%x", superblock.magic_number);
        return false;
    }
    if (superblock.block_size != BLOCK_SIZE)
    {
        log_err("[shaofs_volume] unsupported block size %u", superblock.block_size);
        return false;
    }

    if (superblock.format_version == 0 || superblock.disk_count == 0)
        return init_v1_single_disk(superblock);

    if (superblock.format_version != SHAOFS_FORMAT_VERSION)
    {
        log_err("[shaofs_volume] unsupported format_version=%u", superblock.format_version);
        return false;
    }
    if (superblock.disk_count == 0 || superblock.disk_count > SHAOFS_MAX_DISKS)
    {
        log_err("[shaofs_volume] invalid disk_count=%u", superblock.disk_count);
        return false;
    }
    if (superblock.primary_disk_id != 0 ||
        superblock.disk_table_entry_size != sizeof(ShaoFSDiskEntry))
    {
        log_err("[shaofs_volume] invalid v2 disk table metadata");
        return false;
    }
    if (storage_dev_count() < superblock.disk_count)
    {
        log_err("[shaofs_volume] formatted disk_count=%u but runtime attached only %u disks",
                superblock.disk_count, storage_dev_count());
        return false;
    }

    memset(&g_volume, 0, sizeof(g_volume));
    g_volume.initialized = true;
    g_volume.v2 = true;
    g_volume.disk_count = superblock.disk_count;

    bool runtime_dev_used[SHAOFS_MAX_DISKS] = {};
    uint32_t group_cursor = 0;
    for (uint32_t i = 0; i < superblock.disk_count; i++)
    {
        const ShaoFSDiskEntry& entry = superblock.disks[i];
        uint32_t runtime_dev_id = i;
        if (entry.pci_addr[0] != '\0')
        {
            if (!find_runtime_dev_for_pci(entry.pci_addr, &runtime_dev_id))
            {
                log_err("[shaofs_volume] disk %u formatted PCI %s is not attached at runtime",
                        i, entry.pci_addr);
                return false;
            }
        }
        else if (i == 0)
        {
            runtime_dev_id = g_primary_runtime_dev_id;
        }
        if (runtime_dev_id >= SHAOFS_MAX_DISKS || runtime_dev_used[runtime_dev_id])
        {
            log_err("[shaofs_volume] duplicate or invalid runtime dev id %u for disk %u",
                    runtime_dev_id, i);
            return false;
        }
        runtime_dev_used[runtime_dev_id] = true;
        g_volume.runtime_dev_id[i] = runtime_dev_id;
        if (entry.disk_id != i)
        {
            log_err("[shaofs_volume] disk table entry %u has disk_id=%u", i, entry.disk_id);
            return false;
        }
        if (entry.local_blocknum == 0 || !init_disk_native_geometry(i, entry.local_blocknum))
            return false;
        if (entry.group_start != group_cursor)
        {
            log_err("[shaofs_volume] disk %u non-contiguous group range: expected start=%u got=%u",
                    i, group_cursor, entry.group_start);
            return false;
        }
        if (entry.group_count > 0)
        {
            uint64_t last_local = entry.local_group_start +
                                  (uint64_t)(entry.group_count - 1) * TOTALBLOCKS_PERGROUP +
                                  (TOTALBLOCKS_PERGROUP - 1);
            if (last_local >= entry.local_blocknum)
            {
                log_err("[shaofs_volume] disk %u group range exceeds local capacity", i);
                return false;
            }
        }
        if (i == 0)
        {
            if (entry.local_group_start != superblock.group_blockstart)
            {
                log_err("[shaofs_volume] primary local group start mismatch");
                return false;
            }
            if (entry.journal_local_start + superblock.journal_blocknum > entry.local_blocknum)
            {
                log_err("[shaofs_volume] primary journal exceeds local capacity");
                return false;
            }
        }
        else if (!validate_secondary_disk_header(superblock, i))
        {
            return false;
        }


        g_volume.disks[i] = entry;
        group_cursor += entry.group_count;
    }

    if (group_cursor != superblock.group_num)
    {
        log_err("[shaofs_volume] disk table groups=%u superblock groups=%u",
                group_cursor, superblock.group_num);
        return false;
    }

    log_info("[shaofs_volume] initialized format=v%u disks=%u groups=%u",
             superblock.format_version, g_volume.disk_count, superblock.group_num);
    for (uint32_t i = 0; i < g_volume.disk_count; i++)
    {
        const ShaoFSDiskEntry& d = g_volume.disks[i];
        uint32_t runtime_dev_id = runtime_dev_for_disk(i);
        log_info("[shaofs_volume] disk %u runtime_dev=%u pci=%s local_blocks=%lu native_block_size=%u sectors_per_fs_block=%u local_group_start=%lu groups=[%u,%u) journal_local_start=%lu",
                 i, runtime_dev_id, storage_dev_pci_addr(runtime_dev_id), d.local_blocknum,
                 g_volume.native_block_size[i], g_volume.native_blocks_per_fs_block[i],
                 d.local_group_start, d.group_start, d.group_start + d.group_count,
                 d.journal_local_start);
    }
    return true;
}

uint32_t shaofs_volume_disk_count()
{
    return g_volume.initialized ? g_volume.disk_count : 0;
}

uint32_t shaofs_volume_group_disk(uint32_t gid)
{
    if (!g_volume.initialized) return 0;
    for (uint32_t i = 0; i < g_volume.disk_count; i++)
    {
        const ShaoFSDiskEntry& d = g_volume.disks[i];
        if (gid >= d.group_start && gid < d.group_start + d.group_count)
            return i;
    }
    return 0;
}

bool shaofs_map_block(BlockID virtual_lba, ShaoFSPhysicalSpan* span)
{
    if (unlikely(!g_volume.initialized || span == nullptr))
        return false;

    if (virtual_lba >= sb.total_blocknum)
    {
        log_err("[shaofs_volume] virtual block %lu out of range total=%lu",
                virtual_lba, sb.total_blocknum);
        return false;
    }

    if (!g_volume.v2 || virtual_lba < sb.group_blockstart)
    {
        span->disk_id = 0;
        span->local_lba = virtual_lba;
        span->block_count = 1;
        return true;
    }

    if (virtual_lba >= sb.journal_blockstart &&
        virtual_lba < sb.journal_blockstart + sb.journal_blocknum)
    {
        span->disk_id = 0;
        span->local_lba = g_volume.disks[0].journal_local_start + (virtual_lba - sb.journal_blockstart);
        span->block_count = 1;
        return true;
    }

    if (virtual_lba >= sb.journal_blockstart)
    {
        log_err("[shaofs_volume] virtual block %lu falls into unmapped tail", virtual_lba);
        return false;
    }

    uint64_t group_offset = virtual_lba - sb.group_blockstart;
    uint32_t gid = group_offset / TOTALBLOCKS_PERGROUP;
    uint64_t in_group = group_offset % TOTALBLOCKS_PERGROUP;
    for (uint32_t i = 0; i < g_volume.disk_count; i++)
    {
        const ShaoFSDiskEntry& d = g_volume.disks[i];
        if (gid >= d.group_start && gid < d.group_start + d.group_count)
        {
            span->disk_id = i;
            span->local_lba = d.local_group_start +
                              (uint64_t)(gid - d.group_start) * TOTALBLOCKS_PERGROUP +
                              in_group;
            span->block_count = 1;
            return true;
        }
    }

    log_err("[shaofs_volume] no disk owns virtual group %u for block %lu", gid, virtual_lba);
    return false;
}

static uint32_t max_contiguous_blocks(BlockID virtual_lba, const ShaoFSPhysicalSpan& span, uint32_t remaining)
{
    if (!g_volume.v2) return remaining;

    uint64_t virtual_limit = sb.total_blocknum;
    if (virtual_lba < sb.group_blockstart)
        virtual_limit = sb.group_blockstart;
    else if (virtual_lba >= sb.journal_blockstart)
        virtual_limit = sb.journal_blockstart + sb.journal_blocknum;
    else
    {
        uint64_t group_offset = virtual_lba - sb.group_blockstart;
        uint32_t gid = group_offset / TOTALBLOCKS_PERGROUP;
        uint64_t in_group = group_offset % TOTALBLOCKS_PERGROUP;
        const ShaoFSDiskEntry& d = g_volume.disks[span.disk_id];
        uint64_t groups_left_on_disk = (uint64_t)d.group_start + d.group_count - gid;
        virtual_limit = virtual_lba + (TOTALBLOCKS_PERGROUP - in_group) +
                        (groups_left_on_disk - 1) * TOTALBLOCKS_PERGROUP;
        virtual_limit = std::min<uint64_t>(virtual_limit, sb.journal_blockstart);
    }

    uint64_t run = virtual_limit > virtual_lba ? virtual_limit - virtual_lba : 1;
    return (uint32_t)std::min<uint64_t>(run, remaining);
}

bool shaofs_map_range(BlockID virtual_lba, uint32_t block_count, ShaoFSPhysicalSpan* spans, uint32_t max_spans, uint32_t* span_count)
{
    if (span_count == nullptr) return false;
    *span_count = 0;
    if (block_count == 0) return true;
    if (spans == nullptr || max_spans == 0) return false;

    uint32_t done = 0;
    while (done < block_count)
    {
        ShaoFSPhysicalSpan span;
        if (!shaofs_map_block(virtual_lba + done, &span)) return false;

        uint32_t run = max_contiguous_blocks(virtual_lba + done, span, block_count - done);
        span.block_count = run;

        if (*span_count >= max_spans) return false;
        spans[*span_count] = span;
        (*span_count)++;
        done += run;
    }
    return true;
}

bool shaofs_map_aligned_io_span(BlockID virtual_lba, uint32_t max_fs_blocks, ShaoFSAlignedIOSpan* out)
{
    if (out == nullptr || max_fs_blocks == 0) return false;

    ShaoFSPhysicalSpan phys;
    if (!shaofs_map_block(virtual_lba, &phys)) return false;

    phys.block_count = max_contiguous_blocks(virtual_lba, phys, max_fs_blocks);
    if (phys.block_count == 0) return false;

    out->disk_id = runtime_dev_for_disk(phys.disk_id);
    out->local_lba = phys.local_lba;
    out->fs_block_count = phys.block_count;
    out->native_blocks_per_fs_block = g_volume.native_blocks_per_fs_block[phys.disk_id];
    out->native_lba = to_native_lba(phys.disk_id, phys.local_lba);
    out->native_lba_count = to_native_count(phys.disk_id, phys.block_count);
    return out->native_blocks_per_fs_block != 0;
}

template <typename Fn>
static int for_each_span(BlockID virtual_lba, uint32_t block_count, Fn fn)
{
    uint32_t done = 0;
    while (done < block_count)
    {
        ShaoFSPhysicalSpan span;
        if (!shaofs_map_block(virtual_lba + done, &span)) return -EIO;
        uint32_t run = max_contiguous_blocks(virtual_lba + done, span, block_count - done);
        span.block_count = run;

        int rc = fn(span, done);
        if (rc != 0) return rc;
        done += run;
    }
    return 0;
}

int shaofs_storage_read(void* dest, BlockID virtual_lba, uint32_t block_count)
{
    char* out = static_cast<char*>(dest);
    return for_each_span(virtual_lba, block_count, [&](const ShaoFSPhysicalSpan& span, uint32_t done) {
        uint32_t runtime_dev_id = runtime_dev_for_disk(span.disk_id);
        return storage_read_dev(runtime_dev_id, out + (uint64_t)done * BLOCK_SIZE,
                                to_native_lba(span.disk_id, span.local_lba),
                                to_native_count(span.disk_id, span.block_count));
    });
}

int shaofs_storage_write(const void* payload, BlockID virtual_lba, uint32_t block_count)
{
    const char* in = static_cast<const char*>(payload);
    return for_each_span(virtual_lba, block_count, [&](const ShaoFSPhysicalSpan& span, uint32_t done) {
        uint32_t runtime_dev_id = runtime_dev_for_disk(span.disk_id);
        return storage_write_dev(runtime_dev_id, in + (uint64_t)done * BLOCK_SIZE,
                                 to_native_lba(span.disk_id, span.local_lba),
                                 to_native_count(span.disk_id, span.block_count));
    });
}

int shaofs_storage_read_obj(void* obj, size_t size, BlockID virtual_lba, off_t offset)
{
    if (size == 0) return 0;
    if (offset < 0) return -EINVAL;
    char* out = static_cast<char*>(obj);
    uint64_t byte_pos = (uint64_t)virtual_lba * BLOCK_SIZE + (uint64_t)offset;
    size_t done = 0;

    while (done < size)
    {
        BlockID lba = (byte_pos + done) / BLOCK_SIZE;
        off_t inner = (byte_pos + done) % BLOCK_SIZE;
        ShaoFSPhysicalSpan span;
        if (!shaofs_map_block(lba, &span)) return -EIO;
        size_t bytes = std::min<size_t>(size - done, (size_t)BLOCK_SIZE - inner);
        uint32_t runtime_dev_id = runtime_dev_for_disk(span.disk_id);
        int rc = storage_read_obj_dev(runtime_dev_id, out + done, bytes,
                                      to_native_lba(span.disk_id, span.local_lba), inner);
        if (rc != 0) return rc;
        done += bytes;
    }
    return 0;
}

int shaofs_storage_write_obj(const void* obj, size_t size, BlockID virtual_lba, off_t offset)
{
    if (size == 0) return 0;
    if (offset < 0) return -EINVAL;
    const char* in = static_cast<const char*>(obj);
    uint64_t byte_pos = (uint64_t)virtual_lba * BLOCK_SIZE + (uint64_t)offset;
    size_t done = 0;

    while (done < size)
    {
        BlockID lba = (byte_pos + done) / BLOCK_SIZE;
        off_t inner = (byte_pos + done) % BLOCK_SIZE;
        ShaoFSPhysicalSpan span;
        if (!shaofs_map_block(lba, &span)) return -EIO;
        size_t bytes = std::min<size_t>(size - done, (size_t)BLOCK_SIZE - inner);
        uint32_t runtime_dev_id = runtime_dev_for_disk(span.disk_id);
        int rc = storage_write_obj_dev(runtime_dev_id, in + done, bytes,
                                       to_native_lba(span.disk_id, span.local_lba), inner);
        if (rc != 0) return rc;
        done += bytes;
    }
    return 0;
}

bool shaofs_dma_read_block(void* buf, BlockID virtual_lba)
{
    ShaoFSPhysicalSpan span;
    if (!shaofs_map_block(virtual_lba, &span)) return false;
    if (g_volume.native_blocks_per_fs_block[span.disk_id] == 1)
        return DMA_read_block_dev(runtime_dev_for_disk(span.disk_id), buf, span.local_lba);
    return storage_read_dev(runtime_dev_for_disk(span.disk_id), buf,
                            to_native_lba(span.disk_id, span.local_lba),
                            to_native_count(span.disk_id, 1)) == 0;
}

bool shaofs_dma_write_block(const void* buf, BlockID virtual_lba)
{
    ShaoFSPhysicalSpan span;
    if (!shaofs_map_block(virtual_lba, &span)) return false;
    if (g_volume.native_blocks_per_fs_block[span.disk_id] == 1)
        return DMA_write_block_dev(runtime_dev_for_disk(span.disk_id), buf, span.local_lba);
    return storage_write_dev(runtime_dev_for_disk(span.disk_id), buf,
                             to_native_lba(span.disk_id, span.local_lba),
                             to_native_count(span.disk_id, 1)) == 0;
}

struct ShaoFSBlockEntryCompat {
    uint64_t lba;
    char* data;
};

static inline char* shaofs_blockentry_data(void* blockentry)
{
    return static_cast<ShaoFSBlockEntryCompat*>(blockentry)->data;
}

int shaofs_read_blocks_from_disk(BlockID virtual_lba, uint32_t block_count, void* blockentries[])
{
    return for_each_span(virtual_lba, block_count, [&](const ShaoFSPhysicalSpan& span, uint32_t done) {
        if (g_volume.native_blocks_per_fs_block[span.disk_id] == 1)
            return read_blocks_from_disk_dev(runtime_dev_for_disk(span.disk_id), span.local_lba, span.block_count, blockentries + done);

        for (uint32_t i = 0; i < span.block_count; i++)
        {
            int rc = storage_read_dev(runtime_dev_for_disk(span.disk_id),
                                      shaofs_blockentry_data(blockentries[done + i]),
                                      to_native_lba(span.disk_id, span.local_lba + i),
                                      to_native_count(span.disk_id, 1));
            if (rc != 0) return rc;
        }
        return 0;
    });
}

int shaofs_write_blocks_to_disk(BlockID virtual_lba, uint32_t block_count, void* blockentries[])
{
    return for_each_span(virtual_lba, block_count, [&](const ShaoFSPhysicalSpan& span, uint32_t done) {
        if (g_volume.native_blocks_per_fs_block[span.disk_id] == 1)
            return write_blocks_to_disk_dev(runtime_dev_for_disk(span.disk_id), span.local_lba, span.block_count, blockentries + done);

        for (uint32_t i = 0; i < span.block_count; i++)
        {
            int rc = storage_write_dev(runtime_dev_for_disk(span.disk_id),
                                       shaofs_blockentry_data(blockentries[done + i]),
                                       to_native_lba(span.disk_id, span.local_lba + i),
                                       to_native_count(span.disk_id, 1));
            if (rc != 0) return rc;
        }
        return 0;
    });
}

int shaofs_storage_read_aligned(void* dest, BlockID virtual_lba, uint32_t block_count)
{
    char* out = static_cast<char*>(dest);
    return for_each_span(virtual_lba, block_count, [&](const ShaoFSPhysicalSpan& span, uint32_t done) {
        return storage_read_aligned_dev(runtime_dev_for_disk(span.disk_id),
                                        out + (uint64_t)done * BLOCK_SIZE,
                                        to_native_lba(span.disk_id, span.local_lba),
                                        to_native_count(span.disk_id, span.block_count));
    });
}

int shaofs_storage_write_user_dma(const void* src, BlockID virtual_lba, uint32_t block_count)
{
    const char* in = static_cast<const char*>(src);
    return for_each_span(virtual_lba, block_count, [&](const ShaoFSPhysicalSpan& span, uint32_t done) {
        return storage_write_user_dma_dev(runtime_dev_for_disk(span.disk_id),
                                          in + (uint64_t)done * BLOCK_SIZE,
                                          to_native_lba(span.disk_id, span.local_lba),
                                          to_native_count(span.disk_id, span.block_count));
    });
}

int shaofs_storage_read_aligned_batch(struct storage_batch_read* reqs, unsigned int nr)
{
    if (nr == 0) return 0;
    if (reqs == nullptr) return -EINVAL;

    for (unsigned int i = 0; i < nr; i++)
    {
        char* dest = static_cast<char*>(reqs[i].dest);
        int rc = shaofs_storage_read_aligned(dest, reqs[i].lba, reqs[i].lba_count);
        if (rc != 0) return rc;
    }
    return 0;
}
