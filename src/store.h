#ifndef EZCLIP_STORE_H
#define EZCLIP_STORE_H

#include <stddef.h>

#define STORE_DEFAULT_TTL_MS 2592000000LL

/* Lifecycle and locking */
int store_open(int create);
void store_unlock(void);
long long store_expire(long long new_ttl);

/* Clip operations (versions are immutable; index 0 is the latest at open time) */
void store_put(const char *key, const char *text, size_t len, int publish);
char *store_get(const char *key, long long index, size_t *len);
void store_history(const char *key, long long limit);
void store_list(void);
void store_remove(const char *key);
void store_purge(const char *home);

#endif /* EZCLIP_STORE_H */
