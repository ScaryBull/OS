#include "cache.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>

#define CACHE_INITIAL_CAPACITY (16U * 1024U)

/* FNV-1a 64-bit hash for URL keys */
static size_t hash_url(const char *url) {
    uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)url; *p != '\0'; p++) {
        hash ^= (uint64_t)(*p);
        hash *= 1099511628211ULL;
    }
    return (size_t)(hash % CACHE_BUCKETS);
}

/* LRU list helpers (caller must hold cache->table_mutex) */
static void lru_unlink_locked(Cache *cache, CacheEntry *entry) {
    if (entry->lru_prev != NULL) {
        entry->lru_prev->lru_next = entry->lru_next;
    } else if (cache->lru_head == entry) {
        cache->lru_head = entry->lru_next;
    }

    if (entry->lru_next != NULL) {
        entry->lru_next->lru_prev = entry->lru_prev;
    } else if (cache->lru_tail == entry) {
        cache->lru_tail = entry->lru_prev;
    }

    entry->lru_prev = NULL;
    entry->lru_next = NULL;
}

static void lru_push_front_locked(Cache *cache, CacheEntry *entry) {
    entry->lru_prev = NULL;
    entry->lru_next = cache->lru_head;
    if (cache->lru_head != NULL) {
        cache->lru_head->lru_prev = entry;
    } else {
        cache->lru_tail = entry;
    }
    cache->lru_head = entry;
}

static void lru_move_to_front_locked(Cache *cache, CacheEntry *entry) {
    if (cache->lru_head == entry) {
        return;
    }
    lru_unlink_locked(cache, entry);
    lru_push_front_locked(cache, entry);
}

static void hash_unlink_locked(Cache *cache, CacheEntry *entry) {
    size_t bucket = hash_url(entry->url);
    CacheEntry **pp = &cache->buckets[bucket];
    while (*pp != NULL) {
        if (*pp == entry) {
            *pp = entry->hash_next;
            entry->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

static CacheEntry *cache_entry_create(const char *url) {
    CacheEntry *entry = calloc(1, sizeof(*entry));
    if (entry == NULL) {
        return NULL;
    }

    entry->url = strdup(url);
    if (entry->url == NULL) {
        free(entry);
        return NULL;
    }

    if (pthread_mutex_init(&entry->mutex, NULL) != 0) {
        free(entry->url);
        free(entry);
        return NULL;
    }

    if (pthread_cond_init(&entry->cond, NULL) != 0) {
        pthread_mutex_destroy(&entry->mutex);
        free(entry->url);
        free(entry);
        return NULL;
    }

    entry->state = CACHE_LOADING;
    /* 1 ref for the cache table + 1 ref for the caller */
    entry->refcount = 2;
    return entry;
}

int cache_init(Cache *cache, size_t max_bytes) {
    if (cache == NULL) {
        return -1;
    }
    memset(cache, 0, sizeof(*cache));
    cache->max_bytes = (max_bytes > 0) ? max_bytes : CACHE_DEFAULT_MAX_BYTES;
    if (pthread_mutex_init(&cache->table_mutex, NULL) != 0) {
        return -1;
    }
    return 0;
}

void cache_destroy(Cache *cache) {
    if (cache == NULL) {
        return;
    }

    CacheEntry *to_release = NULL;

    pthread_mutex_lock(&cache->table_mutex);
    for (size_t i = 0; i < CACHE_BUCKETS; i++) {
        CacheEntry *curr = cache->buckets[i];
        cache->buckets[i] = NULL;
        while (curr != NULL) {
            CacheEntry *next = curr->hash_next;
            curr->in_table = 0;
            curr->accounted_bytes = 0;
            curr->lru_prev = NULL;
            curr->lru_next = NULL;
            curr->hash_next = to_release;
            to_release = curr;
            curr = next;
        }
    }
    cache->lru_head = NULL;
    cache->lru_tail = NULL;
    cache->entry_count = 0;
    cache->total_bytes = 0;
    pthread_mutex_unlock(&cache->table_mutex);

    while (to_release != NULL) {
        CacheEntry *next = to_release->hash_next;
        to_release->hash_next = NULL;
        cache_entry_release(to_release);
        to_release = next;
    }

    pthread_mutex_destroy(&cache->table_mutex);
}

CacheEntry *cache_get_or_create(Cache *cache, const char *url, int *is_new) {
    if (cache == NULL || url == NULL || is_new == NULL) {
        return NULL;
    }

    size_t bucket = hash_url(url);
    pthread_mutex_lock(&cache->table_mutex);

    CacheEntry *curr = cache->buckets[bucket];
    while (curr != NULL) {
        if (strcmp(curr->url, url) == 0) {
            pthread_mutex_lock(&curr->mutex);
            if (curr->state != CACHE_ERROR) {
                curr->refcount++;
                pthread_mutex_unlock(&curr->mutex);
                lru_move_to_front_locked(cache, curr);
                pthread_mutex_unlock(&cache->table_mutex);
                *is_new = 0;
                return curr;
            }
            pthread_mutex_unlock(&curr->mutex);
        }
        curr = curr->hash_next;
    }

    CacheEntry *entry = cache_entry_create(url);
    if (entry == NULL) {
        pthread_mutex_unlock(&cache->table_mutex);
        return NULL;
    }

    entry->in_table = 1;
    entry->hash_next = cache->buckets[bucket];
    cache->buckets[bucket] = entry;
    lru_push_front_locked(cache, entry);
    cache->entry_count++;

    pthread_mutex_unlock(&cache->table_mutex);
    *is_new = 1;
    return entry;
}

void cache_remove(Cache *cache, CacheEntry *entry) {
    if (cache == NULL || entry == NULL) {
        return;
    }

    int removed = 0;
    pthread_mutex_lock(&cache->table_mutex);
    if (entry->in_table) {
        hash_unlink_locked(cache, entry);
        lru_unlink_locked(cache, entry);
        if (cache->total_bytes >= entry->accounted_bytes) {
            cache->total_bytes -= entry->accounted_bytes;
        } else {
            cache->total_bytes = 0;
        }
        entry->accounted_bytes = 0;
        entry->in_table = 0;
        if (cache->entry_count > 0) {
            cache->entry_count--;
        }
        removed = 1;
    }
    pthread_mutex_unlock(&cache->table_mutex);

    if (removed) {
        cache_entry_release(entry);
    }
}

void cache_account_bytes(Cache *cache, CacheEntry *entry, size_t added_bytes) {
    if (cache == NULL || entry == NULL || added_bytes == 0) {
        return;
    }

    CacheEntry *evicted = NULL;

    pthread_mutex_lock(&cache->table_mutex);
    if (entry->in_table) {
        entry->accounted_bytes += added_bytes;
        cache->total_bytes += added_bytes;

        /* Evict least-recently-used completed entries with no active readers */
        CacheEntry *cand = cache->lru_tail;
        while (cache->total_bytes > cache->max_bytes && cand != NULL) {
            CacheEntry *prev = cand->lru_prev;
            if (cand != entry) {
                pthread_mutex_lock(&cand->mutex);
                int can_evict = (cand->state == CACHE_COMPLETE && cand->refcount == 1);
                pthread_mutex_unlock(&cand->mutex);

                if (can_evict) {
                    size_t freed_bytes = cand->accounted_bytes;
                    hash_unlink_locked(cache, cand);
                    lru_unlink_locked(cache, cand);
                    if (cache->total_bytes >= freed_bytes) {
                        cache->total_bytes -= freed_bytes;
                    } else {
                        cache->total_bytes = 0;
                    }
                    cand->accounted_bytes = 0;
                    cand->in_table = 0;
                    if (cache->entry_count > 0) {
                        cache->entry_count--;
                    }
                    /* Stash on local singly-linked list to release outside table_mutex */
                    cand->hash_next = evicted;
                    evicted = cand;
                }
            }
            cand = prev;
        }
    }
    pthread_mutex_unlock(&cache->table_mutex);

    while (evicted != NULL) {
        CacheEntry *next = evicted->hash_next;
        evicted->hash_next = NULL;
        log_info("[cache] LRU evicted %s (%zu bytes)", evicted->url, evicted->size);
        cache_entry_release(evicted);
        evicted = next;
    }
}

void cache_entry_retain(CacheEntry *entry) {
    if (entry == NULL) {
        return;
    }
    pthread_mutex_lock(&entry->mutex);
    entry->refcount++;
    pthread_mutex_unlock(&entry->mutex);
}

void cache_entry_release(CacheEntry *entry) {
    if (entry == NULL) {
        return;
    }

    pthread_mutex_lock(&entry->mutex);
    size_t remaining = 0;
    if (entry->refcount > 0) {
        entry->refcount--;
        remaining = entry->refcount;
    }
    pthread_mutex_unlock(&entry->mutex);

    if (remaining == 0) {
        pthread_cond_destroy(&entry->cond);
        pthread_mutex_destroy(&entry->mutex);
        free(entry->url);
        free(entry->data);
        free(entry);
    }
}

int cache_entry_append(CacheEntry *entry, const void *buf, size_t len) {
    if (entry == NULL || (buf == NULL && len > 0)) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }

    pthread_mutex_lock(&entry->mutex);

    if (entry->state != CACHE_LOADING) {
        pthread_mutex_unlock(&entry->mutex);
        return -1;
    }

    if (len > CACHE_MAX_ENTRY_SIZE || entry->size > CACHE_MAX_ENTRY_SIZE - len) {
        pthread_mutex_unlock(&entry->mutex);
        return -1;
    }

    size_t needed = entry->size + len;
    if (needed > entry->capacity) {
        size_t new_cap = entry->capacity > 0 ? entry->capacity : CACHE_INITIAL_CAPACITY;
        while (new_cap < needed) {
            if (new_cap >= CACHE_MAX_ENTRY_SIZE / 2) {
                new_cap = CACHE_MAX_ENTRY_SIZE;
                break;
            }
            new_cap *= 2;
        }
        if (new_cap < needed) {
            new_cap = needed;
        }

        uint8_t *new_data = realloc(entry->data, new_cap);
        if (new_data == NULL) {
            pthread_mutex_unlock(&entry->mutex);
            return -1;
        }
        entry->data = new_data;
        entry->capacity = new_cap;
    }

    memcpy(entry->data + entry->size, buf, len);
    entry->size += len;

    pthread_cond_broadcast(&entry->cond);
    pthread_mutex_unlock(&entry->mutex);
    return 0;
}

void cache_entry_finish(CacheEntry *entry) {
    if (entry == NULL) {
        return;
    }
    pthread_mutex_lock(&entry->mutex);
    if (entry->state == CACHE_LOADING) {
        entry->state = CACHE_COMPLETE;
    }
    pthread_cond_broadcast(&entry->cond);
    pthread_mutex_unlock(&entry->mutex);
}

void cache_entry_fail(CacheEntry *entry) {
    if (entry == NULL) {
        return;
    }
    pthread_mutex_lock(&entry->mutex);
    entry->state = CACHE_ERROR;
    pthread_cond_broadcast(&entry->cond);
    pthread_mutex_unlock(&entry->mutex);
}

ssize_t cache_entry_read_wait(CacheEntry *entry, size_t offset, void *dst, size_t max_len) {
    if (entry == NULL || dst == NULL || max_len == 0) {
        return -1;
    }

    pthread_mutex_lock(&entry->mutex);

    while (offset >= entry->size && entry->state == CACHE_LOADING) {
        pthread_cond_wait(&entry->cond, &entry->mutex);
    }

    if (entry->state == CACHE_ERROR) {
        pthread_mutex_unlock(&entry->mutex);
        return -1;
    }

    if (offset < entry->size) {
        size_t available = entry->size - offset;
        size_t to_copy = available < max_len ? available : max_len;
        memcpy(dst, entry->data + offset, to_copy);
        pthread_mutex_unlock(&entry->mutex);
        return (ssize_t)to_copy;
    }

    pthread_mutex_unlock(&entry->mutex);
    return 0;
}
