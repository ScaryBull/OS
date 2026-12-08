#include "cache.h"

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

int cache_init(Cache *cache) {
    if (cache == NULL) {
        return -1;
    }
    memset(cache, 0, sizeof(*cache));
    if (pthread_mutex_init(&cache->table_mutex, NULL) != 0) {
        return -1;
    }
    return 0;
}

void cache_destroy(Cache *cache) {
    if (cache == NULL) {
        return;
    }

    pthread_mutex_lock(&cache->table_mutex);
    for (size_t i = 0; i < CACHE_BUCKETS; i++) {
        CacheEntry *curr = cache->buckets[i];
        cache->buckets[i] = NULL;
        while (curr != NULL) {
            CacheEntry *next = curr->hash_next;
            curr->hash_next = NULL;
            cache->entry_count--;
            /* Drop table's reference; caller/loader refs may still exist until they exit */
            cache_entry_release(curr);
            curr = next;
        }
    }
    pthread_mutex_unlock(&cache->table_mutex);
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

    entry->hash_next = cache->buckets[bucket];
    cache->buckets[bucket] = entry;
    cache->entry_count++;

    pthread_mutex_unlock(&cache->table_mutex);
    *is_new = 1;
    return entry;
}

void cache_remove(Cache *cache, CacheEntry *entry) {
    if (cache == NULL || entry == NULL) {
        return;
    }

    size_t bucket = hash_url(entry->url);
    int removed = 0;

    pthread_mutex_lock(&cache->table_mutex);
    CacheEntry **pp = &cache->buckets[bucket];
    while (*pp != NULL) {
        if (*pp == entry) {
            *pp = entry->hash_next;
            entry->hash_next = NULL;
            cache->entry_count--;
            removed = 1;
            break;
        }
        pp = &(*pp)->hash_next;
    }
    pthread_mutex_unlock(&cache->table_mutex);

    if (removed) {
        cache_entry_release(entry);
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

CacheState cache_entry_wait_complete(CacheEntry *entry) {
    pthread_mutex_lock(&entry->mutex);
    while (entry->state == CACHE_LOADING) {
        pthread_cond_wait(&entry->cond, &entry->mutex);
    }
    CacheState final_state = entry->state;
    pthread_mutex_unlock(&entry->mutex);
    return final_state;
}

size_t cache_entry_copy_chunk(CacheEntry *entry, size_t offset, void *dst, size_t max_len) {
    pthread_mutex_lock(&entry->mutex);
    size_t copied = 0;
    if (offset < entry->size && max_len > 0) {
        size_t available = entry->size - offset;
        copied = available < max_len ? available : max_len;
        memcpy(dst, entry->data + offset, copied);
    }
    pthread_mutex_unlock(&entry->mutex);
    return copied;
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
