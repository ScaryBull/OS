#ifndef CACHE_H
#define CACHE_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define CACHE_BUCKETS           256
#define CACHE_DEFAULT_MAX_BYTES (64U * 1024U * 1024U) /* 64 MiB default total cache limit */
#define CACHE_MAX_ENTRY_SIZE    (64U * 1024U * 1024U) /* 64 MiB safety cap per entry */

typedef enum {
    CACHE_LOADING = 0,
    CACHE_COMPLETE,
    CACHE_ERROR
} CacheState;

typedef struct CacheEntry {
    char *url;
    uint8_t *data;
    size_t size;
    size_t capacity;
    CacheState state;

    size_t refcount;
    pthread_mutex_t mutex;
    pthread_cond_t cond;

    /* Fields below are protected strictly by Cache::table_mutex */
    int in_table;
    size_t accounted_bytes;
    struct CacheEntry *hash_next;
    struct CacheEntry *lru_prev;
    struct CacheEntry *lru_next;
} CacheEntry;

typedef struct {
    CacheEntry *buckets[CACHE_BUCKETS];
    CacheEntry *lru_head; /* Most recently used */
    CacheEntry *lru_tail; /* Least recently used (eviction candidates) */
    pthread_mutex_t table_mutex;
    size_t entry_count;
    size_t total_bytes;
    size_t max_bytes;
} Cache;

/*
 * Initializes the cache table with a maximum total size in bytes
 * (if max_bytes == 0, uses CACHE_DEFAULT_MAX_BYTES).
 */
int cache_init(Cache *cache, size_t max_bytes);
void cache_destroy(Cache *cache);

/*
 * Atomically looks up url in the cache or creates a new entry in CACHE_LOADING state.
 * - On hit: promotes entry to MRU head, sets *is_new = 0, increments refcount.
 * - On miss: inserts new entry at MRU head, sets *is_new = 1, increments refcount.
 * - On allocation failure: returns NULL.
 */
CacheEntry *cache_get_or_create(Cache *cache, const char *url, int *is_new);

/*
 * Removes entry from the cache table and LRU list (if still present),
 * adjusts total_bytes, and drops the table's reference.
 */
void cache_remove(Cache *cache, CacheEntry *entry);

/*
 * Accounts newly appended bytes for an in-table entry and evicts LRU entries
 * (that are CACHE_COMPLETE with no active readers) if total_bytes > max_bytes.
 */
void cache_account_bytes(Cache *cache, CacheEntry *entry, size_t added_bytes);

/*
 * Reference counting for CacheEntry.
 */
void cache_entry_retain(CacheEntry *entry);
void cache_entry_release(CacheEntry *entry);

/*
 * Writer operations (called by the loader thread).
 */
int cache_entry_append(CacheEntry *entry, const void *buf, size_t len);
void cache_entry_finish(CacheEntry *entry);
void cache_entry_fail(CacheEntry *entry);

/*
 * Streaming reader: blocks while offset >= entry->size and entry is CACHE_LOADING.
 * Returns:
 *   > 0 : number of bytes copied into dst (ready to send to client immediately)
 *     0 : end of stream (CACHE_COMPLETE and all bytes consumed)
 *    -1 : error (CACHE_ERROR or invalid arguments)
 */
ssize_t cache_entry_read_wait(CacheEntry *entry, size_t offset, void *dst, size_t max_len);

#endif /* CACHE_H */
