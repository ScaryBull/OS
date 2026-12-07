#ifndef LOADER_H
#define LOADER_H

#include "cache.h"
#include "http.h"

/*
 * Spawns a detached loader thread that downloads req from the origin server
 * into the given CacheEntry. On failure, marks the entry as CACHE_ERROR and
 * removes it from the cache table.
 * Returns 0 if the thread was launched, or -1 on error.
 */
int loader_start(Cache *cache, CacheEntry *entry, const HttpRequest *req, int timeout_sec);

/*
 * Blocks until all active loader threads have finished (used on shutdown).
 */
void loader_wait_all(void);

#endif /* LOADER_H */
