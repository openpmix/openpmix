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
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/class/pmix_hash_table.h"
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

/* one name - see pmix_iof_names_t in the header */
typedef struct name_t {
    struct name_t *next;
    pmix_iof_file_t *file;     /* while it is open */
    bool kept;                 /* what is in it now is ours to keep */
} name_t;

struct pmix_iof_names_t {
    size_t refs;
    name_t *all;
    pmix_hash_table_t table;   /* path to name_t */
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
    bool emptied;              /* the first open worked: what is in it is ours */
    bool broken;               /* write nothing more */
    bool closed;               /* the caller is through with it */
    /* the progress thread only */
    size_t users;              /* those that have yet to close it */
    name_t *name;              /* where others find it */
    /* the user's thread only, but for the last to release it */
    bool *append;              /* in arg: open it to add to what is there */
    int fd;                    /* under open_lock too */
    pmix_iof_file_t *older, *newer; /* under open_lock, while fd is open */
};

/* Every process of a job can have two files, and one process may write
 * them all, so there can be more of them than it may have descriptors. The
 * ones open are kept here, the least recently written first. When there are
 * as many as we allow ourselves, or the process is running out for other
 * reasons, a user's oldest is closed for a new one of that user, and opened again when there is more to write to it. Only a
 * user's own thread closes that user's files, so nobody is writing to it. */
static pthread_mutex_t open_lock = PTHREAD_MUTEX_INITIALIZER;
static pmix_iof_file_t *open_oldest = NULL, *open_newest = NULL;
static size_t nopen = 0;
size_t pmix_iof_writer_max_open = 0;

static size_t max_open(void)
{
    struct rlimit rl;

    if (0 < pmix_iof_writer_max_open) {
        return pmix_iof_writer_max_open;
    }
    if (0 != getrlimit(RLIMIT_NOFILE, &rl) || RLIM_INFINITY == rl.rlim_cur) {
        return SIZE_MAX;
    }
    /* the rest is for everything else the process does */
    return (32 < rl.rlim_cur) ? (size_t) (rl.rlim_cur / 2) : 16;
}

/* The caller holds open_lock */
static void unlink_open(pmix_iof_file_t *file)
{
    if (NULL != file->older) {
        file->older->newer = file->newer;
    } else {
        open_oldest = file->newer;
    }
    if (NULL != file->newer) {
        file->newer->older = file->older;
    } else {
        open_newest = file->older;
    }
    file->older = NULL;
    file->newer = NULL;
    --nopen;
}

/* The caller holds open_lock */
static void link_open(pmix_iof_file_t *file)
{
    file->newer = NULL;
    file->older = open_newest;
    if (NULL != open_newest) {
        open_newest->newer = file;
    } else {
        open_oldest = file;
    }
    open_newest = file;
    ++nopen;
}

static void close_fd(pmix_iof_file_t *file)
{
    int fd;

    pthread_mutex_lock(&open_lock);
    fd = file->fd;
    if (0 <= fd) {
        unlink_open(file);
        file->fd = -1;
    }
    pthread_mutex_unlock(&open_lock);
    /* not under the lock: this can take as long as the file system likes */
    if (0 <= fd) {
        close(fd);
    }
}

/* Close the least recently written of the user's files if there are "most"
 * open. Returns whether it closed one */
static bool close_oldest(uid_t uid, size_t most)
{
    pmix_iof_file_t *old = NULL;
    int fd = -1;

    pthread_mutex_lock(&open_lock);
    if (most <= nopen) {
        for (old = open_oldest; NULL != old && uid != old->uid; old = old->newer) {
        }
        if (NULL != old) {
            fd = old->fd;
            unlink_open(old);
            old->fd = -1;
        }
    }
    pthread_mutex_unlock(&open_lock);
    if (0 > fd) {
        return false;
    }
    close(fd);
    return true;
}

/* A new descriptor is the lowest that is free. Is this one so high that
 * the process has less than a quarter of its descriptors left? */
static bool nearly_full(int fd)
{
    struct rlimit rl;

    return 0 == getrlimit(RLIMIT_NOFILE, &rl) && RLIM_INFINITY != rl.rlim_cur &&
           (rlim_t) fd >= rl.rlim_cur - rl.rlim_cur / 4;
}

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

pmix_iof_names_t *pmix_iof_names_new(void)
{
    pmix_iof_names_t *names = (pmix_iof_names_t *) calloc(1, sizeof(*names));

    if (NULL != names) {
        PMIX_CONSTRUCT(&names->table, pmix_hash_table_t);
        if (PMIX_SUCCESS != pmix_hash_table_init(&names->table, 32)) {
            PMIX_DESTRUCT(&names->table);
            free(names);
            return NULL;
        }
        names->refs = 1;
    }
    return names;
}

void pmix_iof_names_retain(pmix_iof_names_t *names)
{
    ++names->refs;
}

void pmix_iof_names_release(pmix_iof_names_t *names)
{
    name_t *name, *next;

    if (NULL == names || 0 < --names->refs) {
        return;
    }
    for (name = names->all; NULL != name; name = next) {
        next = name->next;
        if (NULL != name->file) {
            name->file->name = NULL;
        }
        free(name);
    }
    PMIX_DESTRUCT(&names->table);
    free(names);
}

pmix_iof_file_t *pmix_iof_names_share(pmix_iof_names_t *names, const char *path, bool *before)
{
    void *value = NULL;
    name_t *name;

    *before = false;
    if (PMIX_SUCCESS != pmix_hash_table_get_value_ptr(&names->table, path, strlen(path),
                                                      &value)) {
        return NULL;
    }
    name = (name_t *) value;
    *before = name->kept;
    if (NULL != name->file) {
        ++name->file->users;
    }
    return name->file;
}

void pmix_iof_names_record(pmix_iof_names_t *names, const char *path, pmix_iof_file_t *file)
{
    void *value = NULL;
    name_t *name;

    if (PMIX_SUCCESS == pmix_hash_table_get_value_ptr(&names->table, path, strlen(path),
                                                      &value)) {
        name = (name_t *) value;
    } else {
        name = (name_t *) calloc(1, sizeof(*name));
        if (NULL == name) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return;
        }
        if (PMIX_SUCCESS != pmix_hash_table_set_value_ptr(&names->table, path, strlen(path),
                                                          name)) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            free(name);
            return;
        }
        name->next = names->all;
        names->all = name;
    }
    name->file = file;
    file->name = name;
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
    /* open only when the work that closes it was dropped */
    close_fd(file);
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

/* Returns the descriptor, or -1. Sets *stalled if the file system does not
 * answer, now or for another of the job's files */
static int try_open(pmix_iof_file_t *file, bool *stalled)
{
    int fd;

    pthread_mutex_lock(&file->job->lock);
    *stalled = file->job->stalled;
    pthread_mutex_unlock(&file->job->lock);
    if (*stalled) {
        return -1;
    }
    fd = pmix_util_run_as_child(file->uid, file->gid, file->gids, file->ngids, true, file->open,
                                file->arg);
    if (0 > fd && ETIMEDOUT == errno) {
        /* the job's other files are on the same paths */
        pthread_mutex_lock(&file->job->lock);
        file->job->stalled = true;
        pthread_mutex_unlock(&file->job->lock);
        *stalled = true;
    }
    if (0 <= fd && !file_ok(fd, file->uid)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

/* Open the file, or open it again to add to it. Returns whether it is */
static bool open_file(pmix_iof_file_t *file)
{
    bool stalled = false;
    int n, fd;

    while (close_oldest(file->uid, max_open())) {
    }
    fd = try_open(file, &stalled);
    if (0 > fd && !stalled) {
        /* perhaps for want of descriptors, if the rest of the process has
         * most of them. The path is opened a directory at a time, so it
         * takes a few */
        for (n = 0; n < 8 && close_oldest(file->uid, 1); n++) {
        }
        if (0 < n) {
            fd = try_open(file, &stalled);
        }
    }
    if (0 <= fd && nearly_full(fd)) {
        (void) close_oldest(file->uid, 1);
    }
    if (0 > fd) {
        return false;
    }
    pthread_mutex_lock(&open_lock);
    file->fd = fd;
    link_open(file);
    pthread_mutex_unlock(&open_lock);
    return true;
}

static void open_work(void *arg)
{
    pmix_iof_file_t *file = (pmix_iof_file_t *) arg;
    bool ok = open_file(file);

    pthread_mutex_lock(&file->lock);
    if (ok) {
        file->opened = true;
        file->emptied = true;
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

static void no_work(void *arg)
{
    PMIX_HIDE_UNUSED_PARAMS(arg);
}

/* Is the file open to be written - again, if it was closed to make room? */
static bool ensure_open(pmix_iof_file_t *file)
{
    bool opened;

    if (0 <= file->fd) {
        /* the last we want to close */
        pthread_mutex_lock(&open_lock);
        if (file != open_newest) {
            unlink_open(file);
            link_open(file);
        }
        pthread_mutex_unlock(&open_lock);
        return true;
    }
    pthread_mutex_lock(&file->lock);
    opened = file->opened;
    pthread_mutex_unlock(&file->lock);
    if (!opened) {
        return false;
    }
    *file->append = true;
    if (open_file(file)) {
        return true;
    }
    /* say so, as for one that did not open at first */
    pthread_mutex_lock(&file->lock);
    file->opened = false;
    pthread_mutex_unlock(&file->lock);
    retain(file);
    if (PMIX_SUCCESS != pmix_user_worker_submit(file->uid, PMIX_USER_WORKER_FILES, no_work,
                                                open_done, release, file)) {
        release(file);
    }
    return false;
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

        if (!ensure_open(file)) {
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
    close_fd(file);
}

pmix_iof_file_t *pmix_iof_writer_open(uid_t uid, gid_t gid, const gid_t *gids, size_t ngids,
                                      int (*open)(void *arg), void *arg, bool *append,
                                      const char *path,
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
    file->users = 1;
    file->fd = -1;
    file->uid = uid;
    file->gid = gid;
    file->open = open;
    file->append = append;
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
    if (0 < --file->users) {
        return;
    }
    pthread_mutex_lock(&file->lock);
    if (NULL != file->name) {
        /* one we could not open holds what somebody else left there */
        file->name->kept = file->emptied || !file->broken;
        file->name->file = NULL;
        file->name = NULL;
    }
    file->closed = true;
    pthread_mutex_unlock(&file->lock);
    /* our reference goes to the work */
    if (PMIX_SUCCESS != pmix_user_worker_submit(file->uid, PMIX_USER_WORKER_FILES, close_work,
                                                NULL, release, file)) {
        PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
        release(file);
    }
}
