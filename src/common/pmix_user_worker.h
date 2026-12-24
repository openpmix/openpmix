/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_USER_WORKER_H
#define PMIX_USER_WORKER_H

#include "src/include/pmix_config.h"
#include "pmix_common.h"

#include <stdbool.h>
#include <sys/types.h>

BEGIN_C_DECLS

/* Work a server does for one user that may take long - opening and
 * writing files on that user's file systems, removing what the user asked
 * to have removed, reading statistics of the user's processes - is done
 * on a thread of that user's, never on the progress thread. A path that
 * does not answer then holds up the work of the user it belongs to and
 * nobody else's.
 *
 * There is one thread per user and kind of work. It is started by the
 * first work given to it, does what it is given in order, and ends once
 * it has had nothing to do for a while.
 *
 * What runs there must keep to these rules, because a thread held by a
 * file system can outlast PMIx_server_finalize:
 *
 *  - it touches no library state: no lists, objects or globals of ours,
 *    only what "arg" holds;
 *  - "arg" is plain allocated memory, not a PMIx object;
 *  - it is code of libpmix, not of a component.
 *
 * Resource usage is the exception to the last two, and what it takes is
 * done where the library is torn down - see pmix_user_worker_left(). */

typedef enum {
    PMIX_USER_WORKER_FILES = 0,   /* output files and cleanup */
    PMIX_USER_WORKER_SAMPLES = 1  /* resource usage */
} pmix_user_worker_kind_t;

typedef void (*pmix_user_work_fn_t)(void *arg);

/* Have work(arg) run on the thread of uid for this kind of work, then
 * done(arg) on the progress thread, then release(arg) on either. done and
 * release may be NULL. Work PMIx_server_finalize gives up on is released
 * without done being called. On an error nothing was taken: arg is still
 * the caller's. Callable from any thread. */
PMIX_EXPORT pmix_status_t pmix_user_worker_submit(uid_t uid, pmix_user_worker_kind_t kind,
                                                  pmix_user_work_fn_t work,
                                                  pmix_user_work_fn_t done,
                                                  pmix_user_work_fn_t release, void *arg);

/* Tell somebody when several pieces of work are over, or after
 * runas_timeout seconds if they are not over by then - the work goes on.
 *
 *   gate = pmix_user_gate_open(fn, cbdata);
 *   pmix_user_gate_hold(gate);     once per piece of work, and
 *   pmix_user_gate_drop(gate);     from its done function
 *   pmix_user_gate_close(gate);    when all of it has been started
 *
 * fn(cbdata) is called once: from pmix_user_gate_close() if nothing is
 * outstanding, else later on the progress thread. The gate is gone after
 * that and the last drop. pmix_user_gate_let_go() has it called now,
 * whatever is outstanding. All of these take a NULL gate, and do nothing.
 * Progress thread only. */
typedef struct pmix_user_gate_t pmix_user_gate_t;

PMIX_EXPORT pmix_user_gate_t *pmix_user_gate_open(void (*fn)(void *cbdata), void *cbdata);
PMIX_EXPORT void pmix_user_gate_hold(pmix_user_gate_t *gate);
PMIX_EXPORT void pmix_user_gate_drop(pmix_user_gate_t *gate);
PMIX_EXPORT void pmix_user_gate_close(pmix_user_gate_t *gate);
PMIX_EXPORT void pmix_user_gate_let_go(pmix_user_gate_t *gate);

/* Hold the gate until everything this user's thread has been given so far
 * is over. Does nothing if that is so already */
PMIX_EXPORT void pmix_user_worker_flush(uid_t uid, pmix_user_worker_kind_t kind,
                                        pmix_user_gate_t *gate);

/* Let the threads finish what they have been given and stop, waiting
 * runas_timeout seconds for all of them together (without limit if that is
 * 0). What has not been started by then is dropped; what a thread is in
 * the middle of goes on, and that thread ends by itself. Every open gate
 * is let go. Called with the progress thread stopped; more work may be
 * submitted afterwards. */
PMIX_EXPORT void pmix_user_worker_finalize(void);

/* Is a thread still held by work that pmix_user_worker_finalize() gave up
 * on? What that work uses must then stay: the component it is code of, and
 * the classes of its objects */
PMIX_EXPORT bool pmix_user_worker_left(void);

/* TESTING ONLY. How many threads there are now, or with "busy" how many
 * pieces of work are not over */
PMIX_EXPORT int pmix_user_worker_count(bool busy);

END_C_DECLS

#endif
