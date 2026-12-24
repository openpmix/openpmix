/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* See pmix_iof_writer.h.
 *
 * A file has a queue of chunks. Putting one on an idle file submits a
 * piece of work that writes until the queue is empty, or until it has
 * written a share, when it goes to the back of the line so that the
 * user's other files and cleanup get their turn. Closing submits the last
 * piece of work, which writes whatever is left.
 *
 * The queue is guarded by the file's lock, never held across a write. The
 * descriptor belongs to the user's thread alone. */

#include "src/include/pmix_config.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/common/pmix_iof_writer.h"
#include "src/include/pmix_globals.h"
#include "src/util/pmix_runas.h"

size_t pmix_iof_writer_backlog = 16384;
volatile uid_t pmix_iof_writer_test_stall = (uid_t) -1;

/* bytes written before the user's other work gets a turn, and bytes
 * gathered into one write */
#define PMIX_IOF_WRITER_SHARE  (1024 * 1024)
#define PMIX_IOF_WRITER_GATHER (16 * 1024)

struct pmix_iof_jobfiles_t {
    pthread_mutex_t lock;
    size_t refs;
    char *nspace;
    bool stalled;
    bool told;                 /* progress thread only */
};

typedef struct chunk_t {
    struct chunk_t *next;
    char *data;
    size_t len;
} chunk_t;

struct pmix_iof_file_t {
    pthread_mutex_t lock;
    size_t refs;               /* the caller's, and one per piece of work */
    uid_t uid;
    gid_t gid;
    gid_t *gids;
    size_t ngids;
    int (*open)(void *arg);
    void *arg;
    char *path;
    pmix_iof_jobfiles_t *job;
    pmix_iof_file_failed_fn_t failed;
    chunk_t *head, *tail;
    size_t held;               /* chunks not done with */
    bool scheduled;            /* something will come and write them */
    bool opened;
    bool broken;               /* write nothing more */
    bool closed;               /* the caller is through with it */
    /* the user's thread only */
    int fd;
};

pmix_iof_jobfiles_t *pmix_iof_jobfiles_new(const char *nspace)
{
    pmix_iof_jobfiles_t *job = (pmix_iof_jobfiles_t *) calloc(1, sizeof(*job));

    if (NULL != job) {
        job->nspace = strdup(nspace);
        if (NULL == job->nspace) {
            free(job);
            return NULL;
        }
        pthread_mutex_init(&job->lock, NULL);
        job->refs = 1;
    }
    return job;
}

void pmix_iof_jobfiles_release(pmix_iof_jobfiles_t *job)
{
    bool last;

    if (NULL == job) {
        return;
    }
    pthread_mutex_lock(&job->lock);
    last = (0 == --job->refs);
    pthread_mutex_unlock(&job->lock);
    if (last) {
        pthread_mutex_destroy(&job->lock);
        free(job->nspace);
        free(job);
    }
}

static void retain(pmix_iof_file_t *file)
{
    pthread_mutex_lock(&file->lock);
    ++file->refs;
    pthread_mutex_unlock(&file->lock);
}

static void free_chunks(chunk_t *c)
{
    chunk_t *next;

    for (; NULL != c; c = next) {
        next = c->next;
        free(c->data);
        free(c);
    }
}

static void release(void *arg)
{
    pmix_iof_file_t *file = (pmix_iof_file_t *) arg;
    bool last;

    pthread_mutex_lock(&file->lock);
    last = (0 == --file->refs);
    pthread_mutex_unlock(&file->lock);
    if (!last) {
        return;
    }
    free_chunks(file->head);
    if (0 <= file->fd) {
        /* only when the work that closes it was dropped */
        close(file->fd);
    }
    pmix_iof_jobfiles_release(file->job);
    pthread_mutex_destroy(&file->lock);
    free(file->gids);
    free(file->arg);
    free(file->path);
    free(file);
}

/* Write nothing more to this file. The caller holds its lock */
static void break_locked(pmix_iof_file_t *file)
{
    file->broken = true;
    free_chunks(file->head);
    file->head = NULL;
    file->tail = NULL;
    file->held = 0;
}

static bool file_ok(int fd, uid_t owner)
{
    struct stat buf;

    return (0 == fstat(fd, &buf) && S_ISREG(buf.st_mode) && 1 == buf.st_nlink &&
            owner == buf.st_uid);
}

static bool write_all(int fd, const char *buf, size_t len)
{
    ssize_t n;

    while (0 < len) {
        n = write(fd, buf, len);
        if (0 > n) {
            if (EINTR == errno) {
                continue;
            }
            return false;
        }
        buf += n;
        len -= (size_t) n;
    }
    return true;
}

static void open_work(void *arg)
{
    pmix_iof_file_t *file = (pmix_iof_file_t *) arg;
    bool stalled = false;
    int fd = -1;

    pthread_mutex_lock(&file->job->lock);
    stalled = file->job->stalled;
    pthread_mutex_unlock(&file->job->lock);
    if (!stalled) {
        fd = pmix_util_run_as_child(file->uid, file->gid, file->gids, file->ngids, true,
                                    file->open, file->arg);
        if (0 > fd && ETIMEDOUT == errno) {
            /* the job's other files are on the same paths */
            pthread_mutex_lock(&file->job->lock);
            file->job->stalled = true;
            pthread_mutex_unlock(&file->job->lock);
        }
    }
    if (0 <= fd && !file_ok(fd, file->uid)) {
        close(fd);
        fd = -1;
    }
    if (0 <= fd) {
        file->fd = fd;
    }
    pthread_mutex_lock(&file->lock);
    if (0 <= fd) {
        file->opened = true;
    } else {
        break_locked(file);
    }
    pthread_mutex_unlock(&file->lock);
}

static void open_done(void *arg)
{
    pmix_iof_file_t *file = (pmix_iof_file_t *) arg;
    bool opened, closed, first;

    /* "opened" and not the descriptor, which is the other thread's */
    pthread_mutex_lock(&file->lock);
    opened = file->opened;
    closed = file->closed;
    pthread_mutex_unlock(&file->lock);
    if (!opened) {
        first = !file->job->told;
        file->job->told = true;
        file->failed(closed ? NULL : file, file->job->nspace, file->path, file->uid, first);
    }
}

/* Write what is queued, up to about PMIX_IOF_WRITER_SHARE bytes of it.
 * Chunks are mostly single lines, so they are gathered into one write.
 * Returns true if there is more */
static bool write_some(pmix_iof_file_t *file)
{
    char buf[PMIX_IOF_WRITER_GATHER];
    chunk_t *c, *batch;
    size_t used, n, total = 0;
    bool ok;

    while (total < PMIX_IOF_WRITER_SHARE) {
        while (file->uid == pmix_iof_writer_test_stall) {
            usleep(10000);
        }
        /* take as many as fit, or one that is bigger than that */
        pthread_mutex_lock(&file->lock);
        batch = NULL;
        used = 0;
        n = 0;
        while (NULL != (c = file->head) && (NULL == batch || used + c->len <= sizeof(buf))) {
            file->head = c->next;
            c->next = batch;
            batch = c;
            used += c->len;
            ++n;
        }
        if (NULL == file->head) {
            file->tail = NULL;
        }
        pthread_mutex_unlock(&file->lock);
        if (NULL == batch) {
            return false;
        }

        if (0 > file->fd) {
            ok = false;
        } else if (used > sizeof(buf)) {
            ok = write_all(file->fd, batch->data, batch->len);
        } else {
            /* the batch is newest first */
            size_t at = used;

            for (c = batch; NULL != c; c = c->next) {
                at -= c->len;
                memcpy(&buf[at], c->data, c->len);
            }
            ok = write_all(file->fd, buf, used);
        }
        free_chunks(batch);
        total += used;

        pthread_mutex_lock(&file->lock);
        if (!ok) {
            break_locked(file);
        } else {
            file->held -= (n < file->held) ? n : file->held;
        }
        pthread_mutex_unlock(&file->lock);
    }
    return true;
}

static void service_work(void *arg)
{
    pmix_iof_file_t *file = (pmix_iof_file_t *) arg;
    bool more;

    for (;;) {
        if (write_some(file)) {
            retain(file);
            if (PMIX_SUCCESS == pmix_user_worker_submit(file->uid, PMIX_USER_WORKER_FILES,
                                                        service_work, NULL, release, file)) {
                return;
            }
            /* no way to give the others a turn - carry on */
            release(file);
            continue;
        }
        pthread_mutex_lock(&file->lock);
        more = (NULL != file->head);
        if (!more) {
            file->scheduled = false;
        }
        pthread_mutex_unlock(&file->lock);
        if (!more) {
            return;
        }
    }
}

static void close_work(void *arg)
{
    pmix_iof_file_t *file = (pmix_iof_file_t *) arg;

    while (write_some(file)) {
    }
    if (0 <= file->fd) {
        close(file->fd);
        file->fd = -1;
    }
}

pmix_iof_file_t *pmix_iof_writer_open(uid_t uid, gid_t gid, const gid_t *gids, size_t ngids,
                                      int (*open)(void *arg), void *arg, const char *path,
                                      pmix_iof_jobfiles_t *job,
                                      pmix_iof_file_failed_fn_t failed)
{
    pmix_iof_file_t *file;

    file = (pmix_iof_file_t *) calloc(1, sizeof(pmix_iof_file_t));
    if (NULL == file) {
        return NULL;
    }
    pthread_mutex_init(&file->lock, NULL);
    file->refs = 1;
    file->fd = -1;
    file->uid = uid;
    file->gid = gid;
    file->open = open;
    file->failed = failed;
    file->path = strdup(path);
    pthread_mutex_lock(&job->lock);
    ++job->refs;
    pthread_mutex_unlock(&job->lock);
    file->job = job;
    if (0 < ngids) {
        file->gids = (gid_t *) malloc(ngids * sizeof(gid_t));
        if (NULL != file->gids) {
            memcpy(file->gids, gids, ngids * sizeof(gid_t));
            file->ngids = ngids;
        }
    }
    if (NULL == file->path || (0 < ngids && NULL == file->gids)) {
        release(file);
        return NULL;
    }
    file->arg = arg;
    retain(file);
    if (PMIX_SUCCESS != pmix_user_worker_submit(uid, PMIX_USER_WORKER_FILES, open_work,
                                                open_done, release, file)) {
        file->arg = NULL;
        release(file);
        release(file);
        return NULL;
    }
    return file;
}

size_t pmix_iof_writer_limit(const pmix_iof_file_t *file)
{
    if (geteuid() == file->uid && getegid() == file->gid) {
        return pmix_globals.output_limit;
    }
    return pmix_iof_writer_backlog;
}

bool pmix_iof_writer_put(pmix_iof_file_t *file, char *data, size_t len)
{
    size_t limit = pmix_iof_writer_limit(file);
    bool submit = false;
    chunk_t *c;

    pthread_mutex_lock(&file->lock);
    if (file->broken || 0 == len) {
        pthread_mutex_unlock(&file->lock);
        free(data);
        return true;
    }
    if (limit <= file->held) {
        pthread_mutex_unlock(&file->lock);
        free(data);
        return false;
    }
    c = (chunk_t *) calloc(1, sizeof(chunk_t));
    if (NULL == c) {
        pthread_mutex_unlock(&file->lock);
        free(data);
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return true;
    }
    c->data = data;
    c->len = len;
    if (NULL == file->tail) {
        file->head = c;
    } else {
        file->tail->next = c;
    }
    file->tail = c;
    ++file->held;
    if (!file->scheduled) {
        file->scheduled = true;
        submit = true;
        ++file->refs;
    }
    pthread_mutex_unlock(&file->lock);

    if (submit && PMIX_SUCCESS != pmix_user_worker_submit(file->uid, PMIX_USER_WORKER_FILES,
                                                          service_work, NULL, release, file)) {
        /* the next chunk, or the close, tries again */
        pthread_mutex_lock(&file->lock);
        file->scheduled = false;
        pthread_mutex_unlock(&file->lock);
        release(file);
    }
    return true;
}

void pmix_iof_writer_close(pmix_iof_file_t *file)
{
    pthread_mutex_lock(&file->lock);
    file->closed = true;
    pthread_mutex_unlock(&file->lock);
    /* our reference goes to the work */
    if (PMIX_SUCCESS != pmix_user_worker_submit(file->uid, PMIX_USER_WORKER_FILES, close_work,
                                                NULL, release, file)) {
        PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
        release(file);
    }
}
