/*
 * Copyright (C) 2008,2009 Frank Lahm <franklahm@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <https://www.gnu.org/licenses/>.
 */

/*!
 * @file
 * @brief Name and UUID caches of the ACL UUID lookups
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <atalk/afp.h>
#include <atalk/logger.h>
#include <atalk/uuid.h>

#include "cache.h"

typedef struct cacheduser {
    unsigned long uid;      /*!< for future use */
    uuidtype_t type;
    unsigned char *uuid;
    char *name;
    time_t creationtime;
    struct cacheduser *prev;
    struct cacheduser *next;
} cacheduser_t;

static cacheduser_t *namecache[256];   /*!< indexed by hash of name */
static cacheduser_t *uuidcache[256];   /*!< indexed by hash of uuid */

/********************************************************
 * helper function
 ********************************************************/

/*!
 * @brief Log every entry of the name and UUID caches at debug level
 *
 * Each line shows the name, the UUID, the type, a negative marker, and the
 * time the entry entered the cache.
 */
void uuidcache_dump(void)
{
    int i;
    cacheduser_t *entry;
    char timestr[200];
    struct tm *tmp = NULL;

    for (i = 0; i < 256; i++) {
        if ((entry = namecache[i]) != NULL) {
            do {
                tmp = localtime(&entry->creationtime);

                if (tmp == NULL) {
                    continue;
                }

                if (strftime(timestr, 200, "%c", tmp) == 0) {
                    continue;
                }

                LOG(log_debug, logtype_default,
                    "namecache{%d}: name:%s, uuid:%s, type%s: %s, cached: %s",
                    i,
                    entry->name,
                    uuid_bin2string(entry->uuid),
                    (entry->type & UUID_ENOENT) == UUID_ENOENT ? "[negative]" : "",
                    uuidtype[entry->type & UUIDTYPESTR_MASK],
                    timestr);
            } while ((entry = entry->next) != NULL);
        }
    }

    for (i = 0; i < 256; i++) {
        if ((entry = uuidcache[i]) != NULL) {
            do {
                tmp = localtime(&entry->creationtime);

                if (tmp == NULL) {
                    continue;
                }

                if (strftime(timestr, 200, "%c", tmp) == 0) {
                    continue;
                }

                LOG(log_debug, logtype_default,
                    "uuidcache{%d}: uuid:%s, name:%s, type%s: %s, cached: %s",
                    i,
                    uuid_bin2string(entry->uuid),
                    entry->name,
                    (entry->type & UUID_ENOENT) == UUID_ENOENT ? "[negative]" : "",
                    uuidtype[entry->type & UUIDTYPESTR_MASK],
                    timestr);
            } while ((entry = entry->next) != NULL);
        }
    }
}

/*!
 * @brief Hash a string into a cache bucket with 32-bit FNV-1a
 *
 * The low byte of the hash, XORed with its second byte, picks the bucket.
 *
 * @param[in] str  NUL-terminated string
 * @returns the bucket, 0 to 255
 */
static unsigned char hashstring(unsigned char *str)
{
    /* FNV-1a constants */
    uint32_t hash = 2166136261u;  /* FNV offset basis for 32-bit */
    const uint32_t fnv_prime = 16777619u;  /* FNV prime for 32-bit */

    /* FNV-1a hash: XOR then multiply */
    while (*str) {
        hash ^= *str++;          /* XOR with byte */
        hash *= fnv_prime;       /* Multiply by FNV prime */
    }

    /* Mix high and low bytes for better distribution in 8-bit space */
    return ((hash >> 8) ^ hash) & 0xff;
}

/*!
 * @brief Hash a 16-byte UUID into a cache bucket
 *
 * @param[in] uuid  binary UUID
 * @returns the bucket, 0 to 255
 */
static unsigned char hashuuid(uuidp_t uuid)
{
    unsigned char index = 83;
    int i;

    for (i = 0; i < 16; i++) {
        index ^= uuid[i];
        index += uuid[i];
    }

    return index;
}

/********************************************************
 * Interface
 ********************************************************/

/*!
 * @brief Add a name to UUID mapping at the head of its name cache bucket
 *
 * The call duplicates the name and the UUID and records the current time. A
 * lookup drops an entry after CACHESECONDS seconds.
 *
 * @param[in] inname  user or group name
 * @param[in] inuuid  UUID of the name
 * @param[in] type    UUID_USER or UUID_GROUP, with UUID_ENOENT for a negative
 *                    entry
 * @param[in] uid     unused
 * @returns 0, or -1 for a NULL argument or a failed allocation
 */
int add_cachebyname(const char *inname, const uuidp_t inuuid,
                    const uuidtype_t type, const unsigned long uid _U_)
{
    int ret = 0;
    char *name = NULL;
    unsigned char *uuid = NULL;
    cacheduser_t *cacheduser = NULL;
    unsigned char hash;

    /* validate input parameters */
    if (!inname || !inuuid) {
        LOG(log_error, logtype_default, "add_cachebyname: NULL parameter");
        return -1;
    }

    /* allocate mem and copy values */
    name = malloc(strlen(inname) + 1);

    if (!name) {
        LOG(log_error, logtype_default, "add_cachebyname: malloc error");
        ret = -1;
        goto cleanup;
    }

    uuid = malloc(UUID_BINSIZE);

    if (!uuid) {
        LOG(log_error, logtype_default, "add_cachebyname: malloc error");
        ret = -1;
        goto cleanup;
    }

    cacheduser = malloc(sizeof(cacheduser_t));

    if (!cacheduser) {
        LOG(log_error, logtype_default, "add_cachebyname: malloc error");
        ret = -1;
        goto cleanup;
    }

    /* Use memcpy instead of strcpy to satisfy static analyzers */
    memcpy(name, inname, strlen(inname) + 1);  // NOSONAR
    memcpy(uuid, inuuid, UUID_BINSIZE);
    /* fill in the cacheduser */
    cacheduser->name = name;
    cacheduser->uuid = uuid;
    cacheduser->type = type;
    cacheduser->creationtime = time(NULL);
    cacheduser->prev = NULL;
    cacheduser->next = NULL;
    /* get hash */
    hash = hashstring((unsigned char *)name);

    /* insert cache entry into cache array at head of queue */
    if (namecache[hash] == NULL) {
        /* this queue is empty */
        namecache[hash] = cacheduser;
    } else {
        cacheduser->next = namecache[hash];
        namecache[hash]->prev = cacheduser;
        namecache[hash] = cacheduser;
    }

cleanup:

    if (ret != 0) {
        if (name) {
            free(name);
        }

        if (uuid) {
            free(uuid);
        }

        if (cacheduser) {
            free(cacheduser);
        }
    }

    return ret;
}

/*!
 * @brief Search cache by name and uuid type
 *
 * @param[in] name        name to search
 * @param[in,out] type    type (user or group) of name, returns found type here which might
 *                        mark it as a negative entry
 * @param[out] uuid       found uuid is returned here
 * @returns       0 on success, entry found;
 *                -1 no entry found
 */
int search_cachebyname(const char *name, uuidtype_t *type, unsigned char *uuid)
{
    int ret;
    unsigned char hash;
    cacheduser_t *entry;
    time_t tim;
    hash = hashstring((unsigned char *)name);

    if (namecache[hash] == NULL) {
        return -1;
    }

    entry = namecache[hash];

    while (entry) {
        ret = strcmp(entry->name, name);

        if (ret == 0 && *type == (entry->type & UUIDTYPESTR_MASK)) {
            /* found, now check if expired */
            tim = time(NULL);

            if ((tim - entry->creationtime) > CACHESECONDS) {
                LOG(log_debug, logtype_default, "search_cachebyname: expired: name:\"%s\"",
                    entry->name);

                /* remove item */
                if (entry->prev) {
                    /* 2nd to last in queue */
                    entry->prev->next = entry->next;

                    if (entry->next)
                        /* not the last element */
                    {
                        entry->next->prev = entry->prev;
                    }
                } else  {
                    /* queue head */
                    if ((namecache[hash] = entry->next) != NULL) {
                        namecache[hash]->prev = NULL;
                    }
                }

                free(entry->name);
                free(entry->uuid);
                free(entry);
                return -1;
            } else {
                memcpy(uuid, entry->uuid, UUID_BINSIZE);
                *type = entry->type;
                return 0;
            }
        }

        entry = entry->next;
    }

    return -1;
}

/*!
 * @brief Look up a UUID in the UUID cache
 *
 * An entry older than CACHESECONDS seconds leaves the cache, and the lookup
 * fails. The caller frees the returned name.
 *
 * @param[in]  uuidp  binary UUID
 * @param[out] name   receives a newly allocated name
 * @param[out] type   receives the type of the entry, with UUID_ENOENT for a
 *                    negative one
 * @returns 0, or -1 when the UUID has no current entry
 */
int search_cachebyuuid(uuidp_t uuidp, char **name, uuidtype_t *type)
{
    int ret;
    unsigned char hash;
    cacheduser_t *entry;
    time_t tim;
    hash = hashuuid(uuidp);

    if (! uuidcache[hash]) {
        return -1;
    }

    entry = uuidcache[hash];

    while (entry) {
        ret = memcmp(entry->uuid, uuidp, UUID_BINSIZE);

        if (ret == 0) {
            tim = time(NULL);

            if ((tim - entry->creationtime) > CACHESECONDS) {
                LOG(log_debug, logtype_default,
                    "search_cachebyuuid: expired: name:\'%s\' in queue {%d}", entry->name, hash);

                if (entry->prev) {
                    /* 2nd to last in queue */
                    entry->prev->next = entry->next;

                    if (entry->next)
                        /* not the last element */
                    {
                        entry->next->prev = entry->prev;
                    }
                } else {
                    /* queue head  */
                    if ((uuidcache[hash] = entry->next) != NULL) {
                        uuidcache[hash]->prev = NULL;
                    }
                }

                free(entry->name);
                free(entry->uuid);
                free(entry);
                return -1;
            } else {
                *name = malloc(strlen(entry->name) + 1);
                strcpy(*name, entry->name);
                *type = entry->type;
                return 0;
            }
        }

        entry = entry->next;
    }

    return -1;
}

/*!
 * @brief Add a UUID to name mapping at the head of its UUID cache bucket
 *
 * The call duplicates the name and the UUID and records the current time. A
 * lookup drops an entry after CACHESECONDS seconds.
 *
 * @param[in] inuuid  binary UUID
 * @param[in] inname  user or group name of the UUID
 * @param[in] type    UUID_USER or UUID_GROUP, with UUID_ENOENT for a negative
 *                    entry
 * @param[in] uid     unused
 * @returns 0, or -1 when an allocation fails
 */
int add_cachebyuuid(uuidp_t inuuid, const char *inname, uuidtype_t type,
                    const unsigned long uid _U_)
{
    int ret = 0;
    char *name = NULL;
    unsigned char *uuid = NULL;
    cacheduser_t *cacheduser = NULL;
    unsigned char hash;
    /* allocate mem and copy values */
    name = malloc(strlen(inname) + 1);

    if (!name) {
        LOG(log_error, logtype_default, "add_cachebyuuid: mallor error");
        ret = -1;
        goto cleanup;
    }

    uuid = malloc(UUID_BINSIZE);

    if (!uuid) {
        LOG(log_error, logtype_default, "add_cachebyuuid: mallor error");
        ret = -1;
        goto cleanup;
    }

    cacheduser = malloc(sizeof(cacheduser_t));

    if (!cacheduser) {
        LOG(log_error, logtype_default, "add_cachebyuuid: mallor error");
        ret = -1;
        goto cleanup;
    }

    strcpy(name, inname);
    memcpy(uuid, inuuid, UUID_BINSIZE);
    /* fill in the cacheduser */
    cacheduser->name = name;
    cacheduser->type = type;
    cacheduser->uuid = uuid;
    cacheduser->creationtime = time(NULL);
    cacheduser->prev = NULL;
    cacheduser->next = NULL;
    /* get hash */
    hash = hashuuid(uuid);

    /* insert cache entry into cache array at head of queue */
    if (uuidcache[hash] == NULL) {
        /* this queue is empty */
        uuidcache[hash] = cacheduser;
    } else {
        cacheduser->next = uuidcache[hash];
        uuidcache[hash]->prev = cacheduser;
        uuidcache[hash] = cacheduser;
    }

cleanup:

    if (ret != 0) {
        if (name) {
            free(name);
        }

        if (uuid) {
            free(uuid);
        }

        if (cacheduser) {
            free(cacheduser);
        }
    }

    return ret;
}
