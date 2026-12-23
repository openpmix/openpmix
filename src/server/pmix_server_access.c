/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* Access to a namespace by user and group - see docs/hosts/access-control.rst.
 *
 * A namespace has an owner (pmix_access_t in pmix_globals.h) and may
 * name further users and groups allowed to access it; a user
 * (pmix_user_t) belongs to groups. Everything here runs on the progress
 * thread, except the functions that touch nothing but their arguments -
 * pmix_server_access_check(), pmix_server_access_load() and the
 * pmix_user_t and pmix_access_t helpers - which a host keeping its own
 * copies calls from its own. */

#include "src/include/pmix_config.h"

#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif

#include "pmix_common.h"
#include "src/class/pmix_list.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/util/pmix_idname.h"
#include "src/util/pmix_output.h"

#include "pmix_server_ops.h"

/* ------------------------------------------------------------------ */
/* users, and the groups they belong to                                */
/* ------------------------------------------------------------------ */

static void ucon(pmix_user_t *p)
{
    p->uid = 0;
    p->gids = NULL;
    p->ngids = 0;
}
static void udes(pmix_user_t *p)
{
    free(p->gids);
}
PMIX_CLASS_INSTANCE(pmix_user_t, pmix_list_item_t, ucon, udes);

/* The users whose groups the host registered - see pmix_server_user_find(). Progress
 * thread only; a host keeps its own */
static pmix_list_t users;
static bool users_constructed = false;

/* the most groups one user may be found to belong to */
#define PMIX_ACCESS_MAX_GROUPS 65535

pmix_user_t *pmix_server_user_create(uid_t uid)
{
    pmix_user_t *user = PMIX_NEW(pmix_user_t);

    if (NULL != user) {
        user->uid = uid;
    }
    return user;
}

pmix_status_t pmix_server_user_refresh(pmix_user_t *user)
{
    struct passwd pw, *res = NULL;
    long bufsz;
    char *buf;
    gid_t *gids;
    int ng, n, rc, i;

    if (NULL == user) {
        return PMIX_ERR_BAD_PARAM;
    }
    bufsz = sysconf(_SC_GETPW_R_SIZE_MAX);
    if (0 >= bufsz) {
        bufsz = 16384;
    }
    /* A lookup that fails says nothing about the user's groups - a
     * transient directory error, or a buffer too small for the entry - so
     * the groups it had are kept, and a buffer too small is retried with a
     * larger one. Only an answer that there is no such user clears them */
    for (;;) {
        buf = (char *) malloc((size_t) bufsz);
        if (NULL == buf) {
            return PMIX_ERR_NOMEM;
        }
        rc = getpwuid_r(user->uid, &pw, buf, (size_t) bufsz, &res);
        if (ERANGE == rc && bufsz < (1L << 24)) {
            free(buf);
            bufsz *= 2;
            continue;
        }
        break;
    }
    if (0 != rc) {
        free(buf);
        return PMIX_ERR_UNREACH;
    }
    if (NULL == res) {
        /* no account - no groups to be found */
        free(buf);
        free(user->gids);
        user->gids = NULL;
        user->ngids = 0;
        return PMIX_SUCCESS;
    }

    for (ng = 64; ng <= PMIX_ACCESS_MAX_GROUPS; ng *= 2) {
#if defined(__APPLE__)
        /* macOS declares the list as int */
        int *list = (int *) malloc((size_t) ng * sizeof(int));
        if (NULL == list) {
            break;
        }
        n = ng;
        rc = getgrouplist(pw.pw_name, (int) pw.pw_gid, list, &n);
#else
        gid_t *list = (gid_t *) malloc((size_t) ng * sizeof(gid_t));
        if (NULL == list) {
            break;
        }
        n = ng;
        rc = getgrouplist(pw.pw_name, pw.pw_gid, list, &n);
#endif
        if (0 <= rc && 0 <= n && n <= ng) {
            gids = (gid_t *) malloc(((size_t) n + 1) * sizeof(gid_t));
            if (NULL != gids) {
                for (i = 0; i < n; i++) {
                    gids[i] = (gid_t) list[i];
                }
                free(user->gids);
                user->gids = gids;
                user->ngids = (uint16_t) n;
            }
            free(list);
            break;
        }
        free(list);
    }
    free(buf);
    return PMIX_SUCCESS;
}

pmix_user_t *pmix_server_user_find(uid_t uid)
{
    pmix_user_t *user;

    if (!users_constructed) {
        return NULL;
    }
    PMIX_LIST_FOREACH (user, &users, pmix_user_t) {
        if (user->uid == uid) {
            return user;
        }
    }
    return NULL;
}

pmix_status_t pmix_server_user_groups(uid_t uid, gid_t gid, gid_t **gids, size_t *ngids)
{
    pmix_user_t *user;
    gid_t *out;
    size_t n;

    *gids = NULL;
    *ngids = 0;
    user = pmix_server_user_find(uid);
    n = (NULL != user && NULL != user->gids && 0 < user->ngids) ? user->ngids : 1;
    out = (gid_t *) malloc(n * sizeof(gid_t));
    if (NULL == out) {
        return PMIX_ERR_NOMEM;
    }
    if (NULL != user && NULL != user->gids && 0 < user->ngids) {
        memcpy(out, user->gids, n * sizeof(gid_t));
    } else {
        /* the host gave none - the user's one group, and no other */
        out[0] = gid;
    }
    *gids = out;
    *ngids = n;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_user_register(uid_t uid, const gid_t *gids, size_t ngids)
{
    pmix_user_t *user;
    gid_t *copy;

    /* root and our own user are allowed everything - their groups are
     * never needed */
    if (0 == uid || geteuid() == uid) {
        return PMIX_SUCCESS;
    }
    if (UINT16_MAX < ngids || (NULL == gids && 0 < ngids)) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (!users_constructed) {
        PMIX_CONSTRUCT(&users, pmix_list_t);
        users_constructed = true;
    }
    copy = (gid_t *) malloc((0 < ngids ? ngids : 1) * sizeof(gid_t));
    if (NULL == copy) {
        return PMIX_ERR_NOMEM;
    }
    if (0 < ngids) {
        memcpy(copy, gids, ngids * sizeof(gid_t));
    }
    user = pmix_server_user_find(uid);
    if (NULL == user) {
        user = pmix_server_user_create(uid);
        if (NULL == user) {
            free(copy);
            return PMIX_ERR_NOMEM;
        }
        pmix_list_append(&users, &user->super);
    }
    /* the host's word replaces what we had - nothing is looked up, now or
     * later */
    free(user->gids);
    user->gids = copy;
    user->ngids = (uint16_t) ngids;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_gids_from_value(const pmix_value_t *val, gid_t **gids, size_t *ngids)
{
    pmix_data_array_t *da;
    pmix_value_t elem;
    uint32_t id;
    size_t n, esize;
    gid_t *out;
    pmix_status_t rc;

    *gids = NULL;
    *ngids = 0;
    if (PMIX_DATA_ARRAY != val->type) {
        rc = pmix_util_gid_from_value(val, &id);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        out = (gid_t *) malloc(sizeof(gid_t));
        if (NULL == out) {
            return PMIX_ERR_NOMEM;
        }
        out[0] = (gid_t) id;
        *gids = out;
        *ngids = 1;
        return PMIX_SUCCESS;
    }
    da = val->data.darray;
    if (NULL == da || 0 == da->size) {
        return PMIX_SUCCESS;
    }
    if (NULL == da->array) {
        return PMIX_ERR_BAD_PARAM;
    }
    switch (da->type) {
    case PMIX_STRING:
        esize = sizeof(char *);
        break;
    case PMIX_UINT32:
    case PMIX_INT32:
        esize = 4;
        break;
    case PMIX_UINT:
    case PMIX_INT:
        esize = sizeof(int);
        break;
    case PMIX_UINT64:
    case PMIX_INT64:
        esize = 8;
        break;
    case PMIX_UINT16:
    case PMIX_INT16:
        esize = 2;
        break;
    default:
        return PMIX_ERR_BAD_PARAM;
    }
    out = (gid_t *) malloc(da->size * sizeof(gid_t));
    if (NULL == out) {
        return PMIX_ERR_NOMEM;
    }
    for (n = 0; n < da->size; n++) {
        memset(&elem, 0, sizeof(elem));
        elem.type = da->type;
        memcpy(&elem.data, (char *) da->array + n * esize, esize);
        rc = pmix_util_gid_from_value(&elem, &id);
        if (PMIX_SUCCESS != rc) {
            free(out);
            return rc;
        }
        out[n] = (gid_t) id;
    }
    *gids = out;
    *ngids = da->size;
    return PMIX_SUCCESS;
}

void pmix_server_user_remove(uid_t uid)
{
    pmix_user_t *user, *next;

    if (!users_constructed) {
        return;
    }
    PMIX_LIST_FOREACH_SAFE (user, next, &users, pmix_user_t) {
        if (user->uid == uid) {
            pmix_list_remove_item(&users, &user->super);
            PMIX_RELEASE(user);
        }
    }
}

void pmix_server_access_finalize(void)
{
    if (users_constructed) {
        PMIX_LIST_DESTRUCT(&users);
        users_constructed = false;
    }
}

/* ------------------------------------------------------------------ */
/* the rule                                                            */
/* ------------------------------------------------------------------ */

static bool in_groups(const pmix_user_t *user, const pmix_access_t *job)
{
    size_t n, m;

    for (m = 0; NULL != user->gids && m < user->ngids; m++) {
        for (n = 0; n < job->ngids; n++) {
            if ((uint32_t) user->gids[m] == job->gids[n]) {
                return true;
            }
        }
    }
    return false;
}

pmix_status_t pmix_server_access_check(pmix_user_t *requester, const pmix_access_t *job)
{
    uid_t uid, owner;
    size_t n;

    if (NULL == requester) {
        return PMIX_ERR_BAD_PARAM;
    }
    uid = requester->uid;
    /* root, and the account this process runs as */
    if (0 == uid || geteuid() == uid) {
        return PMIX_SUCCESS;
    }
    if (NULL == job) {
        return PMIX_ERR_NO_PERMISSIONS;
    }
    /* the owner - with no owner known, our own identity stands in, and
     * that was answered above */
    owner = (PMIX_OWNER_UNKNOWN == job->source) ? geteuid() : job->uid;
    if (uid == owner) {
        return PMIX_SUCCESS;
    }
    /* users the owner allowed */
    for (n = 0; n < job->nuids; n++) {
        if ((uint32_t) uid == job->uids[n]) {
            return PMIX_SUCCESS;
        }
    }
    /* groups the owner allowed - as the requester's record lists them.
     * Nothing is looked up: the groups are what the host said they are */
    if (0 < job->ngids && in_groups(requester, job)) {
        return PMIX_SUCCESS;
    }
    return PMIX_ERR_NO_PERMISSIONS;
}

/* pmix_server_access_permitted, for any access record */
static bool id_permitted(uid_t uid, gid_t gid, const pmix_access_t *acc)
{
    pmix_user_t *user, single;
    gid_t one = gid;
    bool ok;

    /* root and our own user need no record */
    if (0 == uid || geteuid() == uid) {
        return true;
    }
    if (NULL == acc) {
        return false;
    }
    /* the groups the host registered for this user - else the one group
     * the request is made under, and no other */
    user = pmix_server_user_find(uid);
    if (NULL != user) {
        return (PMIX_SUCCESS == pmix_server_access_check(user, acc));
    }
    PMIX_CONSTRUCT(&single, pmix_user_t);
    single.uid = uid;
    if ((gid_t) -1 != gid) {
        single.gids = &one;
        single.ngids = 1;
    }
    ok = (PMIX_SUCCESS == pmix_server_access_check(&single, acc));
    /* the gid was borrowed */
    single.gids = NULL;
    single.ngids = 0;
    PMIX_DESTRUCT(&single);
    return ok;
}

bool pmix_server_access_permitted(uid_t uid, gid_t gid, const pmix_namespace_t *nptr)
{
    return id_permitted(uid, gid, (NULL == nptr) ? NULL : &nptr->access);
}

void pmix_server_process_groups(const pmix_kernel_groups_t *kg, uid_t uid, const gid_t *egid,
                                const gid_t **gids, size_t *ngids)
{
    pmix_user_t *user;

    if (NULL != kg && NULL != kg->gids && 0 < kg->ngids) {
        *gids = kg->gids;
        *ngids = kg->ngids;
        return;
    }
    user = pmix_server_user_find(uid);
    if (NULL != user && NULL != user->gids && 0 < user->ngids) {
        *gids = user->gids;
        *ngids = user->ngids;
        return;
    }
    *gids = egid;
    *ngids = 1;
}

bool pmix_server_process_in_group(const pmix_kernel_groups_t *kg, uid_t uid, gid_t egid,
                                  gid_t gid)
{
    const gid_t *gids;
    size_t n, ngids;

    pmix_server_process_groups(kg, uid, &egid, &gids, &ngids);
    for (n = 0; n < ngids; n++) {
        if (gids[n] == gid) {
            return true;
        }
    }
    return false;
}

/* Whether a connected peer's user, with its process's groups, is allowed
 * by an access record - NULL for none, which allows only root and us */
static bool peer_id_permitted(const pmix_peer_t *peer, const pmix_access_t *acc)
{
    pmix_user_t proc;
    const gid_t *gids;
    size_t ngids;
    bool ok;

    if (!peer->kgroups.read) {
        return id_permitted(peer->info->uid, peer->info->gid, acc);
    }
    /* on the local socket: the process's own groups */
    if (0 == peer->info->uid || geteuid() == peer->info->uid) {
        return true;
    }
    if (NULL == acc) {
        return false;
    }
    pmix_server_process_groups(&peer->kgroups, peer->info->uid, &peer->kgroups.gid, &gids,
                               &ngids);
    PMIX_CONSTRUCT(&proc, pmix_user_t);
    proc.uid = peer->info->uid;
    /* borrowed for the check */
    proc.gids = (gid_t *) gids;
    proc.ngids = (uint16_t) ((UINT16_MAX < ngids) ? UINT16_MAX : ngids);
    ok = (PMIX_SUCCESS == pmix_server_access_check(&proc, acc));
    proc.gids = NULL;
    proc.ngids = 0;
    PMIX_DESTRUCT(&proc);
    return ok;
}

bool pmix_server_peer_permitted(const pmix_peer_t *peer, const pmix_namespace_t *nptr)
{
    if (NULL == peer || NULL == peer->info) {
        return false;
    }
    /* a job's own processes always access their own job, and the
     * server's own namespace describes the server, not anyone's job */
    if (NULL != nptr && (peer->nptr == nptr ||
                         (NULL != pmix_globals.mypeer && pmix_globals.mypeer->nptr == nptr))) {
        return true;
    }
    return peer_id_permitted(peer, (NULL == nptr) ? NULL : &nptr->access);
}

bool pmix_server_peer_may_access_nspace(const pmix_peer_t *peer, const char *nspace)
{
    pmix_namespace_t *ns;

    if (NULL == nspace || PMIx_Nspace_invalid(nspace)) {
        return true;
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL != ns->nspace && 0 == strcmp(nspace, ns->nspace)) {
            return pmix_server_peer_may_access(peer, ns);
        }
    }
    return true;
}

bool pmix_server_peer_may_access(const pmix_peer_t *peer, const pmix_namespace_t *nptr)
{
    /* a job the host never registered with us has no permissions here
     * to judge by - data for it comes from the host, and is checked
     * where it is held */
    if (NULL == nptr || !nptr->access.registered) {
        return true;
    }
    return pmix_server_peer_permitted(peer, nptr);
}

/* ------------------------------------------------------------------ */
/* events                                                              */
/* ------------------------------------------------------------------ */

pmix_status_t pmix_server_event_raiser(const pmix_info_t *info, size_t ninfo, bool *found,
                                       uid_t *uid, gid_t *gid)
{
    uint32_t u = 0, g = 0;
    bool have_uid = false, have_gid = false;
    size_t n;

    *found = false;
    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_USERID)) {
            if (have_uid ||
                PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &u, PMIX_UINT32)) {
                return PMIX_ERR_BAD_PARAM;
            }
            have_uid = true;
        } else if (PMIx_Check_key(info[n].key, PMIX_GRPID)) {
            if (have_gid ||
                PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &g, PMIX_UINT32)) {
                return PMIX_ERR_BAD_PARAM;
            }
            have_gid = true;
        }
    }
    *gid = have_gid ? (gid_t) g : (gid_t) -1;
    if (have_uid) {
        *found = true;
        *uid = (uid_t) u;
    }
    return PMIX_SUCCESS;
}

bool pmix_server_event_may_reach(const pmix_notify_caddy_t *cd, const pmix_peer_t *recipient)
{
    pmix_user_t user;
    bool found, ok;
    uid_t uid = 0;
    gid_t gid = (gid_t) -1;

    if (NULL == cd) {
        return false;
    }
    /* a stamp that cannot be read names nobody we could admit - the
     * entry point refuses such an event, so this is only a backstop */
    if (PMIX_SUCCESS != pmix_server_event_raiser(cd->info, cd->ninfo, &found, &uid, &gid)) {
        return false;
    }
    /* every event a server delivers was stamped when it was raised
     * (notify_event in src/event), so one without a raiser is not ours to
     * deliver */
    if (!found) {
        return false;
    }
    if (0 == uid || geteuid() == uid) {
        return true;
    }
    if (NULL == recipient || NULL == recipient->info || NULL == recipient->nptr ||
        NULL == recipient->nptr->nspace) {
        return false;
    }
    /* a job's own processes always reach each other */
    if (0 == strncmp(cd->source.nspace, recipient->nptr->nspace, PMIX_MAX_NSLEN)) {
        return true;
    }
    if (NULL != cd->raiser_gids) {
        /* raised on this node: the groups its process was found to have
         * when it connected, as for any other access by that process */
        PMIX_CONSTRUCT(&user, pmix_user_t);
        user.uid = uid;
        user.gids = cd->raiser_gids;
        user.ngids = (uint16_t) ((UINT16_MAX < cd->raiser_ngids) ? UINT16_MAX
                                                                 : cd->raiser_ngids);
        ok = (PMIX_SUCCESS == pmix_server_access_check(&user, &recipient->nptr->access));
        /* the groups were borrowed */
        user.gids = NULL;
        user.ngids = 0;
        PMIX_DESTRUCT(&user);
        return ok;
    }
    /* relayed from another node: the groups the host registered for the
     * user, else the one group the stamp names */
    return pmix_server_access_permitted(uid, gid, recipient->nptr);
}

pmix_status_t pmix_server_event_raiser_groups(const pmix_peer_t *raiser, gid_t **gids,
                                              size_t *ngids)
{
    const gid_t *pg;
    size_t npg;
    gid_t egid;

    *gids = NULL;
    *ngids = 0;
    if (NULL == raiser || NULL == raiser->info) {
        return PMIX_ERR_BAD_PARAM;
    }
    egid = raiser->info->gid;
    pmix_server_process_groups(&raiser->kgroups, raiser->info->uid, &egid, &pg, &npg);
    if (0 == npg) {
        return PMIX_SUCCESS;
    }
    *gids = (gid_t *) malloc(npg * sizeof(gid_t));
    if (NULL == *gids) {
        return PMIX_ERR_NOMEM;
    }
    memcpy(*gids, pg, npg * sizeof(gid_t));
    *ngids = npg;
    return PMIX_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* acting on local processes                                           */
/* ------------------------------------------------------------------ */

pmix_peer_t *pmix_server_access_find_peer(const pmix_proc_t *proc)
{
    pmix_peer_t *peer;
    int n;

    if (NULL == proc) {
        return NULL;
    }
    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        /* a tool acting as a server lists the server it connected to
         * among its clients - that is not a requester to restrict */
        if (NULL == peer || peer == pmix_client_globals.myserver ||
            NULL == peer->info || NULL == peer->info->pname.nspace) {
            continue;
        }
        if (PMIX_CHECK_NSPACE(peer->info->pname.nspace, proc->nspace) &&
            peer->info->pname.rank == proc->rank) {
            return peer;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* data held on another node                                           */
/* ------------------------------------------------------------------ */

pmix_status_t pmix_server_access_approve(pmix_namespace_t *nptr, uid_t uid, gid_t gid)
{
    uint32_t *u, *g;
    size_t n;

    if (NULL == nptr) {
        return PMIX_ERR_BAD_PARAM;
    }
    for (n = 0; n < nptr->access.napv; n++) {
        if (nptr->access.apv_uids[n] == (uint32_t) uid &&
            nptr->access.apv_gids[n] == (uint32_t) gid) {
            return PMIX_SUCCESS;
        }
    }
    u = (uint32_t *) realloc(nptr->access.apv_uids, (nptr->access.napv + 1) * sizeof(uint32_t));
    if (NULL == u) {
        return PMIX_ERR_NOMEM;
    }
    nptr->access.apv_uids = u;
    g = (uint32_t *) realloc(nptr->access.apv_gids, (nptr->access.napv + 1) * sizeof(uint32_t));
    if (NULL == g) {
        return PMIX_ERR_NOMEM;
    }
    nptr->access.apv_gids = g;
    u[nptr->access.napv] = (uint32_t) uid;
    g[nptr->access.napv] = (uint32_t) gid;
    nptr->access.napv++;
    return PMIX_SUCCESS;
}

bool pmix_server_peer_may_use_copy(const pmix_peer_t *peer, const pmix_namespace_t *nptr)
{
    uid_t uid;
    size_t n;

    if (NULL == nptr) {
        return false;
    }
    if (nptr->access.registered) {
        return pmix_server_peer_permitted(peer, nptr);
    }
    if (NULL == peer || NULL == peer->info) {
        return false;
    }
    /* the server's own namespace describes the server, and is anyone's */
    if (NULL != pmix_globals.mypeer && pmix_globals.mypeer->nptr == nptr) {
        return true;
    }
    /* a job's own processes, root and our own user need no one's say-so */
    uid = peer->info->uid;
    if (peer->nptr == nptr || 0 == uid || geteuid() == uid) {
        return true;
    }
    for (n = 0; n < nptr->access.napv; n++) {
        if (nptr->access.apv_uids[n] == (uint32_t) uid &&
            nptr->access.apv_gids[n] == (uint32_t) peer->info->gid) {
            return true;
        }
    }
    return false;
}

bool pmix_server_peer_may_use_copy_nspace(const pmix_peer_t *peer, const char *nspace)
{
    pmix_namespace_t *ns;

    if (NULL == nspace || PMIx_Nspace_invalid(nspace)) {
        return true;
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL != ns->nspace && 0 == strcmp(nspace, ns->nspace)) {
            return pmix_server_peer_may_use_copy(peer, ns);
        }
    }
    /* we hold nothing for it */
    return true;
}

pmix_status_t pmix_server_access_check_remote(const pmix_namespace_t *nptr,
                                              const pmix_info_t *info, size_t ninfo)
{
    uint32_t uid = 0, gid = UINT32_MAX;
    const pmix_proc_t *requestor = NULL;
    bool haveuid = false;
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_USERID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &uid, PMIX_UINT32)) {
                return PMIX_ERR_BAD_PARAM;
            }
            haveuid = true;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GRPID)) {
            /* the group the requester's own server says it connected with */
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &gid, PMIX_UINT32)) {
                return PMIX_ERR_BAD_PARAM;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_REQUESTOR)) {
            if (PMIX_PROC != info[n].value.type || NULL == info[n].value.data.proc) {
                return PMIX_ERR_BAD_PARAM;
            }
            requestor = info[n].value.data.proc;
        }
    }
    /* no requester named: the host is asking for itself */
    if (!haveuid) {
        return PMIX_SUCCESS;
    }
    /* a job's own processes read their own job */
    if (NULL != requestor && NULL != nptr &&
        0 == strncmp(requestor->nspace, nptr->nspace, PMIX_MAX_NSLEN)) {
        return PMIX_SUCCESS;
    }
    if (pmix_server_access_permitted((uid_t) uid, (gid_t) gid, nptr)) {
        return PMIX_SUCCESS;
    }
    return PMIX_ERR_NO_PERMISSIONS;
}

pmix_status_t pmix_server_access_identify(const pmix_peer_t *peer, pmix_info_t **info,
                                          size_t *ninfo)
{
    pmix_info_t *iptr;
    pmix_proc_t me;
    uint32_t uid, gid;
    pid_t pid = 0;
    bool have_pid;
    size_t n, m, nkeep = 0;

    if (NULL == peer || NULL == peer->info || NULL == peer->info->pname.nspace) {
        return PMIX_ERR_BAD_PARAM;
    }
    for (n = 0; n < *ninfo; n++) {
        if (!pmix_server_is_identity_key((*info)[n].key) &&
            !PMIX_CHECK_KEY(&(*info)[n], PMIX_REQUESTOR)) {
            ++nkeep;
        }
    }
    have_pid = pmix_server_verified_pid(peer, &pid);
    PMIX_INFO_CREATE(iptr, nkeep + 4);
    if (NULL == iptr) {
        return PMIX_ERR_NOMEM;
    }
    m = 0;
    for (n = 0; n < *ninfo; n++) {
        if (!pmix_server_is_identity_key((*info)[n].key) &&
            !PMIX_CHECK_KEY(&(*info)[n], PMIX_REQUESTOR)) {
            PMIX_INFO_XFER(&iptr[m], &(*info)[n]);
            ++m;
        }
    }
    uid = (uint32_t) peer->info->uid;
    gid = (uint32_t) peer->info->gid;
    PMIX_LOAD_PROCID(&me, peer->info->pname.nspace, peer->info->pname.rank);
    PMIX_INFO_LOAD(&iptr[m], PMIX_USERID, &uid, PMIX_UINT32);
    ++m;
    PMIX_INFO_LOAD(&iptr[m], PMIX_GRPID, &gid, PMIX_UINT32);
    ++m;
    if (have_pid) {
        PMIX_INFO_LOAD(&iptr[m], PMIX_REQUESTOR_PID, &pid, PMIX_PID);
        ++m;
    }
    PMIX_INFO_LOAD(&iptr[m], PMIX_REQUESTOR, &me, PMIX_PROC);
    ++m;
    if (NULL != *info) {
        PMIX_INFO_FREE(*info, *ninfo);
    }
    *info = iptr;
    *ninfo = m;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_access_requester(const pmix_proc_t *requestor,
                                           const pmix_info_t *directives, size_t ndirs,
                                           pmix_peer_t **peer, bool *host, uid_t *uid,
                                           gid_t *gid)
{
    pmix_peer_t *rpeer;
    uint32_t u32 = 0, g32 = UINT32_MAX;
    bool have_uid = false, relayed = false;
    size_t n;

    *peer = NULL;
    *host = false;
    *uid = (uid_t) -1;
    *gid = (gid_t) -1;

    rpeer = (NULL == requestor) ? NULL : pmix_server_access_find_peer(requestor);
    if (NULL != rpeer) {
        *peer = rpeer;
        *uid = rpeer->info->uid;
        *gid = rpeer->info->gid;
        return PMIX_SUCCESS;
    }
    /* a request that is not from one of our clients or tools is our
     * host's own, and the host is not restricted - unless it says whom it
     * makes the request for, as a host relaying a request from another
     * node does (PMIX_MONITOR_PROXY, with the PMIX_USERID the requester's
     * own server gave it) */
    for (n = 0; NULL != directives && n < ndirs; n++) {
        if (PMIx_Check_key(directives[n].key, PMIX_USERID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&directives[n].value, &u32, PMIX_UINT32)) {
                return PMIX_ERR_BAD_PARAM;
            }
            have_uid = true;
        } else if (PMIx_Check_key(directives[n].key, PMIX_GRPID)) {
            /* the group the requester's own server says it connected with
             * - the one its access is judged by, absent groups the host
             * registered for that user */
            if (PMIX_SUCCESS != PMIx_Value_get_number(&directives[n].value, &g32, PMIX_UINT32)) {
                return PMIX_ERR_BAD_PARAM;
            }
        } else if (PMIx_Check_key(directives[n].key, PMIX_MONITOR_PROXY)) {
            relayed = true;
        }
    }
    if (have_uid) {
        *uid = (uid_t) u32;
        *gid = (gid_t) g32;
        return PMIX_SUCCESS;
    }
    if (relayed) {
        /* relayed for somebody, but not saying who - not the host's own */
        return PMIX_ERR_NO_PERMISSIONS;
    }
    *host = true;
    *uid = geteuid();
    *gid = getegid();
    return PMIX_SUCCESS;
}

bool pmix_server_access_requester_may(pmix_peer_t *peer, bool host, uid_t uid, gid_t gid,
                                      pmix_namespace_t *nptr)
{
    if (host) {
        return true;
    }
    if (NULL != peer) {
        return pmix_server_peer_permitted(peer, nptr);
    }
    return pmix_server_access_permitted(uid, gid, nptr);
}

/* ------------------------------------------------------------------ */
/* a namespace's owner and access list                                 */
/* ------------------------------------------------------------------ */

/* One id from a value holding a number of any integer type */
static pmix_status_t get_one_id(const pmix_value_t *val, uint32_t *id)
{
    if (PMIX_SUCCESS != PMIx_Value_get_number(val, id, PMIX_UINT32)) {
        return PMIX_ERR_BAD_PARAM;
    }
    return PMIX_SUCCESS;
}

/* The ids in a PMIX_ACCESS_USERIDS or PMIX_ACCESS_GRPIDS value: a data
 * array of numbers, or a single number. Names were resolved to numbers
 * where the value entered the library (pmix_server_normalize_ids). */
static pmix_status_t get_ids(const pmix_value_t *val, uint32_t **ids, size_t *nids)
{
    pmix_data_array_t *da;
    pmix_value_t elem;
    uint32_t *out;
    size_t n, esize;
    pmix_status_t rc;

    *ids = NULL;
    *nids = 0;
    if (PMIX_DATA_ARRAY != val->type) {
        out = (uint32_t *) malloc(sizeof(uint32_t));
        if (NULL == out) {
            return PMIX_ERR_NOMEM;
        }
        rc = get_one_id(val, &out[0]);
        if (PMIX_SUCCESS != rc) {
            free(out);
            return rc;
        }
        *ids = out;
        *nids = 1;
        return PMIX_SUCCESS;
    }
    da = val->data.darray;
    if (NULL == da || 0 == da->size) {
        return PMIX_SUCCESS;
    }
    if (NULL == da->array) {
        return PMIX_ERR_BAD_PARAM;
    }
    switch (da->type) {
    case PMIX_UINT32:
    case PMIX_INT32:
        esize = 4;
        break;
    case PMIX_UINT:
    case PMIX_INT:
        esize = sizeof(int);
        break;
    case PMIX_UINT64:
    case PMIX_INT64:
        esize = 8;
        break;
    case PMIX_UINT16:
    case PMIX_INT16:
        esize = 2;
        break;
    default:
        return PMIX_ERR_BAD_PARAM;
    }
    out = (uint32_t *) malloc(da->size * sizeof(uint32_t));
    if (NULL == out) {
        return PMIX_ERR_NOMEM;
    }
    for (n = 0; n < da->size; n++) {
        memset(&elem, 0, sizeof(elem));
        elem.type = da->type;
        memcpy(&elem.data, (char *) da->array + n * esize, esize);
        rc = get_one_id(&elem, &out[n]);
        if (PMIX_SUCCESS != rc) {
            free(out);
            return rc;
        }
    }
    *ids = out;
    *nids = da->size;
    return PMIX_SUCCESS;
}

static void replace_ids(uint32_t **dst, size_t *ndst, uint32_t *ids, size_t nids)
{
    if (NULL != *dst) {
        free(*dst);
    }
    *dst = ids;
    *ndst = nids;
}

/* Read a job's owner and access lists. The owner is read at the top
 * level and inside the host's own job-info array, never inside
 * PMIX_ACCESS_PERMISSIONS: inside that array only the two access-list
 * keys are read, and an array nested in it is not followed */
static pmix_status_t set_from(pmix_access_t *acc, const pmix_info_t *info, size_t ninfo,
                              bool in_jobinfo, bool in_perms, bool *uids_given,
                              bool *gids_given, bool *gid_given)
{
    pmix_data_array_t *da;
    pmix_status_t rc;
    uint32_t id, *ids;
    size_t n, nids;
    bool perms, jobinfo;

    for (n = 0; n < ninfo; n++) {
        if (!in_perms && PMIx_Check_key(info[n].key, PMIX_USERID)) {
            /* a host has always been able to register an owner of
             * another type and have it ignored - keep that, and let the
             * fallback owner stand. The access lists are strict */
            if (PMIX_SUCCESS == get_one_id(&info[n].value, &id)) {
                acc->uid = (uid_t) id;
                acc->source = PMIX_OWNER_REGISTERED;
            }
        } else if (!in_perms && PMIx_Check_key(info[n].key, PMIX_GRPID)) {
            if (PMIX_SUCCESS == get_one_id(&info[n].value, &id)) {
                acc->gid = (gid_t) id;
                *gid_given = true;
            }
        } else if (PMIx_Check_key(info[n].key, PMIX_ACCESS_USERIDS)) {
            rc = get_ids(&info[n].value, &ids, &nids);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
            replace_ids(&acc->uids, &acc->nuids, ids, nids);
            *uids_given = true;
        } else if (PMIx_Check_key(info[n].key, PMIX_ACCESS_GRPIDS)) {
            rc = get_ids(&info[n].value, &ids, &nids);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
            replace_ids(&acc->gids, &acc->ngids, ids, nids);
            *gids_given = true;
        } else if (in_perms) {
            /* nothing else in an access list says anything about access */
            continue;
        } else {
            /* the permissions arrive as an array of pmix_info_t, and a
             * host may send the job's info - permissions included -
             * inside a job-info array */
            perms = PMIx_Check_key(info[n].key, PMIX_ACCESS_PERMISSIONS);
            jobinfo = !in_jobinfo && PMIx_Check_key(info[n].key, PMIX_JOB_INFO_ARRAY);
            if (!perms && !jobinfo) {
                continue;
            }
            if (PMIX_DATA_ARRAY != info[n].value.type ||
                NULL == (da = info[n].value.data.darray) || PMIX_INFO != da->type ||
                (0 < da->size && NULL == da->array)) {
                if (perms) {
                    return PMIX_ERR_BAD_PARAM;
                }
                continue;
            }
            rc = set_from(acc, (pmix_info_t *) da->array, da->size, in_jobinfo || jobinfo,
                          perms, uids_given, gids_given, gid_given);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
        }
    }
    return PMIX_SUCCESS;
}

void pmix_server_access_construct(pmix_access_t *acc)
{
    memset(acc, 0, sizeof(*acc));
    acc->registered = false;
    acc->source = PMIX_OWNER_UNKNOWN;
    acc->uid = geteuid();
    acc->gid = getegid();
}

void pmix_server_access_destruct(pmix_access_t *acc)
{
    free(acc->uids);
    free(acc->gids);
    free(acc->apv_uids);
    free(acc->apv_gids);
    pmix_server_access_construct(acc);
}

/* Read what a registration says about a job's owner and access lists
 * into chg, starting from base, and check it against the processes nptr
 * (if given) already holds. Nothing but chg is changed */
static pmix_status_t check(const pmix_access_t *base, const pmix_namespace_t *nptr,
                           const pmix_info_t *info, size_t ninfo, pmix_access_change_t *chg,
                           pmix_rank_info_t **misfit, pmix_access_t *named)
{
    pmix_info_t *resolved = NULL;
    pmix_rank_info_t *rinfo;
    size_t nresolved = 0;
    pmix_status_t rc;

    memset(chg, 0, sizeof(*chg));
    if (NULL == info || 0 == ninfo) {
        chg->empty = true;
        return PMIX_SUCCESS;
    }
    /* a host may name users and groups; only their numbers are kept */
    rc = pmix_server_normalize_ids(info, ninfo, &resolved, &nresolved);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    if (NULL != resolved) {
        info = resolved;
        ninfo = nresolved;
    }
    /* work on a copy, so a malformed entry changes nothing */
    chg->acc = *base;
    chg->acc.uids = NULL;
    chg->acc.nuids = 0;
    chg->acc.gids = NULL;
    chg->acc.ngids = 0;
    rc = set_from(&chg->acc, info, ninfo, false, false, &chg->uids_given, &chg->gids_given,
                  &chg->gid_given);
    if (NULL != resolved) {
        PMIx_Info_free(resolved, nresolved);
    }
    /* A job's processes are all of one user and one group, which is its
     * owner's - see _register_client. A host may register the processes
     * before the job, so an owner named now must be theirs */
    if (PMIX_SUCCESS == rc && NULL != nptr) {
        PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {
            if ((PMIX_OWNER_UNKNOWN != chg->acc.source && rinfo->uid != chg->acc.uid) ||
                ((chg->gid_given || nptr->owner_gid_known) && rinfo->gid != chg->acc.gid)) {
                if (NULL != misfit) {
                    *misfit = rinfo;
                }
                if (NULL != named) {
                    /* (gid_t) -1 for a group not given - see owner_mismatch */
                    named->uid = chg->acc.uid;
                    named->gid = (chg->gid_given || nptr->owner_gid_known) ? chg->acc.gid
                                                                            : (gid_t) -1;
                }
                rc = PMIX_ERR_BAD_PARAM;
                break;
            }
        }
    }
    if (PMIX_SUCCESS != rc) {
        pmix_server_access_change_free(chg);
    }
    return rc;
}

/* Put a checked change into acc - and nptr, if given. Takes chg's lists */
static void apply(pmix_access_t *acc, pmix_namespace_t *nptr, pmix_access_change_t *chg)
{
    acc->registered = true;
    if (chg->empty) {
        return;
    }
    acc->source = chg->acc.source;
    acc->uid = chg->acc.uid;
    acc->gid = chg->acc.gid;
    if (NULL != nptr && chg->gid_given) {
        nptr->owner_gid_known = true;
    }
    /* a list the registration did not mention is kept as it was */
    if (chg->uids_given) {
        replace_ids(&acc->uids, &acc->nuids, chg->acc.uids, chg->acc.nuids);
        chg->acc.uids = NULL;
        chg->acc.nuids = 0;
    }
    if (chg->gids_given) {
        replace_ids(&acc->gids, &acc->ngids, chg->acc.gids, chg->acc.ngids);
        chg->acc.gids = NULL;
        chg->acc.ngids = 0;
    }
    pmix_server_access_change_free(chg);
}

static pmix_status_t load(pmix_access_t *acc, const pmix_info_t *info, size_t ninfo)
{
    pmix_access_change_t chg;
    pmix_status_t rc;

    if (NULL == acc) {
        return PMIX_ERR_BAD_PARAM;
    }
    rc = check(acc, NULL, info, ninfo, &chg, NULL, NULL);
    if (PMIX_SUCCESS == rc) {
        apply(acc, NULL, &chg);
    }
    return rc;
}

void pmix_server_access_change_free(pmix_access_change_t *chg)
{
    /* only the lists are chg's own - the approval lists are base's */
    free(chg->acc.uids);
    free(chg->acc.gids);
    chg->acc.uids = NULL;
    chg->acc.nuids = 0;
    chg->acc.gids = NULL;
    chg->acc.ngids = 0;
}

pmix_status_t pmix_server_access_load(pmix_access_t *acc, const pmix_info_t *info, size_t ninfo)
{
    return load(acc, info, ninfo);
}

pmix_status_t pmix_server_access_prepare(const pmix_namespace_t *nptr, const pmix_info_t *info,
                                         size_t ninfo, pmix_access_change_t *chg,
                                         pmix_rank_info_t **misfit, pmix_access_t *named)
{
    pmix_access_t fresh;

    if (NULL != nptr) {
        return check(&nptr->access, nptr, info, ninfo, chg, misfit, named);
    }
    pmix_server_access_construct(&fresh);
    return check(&fresh, NULL, info, ninfo, chg, misfit, named);
}

void pmix_server_access_apply(pmix_namespace_t *nptr, pmix_access_change_t *chg)
{
    apply(&nptr->access, nptr, chg);
}

void pmix_server_access_set_owner(pmix_namespace_t *nptr, uid_t uid, gid_t gid,
                                  pmix_owner_source_t source)
{
    if (NULL == nptr) {
        return;
    }
    nptr->access.registered = true;
    /* A stronger source replaces a weaker one, and an equal one does not:
     * the first client registered names the owner, and the others must
     * be the same user (pmix_server_access_owner_fits) */
    if (source > nptr->access.source) {
        nptr->access.uid = uid;
        nptr->access.source = source;
    }
    /* The group is given apart from the user - a host may name the user
     * alone - so it is taken from the first source that gives one */
    if (!nptr->owner_gid_known) {
        nptr->access.gid = gid;
        nptr->owner_gid_known = true;
    }
}

bool pmix_server_access_owner_fits(const pmix_namespace_t *nptr, uid_t uid, gid_t gid)
{
    if (PMIX_OWNER_UNKNOWN != nptr->access.source && uid != nptr->access.uid) {
        return false;
    }
    if (nptr->owner_gid_known && gid != nptr->access.gid) {
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* sessions                                                            */
/* ------------------------------------------------------------------ */

static void sescon(pmix_server_session_t *p)
{
    p->sid = UINT32_MAX;
    pmix_server_access_construct(&p->access);
}
static void sesdes(pmix_server_session_t *p)
{
    pmix_server_access_destruct(&p->access);
}
PMIX_CLASS_INSTANCE(pmix_server_session_t, pmix_list_item_t, sescon, sesdes);

static pmix_server_session_t *find_session(uint32_t sid)
{
    pmix_server_session_t *s;

    PMIX_LIST_FOREACH (s, &pmix_server_globals.sessions, pmix_server_session_t) {
        if (sid == s->sid) {
            return s;
        }
    }
    return NULL;
}

pmix_status_t pmix_server_session_prepare(uint32_t sid, const pmix_info_t *info, size_t ninfo,
                                          pmix_access_change_t *chg)
{
    pmix_server_session_t *s = find_session(sid);
    pmix_access_t fresh;

    if (NULL != s) {
        return check(&s->access, NULL, info, ninfo, chg, NULL, NULL);
    }
    pmix_server_access_construct(&fresh);
    return check(&fresh, NULL, info, ninfo, chg, NULL, NULL);
}

pmix_status_t pmix_server_session_apply(uint32_t sid, pmix_access_change_t *chg)
{
    pmix_server_session_t *s = find_session(sid);

    if (NULL == s) {
        s = PMIX_NEW(pmix_server_session_t);
        if (NULL == s) {
            pmix_server_access_change_free(chg);
            return PMIX_ERR_NOMEM;
        }
        s->sid = sid;
        pmix_list_append(&pmix_server_globals.sessions, &s->super);
    }
    apply(&s->access, NULL, chg);
    return PMIX_SUCCESS;
}

void pmix_server_session_remove(uint32_t sid)
{
    pmix_server_session_t *s = find_session(sid);

    if (NULL != s) {
        pmix_list_remove_item(&pmix_server_globals.sessions, &s->super);
        PMIX_RELEASE(s);
    }
}

bool pmix_server_peer_may_read_session(const pmix_peer_t *peer, uint32_t sid)
{
    pmix_server_session_t *s;
    pmix_namespace_t *ns;

    if (NULL == peer || NULL == peer->info) {
        return false;
    }
    s = find_session(sid);
    if (peer_id_permitted(peer, (NULL == s) ? NULL : &s->access)) {
        return true;
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (sid == ns->sessionid && ns->access.registered &&
            pmix_server_peer_permitted(peer, ns)) {
            return true;
        }
    }
    return false;
}
