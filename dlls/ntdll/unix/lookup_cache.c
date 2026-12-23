/*
 * Cache for the case-insensitive file lookup of the Unix side
 *
 * Copyright 2026 recelilious and the Paneport contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

/*
 * On a case-sensitive volume, find_file_in_dir finds a name that differs from the file's in letter
 * case by reading the whole folder and comparing each entry with the name. A program that looks up
 * files by the hundred in a big folder pays for the whole read each time. This file keeps the
 * listing of a folder, so that the next lookup in that folder is one hash lookup.
 *
 * A listing belongs to a folder, which is named by its device and inode, and has a version, which
 * is the folder's modification and change time. Each use compares the folder's current version with
 * the listing's, and a listing of another version is dropped. A name that the listing holds is
 * checked once by the caller before it is used, because two changes may fall into one timestamp.
 * A name that the listing lacks is trusted only when the listing was made at least two seconds
 * after the folder's last change, which is the coarsest timestamp of the file systems of a Mac or
 * an iPhone. Otherwise the answer is unknown and the caller reads the folder as before.
 *
 * A listing is made only when a folder has been missed twice at one version, in one pass over the
 * folder that converts and folds each name as the scan of find_file_in_dir does (ntdll_umbstowcs
 * with MAX_DIR_ENTRY_LEN, then ntdll_towupper, which is what ntdll_wcsnicmp compares with). When two
 * entries fold to one string, the one that readdir gave first is the one that the table keeps, as
 * the scan returns it.
 *
 * One mutex guards the table. It is held only to find, store or drop a listing, and to copy an
 * answer out. A listing is never changed after it is stored, no pointer into one leaves the lock,
 * and a dropped listing is freed after the lock is released. The cache keeps no descriptor of a
 * folder. PANEPORT_LOOKUP_CACHE=0 in the environment turns it off.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "unix_private.h"

#define LOOKUP_CACHE_MAX_DIRS   64                   /* folders, with or without a listing */
#define LOOKUP_CACHE_MAX_BYTES  (8 * 1024 * 1024)    /* all listings together */
#define LOOKUP_CACHE_QUIET_SEC  2                    /* age that makes a listing trusted for misses */
#define LOOKUP_CACHE_MAX_MISSES 32                   /* most misses that make a listing */

/* the clock of the rule for misses; a test may define its own, and the product does not */
#ifndef LOOKUP_CACHE_CLOCK
#define LOOKUP_CACHE_CLOCK( ts )  clock_gettime( CLOCK_REALTIME, (ts) )
#endif

/* an entry of a listing: this header, WCHAR fold[flen], char real[rlen + 1], padded to even size */
struct lookup_record
{
    unsigned short flen;   /* length of the folded name, in characters */
    unsigned short rlen;   /* length of the host's spelling, in bytes */
};

/* a listing is one block: this header, unsigned int table[nslots], then the records */
struct lookup_listing
{
    struct lookup_listing *garbage;   /* link of the listings to free, while it is being dropped */
    size_t                 size;      /* bytes of the block, as counted against the budget */
    unsigned int           count;     /* entries that the folder had */
    unsigned int           nslots;    /* slots of the index, a power of 2; a slot holds offset + 1, or 0 */
    BOOL                   quiet;     /* made at least 2 s after the folder's last change */
};

struct lookup_slot
{
    BOOL                      used;
    struct lookup_cache_stamp stamp;      /* version of the listing, or of the misses */
    unsigned int              misses;     /* misses scanned at this version */
    BOOL                      no_listing; /* it cannot be listed at this version: do not try again */
    BOOL                      building;   /* a thread is reading the folder for a listing */
    BOOL                      answered;   /* the listing has answered a lookup */
    unsigned int              need;       /* misses at one version that make a listing; 0 is 2 */
    struct lookup_listing    *listing;
    ULONGLONG                 last_use;
};

struct lookup_cache
{
    pthread_mutex_t    mutex;
    struct unix_once   once;
    BOOL               enabled;           /* set once, by init_cache */
    ULONGLONG          tick;              /* use counter of the table */
    size_t             bytes;             /* sizes of the listings that are stored */
    struct lookup_slot slots[LOOKUP_CACHE_MAX_DIRS];
};

static struct lookup_cache lookup_cache_table =
{
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .once = UNIX_ONCE_INIT,
};

/* the pass that makes a listing collects records here, outside the lock */
struct lookup_builder
{
    char        *recs;
    size_t       used;
    size_t       capacity;
    unsigned int count;    /* entries read */
    unsigned int nrecs;    /* records collected */
};

enum build_result { BUILD_OK, BUILD_REFUSED, BUILD_TOO_BIG, BUILD_FAILED };


static int init_cache(void)
{
    const char *value = getenv( "PANEPORT_LOOKUP_CACHE" );

    lookup_cache_table.enabled = !(value && !strcmp( value, "0" ));
    return TRUE;
}


/***********************************************************************
 *           lookup_cache_enabled
 *
 * Whether the cache is on: the variable PANEPORT_LOOKUP_CACHE, read once, turns it off with 0.
 */
BOOL lookup_cache_enabled(void)
{
    unix_once( &lookup_cache_table.once, init_cache );
    return lookup_cache_table.enabled;
}


/***********************************************************************
 *           lookup_cache_get_stamp
 */
void lookup_cache_get_stamp( const struct stat *st, struct lookup_cache_stamp *stamp )
{
    stamp->dev = (ULONGLONG)st->st_dev;
    stamp->ino = (ULONGLONG)st->st_ino;
    stamp->mtime_sec = (LONGLONG)st->st_mtime;
    stamp->ctime_sec = (LONGLONG)st->st_ctime;
#ifdef HAVE_STRUCT_STAT_ST_MTIM
    stamp->mtime_nsec = st->st_mtim.tv_nsec;
#elif defined(HAVE_STRUCT_STAT_ST_MTIMESPEC)
    stamp->mtime_nsec = st->st_mtimespec.tv_nsec;
#else
    stamp->mtime_nsec = 0;
#endif
#ifdef HAVE_STRUCT_STAT_ST_CTIM
    stamp->ctime_nsec = st->st_ctim.tv_nsec;
#elif defined(HAVE_STRUCT_STAT_ST_CTIMESPEC)
    stamp->ctime_nsec = st->st_ctimespec.tv_nsec;
#else
    stamp->ctime_nsec = 0;
#endif
}


static BOOL same_folder( const struct lookup_cache_stamp *a, const struct lookup_cache_stamp *b )
{
    return a->dev == b->dev && a->ino == b->ino;
}


static BOOL same_version( const struct lookup_cache_stamp *a, const struct lookup_cache_stamp *b )
{
    return same_folder( a, b ) &&
           a->mtime_sec == b->mtime_sec && a->mtime_nsec == b->mtime_nsec &&
           a->ctime_sec == b->ctime_sec && a->ctime_nsec == b->ctime_nsec;
}


/* whether now is at least LOOKUP_CACHE_QUIET_SEC after the later of the folder's two times; a
 * clock that is set back, so that now is before them, gives no */
static BOOL is_quiet( const struct lookup_cache_stamp *stamp, const struct timespec *now )
{
    LONGLONG sec = stamp->mtime_sec;
    unsigned int nsec = stamp->mtime_nsec;
    ULONGLONG dsec;

    if (stamp->ctime_sec > sec || (stamp->ctime_sec == sec && stamp->ctime_nsec > nsec))
    {
        sec = stamp->ctime_sec;
        nsec = stamp->ctime_nsec;
    }
    if ((LONGLONG)now->tv_sec < sec) return FALSE;
    dsec = (ULONGLONG)(LONGLONG)now->tv_sec - (ULONGLONG)sec;
    return dsec > LOOKUP_CACHE_QUIET_SEC ||
           (dsec == LOOKUP_CACHE_QUIET_SEC && (unsigned int)now->tv_nsec >= nsec);
}


/* folds a name as the scan's comparison does; fails for a name that the scan could match
 * differently from an equality of folded strings, which the caller then scans as before */
static BOOL fold_name( const WCHAR *name, int length, WCHAR *fold )
{
    int i;

    if (length <= 0 || length > MAX_DIR_ENTRY_LEN) return FALSE;
    for (i = 0; i < length; i++)
    {
        if (!name[i]) return FALSE;
        fold[i] = ntdll_towupper( name[i] );
    }
    return TRUE;
}


static unsigned int hash_fold( const WCHAR *fold, unsigned int length )
{
    unsigned int i, hash = 2166136261u;

    for (i = 0; i < length; i++)
    {
        hash ^= fold[i];
        hash *= 16777619u;
    }
    return hash ^ (hash >> 15);
}


static size_t record_size( unsigned int flen, unsigned int rlen )
{
    return (sizeof(struct lookup_record) + flen * sizeof(WCHAR) + rlen + 1 + 1) & ~(size_t)1;
}


static unsigned int *listing_table( const struct lookup_listing *listing )
{
    return (unsigned int *)(listing + 1);
}


static char *listing_pool( const struct lookup_listing *listing )
{
    return (char *)(listing_table( listing ) + listing->nslots);
}


static const struct lookup_record *find_record( const struct lookup_listing *listing, const WCHAR *fold,
                                                unsigned int flen, unsigned int hash )
{
    const unsigned int *table = listing_table( listing );
    const char *pool = listing_pool( listing );
    unsigned int i = hash & (listing->nslots - 1);

    while (table[i])
    {
        const struct lookup_record *rec = (const struct lookup_record *)(pool + table[i] - 1);

        if (rec->flen == flen && !memcmp( rec + 1, fold, flen * sizeof(WCHAR) )) return rec;
        i = (i + 1) & (listing->nslots - 1);
    }
    return NULL;
}


static struct lookup_slot *find_slot( const struct lookup_cache_stamp *stamp )
{
    unsigned int i;

    for (i = 0; i < LOOKUP_CACHE_MAX_DIRS; i++)
        if (lookup_cache_table.slots[i].used &&
            same_folder( &lookup_cache_table.slots[i].stamp, stamp ))
            return &lookup_cache_table.slots[i];
    return NULL;
}


/* takes a listing out of the table and onto the list of those to free once the lock is released */
static void unlink_listing( struct lookup_slot *slot, struct lookup_listing **garbage )
{
    struct lookup_listing *listing = slot->listing;

    if (!listing) return;
    lookup_cache_table.bytes -= listing->size;
    listing->garbage = *garbage;
    *garbage = listing;
    slot->listing = NULL;
}


static void free_garbage( struct lookup_listing *garbage )
{
    struct lookup_listing *next;

    for (; garbage; garbage = next)
    {
        next = garbage->garbage;
        free( garbage );
    }
}


/* gives the slot a new version, which drops its listing and its record of misses. A listing that
 * goes without having answered a lookup was wasted, as it is for a folder that changes between
 * two lookups, so the folder then needs twice the misses for its next listing, up to a bound; a
 * listing that answers sets it back to 2. */
static void reset_slot( struct lookup_slot *slot, const struct lookup_cache_stamp *stamp,
                        struct lookup_listing **garbage )
{
    if (slot->listing && !slot->answered)
    {
        unsigned int need = slot->need ? slot->need : 2;

        slot->need = need < LOOKUP_CACHE_MAX_MISSES ? 2 * need : need;
    }
    unlink_listing( slot, garbage );
    slot->stamp = *stamp;
    slot->misses = 0;
    slot->no_listing = FALSE;
    slot->building = FALSE;
    slot->answered = FALSE;
}


/* finds the slot of a folder, or makes one for it, which sends the least recently used folder
 * away when the table is full; the slot has the stamp that the caller gave */
static struct lookup_slot *get_slot( const struct lookup_cache_stamp *stamp, struct lookup_listing **garbage )
{
    struct lookup_slot *slot, *lru = NULL;
    unsigned int i;

    if ((slot = find_slot( stamp )))
    {
        if (!same_version( &slot->stamp, stamp )) reset_slot( slot, stamp, garbage );
        return slot;
    }
    for (i = 0; i < LOOKUP_CACHE_MAX_DIRS; i++)
    {
        slot = &lookup_cache_table.slots[i];
        if (!slot->used) break;
        if (!lru || slot->last_use < lru->last_use) lru = slot;
    }
    if (i == LOOKUP_CACHE_MAX_DIRS)
    {
        slot = lru;
        unlink_listing( slot, garbage );
    }
    memset( slot, 0, sizeof(*slot) );
    slot->used = TRUE;
    slot->last_use = ++lookup_cache_table.tick;
    slot->stamp = *stamp;
    return slot;
}


/***********************************************************************
 *           lookup_cache_find
 *
 * Asks the listing of a folder, at the version that the caller has just read, for a name. On a
 * hit the host's spelling of the entry is copied to real_name. A listing of another version is
 * dropped here. Unknown is the answer for a folder without a listing, a name that the cache does
 * not handle, and a miss in a listing that was made too soon after the folder's last change.
 */
enum lookup_cache_answer lookup_cache_find( const struct lookup_cache_stamp *stamp, const WCHAR *name,
                                            int length, char *real_name, size_t size )
{
    WCHAR fold[MAX_DIR_ENTRY_LEN];
    struct lookup_listing *garbage = NULL;
    enum lookup_cache_answer answer = LOOKUP_CACHE_UNKNOWN;
    const struct lookup_record *rec;
    struct lookup_slot *slot;
    unsigned int hash;

    if (!fold_name( name, length, fold )) return LOOKUP_CACHE_UNKNOWN;
    hash = hash_fold( fold, length );

    mutex_lock( &lookup_cache_table.mutex );
    if ((slot = find_slot( stamp )))
    {
        slot->last_use = ++lookup_cache_table.tick;
        if (!same_version( &slot->stamp, stamp )) reset_slot( slot, stamp, &garbage );
        else if (slot->listing)
        {
            if ((rec = find_record( slot->listing, fold, length, hash )))
            {
                if (rec->rlen < size)
                {
                    memcpy( real_name, (const char *)(rec + 1) + rec->flen * sizeof(WCHAR), rec->rlen + 1 );
                    answer = LOOKUP_CACHE_FOUND;
                }
            }
            else if (slot->listing->quiet) answer = LOOKUP_CACHE_ABSENT;
            if (answer != LOOKUP_CACHE_UNKNOWN)
            {
                slot->answered = TRUE;
                slot->need = 0;
            }
        }
    }
    mutex_unlock( &lookup_cache_table.mutex );
    free_garbage( garbage );
    return answer;
}


/***********************************************************************
 *           lookup_cache_drop
 *
 * Drops the listing of a folder, after the caller found that a name that it gave does not exist.
 * The folder counts as missed once at its version, so that the next miss lists it again.
 */
void lookup_cache_drop( const struct lookup_cache_stamp *stamp )
{
    struct lookup_listing *garbage = NULL;
    struct lookup_slot *slot;

    mutex_lock( &lookup_cache_table.mutex );
    if ((slot = find_slot( stamp )))
    {
        unlink_listing( slot, &garbage );
        slot->stamp = *stamp;
        slot->misses = 1;
        slot->no_listing = FALSE;
        slot->answered = FALSE;
    }
    mutex_unlock( &lookup_cache_table.mutex );
    free_garbage( garbage );
}


static void builder_free( struct lookup_builder *builder )
{
    free( builder->recs );
    memset( builder, 0, sizeof(*builder) );
}


/* adds the entry of a folder as readdir gave it */
static enum build_result builder_add( struct lookup_builder *builder, const char *d_name )
{
    WCHAR buffer[MAX_DIR_ENTRY_LEN];
    struct lookup_record rec;
    size_t len = strlen( d_name ), need, capacity;
    unsigned int i, flen;
    char *recs, *p;

    builder->count++;
    if (len > MAX_DIR_ENTRY_LEN) return BUILD_REFUSED;
    flen = ntdll_umbstowcs( d_name, len, buffer, MAX_DIR_ENTRY_LEN );
    if (!flen) return BUILD_OK;  /* only a name of no characters could match it, and none is asked */
    if (flen > MAX_DIR_ENTRY_LEN) return BUILD_REFUSED;
    for (i = 0; i < flen; i++)
    {
        if (!buffer[i]) return BUILD_REFUSED;  /* the scan stops its comparison at it */
        buffer[i] = ntdll_towupper( buffer[i] );
    }

    need = record_size( flen, len );
    if (need > LOOKUP_CACHE_MAX_BYTES / 2 - builder->used) return BUILD_TOO_BIG;
    if (builder->used + need > builder->capacity)
    {
        capacity = builder->capacity ? builder->capacity : 4096;
        while (capacity < builder->used + need) capacity *= 2;
        if (!(recs = realloc( builder->recs, capacity ))) return BUILD_FAILED;
        builder->recs = recs;
        builder->capacity = capacity;
    }
    p = builder->recs + builder->used;
    rec.flen = flen;
    rec.rlen = len;
    memcpy( p, &rec, sizeof(rec) );
    memcpy( p + sizeof(rec), buffer, flen * sizeof(WCHAR) );
    memcpy( p + sizeof(rec) + flen * sizeof(WCHAR), d_name, len + 1 );
    builder->used += need;
    builder->nrecs++;
    return BUILD_OK;
}


/* makes the listing block of the records that were collected, and indexes them in the order that
 * readdir gave them, so that of two names that fold alike the first one stays */
static enum build_result builder_finish( struct lookup_builder *builder, BOOL quiet,
                                         struct lookup_listing **ret )
{
    struct lookup_listing *listing;
    unsigned int *table, nslots = 8, n, mask, i, hash;
    size_t size, off = 0;
    char *pool;

    while (nslots < 2 * builder->nrecs) nslots *= 2;
    size = sizeof(*listing) + nslots * sizeof(unsigned int) + builder->used;
    if (size > LOOKUP_CACHE_MAX_BYTES / 2) return BUILD_TOO_BIG;
    if (!(listing = malloc( size ))) return BUILD_FAILED;

    listing->garbage = NULL;
    listing->size = size;
    listing->count = builder->count;
    listing->nslots = nslots;
    listing->quiet = quiet;
    table = listing_table( listing );
    memset( table, 0, nslots * sizeof(unsigned int) );
    pool = listing_pool( listing );
    if (builder->used) memcpy( pool, builder->recs, builder->used );

    mask = nslots - 1;
    for (n = 0; n < builder->nrecs; n++)
    {
        const struct lookup_record *rec = (const struct lookup_record *)(pool + off);

        hash = hash_fold( (const WCHAR *)(rec + 1), rec->flen );
        if (!find_record( listing, (const WCHAR *)(rec + 1), rec->flen, hash ))
        {
            i = hash & mask;
            while (table[i]) i = (i + 1) & mask;
            table[i] = off + 1;
        }
        off += record_size( rec->flen, rec->rlen );
    }
    *ret = listing;
    return BUILD_OK;
}


/* reads the folder once, as the scan does, and makes its listing; fails when the folder is not
 * what the caller saw, when it changes during the pass, or when a read fails */
static enum build_result read_folder( int root_fd, const char *dir, const struct lookup_cache_stamp *stamp,
                                      struct lookup_listing **ret )
{
    struct lookup_cache_stamp now_stamp;
    struct lookup_builder builder;
    enum build_result result = BUILD_FAILED;
    struct timespec now;
    struct dirent *de;
    struct stat st;
    BOOL quiet;
    DIR *d;
    int fd;

    memset( &builder, 0, sizeof(builder) );
    if ((fd = openat( root_fd, dir, O_RDONLY )) == -1) return BUILD_FAILED;
    if (!(d = fdopendir( fd )))
    {
        close( fd );
        return BUILD_FAILED;
    }
    if (fstat( dirfd( d ), &st )) goto done;
    lookup_cache_get_stamp( &st, &now_stamp );
    if (!same_version( &now_stamp, stamp )) goto done;

    if (LOOKUP_CACHE_CLOCK( &now )) quiet = FALSE;
    else quiet = is_quiet( stamp, &now );

    for (;;)
    {
        errno = 0;
        if (!(de = readdir( d ))) break;
        if ((result = builder_add( &builder, de->d_name )) != BUILD_OK) goto done;
    }
    result = BUILD_FAILED;
    if (errno) goto done;

    /* a folder that changed while it was read has no listing that matches a version */
    if (fstat( dirfd( d ), &st )) goto done;
    lookup_cache_get_stamp( &st, &now_stamp );
    if (!same_version( &now_stamp, stamp )) goto done;

    result = builder_finish( &builder, quiet, ret );

done:
    closedir( d );
    builder_free( &builder );
    return result;
}


/* stores a listing that was made for the version in stamp, and returns TRUE if it is stored; the
 * listing is the caller's to free otherwise. The result is that of the pass that made it. */
static BOOL store_listing( const struct lookup_cache_stamp *stamp, enum build_result result,
                           struct lookup_listing *listing )
{
    struct lookup_listing *garbage = NULL;
    struct lookup_slot *slot, *other, *s;
    BOOL ret = FALSE;
    unsigned int i;

    mutex_lock( &lookup_cache_table.mutex );
    slot = find_slot( stamp );
    if (slot && same_version( &slot->stamp, stamp ))
    {
        slot->building = FALSE;
        if (result == BUILD_TOO_BIG || result == BUILD_REFUSED) slot->no_listing = TRUE;
        else if (result == BUILD_OK && slot->listing && (slot->listing->quiet || !listing->quiet))
        {
            /* another thread stored one, and the new one is no better: keep the stored one */
            listing->garbage = garbage;
            garbage = listing;
            ret = TRUE;
        }
        else if (result == BUILD_OK)
        {
            unlink_listing( slot, &garbage );
            slot->answered = FALSE;

            /* make room: the least recently used folders other than this one go first */
            while (lookup_cache_table.bytes + listing->size > LOOKUP_CACHE_MAX_BYTES)
            {
                other = NULL;
                for (i = 0; i < LOOKUP_CACHE_MAX_DIRS; i++)
                {
                    s = &lookup_cache_table.slots[i];
                    if (!s->used || !s->listing || s == slot) continue;
                    if (!other || s->last_use < other->last_use) other = s;
                }
                if (!other) break;
                unlink_listing( other, &garbage );
                memset( other, 0, sizeof(*other) );
            }
            if (lookup_cache_table.bytes + listing->size <= LOOKUP_CACHE_MAX_BYTES)
            {
                slot->listing = listing;
                slot->last_use = ++lookup_cache_table.tick;
                lookup_cache_table.bytes += listing->size;
                ret = TRUE;
            }
        }
    }
    mutex_unlock( &lookup_cache_table.mutex );
    free_garbage( garbage );
    return ret;
}


/***********************************************************************
 *           lookup_cache_list
 *
 * Called after a lookup in a folder was answered unknown and scanned. Counts the miss of the
 * folder at its version, and on the second miss reads the folder once and stores its listing; a
 * folder whose listings went unused needs more misses (see reset_slot). One thread at a time reads
 * a folder. A listing that was made too soon after the folder's last change is made again once the
 * folder has been quiet for 2 s. Returns TRUE when a listing of this version is stored.
 */
BOOL lookup_cache_list( int root_fd, const char *dir, const struct lookup_cache_stamp *stamp )
{
    struct lookup_listing *garbage = NULL, *listing = NULL;
    struct lookup_slot *slot;
    struct timespec now;
    enum build_result result;
    BOOL quiet, wanted;

    if (LOOKUP_CACHE_CLOCK( &now )) quiet = FALSE;
    else quiet = is_quiet( stamp, &now );

    mutex_lock( &lookup_cache_table.mutex );
    slot = get_slot( stamp, &garbage );
    slot->last_use = ++lookup_cache_table.tick;
    if (slot->no_listing || slot->building) wanted = FALSE;
    else if (slot->listing)
    {
        /* one that is trusted for misses needs no more; one that is not is made again */
        wanted = !slot->listing->quiet && quiet;
    }
    else wanted = ++slot->misses >= (slot->need ? slot->need : 2);
    if (wanted) slot->building = TRUE;  /* a thread that misses meanwhile scans */
    mutex_unlock( &lookup_cache_table.mutex );
    free_garbage( garbage );
    if (!wanted) return FALSE;

    result = read_folder( root_fd, dir, stamp, &listing );
    if (store_listing( stamp, result, listing )) return TRUE;
    free( listing );
    return FALSE;
}
