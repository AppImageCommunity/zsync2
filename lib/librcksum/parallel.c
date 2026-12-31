/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/* Looks through a file on several processors. Each worker matches with lookup
 * tables of its own, so the matching itself takes no lock; what they find is
 * the same data wherever they find it, so they may write it at the same time.
 * Their findings are put together when all are done. */

#include "zsglobal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>

#include "rcksum.h"
#include "internal.h"

/* Matching data is skipped through far faster than other data is searched, so
 * the file is handed out in pieces small enough to keep all workers busy. */
#define PIECE ((off_t)4 << 20)
/* A run of matching blocks goes on into the next piece; without reading on,
 * its last block there would be missed. */
#define OVERLAP_BLOCKS 64
#define BUFFER_BLOCKS 512
/* Each worker has its own tables, some tens of MB for a file of GBs. */
#define MOST_WORKERS 16

struct job {
    int fd;
    off_t size;
    off_t next;
    int failed;
    pthread_mutex_t lock;
};

/* Each worker writes to its state for every byte; on a cache line shared with
 * the next one, the processors would keep taking it from each other. */
struct __attribute__((aligned(128))) worker {
    struct job *job;
    struct rcksum_state z;
    pthread_t thread;
};

static int clone_state(struct rcksum_state *c, const struct rcksum_state *z) {
    size_t entries = (size_t) z->blocks + z->seq_matches;
    int i;

    *c = *z;
    c->rsum_hash = NULL;
    c->bithash = NULL;
    c->rover = NULL;
    c->next_match = NULL;
    c->skip = 0;
    c->filename = NULL;
    c->blockhashes = malloc(entries * sizeof(c->blockhashes[0]));
    c->ranges = z->numranges ?
        malloc((size_t) z->numranges * 2 * sizeof(z->ranges[0])) : NULL;
    if (!c->blockhashes || (z->numranges && !c->ranges)) {
        return 0;
    }
    memcpy(c->blockhashes, z->blockhashes, entries * sizeof(c->blockhashes[0]));
    if (z->numranges) {
        memcpy(c->ranges, z->ranges,
               (size_t) z->numranges * 2 * sizeof(z->ranges[0]));
    }
    if (!build_hash(c)) {
        return 0;
    }
    /* The bit table is read for nearly every byte and never changes after it
     * is built, so one copy for all leaves more of the caches to the rest. */
    free(c->bithash);
    c->bithash = z->bithash;
    /* What is known already need not be looked for. */
    for (i = 0; i < z->numranges; i++) {
        zs_blockid x;
        for (x = z->ranges[2 * i]; x <= z->ranges[2 * i + 1]; x++) {
            remove_block_from_hash(c, x);
        }
    }
    return 1;
}

static void free_clone(struct rcksum_state *c) {
    free(c->blockhashes);
    free(c->rsum_hash);
    free(c->ranges);
}

/* Reads exactly len bytes unless the file ends first; -1 on an error. */
static ssize_t read_at(int fd, unsigned char *buf, size_t len, off_t offset) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = pread(fd, buf + got, len - got, offset + got);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            return -1;
        }
        if (n == 0) {
            break;
        }
        got += n;
    }
    return got;
}

/* Matches the windows beginning in [from, to). */
static int scan_piece(struct rcksum_state *z, struct job *job,
                      unsigned char *buf, off_t from, off_t to) {
    size_t bufsize = z->blocksize * BUFFER_BLOCKS;
    off_t end = to + (off_t) z->blocksize * OVERLAP_BLOCKS;
    off_t at = from;

    if (end > job->size) {
        end = job->size;
    }

    for (;;) {
        size_t want = (off_t) bufsize < end - at ? bufsize : (size_t) (end - at);
        ssize_t len = read_at(job->fd, buf, want, at);
        int last;

        if (len != (ssize_t) want) {
            return 0;
        }
        last = at + len >= end;
        if (end == job->size && last) {     /* 0 pad to complete a block */
            memset(buf + len, 0, z->context);
            len += z->context;
        }
        if ((size_t) len > z->context) {
            rcksum_submit_source_data(z, buf, len, at - from);
        }
        if (last) {
            return 1;
        }
        /* The windows not yet looked at need their context again. */
        at += len - z->context;
    }
}

static void *work(void *argument) {
    struct worker *w = argument;
    struct job *job = w->job;
    unsigned char *buf = malloc(w->z.blocksize * BUFFER_BLOCKS + w->z.context);

    for (;;) {
        off_t from;

        pthread_mutex_lock(&job->lock);
        from = job->next;
        job->next += PIECE;
        if (!buf) {
            job->failed = 1;
        }
        pthread_mutex_unlock(&job->lock);

        if (!buf || from >= job->size) {
            break;
        }
        if (!scan_piece(&w->z, job, buf, from,
                        from + PIECE < job->size ? from + PIECE : job->size)) {
            pthread_mutex_lock(&job->lock);
            job->failed = 1;
            pthread_mutex_unlock(&job->lock);
            break;
        }
    }
    free(buf);
    return NULL;
}

static int merge(struct rcksum_state *z, const struct rcksum_state *found) {
    int i, got = 0;

    for (i = 0; i < found->numranges; i++) {
        zs_blockid x;
        for (x = found->ranges[2 * i]; x <= found->ranges[2 * i + 1]; x++) {
            if (!already_got_block(z, x)) {
                remove_block_from_hash(z, x);
                add_to_ranges(z, x);
                got++;
            }
        }
    }
    return got;
}

/* Returns the number of blocks obtained, or -1 if the file could not be looked
 * through; the state is then as it was. */
int rcksum_submit_source_parallel(struct rcksum_state *z, int fd, off_t size,
                                  int threads) {
    struct job job = { fd, size, 0, 0, PTHREAD_MUTEX_INITIALIZER };
    struct worker *workers;
    int i, ready = 0, started = 0, got = 0;

    if (threads > MOST_WORKERS) {
        threads = MOST_WORKERS;
    }
    if ((off_t) threads > (size + PIECE - 1) / PIECE) {
        threads = (size + PIECE - 1) / PIECE;
    }
    if (!z->rsum_hash && !build_hash(z)) {
        return -1;
    }
    if (posix_memalign((void **) &workers, 128, threads * sizeof(*workers)) != 0) {
        return -1;
    }
    memset(workers, 0, threads * sizeof(*workers));

    for (; ready < threads; ready++) {
        workers[ready].job = &job;
        if (!clone_state(&workers[ready].z, z)) {
            free_clone(&workers[ready].z);
            break;
        }
    }
    for (; ready == threads && started < threads; started++) {
        if (pthread_create(&workers[started].thread, NULL, work,
                           &workers[started]) != 0) {
            break;
        }
    }
    for (i = 0; i < started; i++) {
        pthread_join(workers[i].thread, NULL);
    }

    if (started < threads || job.failed) {
        got = -1;
    }
    else {
        for (i = 0; i < ready; i++) {
            got += merge(z, &workers[i].z);
        }
    }
    for (i = 0; i < ready; i++) {
        free_clone(&workers[i].z);
    }
    free(workers);
    pthread_mutex_destroy(&job.lock);
    return got;
}
