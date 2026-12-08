#ifndef CACHE_H
#define CACHE_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define CACHE_BUCKETS        256
#define CACHE_MAX_ENTRY_SIZE (64U * 1024U * 1024U) /* 64 MiB safety cap per entry */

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

    struct CacheEntry *hash_next; /* Protected by Cache::table_mutex */
} CacheEntry;

typedef struct {
    CacheEntry *buckets[CACHE_BUCKETS];
    pthread_mutex_t table_mutex;
    size_t entry_count;
} Cache;

/*
 * Initializes and destroys the cache table.
 */
int cache_init(Cache *cache);
void cache_destroy(Cache *cache);

/*
 * Atomically looks up url in the cache or creates a new entry in CACHE_LOADING state.
 * - On hit: sets *is_new = 0 and returns entry with refcount incremented for caller.
 * - On miss: inserts new entry, sets *is_new = 1, returns entry with refcount incremented for caller.
 * - On allocation failure: returns NULL.
 */
CacheEntry *cache_get_or_create(Cache *cache, const char *url, int *is_new);

/*
 * Removes entry from the cache table (if still present) and drops the table's reference.
 */
void cache_remove(Cache *cache, CacheEntry *entry);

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
 * Blocks until entry leaves CACHE_LOADING state.
 * Returns final state (CACHE_COMPLETE or CACHE_ERROR).
 */
CacheState cache_entry_wait_complete(CacheEntry *entry);

/*
 * Copies up to max_len bytes starting at offset from entry into dst.
 * Returns number of bytes copied (0 if offset >= entry->size).
 */
size_t cache_entry_copy_chunk(CacheEntry *entry, size_t offset, void *dst, size_t max_len);

/*
 * Streaming reader: blocks while offset >= entry->size and entry is CACHE_LOADING.
 * Returns:
 *   > 0 : number of bytes copied into dst (ready to send to client immediately)
 *     0 : end of stream (CACHE_COMPLETE and all bytes consumed)
 *    -1 : error (CACHE_ERROR or invalid arguments)
 */
ssize_t cache_entry_read_wait(CacheEntry *entry, size_t offset, void *dst, size_t max_len);

#endif /* CACHE_H */
