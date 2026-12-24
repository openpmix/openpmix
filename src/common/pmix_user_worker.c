/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* See pmix_user_worker.h.
 *
 * Everything here is guarded by one lock, which is never held while work
 * runs. A thread takes the first item off its own queue, runs it, and
 * puts it on the "completed" list; the progress thread takes it from
 * there. The progress thread is woken through one event, which is posted
 * only while "posting" is set: finalize clears it under the lock before
 * the event base goes, so a thread that finishes later never touches a
 * base that is gone. */

#include "src/include/pmix_config.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "src/common/pmix_user_worker.h"
#include "src/include/pmix_globals.h"
#include "src/util/pmix_runas.h"

/* how long a thread with nothing to do stays, in seconds */
#define PMIX_USER_WORKER_IDLE 5

typedef struct item_t {
    struct item_t *next;
    pmix_user_work_fn_t work;
    pmix_user_work_fn_t done;
    pmix_user_work_fn_t release;
    void *arg;
    bool abandoned; /* finalize gave up while it was running */
} item_t;

typedef struct worker_t {
    struct worker_t *next;
    uid_t uid;
    pmix_user_worker_kind_t kind;
    pthread_t thread;
    pthread_cond_t cond;  /* there is work, or it is to stop */
    item_t *head, *tail;
    item_t *running;
    bool stop;            /* end when there is nothing left */
} worker_t;

struct pmix_user_gate_t {
    pmix_user_gate_t *next;
    void (*fn)(void *cbdata);
    void *cbdata;
    size_t held;          /* the opener's counts as one until it closes */
    pmix_event_t ev;
    bool timer;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER; /* for finalize */
static worker_t *workers = NULL;
static worker_t *ended = NULL;      /* to be joined */
static item_t *completed = NULL, *completed_tail = NULL;
static pmix_event_t wake_ev;
static bool posting = false;
/* progress thread only */
static pmix_user_gate_t *gates = NULL;

static void drop_item(item_t *it)
{
    if (NULL != it->release) {
        it->release(it->arg);
    }
    free(it);
}

static void drain_completed(void)
{
    item_t *it;

    for (;;) {
        pthread_mutex_lock(&lock);
        it = completed;
        if (NULL != it) {
            completed = it->next;
            if (NULL == completed) {
                completed_tail = NULL;
            }
        }
        pthread_mutex_unlock(&lock);
        if (NULL == it) {
            return;
        }
        it->done(it->arg);
        drop_item(it);
    }
}

static void wake_cb(int sd, short args, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(sd, args, cbdata);

    drain_completed();
}

/* absolute time "secs" from now, for pthread_cond_timedwait() */
static void from_now(struct timespec *ts, int secs)
{
    struct timeval now;

    gettimeofday(&now, NULL);
    ts->tv_sec = now.tv_sec + secs;
    ts->tv_nsec = (long) now.tv_usec * 1000;
}

static void *worker_main(void *arg)
{
    worker_t *w = (worker_t *) arg, **p;
    struct timespec ts;
    item_t *it;
    int rc;

    pthread_mutex_lock(&lock);
    for (;;) {
        rc = 0;
        from_now(&ts, PMIX_USER_WORKER_IDLE);
        while (NULL == w->head && !w->stop && ETIMEDOUT != rc) {
            rc = pthread_cond_timedwait(&w->cond, &lock, &ts);
        }
        it = w->head;
        if (NULL == it) {
            break;
        }
        w->head = it->next;
        if (NULL == w->head) {
            w->tail = NULL;
        }
        it->next = NULL;
        w->running = it;
        pthread_mutex_unlock(&lock);

        it->work(it->arg);

        pthread_mutex_lock(&lock);
        if (it->abandoned || NULL == it->done) {
            /* it is still what this thread is running until it has been
             * released: see pmix_user_worker_left() */
            pthread_mutex_unlock(&lock);
            if (NULL != it->release) {
                it->release(it->arg);
            }
            pthread_mutex_lock(&lock);
            w->running = NULL;
            free(it);
        } else {
            w->running = NULL;
            if (NULL == completed_tail) {
                completed = it;
            } else {
                completed_tail->next = it;
            }
            completed_tail = it;
            if (posting) {
                pmix_event_active(&wake_ev, EV_WRITE, 1);
            }
        }
        pthread_cond_broadcast(&changed);
    }
    /* nothing left: leave the list, to be joined by whoever is next here */
    for (p = &workers; NULL != *p; p = &(*p)->next) {
        if (*p == w) {
            *p = w->next;
            break;
        }
    }
    w->next = ended;
    ended = w;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    return NULL;
}

/* With the lock held. A thread on this list takes the lock no more */
static void join_ended(void)
{
    worker_t *w;

    while (NULL != (w = ended)) {
        ended = w->next;
        (void) pthread_join(w->thread, NULL);
        pthread_cond_destroy(&w->cond);
        free(w);
    }
}

/* With the lock held */
static worker_t *get_worker(uid_t uid, pmix_user_worker_kind_t kind)
{
    worker_t *w;
    sigset_t all, old;
    int rc;

    for (w = workers; NULL != w; w = w->next) {
        if (uid == w->uid && kind == w->kind) {
            /* it may be one an earlier finalize left behind */
            w->stop = false;
            return w;
        }
    }
    w = (worker_t *) calloc(1, sizeof(worker_t));
    if (NULL == w) {
        return NULL;
    }
    w->uid = uid;
    w->kind = kind;
    if (0 != pthread_cond_init(&w->cond, NULL)) {
        free(w);
        return NULL;
    }
    /* the thread takes no signals - they are the host's */
    sigfillset(&all);
    (void) pthread_sigmask(SIG_SETMASK, &all, &old);
    rc = pthread_create(&w->thread, NULL, worker_main, w);
    (void) pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (0 != rc) {
        pthread_cond_destroy(&w->cond);
        free(w);
        return NULL;
    }
    w->next = workers;
    workers = w;
    return w;
}

pmix_status_t pmix_user_worker_submit(uid_t uid, pmix_user_worker_kind_t kind,
                                      pmix_user_work_fn_t work, pmix_user_work_fn_t done,
                                      pmix_user_work_fn_t release, void *arg)
{
    worker_t *w;
    item_t *it;

    if (NULL == work) {
        return PMIX_ERR_BAD_PARAM;
    }
    it = (item_t *) calloc(1, sizeof(item_t));
    if (NULL == it) {
        return PMIX_ERR_NOMEM;
    }
    it->work = work;
    it->done = done;
    it->release = release;
    it->arg = arg;

    pthread_mutex_lock(&lock);
    join_ended();
    if (!posting && NULL != done && NULL != pmix_globals.evbase &&
        !pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        pmix_event_assign(&wake_ev, pmix_globals.evbase, -1, EV_WRITE, wake_cb, NULL);
        posting = true;
    }
    w = get_worker(uid, kind);
    if (NULL == w) {
        pthread_mutex_unlock(&lock);
        free(it);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    if (NULL == w->tail) {
        w->head = it;
    } else {
        w->tail->next = it;
    }
    w->tail = it;
    pthread_cond_signal(&w->cond);
    pthread_mutex_unlock(&lock);
    return PMIX_SUCCESS;
}

bool pmix_user_worker_left(void)
{
    worker_t *w;
    bool left = false;

    pthread_mutex_lock(&lock);
    for (w = workers; NULL != w; w = w->next) {
        left = left || (NULL != w->running && w->running->abandoned);
    }
    pthread_mutex_unlock(&lock);
    return left;
}

int pmix_user_worker_count(bool busy_only)
{
    worker_t *w;
    item_t *it;
    int n = 0;

    pthread_mutex_lock(&lock);
    for (w = workers; NULL != w; w = w->next) {
        if (!busy_only) {
            ++n;
            continue;
        }
        n += (NULL != w->running) ? 1 : 0;
        for (it = w->head; NULL != it; it = it->next) {
            ++n;
        }
    }
    for (it = completed; busy_only && NULL != it; it = it->next) {
        ++n;
    }
    pthread_mutex_unlock(&lock);
    return n;
}

/* Tell the owner of a gate, once. It stays on the list while anything
 * still holds it */
void pmix_user_gate_let_go(pmix_user_gate_t *gate)
{
    void (*fn)(void *cbdata);

    if (NULL == gate || NULL == gate->fn) {
        return;
    }
    fn = gate->fn;
    gate->fn = NULL;
    if (gate->timer) {
        pmix_event_del(&gate->ev);
        gate->timer = false;
    }
    fn(gate->cbdata);
}

static void gate_timeout(int sd, short args, void *cbdata)
{
    pmix_user_gate_t *gate = (pmix_user_gate_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    gate->timer = false;
    pmix_user_gate_let_go(gate);
}

pmix_user_gate_t *pmix_user_gate_open(void (*fn)(void *cbdata), void *cbdata)
{
    pmix_user_gate_t *gate = (pmix_user_gate_t *) calloc(1, sizeof(pmix_user_gate_t));

    if (NULL != gate) {
        gate->fn = fn;
        gate->cbdata = cbdata;
        gate->held = 1;
        gate->next = gates;
        gates = gate;
    }
    return gate;
}

void pmix_user_gate_hold(pmix_user_gate_t *gate)
{
    if (NULL != gate) {
        ++gate->held;
    }
}

void pmix_user_gate_drop(pmix_user_gate_t *gate)
{
    pmix_user_gate_t **p;

    if (NULL == gate || 0 < --gate->held) {
        return;
    }
    for (p = &gates; NULL != *p; p = &(*p)->next) {
        if (*p == gate) {
            *p = gate->next;
            break;
        }
    }
    pmix_user_gate_let_go(gate);
    free(gate);
}

void pmix_user_gate_close(pmix_user_gate_t *gate)
{
    struct timeval tv = {0, 0};

    if (NULL == gate) {
        return;
    }
    if (1 < gate->held && 0 < pmix_util_runas_timeout) {
        tv.tv_sec = pmix_util_runas_timeout;
        pmix_event_evtimer_set(pmix_globals.evbase, &gate->ev, gate_timeout, gate);
        gate->timer = true;
        pmix_event_evtimer_add(&gate->ev, &tv);
    }
    pmix_user_gate_drop(gate);
}

static void nothing(void *arg)
{
    PMIX_HIDE_UNUSED_PARAMS(arg);
}

static void flushed(void *arg)
{
    pmix_user_gate_drop((pmix_user_gate_t *) arg);
}

void pmix_user_worker_flush(uid_t uid, pmix_user_worker_kind_t kind, pmix_user_gate_t *gate)
{
    worker_t *w;
    bool have;

    if (NULL == gate) {
        return;
    }
    pthread_mutex_lock(&lock);
    /* work is over once its done function has been called, and these are
     * waiting for that. They do not say whose they are */
    have = (NULL != completed);
    for (w = workers; NULL != w; w = w->next) {
        if (uid == w->uid && kind == w->kind && (NULL != w->head || NULL != w->running)) {
            have = true;
        }
    }
    pthread_mutex_unlock(&lock);
    if (have) {
        pmix_user_gate_hold(gate);
        if (PMIX_SUCCESS != pmix_user_worker_submit(uid, kind, nothing, flushed, NULL, gate)) {
            pmix_user_gate_drop(gate);
        }
    }
}

/* With the lock held: is there work to wait for? What an earlier finalize
 * gave up on is not */
static bool busy(void)
{
    worker_t *w;

    for (w = workers; NULL != w; w = w->next) {
        if (NULL != w->head || (NULL != w->running && !w->running->abandoned)) {
            return true;
        }
    }
    return false;
}

void pmix_user_worker_finalize(void)
{
    struct timespec until;
    pmix_user_gate_t *gate;
    item_t *dropped = NULL, *it;
    worker_t *w;
    bool idle;
    int rc = 0;

    pthread_mutex_lock(&lock);
    if (posting) {
        /* the progress thread has stopped: what completes from here on is
         * drained below */
        posting = false;
        pthread_mutex_unlock(&lock);
        pmix_event_del(&wake_ev);
        pthread_mutex_lock(&lock);
    }
    from_now(&until, pmix_util_runas_timeout);
    while (busy() && ETIMEDOUT != rc) {
        if (0 < pmix_util_runas_timeout) {
            rc = pthread_cond_timedwait(&changed, &lock, &until);
        } else {
            rc = pthread_cond_wait(&changed, &lock);
        }
    }
    for (w = workers; NULL != w; w = w->next) {
        if (NULL != w->running) {
            w->running->abandoned = true;
        }
        while (NULL != (it = w->head)) {
            w->head = it->next;
            it->next = dropped;
            dropped = it;
        }
        w->tail = NULL;
        w->stop = true;
        pthread_cond_signal(&w->cond);
    }
    /* the threads that are not held by anything end now */
    do {
        idle = false;
        for (w = workers; NULL != w; w = w->next) {
            if (NULL == w->running) {
                idle = true;
            }
        }
        if (idle) {
            pthread_cond_wait(&changed, &lock);
        }
    } while (idle);
    join_ended();
    pthread_mutex_unlock(&lock);

    drain_completed();
    while (NULL != (it = dropped)) {
        dropped = it->next;
        drop_item(it);
    }
    /* nothing will drop these any more */
    while (NULL != (gate = gates)) {
        gates = gate->next;
        pmix_user_gate_let_go(gate);
        free(gate);
    }
}
