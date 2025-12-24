// shm_linklist.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <semaphore.h>

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "php.h"
#define MAX_FILENAME 228

// Header structures that live at start of shared memory
typedef struct {
    int max_files;
    int max_blocks;
    int block_size;     // bytes per block
    int lru_head;       // index or -1
    int lru_tail;       // index or -1
    sem_t fs_lock;      // global semaphore (process-shared)
} MemFSHeader;

// FileEntry layout stored in SHM (fixed-size name for simplicity)
typedef struct {
    char name[MAX_FILENAME];
    unsigned int size;
    int first_block;    // index of first block or -1
    int lru_prev;       // index or -1
    int lru_next;       // index or -1
    int used;           // 0/1
    sem_t lock;         // per-file semaphore (process-shared)
} FileEntry;

// DataBlock header (block data follows immediately after this header)
typedef struct {
    int used;   // 0/1
    int next;   // next block index or -1
    // follow by block_size bytes of data
} DataBlockHeader;

MemFSHeader *fs = NULL; // Global shared memory header pointer (initialized by fs_init)

// Helper: compute total shared memory size required
static size_t compute_shm_size(int max_files, int block_size, int blocks_per_file) {
    int max_blocks = max_files * blocks_per_file;
    size_t size = 0;
    size += sizeof(MemFSHeader);
    size += (size_t)max_files * sizeof(FileEntry);
    // each block = header + block_size bytes
    size += (size_t)max_blocks * (sizeof(DataBlockHeader) + block_size);
    size += (size_t)max_files * sizeof(int); // hash table (int index)
    return size;
}

// Helper getters (all accept pointer to base header in shared memory)
static FileEntry* files_ptr(MemFSHeader *hdr) {
    return (FileEntry*)( (char*)hdr + sizeof(MemFSHeader) );
}

static DataBlockHeader* block_header_ptr(MemFSHeader *hdr, int block_index) {
    // blocks start after files array
    FileEntry *files = files_ptr(hdr);
    (void)files;  // tell compiler it's intentionally unused
    size_t offset = sizeof(MemFSHeader) + (size_t)hdr->max_files * sizeof(FileEntry);
    size_t per_block = sizeof(DataBlockHeader) + hdr->block_size;
    return (DataBlockHeader*)( (char*)hdr + offset + (size_t)block_index * per_block );
}

static unsigned char* block_data_ptr(MemFSHeader *hdr, int block_index) {
    DataBlockHeader *bh = block_header_ptr(hdr, block_index);
    return (unsigned char*)( (char*)bh + sizeof(DataBlockHeader) );
}

static int* hash_ptr(MemFSHeader *hdr) {
    // hash table is after block region
    size_t offset = sizeof(MemFSHeader) + (size_t)hdr->max_files * sizeof(FileEntry)
                    + (size_t)hdr->max_blocks * (sizeof(DataBlockHeader) + hdr->block_size);
    return (int*)( (char*)hdr + offset );
}

// simple hash (djb2-like) modulo hash_size
static unsigned int hash_str_mod(const char *s, unsigned int mod) {
    unsigned long h = 5381;
    while (*s) h = ((h << 5) + h) + (unsigned char)(*s++);
    return (unsigned int)(h % mod);
}

// API: init shared mem (one-time create), attach otherwise
// returns: 0 = failure, 1 = attached existing, 2 = created new
int fs_init(MemFSHeader **out_hdr, const char *path, int max_files, int block_size, int blocks_per_file) {
    if (!out_hdr || !path || max_files <= 0 || block_size <= 0 || blocks_per_file <= 0) return 0;

    key_t key = ftok(path, 65);
    if (key == -1) {
        php_error_docref(NULL, E_WARNING, "ftok() failed: %s", strerror(errno));
        return 0;
    }

    size_t shm_size = compute_shm_size(max_files, block_size, blocks_per_file);
    int created = 0;
    int shmid = shmget(key, shm_size, 0666);
    if (shmid == -1) {
        // try create
        shmid = shmget(key, shm_size, 0666 | IPC_CREAT | IPC_EXCL);
        if (shmid == -1) {
            // maybe another process created in between, try without IPC_EXCL
            shmid = shmget(key, shm_size, 0666 | IPC_CREAT);
            if (shmid == -1) {
                php_error_docref(NULL, E_WARNING, "shmget() failed: %s", strerror(errno));
                return 0;
            }
            created = 0;
        } else {
            created = 1;
        }
    }

    void *base = shmat(shmid, NULL, 0);
    if (base == (void*)-1) {
        php_error_docref(NULL, E_WARNING, "shmat() failed: %s", strerror(errno));
        return 0;
    }

    MemFSHeader *hdr = (MemFSHeader*)base;
    *out_hdr = hdr;

    if (created) {
        // initialize header
        hdr->max_files = max_files;
        hdr->block_size = block_size;
        hdr->max_blocks = max_files * blocks_per_file;
        hdr->lru_head = -1;
        hdr->lru_tail = -1;
        if (sem_init(&hdr->fs_lock, 1, 1) != 0) {
            php_error_docref(NULL, E_WARNING, "sem_init() fs_lock failed: %s", strerror(errno));
            // still continue but note: sem_init can fail (permissions)
        }

        // initialize files
        FileEntry *files = files_ptr(hdr);
        for (int i = 0; i < hdr->max_files; ++i) {
            files[i].name[0] = '\0';
            files[i].size = 0;
            files[i].first_block = -1;
            files[i].lru_prev = files[i].lru_next = -1;
            files[i].used = 0;
            if (sem_init(&files[i].lock, 1, 1) != 0) {
                php_error_docref(NULL, E_WARNING, "sem_init() file lock failed: %s", strerror(errno));
            }
        }

        // initialize blocks
        for (int i = 0; i < hdr->max_blocks; ++i) {
            DataBlockHeader *bh = block_header_ptr(hdr, i);
            bh->used = 0;
            bh->next = -1;
            // block data left uninitialized (ok)
        }

        // init hash
        int *hash = hash_ptr(hdr);
        for (int i = 0; i < hdr->max_files; ++i) hash[i] = -1;
    }

    return created ? 2 : 1;
}

// ---- Helpers for operations ----
static int hash_find_index(MemFSHeader *hdr, const char *name) {
    int *hash = hash_ptr(hdr);
    unsigned int h = hash_str_mod(name, hdr->max_files);
    int idx = hash[h];
    if (idx != -1 && strcmp(files_ptr(hdr)[idx].name, name) == 0) return idx;
    return -1;
}

static void hash_insert_index(MemFSHeader *hdr, int idx) {
    int *hash = hash_ptr(hdr);
    unsigned int h = hash_str_mod(files_ptr(hdr)[idx].name, hdr->max_files);
    hash[h] = idx;
}

static void hash_remove_index(MemFSHeader *hdr, int idx) {
    int *hash = hash_ptr(hdr);
    unsigned int h = hash_str_mod(files_ptr(hdr)[idx].name, hdr->max_files);
    // only remove if matches
    if (hash[h] == idx) hash[h] = -1;
}

// allocate a free block index (must be called while holding fs_lock or protected)
static int fs_alloc_block(MemFSHeader *hdr) {
    for (int i = 0; i < hdr->max_blocks; ++i) {
        DataBlockHeader *bh = block_header_ptr(hdr, i);
        if (!bh->used) return i;
    }
    return -1;
}

static void fs_free_block_chain(MemFSHeader *hdr, int first) {
    int cur = first;
    while (cur != -1) {
        DataBlockHeader *bh = block_header_ptr(hdr, cur);
        int nxt = bh->next;
        bh->used = 0;
        bh->next = -1;
        cur = nxt;
    }
}

// LRU helpers (index-based)
static void lru_move_front(MemFSHeader *hdr, int idx) {
    if (idx < 0 || idx >= hdr->max_files) return;
    if (hdr->lru_head == idx) return;

    FileEntry *files = files_ptr(hdr);
    FileEntry *f = &files[idx];

    // unlink
    if (f->lru_prev != -1) files[f->lru_prev].lru_next = f->lru_next;
    if (f->lru_next != -1) files[f->lru_next].lru_prev = f->lru_prev;
    if (hdr->lru_tail == idx) hdr->lru_tail = f->lru_prev;

    // put front
    f->lru_prev = -1;
    f->lru_next = hdr->lru_head;
    if (hdr->lru_head != -1) files[hdr->lru_head].lru_prev = idx;
    hdr->lru_head = idx;
    if (hdr->lru_tail == -1) hdr->lru_tail = idx;
}

static void lru_remove(MemFSHeader *hdr, int idx) {
    if (idx < 0 || idx >= hdr->max_files) return;
    FileEntry *files = files_ptr(hdr);
    FileEntry *f = &files[idx];
    if (f->lru_prev != -1) files[f->lru_prev].lru_next = f->lru_next;
    if (f->lru_next != -1) files[f->lru_next].lru_prev = f->lru_prev;
    if (hdr->lru_head == idx) hdr->lru_head = f->lru_next;
    if (hdr->lru_tail == idx) hdr->lru_tail = f->lru_prev;
    f->lru_prev = f->lru_next = -1;
}

// ---- File operations (safe for multiprocess) ----

// create or return existing file entry (returns pointer to FileEntry in shm)
static FileEntry* fs_create(MemFSHeader *hdr, const char *name) {
    sem_wait(&hdr->fs_lock);
    int idx = hash_find_index(hdr, name);
    if (idx != -1) { sem_post(&hdr->fs_lock); return &files_ptr(hdr)[idx]; }

    // find free slot
    FileEntry *files = files_ptr(hdr);
    for (int i = 0; i < hdr->max_files; ++i) {
        if (!files[i].used) {
            files[i].used = 1;
            strncpy(files[i].name, name, MAX_FILENAME - 1);
            files[i].name[MAX_FILENAME - 1] = '\0';
            files[i].size = 0;
            files[i].first_block = -1;
            files[i].lru_prev = files[i].lru_next = -1;
            if (sem_init(&files[i].lock, 1, 1) != 0) {
                // possible if already initialized concurrently — ignore
            }
            hash_insert_index(hdr, i);
            lru_move_front(hdr, i);
            sem_post(&hdr->fs_lock);
            return &files[i];
        }
    }

    sem_post(&hdr->fs_lock);
    return NULL;
}

// write (overwrite) file's content (auto resize): returns 0 ok, -1 fail create, -2 no blocks
int fs_write(MemFSHeader *hdr, const char *name, const unsigned char *data, unsigned int len) {
    FileEntry *f = fs_create(hdr, name);
    if (!f) return -1;

    // lock per-file
    sem_wait(&f->lock);

    // free old blocks
    if (f->first_block != -1) {
        fs_free_block_chain(hdr, f->first_block);
        f->first_block = -1;
    }

    int needed = (len + hdr->block_size - 1) / hdr->block_size;
    int prev = -1;
    unsigned int offset = 0;

    for (int i = 0; i < needed; ++i) {
        sem_wait(&hdr->fs_lock);
        int b = fs_alloc_block(hdr);
        sem_post(&hdr->fs_lock);
        if (b == -1) { sem_post(&f->lock); return -2; }

        DataBlockHeader *bh = block_header_ptr(hdr, b);
        unsigned char *blkdata = block_data_ptr(hdr, b);

        bh->used = 1;
        bh->next = -1;

        unsigned int to_copy = (len - offset > (unsigned)hdr->block_size) ? hdr->block_size : (len - offset);
        if (to_copy > 0) memcpy(blkdata, data + offset, to_copy);
        // if to_copy < block_size, remaining bytes remain as previous content — okay for session cache
        offset += to_copy;

        if (prev != -1) {
            DataBlockHeader *prevbh = block_header_ptr(hdr, prev);
            prevbh->next = b;
        } else {
            f->first_block = b;
        }
        prev = b;
    }

    f->size = len;

    // move to front LRU
    sem_wait(&hdr->fs_lock);
    int idx = (int)(f - files_ptr(hdr));
    lru_move_front(hdr, idx);
    sem_post(&hdr->fs_lock);

    sem_post(&f->lock);
    return 0;
}

// read file: returns bytes read, -1 if not found
int fs_read(MemFSHeader *hdr, const char *name, unsigned char **buf) {
    sem_wait(&hdr->fs_lock);
    int idx = hash_find_index(hdr, name);
    if (idx == -1) {
        sem_post(&hdr->fs_lock);
        return -1;
    }
    FileEntry *f = &files_ptr(hdr)[idx];
    sem_post(&hdr->fs_lock);

    *buf = emalloc(f->size);
    if (!*buf) {
        php_error_docref(NULL, E_WARNING, "Memory allocation failed for read buffer");
        return -1;
    }
    unsigned int bufsize = f->size;

    sem_wait(&f->lock);
    unsigned int offset = 0;
    int b = f->first_block;
    while (b != -1 && offset < bufsize) {
        DataBlockHeader *bh = block_header_ptr(hdr, b);
        unsigned char *blkdata = block_data_ptr(hdr, b);
        unsigned int to_copy = (f->size - offset > (unsigned)hdr->block_size)
                                 ? hdr->block_size
                                 : (f->size - offset);
        if (offset + to_copy > bufsize)
            to_copy = bufsize - offset;
        if (to_copy > 0)
            memcpy(*buf + offset, blkdata, to_copy);
        offset += to_copy;
        b = bh->next;
    }

    sem_wait(&hdr->fs_lock);
    lru_move_front(hdr, idx);
    sem_post(&hdr->fs_lock);

    sem_post(&f->lock);
    return (int)offset;
}

// delete file: returns 0 ok, -1 not found
int fs_delete(MemFSHeader *hdr, const char *name) {
    sem_wait(&hdr->fs_lock);
    int idx = hash_find_index(hdr, name);
    if (idx == -1) { sem_post(&hdr->fs_lock); return -1; }
    FileEntry *f = &files_ptr(hdr)[idx];
    sem_post(&hdr->fs_lock);

    sem_wait(&f->lock);
    if (f->first_block != -1) {
        fs_free_block_chain(hdr, f->first_block);
        f->first_block = -1;
    }

    sem_wait(&hdr->fs_lock);
    hash_remove_index(hdr, idx);
    lru_remove(hdr, idx);

    // reset entry
    f->used = 0;
    f->size = 0;
    f->first_block = -1;
    f->name[0] = '\0';
    sem_post(&hdr->fs_lock);

    sem_post(&f->lock);
    return 0;
}

// pop LRU tail file (delete it).
// returns 0 if success, -1 if empty/error
// sets *fname, *buf, and *offset = number of bytes copied
int fs_pop(MemFSHeader *hdr, char **fname, unsigned char **buf, unsigned int *offset) {
    sem_wait(&hdr->fs_lock);

    if (hdr->lru_tail == -1) {
        sem_post(&hdr->fs_lock);
        return -1;
    }

    int idx = hdr->lru_tail;
    FileEntry *f = &files_ptr(hdr)[idx];

    // allocate and copy filename
    *fname = emalloc(MAX_FILENAME);
    if (!*fname) {
        sem_post(&hdr->fs_lock);
        php_error_docref(NULL, E_WARNING, "Memory allocation failed for filename");
        return -1;
    }
    strncpy(*fname, f->name, MAX_FILENAME - 1);
    (*fname)[MAX_FILENAME - 1] = '\0';

    // allocate buffer for file data
    *buf = emalloc(f->size);
    if (!*buf) {
        efree(*fname);
        sem_post(&hdr->fs_lock);
        php_error_docref(NULL, E_WARNING, "Memory allocation failed for data buffer");
        return -1;
    }
    unsigned int bufsize = f->size;

    // detach fs_lock for reading data
    sem_post(&hdr->fs_lock);

    *offset = 0;
    sem_wait(&f->lock);
    int b = f->first_block;
    while (b != -1 && *offset < bufsize) {
        DataBlockHeader *bh = block_header_ptr(hdr, b);
        unsigned char *blkdata = block_data_ptr(hdr, b);
        unsigned int to_copy = (f->size - *offset > (unsigned)hdr->block_size)
                                 ? hdr->block_size
                                 : (f->size - *offset);
        if (*offset + to_copy > bufsize)
            to_copy = bufsize - *offset;
        if (to_copy > 0)
            memcpy(*buf + *offset, blkdata, to_copy);
        *offset += to_copy;
        b = bh->next;
    }
    sem_post(&f->lock);

    // now actually delete file entry directly by index
    sem_wait(&hdr->fs_lock);
    fs_free_block_chain(hdr, f->first_block);
    f->first_block = -1;
    hash_remove_index(hdr, idx);
    lru_remove(hdr, idx);
    f->used = 0;
    f->size = 0;
    f->name[0] = '\0';
    sem_post(&hdr->fs_lock);

    return 0;
}

// check existence (O(1))
int fs_exists(MemFSHeader *hdr, const char *name) {
    sem_wait(&hdr->fs_lock);
    int idx = hash_find_index(hdr, name);
    sem_post(&hdr->fs_lock);
    return (idx != -1);
}

/* ---------------- Arginfo ---------------- */

// mem_fs_init(string $path, int $max_files, int $block_size, int $blocks_per_file): int
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_mem_fs_init, 0, 4, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, path, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, max_files, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, block_size, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, blocks_per_file, IS_LONG, 0)
ZEND_END_ARG_INFO()

// mem_fs_write(string $name, string $data): int
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_mem_fs_write, 0, 2, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, name, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, data, IS_STRING, 0)
ZEND_END_ARG_INFO()

// mem_fs_read(string $name, int $bufsize): string|false
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_MASK_EX(arginfo_mem_fs_read, 0, 1, MAY_BE_STRING|MAY_BE_FALSE)
    ZEND_ARG_TYPE_INFO(0, name, IS_STRING, 0)
ZEND_END_ARG_INFO()

// mem_fs_delete(string $name): int
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_mem_fs_delete, 0, 1, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, name, IS_STRING, 0)
ZEND_END_ARG_INFO()

// mem_fs_pop(): int
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_mem_fs_pop, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

// mem_fs_exists(string $name): bool
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_mem_fs_exists, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, name, IS_STRING, 0)
ZEND_END_ARG_INFO()

/* ---------------- Wrappers ---------------- */

PHP_FUNCTION(mem_fs_init)
{
    char *path;
    size_t path_len;
    zend_long max_files, block_size, blocks_per_file;
    int ret;

    ZEND_PARSE_PARAMETERS_START(4, 4)
        Z_PARAM_STRING(path, path_len)
        Z_PARAM_LONG(max_files)
        Z_PARAM_LONG(block_size)
        Z_PARAM_LONG(blocks_per_file)
    ZEND_PARSE_PARAMETERS_END();

    if (fs)
    {
        RETURN_LONG(1);
    }
    
    ret = fs_init(&fs, path, (int)max_files, (int)block_size, (int)blocks_per_file);
    RETURN_LONG(ret);
}

PHP_FUNCTION(mem_fs_write)
{
    char *name, *data;
    size_t name_len, data_len;
    int ret;

    ZEND_PARSE_PARAMETERS_START(2, 2)
        Z_PARAM_STRING(name, name_len)
        Z_PARAM_STRING(data, data_len)
    ZEND_PARSE_PARAMETERS_END();

    if (!fs) RETURN_FALSE;

    ret = fs_write(fs, name, (const unsigned char*)data, (unsigned int)data_len);
    RETURN_LONG(ret);
}

PHP_FUNCTION(mem_fs_read)
{
    char *name;
    size_t name_len;
    unsigned char *buf = NULL;
    int ret;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STRING(name, name_len)
    ZEND_PARSE_PARAMETERS_END();

    if (!fs) RETURN_FALSE;

    ret = fs_read(fs, name, &buf);

    if (ret > 0) {
        RETVAL_STRINGL((char*)buf, ret);
    } else {
        if (buf) efree(buf);
        RETVAL_FALSE;
    }
}

PHP_FUNCTION(mem_fs_delete)
{
    char *name;
    size_t name_len;
    int ret;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STRING(name, name_len)
    ZEND_PARSE_PARAMETERS_END();

    if (!fs) RETURN_FALSE;

    ret = fs_delete(fs, name);
    RETURN_LONG(ret);
}

PHP_FUNCTION(mem_fs_pop)
{
    char *fname = NULL;
    unsigned char *buf = NULL;
    unsigned int size = 0;
    int ret;

    if (!fs) {
        RETURN_FALSE;
    }

    ret = fs_pop(fs, &fname, &buf, &size);

    // return associative array
    array_init(return_value);

    add_assoc_string(return_value, "name", fname);   // filename
    add_assoc_stringl(return_value, "data", (char *)buf, size); // file contents
    add_assoc_long(return_value, "size", size);      // size in bytes
    add_assoc_long(return_value, "ret", ret);      // ret pop result

    // free C-side allocated memory (copy already in zval)
    efree(fname);
    efree(buf);
}


PHP_FUNCTION(mem_fs_exists)
{
    char *name;
    size_t name_len;
    int ret;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STRING(name, name_len)
    ZEND_PARSE_PARAMETERS_END();

    if (!fs) RETURN_FALSE;

    ret = fs_exists(fs, name);
    RETURN_BOOL(ret);
}

// Module shutdown function
PHP_MSHUTDOWN_FUNCTION(memfs)
{
    if (fs) {
        if (shmdt(fs) == -1) {
            php_error_docref(NULL, E_WARNING, "Failed to detach shared memory");
        } else {
            fs = NULL; // reset pointer
        }
    }
    return SUCCESS;
}

/* ---------------- Function Entries ---------------- */
static const zend_function_entry memfs_functions[] = {
    PHP_FE(mem_fs_init,   arginfo_mem_fs_init)
    PHP_FE(mem_fs_write,  arginfo_mem_fs_write)
    PHP_FE(mem_fs_read,   arginfo_mem_fs_read)
    PHP_FE(mem_fs_delete, arginfo_mem_fs_delete)
    PHP_FE(mem_fs_pop,    arginfo_mem_fs_pop)
    PHP_FE(mem_fs_exists, arginfo_mem_fs_exists)
    PHP_FE_END
};

/* ---------------- Module Entry ---------------- */
zend_module_entry memfs_module_entry = {
    STANDARD_MODULE_HEADER,
    "memfs",
    memfs_functions,
    NULL, 
    PHP_MSHUTDOWN(memfs), 
    NULL, 
    NULL, 
    NULL,
    "0.1",
    STANDARD_MODULE_PROPERTIES
};


ZEND_GET_MODULE(memfs)

