/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * A spawned job inherits its parent's output forwarding.
 *
 * Until this existed, pmix_server_spawn_parser() defaulted the output
 * channels on only when the spawn came from a TOOL. A spawn issued by an
 * ordinary client - an MPI application calling MPI_Comm_spawn is the case
 * that matters - therefore subscribed to nothing, and the child job's
 * output arrived at the server, matched no request, and was cached until
 * it aged out of the cache. Nobody ever saw it. See openpmix#4120.
 *
 * The fix is not to forward the child's output to the spawning client -
 * a client has nowhere to put it - but to give the child whatever the
 * parent job already has. "The parent's settings" are not stored
 * anywhere as settings; what exists is the set of live subscriptions
 * covering the spawning process's job, which is the same thing seen from
 * the other end: whoever receives the parent's output should receive the
 * child's. So the requests are cloned onto the child's namespace.
 *
 * The ordering under test is: a channel named on the spawn request wins,
 * otherwise the parent's subscriptions are inherited. There is no third
 * level: if nothing is watching the parent there is nowhere for the
 * child's output to go, and forwarding it to the spawner would be a
 * loopback rather than a fallback.
 *
 * This drives pmix_server_process_iof() and pmix_server_spawn_parser()
 * directly and reads pmix_globals.iof_requests back, rather than moving
 * real output - what is under test is which subscriptions get created
 * and for whom, and no spawn is needed to establish that. (Nor could one
 * be: test/simple/simptest cannot host a spawn - see src/server/AGENTS.md.)
 *
 * What the server writes itself - output files, and its own stdout and
 * stderr - follows the same rule: a job it registers is formatted as the
 * job that spawned it, but for its own directives, and is written to the
 * same output files if it names none. Whoever writes a job's files is sent
 * all of the job's output, forwarded or not.
 *
 * A subscription follows into the child job only if its requester may
 * access that job - see docs/hosts/access-control.rst. The watchers built here
 * are root unless a case says otherwise, so only the access cases turn
 * on who they are.
 */

#include "src/include/pmix_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/common/pmix_iof.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/ptl_types.h"
#include "src/server/pmix_server_ops.h"

static int failures = 0;

static void report(const char *what, bool pass)
{
    printf("%-64s : %s\n", what, pass ? "PASS" : "FAIL");
    fflush(stdout);
    if (!pass) {
        ++failures;
    }
}

/* Build a peer standing in for a process in the given namespace. Only
 * the identity and the role matter here - nothing in this test packs a
 * message, so no bfrops module is needed. */
static pmix_peer_t *mkpeer(const char *nspace, pmix_rank_t rank, bool tool)
{
    pmix_peer_t *p;

    p = PMIX_NEW(pmix_peer_t);
    p->info = PMIX_NEW(pmix_rank_info_t);
    p->info->pname.nspace = strdup(nspace);
    p->info->pname.rank = rank;
    if (tool) {
        p->proc_type.type |= PMIX_PROC_TOOL;
    }
    return p;
}

/* Register a subscription covering an entire job, as a tool's spawn
 * does, and hand back the index so it can be removed again. */
static int watch_job(pmix_peer_t *requestor, const char *nspace,
                     pmix_iof_channel_t channels, size_t remote_id)
{
    pmix_iof_req_t *req;

    req = PMIX_NEW(pmix_iof_req_t);
    PMIX_RETAIN(requestor);
    req->requestor = requestor;
    req->nprocs = 1;
    PMIX_PROC_CREATE(req->procs, 1);
    PMIX_LOAD_PROCID(&req->procs[0], nspace, PMIX_RANK_WILDCARD);
    req->channels = channels;
    req->remote_id = remote_id;
    req->local_id = pmix_pointer_array_add(&pmix_globals.iof_requests, req);
    return (int) req->local_id;
}

/* Find the one subscription covering the given namespace. Returns NULL
 * if there is none, and sets *count to how many there were, so a test
 * can tell "none" from "more than we expected". */
static pmix_iof_req_t *find_watch(const char *nspace, int *count)
{
    pmix_iof_req_t *req, *found = NULL;
    int i;

    *count = 0;
    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (NULL == req || 0 == req->nprocs) {
            continue;
        }
        if (PMIX_CHECK_NSPACE(req->procs[0].nspace, nspace)) {
            ++(*count);
            if (NULL == found) {
                found = req;
            }
        }
    }
    return found;
}

/* Drop every subscription naming a namespace, so each case starts clean */
static void drop_watches(const char *nspace)
{
    pmix_iof_req_t *req;
    int i;

    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (NULL == req || 0 == req->nprocs) {
            continue;
        }
        if (PMIX_CHECK_NSPACE(req->procs[0].nspace, nspace)) {
            pmix_pointer_array_set_item(&pmix_globals.iof_requests, i, NULL);
            PMIX_RELEASE(req);
        }
    }
}

/* Run a spawn's IOF setup the way _spcbfunc does */
static pmix_status_t run_spawn_iof(pmix_peer_t *spawner, bool inherit,
                                   pmix_iof_channel_t channels,
                                   const char *child)
{
    pmix_setup_caddy_t *cd;
    pmix_status_t rc;

    cd = PMIX_NEW(pmix_setup_caddy_t);
    PMIX_RETAIN(spawner);
    cd->peer = spawner;
    cd->inherit_iof = inherit;
    cd->iof_to_requester = PMIX_PEER_IS_TOOL(spawner);
    cd->channels = channels;
    rc = pmix_server_process_iof(cd, (char *) child);
    PMIX_RELEASE(cd);
    return rc;
}

/* Register a namespace whose job data records who spawned it, which is
 * what a host supplies to every server the namespace is registered with
 * - including servers that had nothing to do with the spawn. */
static pmix_status_t register_child(const char *nspace, const char *parent_ns,
                                    pmix_rank_t parent_rank)
{
    pmix_info_t info[2];
    pmix_proc_t parent;
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t one = 1;

    /* a pmix_nspace_t, not the caller's string: this API takes a
     * fixed-size array, and gcc rejects a shorter literal outright under
     * -Werror=stringop-overread. Same reason as test/unit/resolve_api.c */
    PMIX_LOAD_NSPACE(ns, nspace);
    PMIX_LOAD_PROCID(&parent, parent_ns, parent_rank);
    PMIX_INFO_LOAD(&info[0], PMIX_PARENT_ID, &parent, PMIX_PROC);
    PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &one, PMIX_UINT32);

    rc = PMIx_server_register_nspace(ns, 0, info, 2, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    return rc;
}

/* The same, plus the host's PMIX_IOF_INHERIT decision. Absence of that
 * attribute means "inherit", so a host only sends it to say no. */
static pmix_status_t register_child_noinherit(const char *nspace,
                                              const char *parent_ns,
                                              pmix_rank_t parent_rank)
{
    pmix_info_t info[3];
    pmix_proc_t parent;
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t one = 1;
    bool no = false;

    /* see register_child() above for why this is not the caller's string */
    PMIX_LOAD_NSPACE(ns, nspace);
    PMIX_LOAD_PROCID(&parent, parent_ns, parent_rank);
    PMIX_INFO_LOAD(&info[0], PMIX_PARENT_ID, &parent, PMIX_PROC);
    PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &one, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[2], PMIX_IOF_INHERIT, &no, PMIX_BOOL);

    rc = PMIx_server_register_nspace(ns, 0, info, 3, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);
    return rc;
}

/* The same, as a host registers a job whose spawn request named its
 * output channels: all three stated, as the server resolved them */
static pmix_status_t register_child_named(const char *nspace, const char *parent_ns,
                                          bool out, bool err, bool diag)
{
    pmix_info_t info[5];
    pmix_proc_t parent;
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t one = 1;
    size_t n;

    /* see register_child() above for why this is not the caller's string */
    PMIX_LOAD_NSPACE(ns, nspace);
    PMIX_LOAD_PROCID(&parent, parent_ns, 0);
    PMIX_INFO_LOAD(&info[0], PMIX_PARENT_ID, &parent, PMIX_PROC);
    PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &one, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[2], PMIX_FWD_STDOUT, &out, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[3], PMIX_FWD_STDERR, &err, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[4], PMIX_FWD_STDDIAG, &diag, PMIX_BOOL);

    rc = PMIx_server_register_nspace(ns, 0, info, 5, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    for (n = 0; n < 5; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    return rc;
}

/* Does "info" hold "key" exactly once, as a bool of value "want"? */
static bool states(const pmix_info_t *info, size_t ninfo, const char *key, bool want)
{
    size_t n, seen = 0;
    bool ok = false;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], key)) {
            ++seen;
            ok = (PMIX_BOOL == info[n].value.type && want == info[n].value.data.flag);
        }
    }
    return 1 == seen && ok;
}

/* Parse a request of "nkeys" bools (plus one unrelated directive) for
 * "peer", state its channels, and hand back what the host would see */
static pmix_info_t *stated(pmix_peer_t *peer, const char **keys, const bool *vals,
                           size_t nkeys, size_t *ninfo)
{
    pmix_info_t *info;
    pmix_iof_channel_t ch;
    pmix_iof_flags_t flags;
    bool inherit, tag = true;
    size_t n;

    *ninfo = nkeys + 1;
    info = PMIx_Info_create(*ninfo);
    for (n = 0; n < nkeys; n++) {
        PMIx_Info_load(&info[n], keys[n], &vals[n], PMIX_BOOL);
    }
    PMIx_Info_load(&info[nkeys], PMIX_IOF_TAG_OUTPUT, &tag, PMIX_BOOL);
    pmix_iof_init_flags(&flags);
    pmix_server_spawn_parser(peer, &ch, &flags, &inherit, info, *ninfo);
    if (PMIX_SUCCESS != pmix_server_state_channels(ch, &info, ninfo)) {
        PMIx_Info_free(info, *ninfo);
        *ninfo = 0;
        return NULL;
    }
    return info;
}

/* What a spawn request that named its output channels tells the host */
static void test_state_channels(void)
{
    pmix_peer_t *client, *tool;
    pmix_info_t *info;
    size_t ninfo;
    const char *out[] = {PMIX_FWD_STDOUT};
    const char *two[] = {PMIX_FWD_STDOUT, PMIX_FWD_STDOUT};
    bool f[] = {false}, t[] = {true}, ft[] = {false, true};

    client = mkpeer("parentjob", 0, false);
    tool = mkpeer("toolns", 0, true);

    /* a client's "no stdout" is silence on every channel */
    info = stated(client, out, f, 1, &ninfo);
    report("state: a client's false states all three channels off",
           NULL != info && 4 == ninfo
           && states(info, ninfo, PMIX_FWD_STDOUT, false)
           && states(info, ninfo, PMIX_FWD_STDERR, false)
           && states(info, ninfo, PMIX_FWD_STDDIAG, false));
    report("state: and keeps the request's other directives",
           NULL != info && states(info, ninfo, PMIX_IOF_TAG_OUTPUT, true));
    PMIx_Info_free(info, ninfo);

    /* a client naming one channel on gets only that one */
    info = stated(client, out, t, 1, &ninfo);
    report("state: a client's stdout alone states only stdout on",
           NULL != info && 4 == ninfo
           && states(info, ninfo, PMIX_FWD_STDOUT, true)
           && states(info, ninfo, PMIX_FWD_STDERR, false)
           && states(info, ninfo, PMIX_FWD_STDDIAG, false));
    PMIx_Info_free(info, ninfo);

    /* a tool keeps its default for the channels it did not name */
    info = stated(tool, out, f, 1, &ninfo);
    report("state: a tool's false states only that channel off",
           NULL != info && 4 == ninfo
           && states(info, ninfo, PMIX_FWD_STDOUT, false)
           && states(info, ninfo, PMIX_FWD_STDERR, true)
           && states(info, ninfo, PMIX_FWD_STDDIAG, true));
    PMIx_Info_free(info, ninfo);

    /* a channel named twice is stated once, as the parser read it */
    info = stated(client, two, ft, 2, &ninfo);
    report("state: a channel named twice is stated once",
           NULL != info && 4 == ninfo && states(info, ninfo, PMIX_FWD_STDOUT, true));
    PMIx_Info_free(info, ninfo);

    /* a request naming none is left as it was */
    info = stated(client, NULL, NULL, 0, &ninfo);
    report("state: a request naming no channel is unchanged",
           NULL != info && 1 == ninfo && states(info, ninfo, PMIX_IOF_TAG_OUTPUT, true));
    PMIx_Info_free(info, ninfo);

    PMIX_RELEASE(client);
    PMIX_RELEASE(tool);
}

static void test_spawn_parser(void)
{
    pmix_peer_t *client, *tool;
    pmix_iof_channel_t ch;
    pmix_iof_flags_t flags;
    pmix_info_t info;
    bool inherit;
    bool flag = false;

    client = mkpeer("parentjob", 0, false);
    tool = mkpeer("toolns", 0, true);

    /* a client that says nothing wants to inherit */
    pmix_iof_init_flags(&flags);
    inherit = false;
    pmix_server_spawn_parser(client, &ch, &flags, &inherit, NULL, 0);
    report("spawn_parser: silent client inherits",
           inherit && PMIX_FWD_NO_CHANNELS == ch);

    /* a tool that says nothing keeps its own default - it is not a member
     * of a job, so it has no parent to inherit from, and prun relies on
     * this being all channels */
    pmix_iof_init_flags(&flags);
    inherit = true;
    pmix_server_spawn_parser(tool, &ch, &flags, &inherit, NULL, 0);
    report("spawn_parser: silent tool defaults to all, does not inherit",
           !inherit
           && (PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL
               | PMIX_FWD_STDDIAG_CHANNEL) == ch);

    /* naming a channel decides the matter - including naming it FALSE,
     * which is a request for silence and must not be overridden by an
     * inherited subscription */
    PMIX_INFO_LOAD(&info, PMIX_FWD_STDOUT, &flag, PMIX_BOOL);
    pmix_iof_init_flags(&flags);
    inherit = true;
    pmix_server_spawn_parser(client, &ch, &flags, &inherit, &info, 1);
    report("spawn_parser: an explicit 'false' suppresses inheritance",
           !inherit && PMIX_FWD_NO_CHANNELS == ch);
    PMIX_INFO_DESTRUCT(&info);

    flag = true;
    PMIX_INFO_LOAD(&info, PMIX_FWD_STDERR, &flag, PMIX_BOOL);
    pmix_iof_init_flags(&flags);
    inherit = true;
    pmix_server_spawn_parser(client, &ch, &flags, &inherit, &info, 1);
    report("spawn_parser: a named channel suppresses inheritance",
           !inherit && PMIX_FWD_STDERR_CHANNEL == ch);
    PMIX_INFO_DESTRUCT(&info);

    /* stdin is the other direction and says nothing about output */
    flag = true;
    PMIX_INFO_LOAD(&info, PMIX_FWD_STDIN, &flag, PMIX_BOOL);
    pmix_iof_init_flags(&flags);
    inherit = false;
    pmix_server_spawn_parser(client, &ch, &flags, &inherit, &info, 1);
    report("spawn_parser: FWD_STDIN alone still inherits output",
           inherit && PMIX_FWD_STDIN_CHANNEL == ch);
    PMIX_INFO_DESTRUCT(&info);

    PMIX_RELEASE(client);
    PMIX_RELEASE(tool);
}

/* A child owned by another user, naming allowed_uid in its access list
 * when that is not zero */
static pmix_status_t register_child_owned(const char *nspace, const char *parent_ns,
                                          uint32_t owner, uint32_t allowed_uid)
{
    pmix_info_t info[4], entry;
    pmix_data_array_t *ids, perms;
    pmix_proc_t parent;
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t one = 1;
    size_t n, ninfo = 3;

    /* see register_child() above for why this is not the caller's string */
    PMIX_LOAD_NSPACE(ns, nspace);
    PMIX_LOAD_PROCID(&parent, parent_ns, 0);
    PMIX_INFO_LOAD(&info[0], PMIX_PARENT_ID, &parent, PMIX_PROC);
    PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &one, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[2], PMIX_USERID, &owner, PMIX_UINT32);
    if (0 != allowed_uid) {
        PMIX_DATA_ARRAY_CREATE(ids, 1, PMIX_UINT32);
        ((uint32_t *) ids->array)[0] = allowed_uid;
        PMIX_INFO_LOAD(&entry, PMIX_ACCESS_USERIDS, ids, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_FREE(ids);
        perms.type = PMIX_INFO;
        perms.size = 1;
        perms.array = &entry;
        PMIX_INFO_LOAD(&info[3], PMIX_ACCESS_PERMISSIONS, &perms, PMIX_DATA_ARRAY);
        PMIX_INFO_DESTRUCT(&entry);
        ninfo = 4;
    }

    rc = PMIx_server_register_nspace(ns, 0, info, ninfo, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    for (n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    return rc;
}

/* ids no real account should have */
#define INH_WATCHER_UID 4242
#define INH_OWNER_UID   5151

static void test_inherit_access(void)
{
    pmix_peer_t *watcher, *client;
    int count;

    watcher = mkpeer("acctoolns", 0, true);
    watcher->info->uid = INH_WATCHER_UID;
    watcher->info->gid = INH_WATCHER_UID;
    client = mkpeer("accparentjob", 0, false);
    watch_job(watcher, "accparentjob", PMIX_FWD_STDOUT_CHANNEL, 5);

    if (PMIX_SUCCESS != register_child_owned("accchild-private", "accparentjob",
                                             INH_OWNER_UID, 0) ||
        PMIX_SUCCESS != register_child_owned("accchild-shared", "accparentjob",
                                             INH_OWNER_UID, INH_WATCHER_UID)) {
        report("access: could not register the child namespaces", false);
        goto done;
    }

    run_spawn_iof(client, true, PMIX_FWD_NO_CHANNELS, "accchild-private");
    find_watch("accchild-private", &count);
    report("access: a watcher may not follow into another user's job", 0 == count);
    drop_watches("accchild-private");

    run_spawn_iof(client, true, PMIX_FWD_NO_CHANNELS, "accchild-shared");
    find_watch("accchild-shared", &count);
    report("access: a watcher follows into a job that names it", 1 == count);
    drop_watches("accchild-shared");

done:
    drop_watches("accparentjob");
    PMIX_RELEASE(watcher);
    PMIX_RELEASE(client);
}

static void test_inheritance(void)
{
    pmix_peer_t *watcher, *client;
    pmix_iof_req_t *req;
    int count;

    watcher = mkpeer("toolns", 0, true);
    client = mkpeer("parentjob", 0, false);

    /* the parent job is being watched by a tool, as it would be after
     * prun spawned it */
    watch_job(watcher, "parentjob",
              PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL, 7);

    /* The host registers the spawned namespace with us; the spawn-time
     * path will not clone onto a namespace it has never been told about
     * (see below), so registering it is what makes these the ordinary
     * case rather than the deferral one. */
    if (PMIX_SUCCESS != register_child("childjob", "parentjob", 0)) {
        report("inherit: could not register the child namespace", false);
        goto done;
    }

    /* ---- the child inherits it ---- */
    run_spawn_iof(client, true, PMIX_FWD_NO_CHANNELS, "childjob");
    req = find_watch("childjob", &count);
    report("inherit: child job gets a subscription", NULL != req && 1 == count);
    if (NULL != req) {
        report("inherit: it goes to the parent's watcher, not the spawner",
               req->requestor == watcher);
        report("inherit: it carries the parent's channels",
               (PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL) == req->channels);
        report("inherit: it keeps the watcher's handler id",
               7 == req->remote_id);
        report("inherit: it names the whole child job",
               PMIX_RANK_WILDCARD == req->procs[0].rank);
    }
    drop_watches("childjob");

    /* ---- a process naming channels takes only those from its parent ----
     *
     * Its output goes where its own job's output goes - never to the
     * process itself - on the channels it named true, and on no others */
    run_spawn_iof(client, false, PMIX_FWD_STDERR_CHANNEL, "childjob");
    req = find_watch("childjob", &count);
    report("named: exactly one subscription", NULL != req && 1 == count);
    if (NULL != req) {
        report("named: it goes to the parent's watcher, not the spawner",
               req->requestor == watcher);
        report("named: it carries only the channel named true",
               PMIX_FWD_STDERR_CHANNEL == req->channels);
    }
    drop_watches("childjob");

    run_spawn_iof(client, false, PMIX_FWD_NO_CHANNELS, "childjob");
    find_watch("childjob", &count);
    report("named: a request turning every channel off inherits nothing", 0 == count);
    drop_watches("childjob");

    /* ---- a tool's request is forwarded to the tool ---- */
    {
        pmix_peer_t *spawntool = mkpeer("spawntoolns", 0, true);

        run_spawn_iof(spawntool, false, PMIX_FWD_STDDIAG_CHANNEL, "childjob");
        req = find_watch("childjob", &count);
        report("tool: exactly one subscription", NULL != req && 1 == count);
        if (NULL != req) {
            report("tool: it goes to the tool that asked", req->requestor == spawntool);
            report("tool: it carries only what was asked for",
                   PMIX_FWD_STDDIAG_CHANNEL == req->channels);
        }
        drop_watches("childjob");
        PMIX_RELEASE(spawntool);
    }

    /* ---- nothing to inherit: nobody watches, and nobody may ----
     *
     * This is the case that must NOT fall back to forwarding the child's
     * output to the spawner. Output is never forwarded to an application
     * process: it would only come back out of that process's own stdout
     * for the runtime to pick up and forward again. */
    {
        pmix_peer_t *orphan = mkpeer("unwatchedjob", 0, false);

        run_spawn_iof(orphan, true, PMIX_FWD_NO_CHANNELS, "childjob");
        find_watch("childjob", &count);
        report("no parent: no subscription is created at all", 0 == count);
        drop_watches("childjob");
        PMIX_RELEASE(orphan);
    }

    /* ---- two watchers on the parent are both inherited ---- */
    {
        pmix_peer_t *watcher2 = mkpeer("toolns2", 0, true);

        watch_job(watcher2, "parentjob", PMIX_FWD_STDDIAG_CHANNEL, 3);
        run_spawn_iof(client, true, PMIX_FWD_NO_CHANNELS, "childjob");
        find_watch("childjob", &count);
        report("inherit: every watcher of the parent is carried over", 2 == count);
        drop_watches("childjob");
        PMIX_RELEASE(watcher2);
    }

    /* ---- a namespace we have not been told about is left alone ----
     *
     * The spawn completion can reach us before - or without - the host
     * registering the spawned namespace here: a daemon hosting none of
     * the child's processes may never register it at all. The host's
     * PMIX_IOF_INHERIT decision travels with that registration, so
     * cloning now would be deciding on the host's behalf with its answer
     * unread. The delivery-time path cannot run before the namespace
     * exists, so it always has a real answer; leave it to that. */
    run_spawn_iof(client, true, PMIX_FWD_NO_CHANNELS, "unregisteredjob");
    find_watch("unregisteredjob", &count);
    report("inherit: an unregistered namespace defers to delivery", 0 == count);
    drop_watches("unregisteredjob");

done:
    drop_watches("parentjob");
    PMIX_RELEASE(watcher);
    PMIX_RELEASE(client);
}

/* Hand the server a chunk of output from a namespace, as a host does.
 *
 * The channel is deliberately one the watcher did NOT subscribe to. What
 * is under test is the ANCESTRY decision - whether a subscription gets
 * cloned onto this namespace at all - and stopping short of the actual
 * forwarding is what lets these peers stay the identity-only stubs the
 * rest of this file builds: pmix_iof_process_iof() returns at its
 * channel test, before it reaches the pack that would need a bfrops
 * module and a socket. Do not "fix" the mismatch.
 */
static void deliver_from(const char *nspace, pmix_rank_t rank)
{
    pmix_proc_t source;
    pmix_byte_object_t bo;
    pmix_info_t local;
    char text[] = "output\n";
    bool flag = false;

    PMIX_LOAD_PROCID(&source, nspace, rank);
    bo.bytes = text;
    bo.size = strlen(text);
    /* not ours to emit - keeps the test's own stdout clean */
    PMIX_INFO_LOAD(&local, PMIX_IOF_LOCAL_OUTPUT, &flag, PMIX_BOOL);

    PMIx_server_IOF_deliver(&source, PMIX_FWD_STDOUT_CHANNEL, &bo, &local, 1, NULL, NULL);

    PMIX_INFO_DESTRUCT(&local);
}

/* The delivery-time half of inheritance.
 *
 * The spawn-time clone above is made by the server that PROCESSED the
 * spawn - the one hosting the spawning process. On a multi-node DVM that
 * is not the server holding the watching tool's subscription, so the
 * clone is built where the output does not arrive and the server that
 * does receive it has nothing to match against. This is the other end:
 * output arrives for a namespace nobody here watches, and before it is
 * cached and lost the server asks whether it is the child of a job that
 * someone here does watch.
 */
static void test_delivery_ancestry(void)
{
    pmix_peer_t *watcher;
    pmix_iof_req_t *req;
    int count;

    watcher = mkpeer("toolns", 0, true);

    /* somebody here watches the parent job's stderr, and nothing at all
     * names the child. The drop is not tidying: a childjob subscription
     * left behind by the spawn-time cases above would let every case
     * here pass without the delivery-time path running at all. */
    drop_watches("childjob");
    watch_job(watcher, "parentjob", PMIX_FWD_STDERR_CHANNEL, 9);

    if (PMIX_SUCCESS != register_child("childjob", "parentjob", 0)) {
        report("ancestry: could not register the child namespace", false);
        goto cleanup;
    }

    /* ---- output from an unwatched child finds its parent's watcher ---- */
    deliver_from("childjob", 0);
    req = find_watch("childjob", &count);
    report("ancestry: delivery creates the child's subscription",
           NULL != req && 1 == count);
    if (NULL != req) {
        report("ancestry: it goes to the ancestor's watcher",
               req->requestor == watcher);
        report("ancestry: it carries the ancestor's channels",
               PMIX_FWD_STDERR_CHANNEL == req->channels);
        report("ancestry: it keeps the watcher's handler id", 9 == req->remote_id);
    }

    /* ---- the walk is transitive ----
     *
     * A grandchild is watched too: "treated the way its parent is
     * treated" says nothing about depth. Note the child's own clone is
     * dropped first, so the grandchild's answer has to come from two
     * levels up rather than from the entry the case above created. */
    if (PMIX_SUCCESS != register_child("grandchild", "childjob", 0)) {
        report("ancestry: could not register the grandchild namespace", false);
        goto cleanup;
    }
    drop_watches("childjob");
    deliver_from("grandchild", 0);
    req = find_watch("grandchild", &count);
    report("ancestry: a grandchild inherits through an unwatched parent",
           NULL != req && 1 == count && (NULL == req || req->requestor == watcher));
    drop_watches("grandchild");

    /* ---- a job with no ancestry gets nothing ----
     *
     * There is nowhere for its output to go, and inventing a
     * subscription would be worse than caching it. */
    if (PMIX_SUCCESS != register_child("orphanjob", "unwatchedjob", 0)) {
        report("ancestry: could not register the orphan namespace", false);
        goto cleanup;
    }
    deliver_from("orphanjob", 0);
    find_watch("orphanjob", &count);
    report("ancestry: an unwatched ancestry creates no subscription", 0 == count);

    /* ---- the host can turn inheritance off ----
     *
     * PMIX_IOF_INHERIT=false in the job data is how a host says a
     * spawned job is not to be treated the way its parent is - PRRTE's
     * "inherit" setting reaching us. The ancestry is intact and the
     * parent is watched, so only the attribute stands between this job
     * and a subscription. */
    if (PMIX_SUCCESS != register_child_noinherit("quietjob", "parentjob", 0)) {
        report("ancestry: could not register the quiet namespace", false);
        goto cleanup;
    }
    deliver_from("quietjob", 0);
    find_watch("quietjob", &count);
    report("ancestry: PMIX_IOF_INHERIT=false suppresses inheritance", 0 == count);

    /* ---- a job whose spawn named its channels takes only those ----
     *
     * The server that took the request need not be this one: the job's
     * own information is what says so here. The watcher has stderr only,
     * so a job that named stdout alone has nothing of it */
    if (PMIX_SUCCESS != register_child_named("silentjob", "parentjob", false, false, false) ||
        PMIX_SUCCESS != register_child_named("outjob", "parentjob", true, false, false) ||
        PMIX_SUCCESS != register_child_named("errjob", "parentjob", false, true, false)) {
        report("ancestry: could not register the named namespaces", false);
        goto cleanup;
    }
    deliver_from("silentjob", 0);
    find_watch("silentjob", &count);
    report("ancestry: a spawn that turned its output off inherits nothing", 0 == count);
    deliver_from("outjob", 0);
    find_watch("outjob", &count);
    report("ancestry: a channel the spawn did not name is not inherited", 0 == count);
    deliver_from("errjob", 0);
    req = find_watch("errjob", &count);
    report("ancestry: one the spawn named true is",
           NULL != req && 1 == count && PMIX_FWD_STDERR_CHANNEL == req->channels &&
               req->requestor == watcher);

    /* ---- a clone is made once ----
     *
     * Output on a channel the clone does not carry matches nothing, and
     * asks again - it must find the clone already there */
    deliver_from("errjob", 0);
    find_watch("errjob", &count);
    report("ancestry: later output does not clone the subscription again", 1 == count);

cleanup:
    drop_watches("silentjob");
    drop_watches("outjob");
    drop_watches("errjob");
    drop_watches("quietjob");
    drop_watches("childjob");
    drop_watches("grandchild");
    drop_watches("orphanjob");
    drop_watches("parentjob");
    PMIX_RELEASE(watcher);
}

/* Register a job with these directives on top of the ones every job here
 * has, and return what the server made of its output flags */
static pmix_iof_flags_t *reg_output(const char *nspace, const char *parent_ns,
                                    const pmix_info_t *extra, size_t nextra)
{
    pmix_info_t info[8];
    pmix_namespace_t *n;
    pmix_proc_t parent;
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t one = 1;
    size_t m = 0, k;

    PMIX_LOAD_NSPACE(ns, nspace);
    PMIX_INFO_LOAD(&info[m], PMIX_JOB_SIZE, &one, PMIX_UINT32);
    ++m;
    if (NULL != parent_ns) {
        PMIX_LOAD_PROCID(&parent, parent_ns, 0);
        PMIX_INFO_LOAD(&info[m], PMIX_PARENT_ID, &parent, PMIX_PROC);
        ++m;
    }
    for (k = 0; k < nextra; k++) {
        PMIX_INFO_CONSTRUCT(&info[m]);
        PMIX_INFO_XFER(&info[m], &extra[k]);
        ++m;
    }
    rc = PMIx_server_register_nspace(ns, 0, info, m, NULL, NULL);
    for (k = 0; k < m; k++) {
        PMIX_INFO_DESTRUCT(&info[k]);
    }
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        return NULL;
    }
    PMIX_LIST_FOREACH (n, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIX_CHECK_NSPACE(n->nspace, nspace)) {
            return &n->iof_flags;
        }
    }
    return NULL;
}

/* let what is queued on the progress thread run */
static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "iof-inherit.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

/* output of a job that is ours to write, to its files as elsewhere */
static void write_from(const char *nspace)
{
    pmix_proc_t source;
    pmix_byte_object_t bo;
    char text[] = "output\n";

    PMIX_LOAD_PROCID(&source, nspace, 0);
    bo.bytes = text;
    bo.size = strlen(text);
    PMIx_server_IOF_deliver(&source, PMIX_FWD_STDOUT_CHANNEL, &bo, NULL, 0, NULL, NULL);
    progress_barrier();
}

static bool same(const char *a, const char *b)
{
    return NULL != a && 0 == strcmp(a, b);
}

static void test_server_output(void)
{
    pmix_iof_flags_t *f;
    pmix_info_t x[3];
    uint32_t other = INH_OWNER_UID;
    pmix_proc_t writer;
    bool yes = true, no = false;

    PMIX_INFO_LOAD(&x[0], PMIX_IOF_TAG_OUTPUT, &yes, PMIX_BOOL);
    PMIX_INFO_LOAD(&x[1], PMIX_IOF_OUTPUT_TO_FILE, "/nonexistent/foo", PMIX_STRING);
    PMIX_INFO_LOAD(&x[2], PMIX_IOF_FILE_ONLY, &no, PMIX_BOOL);
    f = reg_output("so-parent", NULL, x, 3);
    if (NULL == f || !f->tag || !same(f->file, "/nonexistent/foo") || f->nocopy) {
        report("output: fixture", false);
        return;
    }

    f = reg_output("so-plain", "so-parent", NULL, 0);
    report("output: a child is formatted as its parent is", NULL != f && f->set && f->tag);
    report("output: and has its files, copied to the terminal as its parent's are",
           NULL != f && same(f->file, "/nonexistent/foo") && f->files_inherited && !f->nocopy);
    f = reg_output("so-grand", "so-plain", NULL, 0);
    report("output: so has a child of that one",
           NULL != f && f->tag && same(f->file, "/nonexistent/foo"));

    PMIX_INFO_DESTRUCT(&x[1]);
    PMIX_INFO_DESTRUCT(&x[2]);
    PMIX_INFO_LOAD(&x[1], PMIX_IOF_TAG_OUTPUT, &no, PMIX_BOOL);
    PMIX_INFO_LOAD(&x[2], PMIX_IOF_TIMESTAMP_OUTPUT, &yes, PMIX_BOOL);
    f = reg_output("so-stamp", "so-parent", &x[2], 1);
    report("output: a directive of its own is added", NULL != f && f->tag && f->timestamp);
    f = reg_output("so-untag", "so-parent", &x[1], 1);
    report("output: and one set false turns the parent's off", NULL != f && !f->tag);
    PMIX_INFO_DESTRUCT(&x[1]);

    PMIX_INFO_LOAD(&x[1], PMIX_IOF_OUTPUT_TO_FILE, "/nonexistent/own", PMIX_STRING);
    f = reg_output("so-own", "so-parent", &x[1], 1);
    report("output: a child that names a file has that one, formatted as its parent's",
           NULL != f && f->tag && same(f->file, "/nonexistent/own") && !f->files_inherited);
    PMIX_INFO_DESTRUCT(&x[1]);

    PMIX_INFO_LOAD(&x[1], PMIX_IOF_INHERIT, &no, PMIX_BOOL);
    f = reg_output("so-noinherit", "so-parent", &x[1], 1);
    report("output: nothing is inherited when the host says not to",
           NULL != f && !f->tag && NULL == f->file);
    PMIX_INFO_DESTRUCT(&x[1]);

    /* a channel the parent turned off */
    PMIX_INFO_DESTRUCT(&x[2]);
    PMIX_INFO_LOAD(&x[1], PMIX_FWD_STDOUT, &yes, PMIX_BOOL);
    PMIX_INFO_LOAD(&x[2], PMIX_FWD_STDERR, &no, PMIX_BOOL);
    (void) reg_output("so-half", NULL, &x[1], 2);
    f = reg_output("so-hchild", "so-half", NULL, 0);
    report("output: a channel that is off for the parent is off for the child",
           NULL != f && 0 != (f->quiet & PMIX_FWD_STDERR_CHANNEL) &&
               0 == (f->quiet & PMIX_FWD_STDOUT_CHANNEL));
    PMIX_INFO_DESTRUCT(&x[1]);

    PMIX_INFO_LOAD(&x[1], PMIX_USERID, &other, PMIX_UINT32);
    f = reg_output("so-other", "so-parent", &x[1], 1);
    report("output: a job of another user is not written to the parent's files",
           NULL != f && f->tag && NULL == f->file);
    PMIX_INFO_DESTRUCT(&x[1]);

    /* A job whose owner nobody gave is our own user's, for this as for
     * everything else. What it is to inherit is settled when it writes -
     * and nobody, root included, can make files at these names */
    PMIX_INFO_LOAD(&x[1], PMIX_USERID, &other, PMIX_UINT32);
    PMIX_INFO_DESTRUCT(&x[2]);
    PMIX_INFO_LOAD(&x[2], PMIX_IOF_OUTPUT_TO_FILE, "/dev/null/theirs", PMIX_STRING);
    (void) reg_output("so-theirs", NULL, &x[1], 2);
    f = reg_output("so-nobody", "so-theirs", NULL, 0);
    write_from("so-nobody");
    report("output: a job with no known owner is not written to another user's files",
           NULL != f && NULL == f->file && !f->files_inherited);
    PMIX_INFO_DESTRUCT(&x[2]);
    PMIX_INFO_LOAD(&x[2], PMIX_IOF_OUTPUT_TO_FILE, "/dev/null/mine", PMIX_STRING);
    (void) reg_output("so-mine", NULL, &x[2], 1);
    f = reg_output("so-ours", "so-mine", NULL, 0);
    write_from("so-ours");
    report("output: but is to our own user's",
           NULL != f && same(f->file, "/dev/null/mine") && f->files_inherited);
    PMIX_INFO_DESTRUCT(&x[1]);

    /* files that a tool writes are the tool's to sort out */
    PMIX_LOAD_PROCID(&writer, "so-tool", 0);
    PMIX_INFO_LOAD(&x[1], PMIX_IOF_OUTPUT_TO_FILE, "/nonexistent/tool", PMIX_STRING);
    PMIX_INFO_DESTRUCT(&x[2]);
    PMIX_INFO_LOAD(&x[2], PMIX_IOF_FILE_WRITER, &writer, PMIX_PROC);
    (void) reg_output("so-written", NULL, &x[1], 2);
    f = reg_output("so-wchild", "so-written", NULL, 0);
    report("output: nor to files that a tool writes", NULL != f && NULL == f->file);
    PMIX_INFO_DESTRUCT(&x[0]);
    PMIX_INFO_DESTRUCT(&x[1]);
    PMIX_INFO_DESTRUCT(&x[2]);
}

/* A job that names files and turns its forwarding off: the tool that writes
 * the files is sent the output all the same, and nobody else is */
static void test_writer_channels(void)
{
    pmix_peer_t *tool, *watcher, *client;
    pmix_iof_req_t *req;
    pmix_info_t x[5];
    bool no = false;
    int count;
    size_t n;

    tool = mkpeer("wc-tool", 0, true);
    /* the job's owner */
    tool->info->uid = geteuid();
    tool->info->gid = getegid();
    watcher = mkpeer("wc-other", 0, true);
    client = mkpeer("wc-parent", 0, false);
    watch_job(tool, "wc-parent", PMIX_FWD_ALL_CHANNELS, 3);
    watch_job(watcher, "wc-parent", PMIX_FWD_ALL_CHANNELS, 4);

    PMIX_INFO_LOAD(&x[0], PMIX_IOF_OUTPUT_TO_FILE, "/nonexistent/wc", PMIX_STRING);
    PMIX_INFO_LOAD(&x[1], PMIX_IOF_FILE_WRITER, &(pmix_proc_t){0}, PMIX_PROC);
    PMIX_LOAD_PROCID(x[1].value.data.proc, "wc-tool", 0);
    PMIX_INFO_LOAD(&x[2], PMIX_FWD_STDOUT, &no, PMIX_BOOL);
    PMIX_INFO_LOAD(&x[3], PMIX_FWD_STDERR, &no, PMIX_BOOL);
    PMIX_INFO_LOAD(&x[4], PMIX_FWD_STDDIAG, &no, PMIX_BOOL);
    if (NULL == reg_output("wc-child", "wc-parent", x, 5)) {
        report("writer: fixture", false);
    }
    run_spawn_iof(client, false, PMIX_FWD_NO_CHANNELS, "wc-child");
    req = find_watch("wc-child", &count);
    report("writer: is sent output that is not to be forwarded, and nobody else is",
           NULL != req && 1 == count && req->requestor == tool &&
               0 != (req->channels & PMIX_FWD_STDOUT_CHANNEL) &&
               0 != (req->channels & PMIX_FWD_STDERR_CHANNEL));
    for (n = 0; n < 5; n++) {
        PMIX_INFO_DESTRUCT(&x[n]);
    }
    drop_watches("wc-child");
    drop_watches("wc-parent");
    PMIX_RELEASE(tool);
    PMIX_RELEASE(watcher);
    PMIX_RELEASE(client);
}

static int nrefused = 0;
static pmix_proc_t refused_target;

static pmix_status_t host_notify(pmix_status_t code, const pmix_proc_t *source,
                                 pmix_data_range_t range, pmix_info_t info[], size_t ninfo,
                                 pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;
    PMIX_HIDE_UNUSED_PARAMS(source, cbfunc, cbdata);

    if (PMIX_ERR_IOF_FAILURE == code && PMIX_RANGE_CUSTOM == range) {
        ++nrefused;
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_CUSTOM_RANGE) &&
                PMIX_PROC == info[n].value.type) {
                PMIX_XFER_PROCID(&refused_target, info[n].value.data.proc);
            }
        }
    }
    return PMIX_OPERATION_SUCCEEDED;
}

/* The writer of a job's output files has to be the job's owner, also where
 * the job's access list gives it the output */
static void test_writer_owner(void)
{
    pmix_peer_t *tool, *watcher, *client;
    pmix_info_t x[4], entry;
    pmix_data_array_t *ids, perms;
    uint32_t owner = INH_OWNER_UID, uid = INH_WATCHER_UID;
    pmix_proc_t writer;
    pmix_iof_req_t *req;
    int count, before = nrefused, k;
    size_t n;

    tool = mkpeer("wo-tool", 0, true);
    tool->info->uid = INH_WATCHER_UID;
    tool->info->gid = INH_WATCHER_UID;
    watcher = mkpeer("wo-own", 0, true);
    client = mkpeer("wo-parent", 0, false);
    watch_job(tool, "wo-parent", PMIX_FWD_ALL_CHANNELS, 3);
    watch_job(watcher, "wo-parent", PMIX_FWD_ALL_CHANNELS, 4);

    PMIX_LOAD_PROCID(&writer, "wo-tool", 0);
    PMIX_INFO_LOAD(&x[0], PMIX_IOF_OUTPUT_TO_FILE, "/nonexistent/wo", PMIX_STRING);
    PMIX_INFO_LOAD(&x[1], PMIX_IOF_FILE_WRITER, &writer, PMIX_PROC);
    PMIX_INFO_LOAD(&x[2], PMIX_USERID, &owner, PMIX_UINT32);
    PMIX_DATA_ARRAY_CREATE(ids, 1, PMIX_UINT32);
    ((uint32_t *) ids->array)[0] = uid;
    PMIX_INFO_LOAD(&entry, PMIX_ACCESS_USERIDS, ids, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_FREE(ids);
    perms.type = PMIX_INFO;
    perms.size = 1;
    perms.array = &entry;
    PMIX_INFO_LOAD(&x[3], PMIX_ACCESS_PERMISSIONS, &perms, PMIX_DATA_ARRAY);
    PMIX_INFO_DESTRUCT(&entry);
    if (NULL == reg_output("wo-child", "wo-parent", x, 4)) {
        report("owner: fixture", false);
    }
    run_spawn_iof(client, true, PMIX_FWD_NO_CHANNELS, "wo-child");
    req = find_watch("wo-child", &count);
    report("owner: files are not left to a writer of another user the job admits",
           1 == count && NULL != req && req->requestor == watcher);
    /* the other watcher has its output, and the job hears of the files. The
     * stand-in has no connection, so it is spared the delivery */
    if (NULL != req) {
        req->channels = PMIX_FWD_STDDIAG_CHANNEL;
    }
    deliver_from("wo-child", 0);
    for (k = 0; k < 100 && before == nrefused; k++) {
        usleep(20000);
    }
    report("owner: and the job is told",
           before + 1 == nrefused && PMIX_CHECK_NSPACE(refused_target.nspace, "wo-child"));
    for (n = 0; n < 4; n++) {
        PMIX_INFO_DESTRUCT(&x[n]);
    }
    drop_watches("wo-child");
    drop_watches("wo-parent");
    PMIX_RELEASE(tool);
    PMIX_RELEASE(watcher);
    PMIX_RELEASE(client);
}

/* Output that its job's permissions keep from the parent's watcher is
 * reported to the job, once */
static void test_refusal(void)
{
    pmix_peer_t *watcher;
    int count, n;

    watcher = mkpeer("rf-tool", 0, true);
    watcher->info->uid = INH_WATCHER_UID;
    watcher->info->gid = INH_WATCHER_UID;
    watch_job(watcher, "rf-parent", PMIX_FWD_ALL_CHANNELS, 6);
    if (PMIX_SUCCESS != register_child_owned("rf-child", "rf-parent", INH_OWNER_UID, 0)) {
        report("refusal: fixture", false);
    }
    deliver_from("rf-child", 0);
    deliver_from("rf-child", 0);
    for (n = 0; n < 100 && 0 == nrefused; n++) {
        usleep(20000);
    }
    /* one more delivery is a barrier: a second event would be ahead of it */
    deliver_from("rf-child", 0);
    find_watch("rf-child", &count);
    report("refusal: output a watcher may not have is not sent to it", 0 == count);
    report("refusal: and the job it came from is told, once",
           1 == nrefused && PMIX_CHECK_NSPACE(refused_target.nspace, "rf-child"));
    drop_watches("rf-parent");
    PMIX_RELEASE(watcher);
}

static pmix_server_module_t mymodule = {
    .notify_event = host_notify
};

int main(int argc, char **argv)
{
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    test_spawn_parser();
    test_state_channels();
    test_inheritance();
    test_delivery_ancestry();
    test_inherit_access();
    test_server_output();
    test_writer_channels();
    test_refusal();
    test_writer_owner();

    PMIx_server_finalize();

    printf("\n%s: %d failure(s)\n", 0 == failures ? "SUCCESS" : "FAILURE", failures);
    return (0 == failures) ? 0 : 1;
}
