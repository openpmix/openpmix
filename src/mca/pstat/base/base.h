/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2019      Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

#ifndef PMIX_PSTAT_BASE_H
#define PMIX_PSTAT_BASE_H

#include "pmix_config.h"
#include "src/include/pmix_globals.h"
#include "src/include/pmix_types.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/pstat/pstat.h"

/*
 * Global functions for MCA overall pstat open and close
 */

BEGIN_C_DECLS

/**
 * Framework structure declaration for this framework
 */
PMIX_EXPORT extern pmix_mca_base_framework_t pmix_pstat_base_framework;

/**
 * Select an available component.
 *
 * @return PMIX_SUCCESS Upon success.
 * @return PMIX_NOT_FOUND If no component can be selected.
 * @return PMIX_ERROR Upon other failure.
 *
 * At the end of this process, we'll either have a single
 * component that is selected and initialized, or no component was
 * selected.  If no component was selected, subsequent invocation
 * of the pstat functions will return an error indicating no data
 * could be obtained
 */
PMIX_EXPORT int pmix_pstat_base_select(void);

PMIX_EXPORT extern pmix_pstat_base_component_t *pmix_pstat_base_component;

typedef struct {
    pmix_event_base_t *evbase;
    pmix_list_t ops;
    /* most periodic monitors one requester may hold - see
     * pmix_pstat_base_may_add() */
    int max_per_peer;
    /* pmix_pstat_user_t: who has a sample under way, or waiting */
    pmix_list_t users;
    /* most processes one sample reports. PMIX_COUNT_LIMIT, except in a test */
    size_t max_procs;
} pmix_pstat_base_t;

PMIX_EXPORT extern pmix_pstat_base_t pmix_pstat_base;

/* A peer has left this server: the periodic monitors it asked for end
 * with it (once no other live connection under its name remains).
 * Called on the progress thread by the connection teardown; a no-op
 * unless the framework is open. */
PMIX_EXPORT void pmix_pstat_base_peer_lost(struct pmix_peer_t *peer);

/* May requestor start one more periodic monitor? PMIX_SUCCESS, or
 * PMIX_ERR_OUT_OF_RESOURCE once it holds pstat_base_max_monitors_per_peer
 * of them. The host's own requests are not limited. Called on the
 * progress thread, which is where ops are added and removed. */
PMIX_EXPORT pmix_status_t pmix_pstat_base_may_add(const pmix_proc_t *requestor);

/* The devices a request names, each once. "names" is NULL if it names none,
 * and otherwise can be searched with PMIx_Argv_idx() */
typedef struct {
    char **names;
    size_t n;
    size_t size;              /* of "names" */
    uint64_t seed;
    pmix_hash_table_t *seen;  /* those in "names" */
} pmix_pstat_names_t;

typedef struct {
    bool cmdline;
    bool pctcpu;
    bool state;
    bool time;
    bool pri;
    bool nthreads;
    bool cpu;
    bool vsize;
    bool pkvsize;
    bool rss;
    bool pss;
} pmix_procstats_t;
#define PMIX_PROCSTATS_INIT(a) \
    memset(a, 0, sizeof(pmix_procstats_t))

#define PMIX_PROCSTATS_ALL(a) \
    memset(a, 1, sizeof(pmix_procstats_t))

typedef struct {
    bool rdcompleted;
    bool rdmerged;
    bool rdsectors;
    bool rdms;
    bool wrtcompleted;
    bool wrtmerged;
    bool wrtsectors;
    bool wrtms;
    bool ioprog;
    bool ioms;
    bool ioweight;
} pmix_dkstats_t;
#define PMIX_DKSTATS_INIT(a) \
    memset(a, 0, sizeof(pmix_dkstats_t))

#define PMIX_DKSTATS_ALL(a) \
    memset(a, 1, sizeof(pmix_dkstats_t))

typedef struct {
    bool rcvdb;
    bool rcvdp;
    bool rcvde;
    bool sntb;
    bool sntp;
    bool snte;
} pmix_netstats_t;
#define PMIX_NETSTATS_INIT(a) \
    memset(a, 0, sizeof(pmix_netstats_t))

#define PMIX_NETSTATS_ALL(a) \
    memset(a, 1, sizeof(pmix_netstats_t))

typedef struct {
    bool la;
    bool la5;
    bool la15;
    bool mtot;
    bool mfree;
    bool mbuf;
    bool mcached;
    bool mswapcached;
    bool mswaptot;
    bool mswapfree;
    bool mmap;
} pmix_ndstats_t;
#define PMIX_NDSTATS_INIT(a) \
    memset(a, 0, sizeof(pmix_ndstats_t))

#define PMIX_NDSTATS_ALL(a) \
    memset(a, 1, sizeof(pmix_ndstats_t))


/* One process, or set of processes, a monitor samples. A process is known
 * by its pid - the one the host recorded for a PMIx process it launched
 * (PMIX_PROC_PID), or one the requester named - and it is read from the
 * kernel. Nothing the process said about itself is used. */
typedef struct {
    pmix_list_item_t super;
    bool named;         // a PMIx process: name is valid
    pmix_proc_t name;
    pid_t pid;          // -1: every process of owner on this node
    uid_t owner;        // the uid the process must belong to when sampled;
                        // (uid_t) -1: any (a PMIx process whose job has no
                        // recorded owner)
} pmix_pstat_target_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_pstat_target_t);

typedef struct pmix_pstat_op_t pmix_pstat_op_t;

/* A collector: add what the op asks for to answer, a list made
 * by PMIx_Info_list_start(). It runs on a thread of the requester's user,
 * so it may take as long as it likes, and may read the op's description of
 * the request and nothing else of the library's - not pmix_globals, not
 * the op's timer or lists it is on. PMIX_ERR_PARTIAL_SUCCESS: what is in
 * the list is good, but the limit was reached */
typedef pmix_status_t (*pmix_pstat_base_collect_fn_t)(pmix_pstat_op_t *op, void *answer);

/* A component's sampler for one process: add its statistics to answer.
 * PMIX_ERR_NOT_FOUND means the process is gone, or is not the one the
 * target means - skipped, not an error */
typedef pmix_status_t (*pmix_pstat_base_sample_fn_t)(void *answer, pmix_pstat_op_t *op,
                                                     const pmix_pstat_target_t *tgt, pid_t pid);

/* What a component gives the base: a reader for each kind of statistics.
 * Each adds to answer, a list made by PMIx_Info_list_start(), the fields that
 * are set in the last argument, for the networks or disks that are named, or
 * for all if "names" is NULL. PMIX_ERR_NOT_FOUND means there is nothing of
 * the kind here, which is not an error. They are called by a collector, and
 * what is said of one above holds for them */
typedef struct {
    pmix_pstat_base_sample_fn_t proc;
    pmix_status_t (*node)(void *answer, pmix_ndstats_t *stats);
    pmix_status_t (*net)(void *answer, char **names, pmix_netstats_t *stats);
    pmix_status_t (*disk)(void *answer, char **names, pmix_dkstats_t *stats);
} pmix_pstat_base_readers_t;

struct pmix_pstat_op_t {
    pmix_list_item_t super;
    /* ---- for the progress thread only */
    bool ended;         // cancelled, or its requester left
    bool sampling;      // a sample is waiting or under way
    /* ---- fixed before the first sample, and only read after that */
    uid_t uid;          // on whose thread it is sampled
    pmix_pstat_base_collect_fn_t collect;
    const pmix_pstat_base_readers_t *readers;
    char *hostname;     // ours
    uint32_t nodeid;
    bool procs;         // it samples processes: targets come from the directives
    bool node;          // it answers PMIX_MONITOR_NODE_RESOURCE_USAGE
    pmix_proc_t requestor;
    char *id;
    pmix_event_t ev;
    struct timeval tv;
    bool active;
    uint32_t rate;
    pmix_status_t eventcode;
    pmix_list_t targets;  // pmix_pstat_target_t: the processes to sample
    pmix_pstat_names_t disks;
    pmix_pstat_names_t nets;
    pmix_procstats_t pstats;
    pmix_dkstats_t dkstats;
    pmix_netstats_t netstats;
    pmix_ndstats_t ndstats;
};
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_pstat_op_t);

/* One sample to be taken of an op */
typedef struct {
    pmix_list_item_t super;
    pmix_pstat_op_t *op;     // a reference
    bool repeat;             // a timer's, reported in an event
    /* the first one, which answers the request */
    const pmix_info_t *directives;
    size_t ndirs;
    pmix_pstat_base_cbfunc_t cbfunc;
    void *cbdata;
    /* what came of it */
    bool taken;
    pmix_status_t status;
    pmix_info_t *results;
    size_t nresults;
} pmix_pstat_sample_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_pstat_sample_t);

/* One user's samples. They are taken one at a time, in order */
typedef struct {
    pmix_list_item_t super;
    uid_t uid;
    pmix_pstat_sample_t *running; // the one with the user's thread, retained
    pmix_list_t waiting;     // pmix_pstat_sample_t
} pmix_pstat_user_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_pstat_user_t);

/* The query function of every component's module, given its readers: parse
 * the request, and start it, or cancel an earlier one */
PMIX_EXPORT pmix_status_t pmix_pstat_base_query(const pmix_pstat_base_readers_t *readers,
                                                pmix_proc_t *requestor,
                                                const pmix_info_t *monitor,
                                                pmix_status_t eventcode,
                                                const pmix_info_t directives[], size_t ndirs,
                                                pmix_pstat_base_cbfunc_t cbfunc, void *cbdata);

/* Take the first sample of an op, answer the request with it, and repeat it
 * if the op has a rate. The return is that of the module's query function,
 * and PMIX_ERR_LOST_CONNECTION if the requester has left.
 * Takes over the op in every case. */
PMIX_EXPORT pmix_status_t pmix_pstat_base_start(pmix_pstat_op_t *op,
                                                pmix_pstat_base_collect_fn_t collect,
                                                const pmix_info_t directives[], size_t ndirs,
                                                pmix_pstat_base_cbfunc_t cbfunc, void *cbdata);

/* End a repeating op: take it off pmix_pstat_base.ops and drop that
 * reference. A sample under way is let finish, and is not reported */
PMIX_EXPORT void pmix_pstat_base_end(pmix_pstat_op_t *op);

/* The framework is closing: end every op, and answer the requests still
 * waiting for their turn with PMIX_ERR_NOT_AVAILABLE */
PMIX_EXPORT void pmix_pstat_base_stop(void);

// p - pmix_pstat_op_t*
// s - time in seconds
// cb - callback function that will execute the collection
/* The timer is PERSISTENT: libevent re-arms it, before the callback is
 * entered, and a pmix_event_del() from whatever thread waits for a callback
 * under way and leaves the timer disarmed. A callback that re-armed a
 * one-shot timer on its way out could do so after that pmix_event_del() had
 * removed it. So do not re-arm from a callback, and do not turn this into
 * pmix_event_evtimer_set(), which asks for flags 0. */
#define PMIX_PSTAT_OP_START(p, s, cb)                                           \
    do {                                                                        \
        pmix_event_assign(&(p)->ev, pmix_pstat_base.evbase, -1,                 \
                          PMIX_EV_PERSIST, (event_callback_fn) (cb), (p));      \
        (p)->tv.tv_sec = (s);                                                   \
        (p)->tv.tv_usec = 0;                                                    \
        PMIX_OUTPUT_VERBOSE((1, pmix_pstat_base_framework.framework_output,     \
                             "defining pstat event: %ld sec at %s:%d",          \
                             (long) (p)->tv.tv_sec, __FILE__, __LINE__));       \
        PMIX_POST_OBJECT(p);                                                    \
        (p)->active = true;                                                     \
        pmix_event_add(&(p)->ev, &(p)->tv);                                     \
    } while (0)

/* Build the processes a PMIX_MONITOR_PROC_RESOURCE_USAGE request covers,
 * from its directives, applying who may see what:
 *   - PMIX_MONITOR_TARGET_PROCS: PMIx processes of this node, by the pid
 *     the host recorded for each (PMIX_PROC_PID; a process with none is
 *     skipped). The requester must be allowed each job it names;
 *   - PMIX_MONITOR_TARGET_PIDS: processes of this node, which the
 *     requester must own (as the kernel reports it). A pid of -1 is every
 *     process with the requester's uid;
 *   - neither: every PMIx process of this node with a recorded pid, in the
 *     jobs the requester may access.
 * The host is the requester for a request that is not from one of our
 * clients or tools, and is not restricted - see
 * pmix_server_access_requester(). Named targets the requester may not see
 * fail the request with PMIX_ERR_NO_PERMISSIONS. */
PMIX_EXPORT pmix_status_t pmix_pstat_base_targets(const pmix_proc_t *requestor,
                                                  const pmix_info_t directives[], size_t ndirs,
                                                  pmix_list_t *targets);

/* The uid that owns process pid, as the kernel reports it. Returns
 * PMIX_ERR_NOT_FOUND for no such process, PMIX_ERR_NOT_SUPPORTED where
 * this platform offers no way to ask */
PMIX_EXPORT pmix_status_t pmix_pstat_base_pid_owner(pid_t pid, uid_t *owner);

/* Sample every process an op covers, with the component's sampler. A
 * target of every process of a uid is looked up afresh each time, as
 * processes come and go. At pmix_pstat_base.max_procs processes it stops
 * and returns PMIX_ERR_PARTIAL_SUCCESS */
PMIX_EXPORT pmix_status_t pmix_pstat_base_sample_targets(void *answer, pmix_pstat_op_t *op,
                                                         pmix_pstat_base_sample_fn_t fn);

/* Every process on this node owned by uid. The caller frees *pids */
PMIX_EXPORT pmix_status_t pmix_pstat_base_pids_of(uid_t uid, pid_t **pids, size_t *npids);

PMIX_EXPORT void pmix_pstat_parse_procstats(pmix_procstats_t *pst,
                                            pmix_info_t *info, size_t sz);

PMIX_EXPORT void pmix_pstat_free_names(pmix_pstat_names_t *names);

PMIX_EXPORT void pmix_pstat_parse_dkstats(pmix_pstat_names_t *disks, pmix_dkstats_t *dkst,
                                          pmix_info_t *info, size_t sz);

PMIX_EXPORT void pmix_pstat_parse_netstats(pmix_pstat_names_t *nets, pmix_netstats_t *netst,
                                           pmix_info_t *info, size_t sz);

PMIX_EXPORT void pmix_pstat_parse_ndstats(pmix_ndstats_t *ndst,
                                          pmix_info_t *info, size_t sz);

END_C_DECLS

#endif /* PMIX_BASE_PSTAT_H */
