#pragma once

#include "fs.h"

extern "C" {
#include "runtime/storage.h"
}

struct ShaoFSPhysicalSpan {
    uint32_t disk_id;        // formatted ShaoFS disk id
    BlockID local_lba;
    uint32_t block_count;
};

struct ShaoFSAlignedIOSpan {
    uint32_t disk_id;        // runtime storage dev id, ready for storage_*_dev()
    BlockID local_lba;
    uint32_t fs_block_count;
    uint32_t native_blocks_per_fs_block;
    uint64_t native_lba;
    uint32_t native_lba_count;
};

bool shaofs_read_primary_superblock(SuperBlock* superblock);
bool shaofs_volume_init_from_superblock(const SuperBlock& superblock);
bool shaofs_map_block(BlockID virtual_lba, ShaoFSPhysicalSpan* span);
bool shaofs_map_range(BlockID virtual_lba, uint32_t block_count, ShaoFSPhysicalSpan* spans, uint32_t max_spans, uint32_t* span_count);
bool shaofs_map_aligned_io_span(BlockID virtual_lba, uint32_t max_fs_blocks, ShaoFSAlignedIOSpan* span);
uint32_t shaofs_volume_disk_count();
uint32_t shaofs_volume_group_disk(uint32_t gid);

int shaofs_storage_read(void* dest, BlockID virtual_lba, uint32_t block_count);
int shaofs_storage_write(const void* payload, BlockID virtual_lba, uint32_t block_count);
int shaofs_storage_read_obj(void* obj, size_t size, BlockID virtual_lba, off_t offset);
int shaofs_storage_write_obj(const void* obj, size_t size, BlockID virtual_lba, off_t offset);
bool shaofs_dma_read_block(void* buf, BlockID virtual_lba);
bool shaofs_dma_write_block(const void* buf, BlockID virtual_lba);
int shaofs_read_blocks_from_disk(BlockID virtual_lba, uint32_t block_count, void* blockentries[]);
int shaofs_write_blocks_to_disk(BlockID virtual_lba, uint32_t block_count, void* blockentries[]);
int shaofs_storage_read_aligned(void* dest, BlockID virtual_lba, uint32_t block_count);
int shaofs_storage_write_user_dma(const void* src, BlockID virtual_lba, uint32_t block_count);
int shaofs_storage_read_aligned_batch(struct storage_batch_read* reqs, unsigned int nr);
