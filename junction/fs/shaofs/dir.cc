#include "fs.h"
#include "dir.h"
#include "inodeCache.h"
#include "file.h"
#include "dentryCache.h"
#include "syscall.h"

struct DirIndexNode
{
    DirIndexNode* hash_next;
    DirIndexNode* free_next;
    uint64_t hash;
    uint64_t offset;
    int inum;
    file_type_t type;
    char name[NAMESIZ];
};

static constexpr uint32_t kDirIndexNodeChunkEntries = 512;
static constexpr uint32_t kDirIndexMinBuckets = 16;
static constexpr uint32_t kDirIndexMaxBuckets = 32768;

struct DirIndexChunk
{
    DirIndexChunk* next;
    DirIndexNode nodes[kDirIndexNodeChunkEntries];
};

struct DirIndex
{
    DirIndexNode** buckets;
    DirIndexChunk* chunks;
    DirIndexNode* spare_nodes;
    DirIndexNode* free_slots;
    uint32_t bucket_count;
    uint32_t entry_count;
    uint32_t live_children = 0;
};

void dir_index_destroy(DirIndex* index)
{
    if (!index) return;

    DirIndexChunk* chunk = index->chunks;
    while (chunk)
    {
        DirIndexChunk* next = chunk->next;
        sfree(chunk);
        chunk = next;
    }
    if (index->buckets) sfree(index->buckets);
    sfree(index);
}

static inline bool dir_name_is_dot_or_dotdot(const char* name)
{
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

static inline uint64_t dir_name_hash(const char* name)
{
    uint64_t h = 5381;
    for (int i = 0; i < NAMESIZ && name[i] != '\0'; i++)
        h = ((h << 5) + h) + (unsigned char)name[i];
    return h ? h : 1;
}

static inline uint32_t dir_index_bucket(uint64_t hash, uint32_t bucket_count)
{
    return (uint32_t)(hash & (bucket_count - 1));
}

static uint32_t dir_index_bucket_count_for(size_t slots)
{
    uint32_t buckets = kDirIndexMinBuckets;
    size_t want = slots < 8 ? kDirIndexMinBuckets : slots * 2;
    while (buckets < want && buckets < kDirIndexMaxBuckets) buckets <<= 1;
    return buckets;
}

static bool dir_index_alloc_buckets(DirIndex* index, uint32_t bucket_count)
{
    size_t bytes = bucket_count * sizeof(DirIndexNode*);
    DirIndexNode** buckets = static_cast<DirIndexNode**>(szalloc(bytes));
    if (unlikely(!buckets)) return false;

    index->buckets = buckets;
    index->bucket_count = bucket_count;
    return true;
}

static bool dir_index_add_chunk(DirIndex* index)
{
    DirIndexChunk* chunk = static_cast<DirIndexChunk*>(szalloc(sizeof(DirIndexChunk)));
    if (unlikely(!chunk)) return false;

    chunk->next = index->chunks;
    index->chunks = chunk;

    for (uint32_t i = 0; i < kDirIndexNodeChunkEntries; i++)
    {
        chunk->nodes[i].free_next = index->spare_nodes;
        index->spare_nodes = &chunk->nodes[i];
    }

    return true;
}

static DirIndexNode* dir_index_alloc_node(DirIndex* index)
{
    if (unlikely(!index->spare_nodes) && !dir_index_add_chunk(index)) return nullptr;

    DirIndexNode* node = index->spare_nodes;
    index->spare_nodes = node->free_next;
    memset(node, 0, sizeof(*node));
    return node;
}

static void dir_index_release_node(DirIndex* index, DirIndexNode* node)
{
    node->free_next = index->spare_nodes;
    index->spare_nodes = node;
}

static DirIndexNode* dir_index_find(DirIndex* index, const char* name, uint64_t hash)
{
    if (!index || !index->buckets) return nullptr;

    uint32_t bucket = dir_index_bucket(hash, index->bucket_count);
    for (DirIndexNode* node = index->buckets[bucket]; node; node = node->hash_next)
        if (node->hash == hash && strncmp(node->name, name, NAMESIZ) == 0) return node;
    return nullptr;
}

static bool dir_index_rehash(DirIndex* index, uint32_t new_bucket_count)
{
    if (new_bucket_count <= index->bucket_count) return true;

    size_t bytes = new_bucket_count * sizeof(DirIndexNode*);
    DirIndexNode** new_buckets = static_cast<DirIndexNode**>(szalloc(bytes));
    if (unlikely(!new_buckets)) return false;

    for (uint32_t i = 0; i < index->bucket_count; i++)
    {
        DirIndexNode* node = index->buckets[i];
        while (node)
        {
            DirIndexNode* next = node->hash_next;
            uint32_t bucket = dir_index_bucket(node->hash, new_bucket_count);
            node->hash_next = new_buckets[bucket];
            new_buckets[bucket] = node;
            node = next;
        }
    }

    sfree(index->buckets);
    index->buckets = new_buckets;
    index->bucket_count = new_bucket_count;
    return true;
}

static bool dir_index_maybe_grow(DirIndex* index)
{
    if (index->bucket_count >= kDirIndexMaxBuckets) return true;
    if ((index->entry_count + 1) * 4 < index->bucket_count * 3) return true;
    return dir_index_rehash(index, index->bucket_count << 1);
}

static void dir_index_insert_live(DirIndex* index, DirIndexNode* node)
{
    uint32_t bucket = dir_index_bucket(node->hash, index->bucket_count);
    node->hash_next = index->buckets[bucket];
    index->buckets[bucket] = node;
    index->entry_count++;
    if (!dir_name_is_dot_or_dotdot(node->name)) index->live_children++;
}

static void dir_index_remove_live(DirIndex* index, DirIndexNode* node)
{
    uint32_t bucket = dir_index_bucket(node->hash, index->bucket_count);
    DirIndexNode** link = &index->buckets[bucket];
    while (*link && *link != node) link = &(*link)->hash_next;
    if (*link == node) *link = node->hash_next;

    if (index->entry_count > 0) index->entry_count--;
    if (!dir_name_is_dot_or_dotdot(node->name) && index->live_children > 0) index->live_children--;
    node->hash_next = nullptr;
}

// 获取目录 inode 的 dir_mtx 指针（通过短暂的 inode cache 读锁获取）
static rwmutex_t* get_dir_mtx(const InodeHandle& ih)
{
    auto acc = ih.read_access();
    return &acc->dir_mtx;
}

// RAII 目录读锁：允许多个 lookup / is_empty 并发执行
class DirReadGuard
{
    rwmutex_t* mtx;
public:
    explicit DirReadGuard(const InodeHandle& ih) : mtx(get_dir_mtx(ih)) { rwmutex_rdlock(mtx); }
    ~DirReadGuard() { rwmutex_unlock(mtx); }
    DirReadGuard(const DirReadGuard&) = delete;
    DirReadGuard& operator=(const DirReadGuard&) = delete;
};

// RAII 目录写锁：add_entry / delete_entry 需要排他访问
class DirWriteGuard
{
    rwmutex_t* mtx;
public:
    explicit DirWriteGuard(const InodeHandle& ih) : mtx(get_dir_mtx(ih)) { rwmutex_wrlock(mtx); }
    ~DirWriteGuard() { rwmutex_unlock(mtx); }
    DirWriteGuard(const DirWriteGuard&) = delete;
    DirWriteGuard& operator=(const DirWriteGuard&) = delete;
};

// 遍历目录中的所有 Dirent。调用前 caller 应已持有 dir_mtx（读锁或写锁）。
template <typename Func>
static int dir_foreach_locked(int dir_inum, Func callback)
{
    char block_buf[BLOCK_SIZE];
    uint64_t offset = 0;

    while (true)
    {
        ssize_t read_bytes = file_read(dir_inum, block_buf, offset, BLOCK_SIZE);
        if (read_bytes < 0) return -1;

        int n_entries = read_bytes / sizeof(Dirent);
        Dirent* entries = reinterpret_cast<Dirent*>(block_buf);
        for (int i = 0; i < n_entries; i++)
            if (callback(entries[i], offset + i * sizeof(Dirent))) return 0;

        if (read_bytes < BLOCK_SIZE) break;
        offset += read_bytes;
    }

    return 0;
}

static DirIndex* dir_get_index_locked(const InodeHandle& dir_ih)
{
    auto acc = dir_ih.read_access();
    return acc->dir_index;
}

static int dir_build_index_locked(int dir_inum, const InodeHandle& dir_ih, DirIndex* index)
{
    size_t slots;
    {
        auto acc = dir_ih.read_access();
        slots = acc->file_size / sizeof(Dirent);
    }

    if (!dir_index_alloc_buckets(index, dir_index_bucket_count_for(slots))) return -1;
    uint32_t chunks = (uint32_t)((slots + kDirIndexNodeChunkEntries - 1) / kDirIndexNodeChunkEntries);
    if (chunks == 0) chunks = 1;
    for (uint32_t i = 0; i < chunks; i++)
        if (!dir_index_add_chunk(index)) return -1;

    bool failed = false;
    int ret = dir_foreach_locked(dir_inum, [&](const Dirent& entry, uint64_t offset) {
        DirIndexNode* node = dir_index_alloc_node(index);
        if (unlikely(!node))
        {
            failed = true;
            return true;
        }

        node->offset = offset;
        if (dirent_is_empty(&entry))
        {
            node->free_next = index->free_slots;
            index->free_slots = node;
            return false;
        }

        node->hash = dir_name_hash(entry.name);
        node->inum = entry.inum;
        node->type = entry.filetype;
        strncpy(node->name, entry.name, NAMESIZ);
        node->name[NAMESIZ - 1] = '\0';
        dir_index_insert_live(index, node);
        return false;
    });
    return failed ? -1 : ret;
}

static DirIndex* dir_ensure_index_locked(int dir_inum, const InodeHandle& dir_ih)
{
    if (DirIndex* index = dir_get_index_locked(dir_ih)) return index;

    DirIndex* new_index = static_cast<DirIndex*>(szalloc(sizeof(DirIndex)));
    if (unlikely(!new_index)) return nullptr;

    if (dir_build_index_locked(dir_inum, dir_ih, new_index) != 0)
    {
        dir_index_destroy(new_index);
        return nullptr;
    }

    auto acc = dir_ih.write_access();
    if (!acc->dir_index)
    {
        acc->dir_index = new_index;
        return new_index;
    }

    DirIndex* existing = acc->dir_index;
    dir_index_destroy(new_index);
    return existing;
}

static int dir_lookup_locked(int dir_inum, const InodeHandle& dir_ih, const char* name, file_type_t* type)
{
    if (DirIndex* index = dir_get_index_locked(dir_ih))
    {
        DirIndexNode* node = dir_index_find(index, name, dir_name_hash(name));
        if (!node) return -1;
        if (type) *type = node->type;
        return node->inum;
    }

    int found_inum = -1;
    dir_foreach_locked(dir_inum, [&](const Dirent& entry, uint64_t) {
        if (!dirent_is_empty(&entry) && strncmp(entry.name, name, NAMESIZ) == 0)
        {
            if (type) *type = entry.filetype;
            found_inum = entry.inum;
            return true;
        }
        return false;
    });

    return found_inum;
}

int dir_lookup(int dir_inum, const char* name, file_type_t* type)
{
    InodeHandle dir_ih = ic_get_inode(dir_inum);
    if (!dir_ih) return -1;

    DirReadGuard rguard(dir_ih);
    return dir_lookup_locked(dir_inum, dir_ih, name, type);
}

int dir_lookup_pin(int dir_inum, const char* name, file_type_t* type)
{
    InodeHandle dir_ih = ic_get_inode(dir_inum);
    if (!dir_ih) return -1;

    DirReadGuard rguard(dir_ih);
    int inum = dir_lookup_locked(dir_inum, dir_ih, name, type);
    if (inum != -1) shaofs_pin_open_inode(inum);
    return inum;
}

bool dir_is_empty(int dir_inum)
{
    InodeHandle dir_ih = ic_get_inode(dir_inum);
    if (!dir_ih) return true;

    DirReadGuard rguard(dir_ih);

    if (DirIndex* index = dir_get_index_locked(dir_ih)) return index->live_children == 0;

    bool empty = true;
    dir_foreach_locked(dir_inum, [&](const Dirent& entry, uint64_t) {
        if (!dirent_is_empty(&entry) &&
            strncmp(entry.name, ".", NAMESIZ) != 0 &&
            strncmp(entry.name, "..", NAMESIZ) != 0)
        {
            empty = false;
            return true;
        }
        return false;
    });

    return empty;
}

int dir_add_entry(int dir_inum, const char* name, int inum, file_type_t type)
{
    InodeHandle dir_ih = ic_get_inode(dir_inum);
    if (!dir_ih) return -1;

    DirWriteGuard wguard(dir_ih);   // 目录写锁，串行化增删操作

    DirIndex* index = dir_ensure_index_locked(dir_inum, dir_ih);
    if (unlikely(!index)) return -1;

    uint64_t hash = dir_name_hash(name);
    if (dir_index_find(index, name, hash))
    {
        log_err("[dir_add_entry] Entry '%s' already exists.", name);
        return -EEXIST;
    }

    uint64_t target_offset;
    bool reused_free_slot = false;
    DirIndexNode* node = nullptr;

    if (index->free_slots)
    {
        node = index->free_slots;
        index->free_slots = node->free_next;
        target_offset = node->offset;
        reused_free_slot = true;
    }
    else
    {
        if (!dir_index_maybe_grow(index)) return -1;
        node = dir_index_alloc_node(index);
        if (unlikely(!node)) return -1;

        auto read_acc = dir_ih.read_access();
        target_offset = read_acc->file_size;
        node->offset = target_offset;
    }

    Dirent new_entry;
    memset(&new_entry, 0, sizeof(Dirent));
    new_entry.inum = inum;
    new_entry.filetype = type;
    strncpy(new_entry.name, name, NAMESIZ);
    new_entry.name[NAMESIZ - 1] = '\0';

    ssize_t written = file_write(dir_inum, (const char*)&new_entry, target_offset, sizeof(Dirent));
    if (written != sizeof(Dirent))
    {
        if (reused_free_slot)
        {
            node->free_next = index->free_slots;
            index->free_slots = node;
        }
        else dir_index_release_node(index, node);
        log_err("[dir_add_entry] Failed to write directory entry.");
        return -1;
    }

    node->hash = hash;
    node->inum = inum;
    node->type = type;
    strncpy(node->name, name, NAMESIZ);
    node->name[NAMESIZ - 1] = '\0';
    dir_index_insert_live(index, node);

    {
        auto write_acc = dir_ih.write_access();
        mark_inode_metadata_dirty(&*write_acc);
        write_acc.mark_dirty();
    }
    get_dentry_cache().put(DentryKey(dir_inum, name), {inum, type});

    return 0;
}

static int dir_delete_node_locked(const InodeHandle& dir_ih, int dir_inum, const char* name, DirIndex* index, DirIndexNode* node)
{
    Dirent empty_entry;
    memset(&empty_entry, 0, sizeof(empty_entry));

    uint64_t offset = node->offset;
    ssize_t written = file_write(dir_inum, (const char*)&empty_entry, offset, sizeof(Dirent));
    if (written != sizeof(Dirent)) return -1;

    dir_index_remove_live(index, node);
    memset(node->name, 0, NAMESIZ);
    node->inum = 0;
    node->type = UNKNOWN;
    node->hash = 0;
    node->offset = offset;
    node->free_next = index->free_slots;
    index->free_slots = node;

    {
        auto write_acc = dir_ih.write_access();
        mark_inode_metadata_dirty(&*write_acc);
        write_acc.mark_dirty();
    }
    get_dentry_cache().invalidate(DentryKey(dir_inum, name));
    return 0;
}

int dir_delete_entry(int dir_inum, const char* name)
{
    InodeHandle dir_ih = ic_get_inode(dir_inum);
    if (!dir_ih) return -1;

    DirWriteGuard wguard(dir_ih);

    DirIndex* index = dir_ensure_index_locked(dir_inum, dir_ih);
    if (unlikely(!index)) return -1;

    DirIndexNode* node = dir_index_find(index, name, dir_name_hash(name));
    if (!node) return -1;

    return dir_delete_node_locked(dir_ih, dir_inum, name, index, node);
}

int dir_delete_stale_entry(int dir_inum, const char* name)
{
    InodeHandle dir_ih = ic_get_inode(dir_inum);
    if (!dir_ih) return -ENOENT;

    DirWriteGuard wguard(dir_ih);

    DirIndex* index = dir_ensure_index_locked(dir_inum, dir_ih);
    if (unlikely(!index)) return -ENOENT;

    DirIndexNode* node = dir_index_find(index, name, dir_name_hash(name));
    if (!node) return -ENOENT;

    InodeHandle target_ih = ic_get_inode(node->inum);
    if (!target_ih) return -EIO;

    {
        auto acc = target_ih.read_access();
        if (acc->used) return -EEXIST;
    }

    return dir_delete_node_locked(dir_ih, dir_inum, name, index, node);
}

int dir_delete_file_entry(int dir_inum, const char* name, int* inum, file_type_t* type)
{
    InodeHandle dir_ih = ic_get_inode(dir_inum);
    if (!dir_ih) return -ENOENT;

    DirWriteGuard wguard(dir_ih);

    DirIndex* index = dir_ensure_index_locked(dir_inum, dir_ih);
    if (unlikely(!index)) return -ENOENT;

    DirIndexNode* node = dir_index_find(index, name, dir_name_hash(name));
    if (!node) return -ENOENT;

    if (inum) *inum = node->inum;
    if (type) *type = node->type;
    if (node->type == DIRECTORY) return -EISDIR;

    return dir_delete_node_locked(dir_ih, dir_inum, name, index, node);
}

static int dir_insert_node_locked(const InodeHandle& dir_ih, int dir_inum, const char* name,
                                  int inum, file_type_t type, DirIndex* index)
{
    uint64_t hash = dir_name_hash(name);
    if (dir_index_find(index, name, hash)) return -EEXIST;

    uint64_t target_offset;
    bool reused_free_slot = false;
    DirIndexNode* node = nullptr;

    if (index->free_slots)
    {
        node = index->free_slots;
        index->free_slots = node->free_next;
        target_offset = node->offset;
        reused_free_slot = true;
    }
    else
    {
        if (!dir_index_maybe_grow(index)) return -EIO;
        node = dir_index_alloc_node(index);
        if (unlikely(!node)) return -ENOMEM;

        auto read_acc = dir_ih.read_access();
        target_offset = read_acc->file_size;
        node->offset = target_offset;
    }

    Dirent new_entry;
    memset(&new_entry, 0, sizeof(new_entry));
    new_entry.inum = inum;
    new_entry.filetype = type;
    strncpy(new_entry.name, name, NAMESIZ);
    new_entry.name[NAMESIZ - 1] = '\0';

    ssize_t written = file_write(dir_inum, (const char*)&new_entry, target_offset, sizeof(new_entry));
    if (written != sizeof(new_entry))
    {
        if (reused_free_slot)
        {
            node->free_next = index->free_slots;
            index->free_slots = node;
        }
        else dir_index_release_node(index, node);
        return -EIO;
    }

    node->hash = hash;
    node->inum = inum;
    node->type = type;
    strncpy(node->name, name, NAMESIZ);
    node->name[NAMESIZ - 1] = '\0';
    dir_index_insert_live(index, node);

    {
        auto write_acc = dir_ih.write_access();
        mark_inode_metadata_dirty(&*write_acc);
        write_acc.mark_dirty();
    }
    get_dentry_cache().put(DentryKey(dir_inum, name), {inum, type});
    return 0;
}

static int dir_update_node_locked(const InodeHandle& dir_ih, int dir_inum, const char* name,
                                  int inum, file_type_t type, DirIndexNode* node)
{
    Dirent new_entry;
    memset(&new_entry, 0, sizeof(new_entry));
    new_entry.inum = inum;
    new_entry.filetype = type;
    strncpy(new_entry.name, name, NAMESIZ);
    new_entry.name[NAMESIZ - 1] = '\0';

    ssize_t written = file_write(dir_inum, (const char*)&new_entry, node->offset, sizeof(new_entry));
    if (written != sizeof(new_entry)) return -EIO;

    node->inum = inum;
    node->type = type;

    {
        auto write_acc = dir_ih.write_access();
        mark_inode_metadata_dirty(&*write_acc);
        write_acc.mark_dirty();
    }
    get_dentry_cache().put(DentryKey(dir_inum, name), {inum, type});
    return 0;
}

static int dir_rename_node_locked(const InodeHandle& dir_ih, int dir_inum,
                                  const char* old_name, const char* new_name,
                                  DirIndex* index, DirIndexNode* node)
{
    Dirent new_entry;
    memset(&new_entry, 0, sizeof(new_entry));
    new_entry.inum = node->inum;
    new_entry.filetype = node->type;
    strncpy(new_entry.name, new_name, NAMESIZ);
    new_entry.name[NAMESIZ - 1] = '\0';

    ssize_t written = file_write(dir_inum, (const char*)&new_entry, node->offset, sizeof(new_entry));
    if (written != sizeof(new_entry)) return -EIO;

    dir_index_remove_live(index, node);
    node->hash = dir_name_hash(new_name);
    strncpy(node->name, new_name, NAMESIZ);
    node->name[NAMESIZ - 1] = '\0';
    dir_index_insert_live(index, node);

    {
        auto write_acc = dir_ih.write_access();
        mark_inode_metadata_dirty(&*write_acc);
        write_acc.mark_dirty();
    }
    get_dentry_cache().invalidate(DentryKey(dir_inum, old_name));
    get_dentry_cache().put(DentryKey(dir_inum, new_name), {node->inum, node->type});
    return 0;
}

static int dir_replace_entry_same_dir(const InodeHandle& dir_ih, int dir_inum,
                                      const char* src_name, const char* dst_name,
                                      bool replace,
                                      int* src_inum, file_type_t* src_type,
                                      int* replaced_inum, file_type_t* replaced_type)
{
    DirWriteGuard guard(dir_ih);
    DirIndex* index = dir_ensure_index_locked(dir_inum, dir_ih);
    if (unlikely(!index)) return -EIO;

    DirIndexNode* src = dir_index_find(index, src_name, dir_name_hash(src_name));
    if (!src) return -ENOENT;

    if (src_inum) *src_inum = src->inum;
    if (src_type) *src_type = src->type;

    if (strncmp(src_name, dst_name, NAMESIZ) == 0)
    {
        if (replaced_inum) *replaced_inum = -1;
        if (replaced_type) *replaced_type = UNKNOWN;
        return 0;
    }

    DirIndexNode* dst = dir_index_find(index, dst_name, dir_name_hash(dst_name));
    if (dst)
    {
        if (replaced_inum) *replaced_inum = dst->inum;
        if (replaced_type) *replaced_type = dst->type;
        if (!replace) return -EEXIST;
        if (src->type == DIRECTORY && dst->type == DIRECTORY) return -EEXIST;
        if (src->type == DIRECTORY && dst->type != DIRECTORY) return -ENOTDIR;
        if (src->type != DIRECTORY && dst->type == DIRECTORY) return -EISDIR;
        if (dst->inum == src->inum) return dir_delete_node_locked(dir_ih, dir_inum, src_name, index, src);
        int ret = dir_update_node_locked(dir_ih, dir_inum, dst_name, src->inum, src->type, dst);
        if (ret != 0) return ret;
        ret = dir_delete_node_locked(dir_ih, dir_inum, src_name, index, src);
        if (ret != 0) return ret;
        return 0;
    }

    if (replaced_inum) *replaced_inum = -1;
    if (replaced_type) *replaced_type = UNKNOWN;
    return dir_rename_node_locked(dir_ih, dir_inum, src_name, dst_name, index, src);
}

static int dir_replace_entry_cross_dir(const InodeHandle& first_ih, int first_inum,
                                       const InodeHandle& second_ih, int second_inum,
                                       int src_dir_inum, const char* src_name,
                                       int dst_dir_inum, const char* dst_name,
                                       bool replace,
                                       int* src_inum, file_type_t* src_type,
                                       int* replaced_inum, file_type_t* replaced_type)
{
    DirWriteGuard first_guard(first_ih);
    DirWriteGuard second_guard(second_ih);

    const InodeHandle& src_ih = src_dir_inum == first_inum ? first_ih : second_ih;
    const InodeHandle& dst_ih = dst_dir_inum == first_inum ? first_ih : second_ih;

    DirIndex* src_index = dir_ensure_index_locked(src_dir_inum, src_ih);
    if (unlikely(!src_index)) return -EIO;
    DirIndex* dst_index = dir_ensure_index_locked(dst_dir_inum, dst_ih);
    if (unlikely(!dst_index)) return -EIO;

    DirIndexNode* src = dir_index_find(src_index, src_name, dir_name_hash(src_name));
    if (!src) return -ENOENT;
    if (src->type == DIRECTORY) return -EXDEV;

    if (src_inum) *src_inum = src->inum;
    if (src_type) *src_type = src->type;

    DirIndexNode* dst = dir_index_find(dst_index, dst_name, dir_name_hash(dst_name));
    if (dst)
    {
        if (replaced_inum) *replaced_inum = dst->inum;
        if (replaced_type) *replaced_type = dst->type;
        if (!replace) return -EEXIST;
        if (src->type == DIRECTORY && dst->type == DIRECTORY) return -EEXIST;
        if (src->type == DIRECTORY && dst->type != DIRECTORY) return -ENOTDIR;
        if (src->type != DIRECTORY && dst->type == DIRECTORY) return -EISDIR;
        if (dst->inum == src->inum) return dir_delete_node_locked(src_ih, src_dir_inum, src_name, src_index, src);
        int ret = dir_update_node_locked(dst_ih, dst_dir_inum, dst_name, src->inum, src->type, dst);
        if (ret != 0) return ret;
        ret = dir_delete_node_locked(src_ih, src_dir_inum, src_name, src_index, src);
        if (ret != 0) return ret;
        return 0;
    }

    if (replaced_inum) *replaced_inum = -1;
    if (replaced_type) *replaced_type = UNKNOWN;
    int ret = dir_insert_node_locked(dst_ih, dst_dir_inum, dst_name, src->inum, src->type, dst_index);
    if (ret != 0) return ret;
    return dir_delete_node_locked(src_ih, src_dir_inum, src_name, src_index, src);
}

int dir_replace_entry(int src_dir_inum, const char* src_name,
                      int dst_dir_inum, const char* dst_name,
                      bool replace,
                      int* src_inum, file_type_t* src_type,
                      int* replaced_inum, file_type_t* replaced_type)
{
    if (src_inum) *src_inum = -1;
    if (src_type) *src_type = UNKNOWN;
    if (replaced_inum) *replaced_inum = -1;
    if (replaced_type) *replaced_type = UNKNOWN;

    InodeHandle src_ih = ic_get_inode(src_dir_inum);
    InodeHandle dst_ih = ic_get_inode(dst_dir_inum);
    if (!src_ih || !dst_ih) return -ENOENT;

    if (src_dir_inum == dst_dir_inum)
        return dir_replace_entry_same_dir(src_ih, src_dir_inum, src_name, dst_name, replace,
                                          src_inum, src_type, replaced_inum, replaced_type);

    if (src_dir_inum < dst_dir_inum)
        return dir_replace_entry_cross_dir(src_ih, src_dir_inum, dst_ih, dst_dir_inum,
                                           src_dir_inum, src_name, dst_dir_inum, dst_name, replace,
                                           src_inum, src_type, replaced_inum, replaced_type);

    return dir_replace_entry_cross_dir(dst_ih, dst_dir_inum, src_ih, src_dir_inum,
                                       src_dir_inum, src_name, dst_dir_inum, dst_name, replace,
                                       src_inum, src_type, replaced_inum, replaced_type);
}

ssize_t dir_read_dirents(int dir_inum, void* buf, off_t offset, size_t len)
{
    InodeHandle dir_ih = ic_get_inode(dir_inum);
    if (!dir_ih) return -ENOENT;

    {
        auto acc = dir_ih.read_access();
        if (!acc->used) return -ENOENT;
        if (acc->type != DIRECTORY) return -ENOTDIR;
    }

    DirReadGuard rguard(dir_ih);
    return file_read(dir_inum, static_cast<char*>(buf), offset, len);
}
