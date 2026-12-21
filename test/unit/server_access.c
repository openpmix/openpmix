/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for access to a namespace by user and group -
 * src/server/pmix_server_access.c, and the places a job's owner and
 * access list are recorded. See docs/hosts/access-control.rst.
 *
 * A job has an owner and may name further users and groups allowed to
 * access it. A requester is allowed if it is root, runs as the server's
 * own user, is the owner, is a listed user, or belongs to a listed group.
 *
 * Test cases:
 *
 *   registration naming an owner and an access list -> recorded
 *   the same inside a PMIX_JOB_INFO_ARRAY              -> recorded
 *   a PMIX_USERID/PMIX_GRPID inside
 *   PMIX_ACCESS_PERMISSIONS - after the host's owner,
 *   alone, nested, or inside a job-info array          -> not the owner;
 *                                                         the list is still
 *                                                         recorded
 *   an access list given by name                       -> resolved to
 *                                                         numbers; the
 *                                                         host's array is
 *                                                         left as it was
 *   an access list naming nobody                       -> registration
 *                                                         refused
 *   an owner that is not a number                      -> ignored, as it
 *                                                         always has been
 *   a malformed PMIX_ACCESS_PERMISSIONS                -> registration
 *                                                         refused, and no
 *                                                         namespace left
 *   no owner registered, a client registered           -> the client's
 *                                                         user and group
 *                                                         own it; a later
 *                                                         client or owner of
 *                                                         another user or
 *                                                         group is refused
 *   an owner registered, then clients                  -> each must be its
 *                                                         user (and group,
 *                                                         where named or
 *                                                         given by the
 *                                                         first)
 *   no owner and no client                             -> only root and
 *                                                         the server's user
 *   an update naming a new list                        -> replaces it; one
 *                                                         not naming a list
 *                                                         keeps it
 *   a re-registration naming a new owner, group and
 *   list, with a malformed PMIX_USER_GRPIDS            -> refused; the job's
 *                                                         owner and lists as
 *                                                         they were
 *   an update with job data but no job size, naming
 *   a new owner                                        -> refused; the owner
 *                                                         as it was
 *   an update for a job never registered               -> refused, no
 *                                                         namespace left
 *   the rule                                           -> each branch
 *   a user's groups                                    -> only what the host
 *                                                         gives: never looked
 *                                                         up, never refreshed
 *   a user registered with PMIX_USER_GRPIDS            -> the host's groups
 *                                                         kept; dropped on
 *                                                         deregistration
 *   ... with one PMIX_GRPID                            -> that group alone
 *   ... with a PMIX_GRPID array                        -> refused
 *   ... with neither                                   -> no record
 *   a job registered with PMIX_USER_GRPIDS             -> its owner's groups
 *                                                         recorded; without,
 *                                                         nothing
 *   a requester with no record                         -> judged by the group
 *                                                         its request is made
 *                                                         under
 *   a job's rule as a host keeps it
 *   (pmix_server_access_load)                          -> names resolved; a
 *                                                         malformed list
 *                                                         changes nothing;
 *                                                         groups count only
 *                                                         if the job names
 *                                                         them
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"

#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ids no real account should have */
#define ACC_OWNER   4242
#define ACC_OGROUP  4343
#define ACC_USER    5151
#define ACC_GROUP   6161
#define ACC_STRANGER 9999
#define ACC_CLIENT  7000

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        npass++;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        nfail++;
    }
}

/* A blocking round trip through the progress thread: anything queued
 * ahead of it has run when it returns */
static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "access-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

static pmix_namespace_t *find_ns(const char *name)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, name)) {
            return ns;
        }
    }
    return NULL;
}

static bool registered(pmix_status_t rc)
{
    return PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc;
}

/* A registration (nlocal zero or more) also carries the job's size,
 * PMIX_JOB_SIZE = nlocal. The caller's entries are passed as they are,
 * in a view one entry longer, and the view's entries are copied back
 * afterwards - so a case that checks the library left the caller's
 * array as it was still sees anything the library changed in it */
static pmix_status_t reg(const char *name, int nlocal, pmix_info_t *info, size_t ninfo)
{
    pmix_nspace_t ns;
    pmix_status_t rc;
    pmix_info_t *view;
    uint32_t jsize = (uint32_t) nlocal;

    PMIX_LOAD_NSPACE(ns, name);
    if (0 > nlocal) {
        rc = PMIx_server_register_nspace(ns, nlocal, info, ninfo, NULL, NULL);
        progress_barrier();
        return rc;
    }
    view = (pmix_info_t *) calloc(ninfo + 1, sizeof(pmix_info_t));
    if (NULL == view) {
        return PMIX_ERR_NOMEM;
    }
    if (0 < ninfo) {
        memcpy(view, info, ninfo * sizeof(pmix_info_t));
    }
    PMIX_INFO_LOAD(&view[ninfo], PMIX_JOB_SIZE, &jsize, PMIX_UINT32);
    rc = PMIx_server_register_nspace(ns, nlocal, view, ninfo + 1, NULL, NULL);
    progress_barrier();
    if (0 < ninfo) {
        memcpy(info, view, ninfo * sizeof(pmix_info_t));
    }
    PMIX_INFO_DESTRUCT(&view[ninfo]);
    free(view);
    return rc;
}

/* an info whose value is a data array of uint32 ids */
static void load_ids(pmix_info_t *info, const char *key, const uint32_t *ids, size_t n)
{
    pmix_data_array_t *da;

    PMIX_DATA_ARRAY_CREATE(da, n, PMIX_UINT32);
    memcpy(da->array, ids, n * sizeof(uint32_t));
    PMIX_INFO_LOAD(info, key, da, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_FREE(da);
}

/* PMIX_ACCESS_PERMISSIONS holding the given entries */
static void load_perms(pmix_info_t *info, pmix_info_t *entries, size_t n)
{
    pmix_data_array_t da;

    da.type = PMIX_INFO;
    da.size = n;
    da.array = entries;
    PMIX_INFO_LOAD(info, PMIX_ACCESS_PERMISSIONS, &da, PMIX_DATA_ARRAY);
}

static bool has_id(const uint32_t *ids, size_t n, uint32_t id)
{
    size_t m;

    for (m = 0; m < n; m++) {
        if (ids[m] == id) {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */

static void test_registered_policy(void)
{
    pmix_info_t info[3], perms[2];
    uint32_t uid = ACC_OWNER, gid = ACC_OGROUP, user = ACC_USER, group = ACC_GROUP;
    pmix_namespace_t *ns;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_GRPID, &gid, PMIX_UINT32);
    load_ids(&perms[0], PMIX_ACCESS_USERIDS, &user, 1);
    load_ids(&perms[1], PMIX_ACCESS_GRPIDS, &group, 1);
    load_perms(&info[2], perms, 2);
    rc = reg("acc-a", 1, info, 3);
    report("a job naming an owner and an access list registers", registered(rc));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);
    PMIX_INFO_DESTRUCT(&perms[0]);
    PMIX_INFO_DESTRUCT(&perms[1]);

    ns = find_ns("acc-a");
    report("its owner is recorded",
           NULL != ns && PMIX_OWNER_REGISTERED == ns->access.source &&
           ACC_OWNER == ns->access.uid && ACC_OGROUP == ns->access.gid);
    report("its access list is recorded",
           NULL != ns && 1 == ns->access.nuids && ACC_USER == ns->access.uids[0] &&
           1 == ns->access.ngids && ACC_GROUP == ns->access.gids[0]);
    if (NULL == ns) {
        return;
    }

    /* the rule */
    report("the owner is allowed", pmix_server_access_permitted(ACC_OWNER, (gid_t) -1, ns));
    report("a listed user is allowed", pmix_server_access_permitted(ACC_USER, (gid_t) -1, ns));
    report("anyone else is refused", !pmix_server_access_permitted(ACC_STRANGER, (gid_t) -1, ns));
    report("root is allowed", pmix_server_access_permitted(0, (gid_t) -1, ns));
    report("the server's own user is allowed",
           pmix_server_access_permitted(geteuid(), (gid_t) -1, ns));

    /* an update naming a new user list replaces it, and leaves the
     * group list alone */
    user = ACC_USER + 1;
    load_ids(&perms[0], PMIX_ACCESS_USERIDS, &user, 1);
    load_perms(&info[0], perms, 1);
    rc = reg("acc-a", -1, info, 1);
    report("an update naming a new user list is accepted", registered(rc));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&perms[0]);
    report("the new list replaces the old",
           1 == ns->access.nuids && ACC_USER + 1 == ns->access.uids[0] &&
           !pmix_server_access_permitted(ACC_USER, (gid_t) -1, ns));
    report("the list the update did not name is kept",
           1 == ns->access.ngids && ACC_GROUP == ns->access.gids[0]);
    report("and so is the owner",
           PMIX_OWNER_REGISTERED == ns->access.source && ACC_OWNER == ns->access.uid);

    /* a registration that names another owner, group and user list
     * along with a malformed group list for the owner is refused before
     * anything changes */
    {
        uint32_t other = ACC_OWNER + 50, ogroup = ACC_OGROUP + 50, stranger = ACC_STRANGER;
        pmix_info_t bad[4];
        bool flag = true;

        PMIX_INFO_LOAD(&bad[0], PMIX_USERID, &other, PMIX_UINT32);
        PMIX_INFO_LOAD(&bad[1], PMIX_GRPID, &ogroup, PMIX_UINT32);
        load_ids(&perms[0], PMIX_ACCESS_USERIDS, &stranger, 1);
        load_perms(&bad[2], perms, 1);
        PMIX_INFO_LOAD(&bad[3], PMIX_USER_GRPIDS, &flag, PMIX_BOOL);
        rc = reg("acc-a", 1, bad, 4);
        PMIX_INFO_DESTRUCT(&bad[0]);
        PMIX_INFO_DESTRUCT(&bad[1]);
        PMIX_INFO_DESTRUCT(&bad[2]);
        PMIX_INFO_DESTRUCT(&bad[3]);
        PMIX_INFO_DESTRUCT(&perms[0]);
        report("a registration with a malformed owner's group list is refused",
               PMIX_ERR_BAD_PARAM == rc);
        report("...and leaves the job's owner and lists as they were",
               PMIX_OWNER_REGISTERED == ns->access.source && ACC_OWNER == ns->access.uid &&
               ACC_OGROUP == ns->access.gid && 1 == ns->access.nuids &&
               ACC_USER + 1 == ns->access.uids[0] && 1 == ns->access.ngids &&
               ACC_GROUP == ns->access.gids[0]);
    }

    /* an update that brings job data without the job's size to a job
     * registered without it is refused - and refused before the owner
     * it names is recorded */
    {
        uint32_t owner = ACC_OWNER, other = ACC_OWNER + 60;
        pmix_info_t first[2], upd[2], *iptr;
        pmix_data_array_t *da;
        pmix_namespace_t *nd;
        pmix_nspace_t nsname;

        PMIX_INFO_LOAD(&first[0], PMIX_REGISTER_NODATA, NULL, PMIX_BOOL);
        PMIX_INFO_LOAD(&first[1], PMIX_USERID, &owner, PMIX_UINT32);
        PMIX_LOAD_NSPACE(nsname, "acc-nodata");
        rc = PMIx_server_register_nspace(nsname, 1, first, 2, NULL, NULL);
        progress_barrier();
        PMIX_INFO_DESTRUCT(&first[0]);
        PMIX_INFO_DESTRUCT(&first[1]);
        report("a job registered without its data is accepted", registered(rc));
        nd = find_ns("acc-nodata");

        PMIX_INFO_LOAD(&upd[0], PMIX_USERID, &other, PMIX_UINT32);
        da = PMIx_Data_array_create(1, PMIX_INFO);
        iptr = (pmix_info_t *) da->array;
        PMIX_INFO_LOAD(&iptr[0], PMIX_HOSTNAME, "acc-host", PMIX_STRING);
        PMIX_INFO_CONSTRUCT(&upd[1]);
        PMIX_LOAD_KEY(upd[1].key, PMIX_JOB_INFO_ARRAY);
        upd[1].value.type = PMIX_DATA_ARRAY;
        upd[1].value.data.darray = da;
        rc = reg("acc-nodata", -1, upd, 2);
        PMIX_INFO_DESTRUCT(&upd[0]);
        PMIX_INFO_DESTRUCT(&upd[1]);
        report("an update with job data but no job size is refused", PMIX_ERR_BAD_PARAM == rc);
        report("...and leaves the job's owner as it was",
               NULL != nd && PMIX_OWNER_REGISTERED == nd->access.source &&
               ACC_OWNER == nd->access.uid);
    }

    /* an update for a job this server does not hold is refused, and
     * leaves no record of the owner it named */
    {
        uint32_t other = ACC_OWNER + 70;
        pmix_info_t upd;

        PMIX_INFO_LOAD(&upd, PMIX_USERID, &other, PMIX_UINT32);
        rc = reg("acc-never", -1, &upd, 1);
        PMIX_INFO_DESTRUCT(&upd);
        report("an update for a job never registered is refused", PMIX_ERR_NOT_FOUND == rc);
        report("...and leaves no namespace behind", NULL == find_ns("acc-never"));
    }
}

static void test_job_info_array(void)
{
    pmix_info_t job[2], perms[1], info;
    pmix_data_array_t da;
    uint32_t uid = ACC_OWNER + 3, group = ACC_GROUP + 3;
    pmix_namespace_t *ns;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&job[0], PMIX_USERID, &uid, PMIX_UINT32);
    load_ids(&perms[0], PMIX_ACCESS_GRPIDS, &group, 1);
    load_perms(&job[1], perms, 1);
    da.type = PMIX_INFO;
    da.size = 2;
    da.array = job;
    PMIX_INFO_LOAD(&info, PMIX_JOB_INFO_ARRAY, &da, PMIX_DATA_ARRAY);
    rc = reg("acc-e", 1, &info, 1);
    report("a job giving them inside a job-info array registers", registered(rc));
    PMIX_INFO_DESTRUCT(&info);
    PMIX_INFO_DESTRUCT(&job[0]);
    PMIX_INFO_DESTRUCT(&job[1]);
    PMIX_INFO_DESTRUCT(&perms[0]);
    ns = find_ns("acc-e");
    report("the owner and list inside a job-info array are recorded",
           NULL != ns && ACC_OWNER + 3 == ns->access.uid && 1 == ns->access.ngids &&
           ACC_GROUP + 3 == ns->access.gids[0]);
}

/* An identity inside PMIX_ACCESS_PERMISSIONS is not read as the owner.
 * A host registers that array with the job as the spawn gave it - PRRTE
 * does, after its own owner keys - and only the two access-list keys are
 * read there. Without the change, each registration below took its
 * owner from inside the access list. */
static void test_perms_owner(void)
{
    pmix_info_t info[3], perms[3], inner, job;
    pmix_data_array_t da;
    uint32_t uid = ACC_OWNER, gid = ACC_OGROUP, user = ACC_USER;
    uint32_t stranger = ACC_STRANGER;
    pmix_access_t acc;
    pmix_namespace_t *ns;
    pmix_status_t rc;

    /* the host's owner first, then the requester's array - the order a
     * host that registers a spawn's access list uses */
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_GRPID, &gid, PMIX_UINT32);
    PMIX_INFO_LOAD(&perms[0], PMIX_USERID, &stranger, PMIX_UINT32);
    PMIX_INFO_LOAD(&perms[1], PMIX_GRPID, &stranger, PMIX_UINT32);
    load_ids(&perms[2], PMIX_ACCESS_USERIDS, &user, 1);
    load_perms(&info[2], perms, 3);
    rc = reg("acc-perms-owner", 1, info, 3);
    report("a job whose access list carries an owner registers", registered(rc));
    ns = find_ns("acc-perms-owner");
    report("the host's owner stands, not the one inside the access list",
           NULL != ns && PMIX_OWNER_REGISTERED == ns->access.source &&
           ACC_OWNER == ns->access.uid && ACC_OGROUP == ns->access.gid);
    report("the access list itself is still recorded",
           NULL != ns && 1 == ns->access.nuids && ACC_USER == ns->access.uids[0]);
    report("and the uid inside the access list is not granted access",
           NULL != ns && !pmix_server_access_permitted(ACC_STRANGER, (gid_t) -1, ns));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);

    /* with no owner of the host's, the array still does not supply one */
    load_perms(&info[0], perms, 1);
    rc = reg("acc-perms-owner2", 1, info, 1);
    ns = find_ns("acc-perms-owner2");
    report("an owner inside the access list is not registered as the owner",
           registered(rc) && NULL != ns && PMIX_OWNER_REGISTERED != ns->access.source &&
           ACC_STRANGER != ns->access.uid);
    PMIX_INFO_DESTRUCT(&info[0]);

    /* nor does an array nested inside it */
    load_perms(&inner, perms, 1);
    load_perms(&info[0], &inner, 1);
    rc = reg("acc-perms-owner3", 1, info, 1);
    ns = find_ns("acc-perms-owner3");
    report("an access list nested in another names no owner",
           registered(rc) && NULL != ns && PMIX_OWNER_REGISTERED != ns->access.source &&
           ACC_STRANGER != ns->access.uid);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&inner);

    /* nor one inside a job-info array, where the host's own owner is read */
    load_perms(&info[0], perms, 1);
    da.type = PMIX_INFO;
    da.size = 1;
    da.array = info;
    PMIX_INFO_LOAD(&job, PMIX_JOB_INFO_ARRAY, &da, PMIX_DATA_ARRAY);
    rc = reg("acc-perms-owner4", 1, &job, 1);
    ns = find_ns("acc-perms-owner4");
    report("an access list inside a job-info array names no owner",
           registered(rc) && NULL != ns && PMIX_OWNER_REGISTERED != ns->access.source &&
           ACC_STRANGER != ns->access.uid);
    PMIX_INFO_DESTRUCT(&job);
    PMIX_INFO_DESTRUCT(&info[0]);

    /* and the same for a host keeping the rule itself */
    pmix_server_access_construct(&acc);
    load_perms(&info[0], perms, 3);
    rc = pmix_server_access_load(&acc, info, 1);
    report("a host loading such an access list gets the list and no owner",
           PMIX_SUCCESS == rc && PMIX_OWNER_REGISTERED != acc.source &&
           ACC_STRANGER != acc.uid && ACC_STRANGER != acc.gid && 1 == acc.nuids &&
           ACC_USER == acc.uids[0]);
    PMIX_INFO_DESTRUCT(&info[0]);
    pmix_server_access_destruct(&acc);

    PMIX_INFO_DESTRUCT(&perms[0]);
    PMIX_INFO_DESTRUCT(&perms[1]);
    PMIX_INFO_DESTRUCT(&perms[2]);
}

static void test_names(void)
{
    struct passwd *pw = getpwuid(geteuid());
    struct group *gr = getgrgid(getegid());
    pmix_info_t info[2];
    pmix_data_array_t *da;
    pmix_namespace_t *ns;
    pmix_status_t rc;
    char **names;

    if (NULL == pw || NULL == pw->pw_name || NULL == gr || NULL == gr->gr_name) {
        fprintf(stdout, "  SKIP: this process's user or group has no name\n");
        return;
    }
    /* a data array of user names, and a single group name */
    PMIX_DATA_ARRAY_CREATE(da, 1, PMIX_STRING);
    names = (char **) da->array;
    names[0] = strdup(pw->pw_name);
    PMIX_INFO_LOAD(&info[0], PMIX_ACCESS_USERIDS, da, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_FREE(da);
    PMIX_INFO_LOAD(&info[1], PMIX_ACCESS_GRPIDS, gr->gr_name, PMIX_STRING);
    rc = reg("acc-b", 1, info, 2);
    report("a job whose access list is given by name registers", registered(rc));
    report("the host's array is left as it was",
           PMIX_DATA_ARRAY == info[0].value.type &&
           PMIX_STRING == info[0].value.data.darray->type &&
           PMIX_STRING == info[1].value.type);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    ns = find_ns("acc-b");
    report("the names are recorded as numbers",
           NULL != ns && has_id(ns->access.uids, ns->access.nuids, (uint32_t) geteuid()) &&
           has_id(ns->access.gids, ns->access.ngids, (uint32_t) getegid()));

    PMIX_INFO_LOAD(&info[0], PMIX_ACCESS_GRPIDS, "access-ut-no-such-group", PMIX_STRING);
    rc = reg("acc-b2", 1, info, 1);
    report("an access list naming no group is refused", PMIX_ERR_NOT_FOUND == rc);
    PMIX_INFO_DESTRUCT(&info[0]);
}

static void test_malformed(void)
{
    pmix_info_t info;
    bool flag = true;
    pmix_status_t rc;
    pmix_byte_object_t notuid = {.bytes = (char *) "not-a-uid", .size = 9};
    pmix_namespace_t *ns;

    /* an owner that is not a number has always been ignored */
    PMIX_INFO_LOAD(&info, PMIX_USERID, &notuid, PMIX_BYTE_OBJECT);
    rc = reg("acc-oddowner", 1, &info, 1);
    ns = find_ns("acc-oddowner");
    report("an owner that is not a number is ignored, and the job registers",
           registered(rc) && NULL != ns && PMIX_OWNER_UNKNOWN == ns->access.source);
    PMIX_INFO_DESTRUCT(&info);

    PMIX_INFO_LOAD(&info, PMIX_ACCESS_PERMISSIONS, &flag, PMIX_BOOL);
    rc = reg("acc-bad", 1, &info, 1);
    report("a PMIX_ACCESS_PERMISSIONS that is not an info array is refused",
           PMIX_ERR_BAD_PARAM == rc);
    report("and leaves no namespace behind", NULL == find_ns("acc-bad"));
    PMIX_INFO_DESTRUCT(&info);
}

static pmix_status_t reg_client(const char *name, pmix_rank_t rank, uid_t uid, gid_t gid)
{
    pmix_proc_t proc;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&proc, name, rank);
    rc = PMIx_server_register_client(&proc, uid, gid, NULL, NULL, NULL);
    progress_barrier();
    return rc;
}

static bool holds_rank(pmix_namespace_t *ns, pmix_rank_t rank)
{
    pmix_rank_info_t *info;

    if (NULL == ns) {
        return false;
    }
    PMIX_LIST_FOREACH (info, &ns->ranks, pmix_rank_info_t) {
        if (info->pname.rank == rank) {
            return true;
        }
    }
    return false;
}

/* A blocking registration that succeeds answers
 * PMIX_OPERATION_SUCCEEDED (see registered()).
 *
 * A job is one user's and one group's: the owner the host names, or the
 * first client registered. A client or an owner that says otherwise is
 * refused, and changes nothing */
static void test_owner_fallback(void)
{
    pmix_info_t info[2];
    uint32_t uid = ACC_CLIENT + 100, cuid = ACC_CLIENT, cgid = ACC_CLIENT + 1;
    pmix_namespace_t *ns;
    pmix_status_t rc;

    /* a client registered before its job: the job belongs to its user */
    rc = reg_client("acc-c", 0, ACC_CLIENT, ACC_CLIENT + 1);
    ns = find_ns("acc-c");
    report("with no owner registered, the client's user owns the job",
           registered(rc) && NULL != ns && PMIX_OWNER_FROM_CLIENT == ns->access.source &&
           ACC_CLIENT == ns->access.uid && ACC_CLIENT + 1 == ns->access.gid &&
           pmix_server_access_permitted(ACC_CLIENT, (gid_t) -1, ns));

    rc = reg_client("acc-c", 1, ACC_CLIENT + 5, ACC_CLIENT + 1);
    report("a second client of another user is refused, and not listed",
           PMIX_ERR_BAD_PARAM == rc && !holds_rank(ns, 1) && ACC_CLIENT == ns->access.uid);
    rc = reg_client("acc-c", 1, ACC_CLIENT, ACC_CLIENT + 6);
    report("a second client of another group is refused, and not listed",
           PMIX_ERR_BAD_PARAM == rc && !holds_rank(ns, 1) && ACC_CLIENT + 1 == ns->access.gid);
    rc = reg_client("acc-c", 0, ACC_CLIENT + 5, ACC_CLIENT + 6);
    report("the first client registered again as another user is refused",
           PMIX_ERR_BAD_PARAM == rc && ACC_CLIENT == ns->access.uid &&
           ACC_CLIENT + 1 == ns->access.gid);
    rc = reg_client("acc-c", 1, ACC_CLIENT, ACC_CLIENT + 1);
    report("a second client of the job's user and group is taken",
           registered(rc) && holds_rank(ns, 1));

    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uid, PMIX_UINT32);
    rc = reg("acc-c", 2, info, 1);
    PMIX_INFO_DESTRUCT(&info[0]);
    report("an owner that is not its clients' user is refused, and changes nothing",
           PMIX_ERR_BAD_PARAM == rc && NULL != find_ns("acc-c") &&
           PMIX_OWNER_FROM_CLIENT == ns->access.source && ACC_CLIENT == ns->access.uid);
    uid = ACC_CLIENT + 6;
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &cuid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_GRPID, &uid, PMIX_UINT32);
    rc = reg("acc-c", 2, info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    report("an owner of its clients' user but not their group is refused",
           PMIX_ERR_BAD_PARAM == rc && ACC_CLIENT + 1 == ns->access.gid &&
           PMIX_OWNER_FROM_CLIENT == ns->access.source);
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &cuid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_GRPID, &cgid, PMIX_UINT32);
    rc = reg("acc-c", 2, info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    report("an owner that is its clients' user and group is registered",
           registered(rc) && PMIX_OWNER_REGISTERED == ns->access.source &&
           ACC_CLIENT == ns->access.uid && ACC_CLIENT + 1 == ns->access.gid);

    /* a job registered first, naming only its user: its clients must be
     * that user, and the first of them gives the group */
    uid = ACC_CLIENT + 100;
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uid, PMIX_UINT32);
    rc = reg("acc-e", 3, info, 1);
    PMIX_INFO_DESTRUCT(&info[0]);
    ns = find_ns("acc-e");
    report("a job registered with its user alone",
           registered(rc) && NULL != ns && PMIX_OWNER_REGISTERED == ns->access.source &&
           ACC_CLIENT + 100 == ns->access.uid);
    rc = reg_client("acc-e", 0, ACC_CLIENT, ACC_CLIENT + 1);
    report("a client that is not the registered owner is refused",
           PMIX_ERR_BAD_PARAM == rc && !holds_rank(ns, 0));
    rc = reg_client("acc-e", 0, ACC_CLIENT + 100, ACC_CLIENT + 101);
    report("a client of the registered owner is taken, and gives the group",
           registered(rc) && holds_rank(ns, 0) && ACC_CLIENT + 101 == ns->access.gid &&
           ACC_CLIENT + 100 == ns->access.uid);
    rc = reg_client("acc-e", 1, ACC_CLIENT + 100, ACC_CLIENT + 102);
    report("a later client of another group is refused",
           PMIX_ERR_BAD_PARAM == rc && !holds_rank(ns, 1));

    /* a job naming its user and group */
    uid = ACC_CLIENT + 200;
    cgid = ACC_CLIENT + 201;
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_GRPID, &cgid, PMIX_UINT32);
    rc = reg("acc-f", 2, info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    ns = find_ns("acc-f");
    rc = reg_client("acc-f", 0, ACC_CLIENT + 200, ACC_CLIENT + 202);
    report("a client of the registered user but not its registered group is refused",
           PMIX_ERR_BAD_PARAM == rc && !holds_rank(ns, 0));
    rc = reg_client("acc-f", 0, ACC_CLIENT + 200, ACC_CLIENT + 201);
    report("a client of the registered user and group is taken",
           registered(rc) && holds_rank(ns, 0));

    /* no owner and no client */
    rc = reg("acc-d", 1, NULL, 0);
    ns = find_ns("acc-d");
    report("with no owner known, only the server's user and root are allowed",
           registered(rc) && NULL != ns && PMIX_OWNER_UNKNOWN == ns->access.source &&
           !pmix_server_access_permitted(ACC_CLIENT, (gid_t) -1, ns) &&
           pmix_server_access_permitted(geteuid(), (gid_t) -1, ns) &&
           pmix_server_access_permitted(0, (gid_t) -1, ns));
}

/* a user who is neither root nor us, with an account and so a group -
 * "nobody", where the system has one */
static struct passwd *other_user(void)
{
    struct passwd *pw = getpwnam("nobody");

    if (NULL == pw || 0 == pw->pw_uid || geteuid() == pw->pw_uid) {
        return NULL;
    }
    return pw;
}

static bool has_gid(const pmix_user_t *user, gid_t gid)
{
    uint16_t n;

    for (n = 0; NULL != user->gids && n < user->ngids; n++) {
        if (user->gids[n] == gid) {
            return true;
        }
    }
    return false;
}

/* a PMIX_USER_GRPIDS of two groups */
static void load_ugids(pmix_info_t *info, uint32_t g0, uint32_t g1)
{
    pmix_data_array_t *gda;

    PMIX_DATA_ARRAY_CREATE(gda, 2, PMIX_UINT32);
    ((uint32_t *) gda->array)[0] = g0;
    ((uint32_t *) gda->array)[1] = g1;
    PMIX_INFO_LOAD(info, PMIX_USER_GRPIDS, gda, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_FREE(gda);
}

static void test_users(void)
{
    pmix_user_t *user;
    pmix_info_t info, reginfo[2];
    pmix_access_t job;
    pmix_namespace_t *ns;
    gid_t mine[256];
    uint32_t fake = ACC_USER + 7, jgid = ACC_GROUP, owner = ACC_OWNER, one = ACC_GROUP;
    int nmine, i;
    bool all = true;
    pmix_status_t rc;

    /* the lookup a host may use for its own records */
    user = pmix_server_user_create(geteuid());
    report("a new user's groups are not looked up", NULL != user && 0 == user->ngids);
    if (NULL == user) {
        return;
    }
    rc = pmix_server_user_refresh(user);
    nmine = getgroups(256, mine);
    for (i = 0; i < nmine; i++) {
        if (!has_gid(user, mine[i])) {
            fprintf(stdout, "    group %u is missing\n", (unsigned) mine[i]);
            all = false;
        }
    }
    report("a host's refresh finds every group we belong to",
           PMIX_SUCCESS == rc && 0 < nmine && all);
    PMIX_RELEASE(user);

    user = pmix_server_user_create((uid_t) ACC_STRANGER);
    rc = pmix_server_user_refresh(user);
    report("a user with no account belongs to no group",
           PMIX_SUCCESS == rc && 0 == user->ngids);
    PMIX_RELEASE(user);

    /* the server keeps only what the host gives it */
    report("a user nobody registered has no record",
           NULL == pmix_server_user_find((uid_t) ACC_STRANGER));

    /* the host registers a user AND its groups: taken as given, nothing
     * looked up - this user has no account, so a lookup would find none */
    PMIX_INFO_LOAD(&reginfo[0], PMIX_USERID, &fake, PMIX_UINT32);
    load_ugids(&reginfo[1], ACC_OGROUP, ACC_GROUP);
    rc = PMIx_server_register_resources(reginfo, 2, NULL, NULL);
    progress_barrier();
    user = pmix_server_user_find((uid_t) fake);
    report("a user registered with PMIX_USER_GRPIDS keeps the host's groups",
           registered(rc) && NULL != user && 2 == user->ngids && has_gid(user, ACC_OGROUP) &&
           has_gid(user, ACC_GROUP));
    pmix_server_access_construct(&job);
    PMIX_INFO_LOAD(&info, PMIX_USERID, &owner, PMIX_UINT32);
    (void) pmix_server_access_load(&job, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    job.gids = &jgid;
    job.ngids = 1;
    report("the rule uses the host's groups",
           NULL != user && PMIX_SUCCESS == pmix_server_access_check(user, &job));
    job.gids = NULL;
    job.ngids = 0;
    pmix_server_access_destruct(&job);
    rc = PMIx_server_deregister_resources(reginfo, 1, NULL, NULL);
    progress_barrier();
    report("deregistering the user drops its record",
           registered(rc) && NULL == pmix_server_user_find((uid_t) fake));
    PMIX_INFO_DESTRUCT(&reginfo[1]);

    /* PMIX_GRPID is one group; an array of them is PMIX_USER_GRPIDS */
    {
        pmix_data_array_t *gda;

        PMIX_DATA_ARRAY_CREATE(gda, 2, PMIX_UINT32);
        ((uint32_t *) gda->array)[0] = ACC_OGROUP;
        ((uint32_t *) gda->array)[1] = ACC_GROUP;
        PMIX_INFO_LOAD(&reginfo[1], PMIX_GRPID, gda, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_FREE(gda);
        rc = PMIx_server_register_resources(reginfo, 2, NULL, NULL);
        progress_barrier();
        report("a PMIX_GRPID array is refused - groups are PMIX_USER_GRPIDS",
               PMIX_ERR_BAD_PARAM == rc && NULL == pmix_server_user_find((uid_t) fake));
        PMIX_INFO_DESTRUCT(&reginfo[1]);
    }
    PMIX_INFO_LOAD(&reginfo[1], PMIX_GRPID, &one, PMIX_UINT32);
    rc = PMIx_server_register_resources(reginfo, 2, NULL, NULL);
    progress_barrier();
    user = pmix_server_user_find((uid_t) fake);
    report("a single PMIX_GRPID is that group alone",
           registered(rc) && NULL != user && 1 == user->ngids && has_gid(user, ACC_GROUP));
    pmix_server_user_remove((uid_t) fake);
    PMIX_INFO_DESTRUCT(&reginfo[1]);

    rc = PMIx_server_register_resources(reginfo, 1, NULL, NULL);
    progress_barrier();
    report("a user registered with no groups is looked up for nothing - it has no record",
           registered(rc) && NULL == pmix_server_user_find((uid_t) fake));
    PMIX_INFO_DESTRUCT(&reginfo[0]);

    /* a job's registration gives its owner's groups */
    PMIX_INFO_LOAD(&reginfo[0], PMIX_USERID, &fake, PMIX_UINT32);
    load_ugids(&reginfo[1], ACC_OGROUP, ACC_GROUP);
    rc = reg("acc-owned", 1, reginfo, 2);
    user = pmix_server_user_find((uid_t) fake);
    report("a job registered with PMIX_USER_GRPIDS records its owner's groups",
           registered(rc) && NULL != user && 2 == user->ngids && has_gid(user, ACC_GROUP));
    pmix_server_user_remove((uid_t) fake);
    PMIX_INFO_DESTRUCT(&reginfo[1]);
    rc = reg("acc-owned2", 1, reginfo, 1);
    report("a job registered without them records nothing for its owner",
           registered(rc) && NULL == pmix_server_user_find((uid_t) fake));
    PMIX_INFO_DESTRUCT(&reginfo[0]);

    /* a requester with no record is judged by the one group its request
     * is made under */
    ns = find_ns("acc-a");
    if (NULL != ns && 0 < ns->access.ngids) {
        report("with no record, the request's own group admits it to a job naming it",
               pmix_server_access_permitted(ACC_STRANGER, (gid_t) ns->access.gids[0], ns));
        report("and another group does not",
               !pmix_server_access_permitted(ACC_STRANGER, (gid_t) ns->access.gids[0] + 1, ns));
    }
}

static void test_check(void)
{
    pmix_access_t job, bare;
    pmix_info_t info[3], perms[2];
    pmix_user_t *user;
    struct passwd *pw = other_user();
    uint32_t owner = ACC_OWNER, listed = ACC_USER, group, bogus = ACC_GROUP;

    pmix_server_access_construct(&job);
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &owner, PMIX_UINT32);
    load_ids(&perms[0], PMIX_ACCESS_USERIDS, &listed, 1);
    group = (NULL != pw) ? (uint32_t) pw->pw_gid : ACC_GROUP;
    load_ids(&perms[1], PMIX_ACCESS_GRPIDS, &group, 1);
    load_perms(&info[1], perms, 2);
    report("a host loads a job's owner and access list",
           PMIX_SUCCESS == pmix_server_access_load(&job, info, 2) &&
           PMIX_OWNER_REGISTERED == job.source && ACC_OWNER == job.uid && 1 == job.nuids &&
           1 == job.ngids);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&perms[0]);
    PMIX_INFO_DESTRUCT(&perms[1]);

    PMIX_INFO_LOAD(&info[0], PMIX_ACCESS_PERMISSIONS, "not-an-array", PMIX_STRING);
    report("a malformed access list is refused and changes nothing",
           PMIX_ERR_BAD_PARAM == pmix_server_access_load(&job, info, 1) && 1 == job.nuids &&
           ACC_USER == job.uids[0]);
    PMIX_INFO_DESTRUCT(&info[0]);

    user = pmix_server_user_create(0);
    report("the rule: root is allowed", PMIX_SUCCESS == pmix_server_access_check(user, &job));
    PMIX_RELEASE(user);
    user = pmix_server_user_create(geteuid());
    report("the rule: our own user is allowed",
           PMIX_SUCCESS == pmix_server_access_check(user, &job));
    PMIX_RELEASE(user);
    user = pmix_server_user_create(ACC_OWNER);
    report("the rule: the owner is allowed", PMIX_SUCCESS == pmix_server_access_check(user, &job));
    PMIX_RELEASE(user);
    user = pmix_server_user_create(ACC_USER);
    report("the rule: a listed user is allowed",
           PMIX_SUCCESS == pmix_server_access_check(user, &job));
    PMIX_RELEASE(user);
    user = pmix_server_user_create(ACC_STRANGER);
    report("the rule: anyone else is refused",
           PMIX_ERR_NO_PERMISSIONS == pmix_server_access_check(user, &job));
    PMIX_RELEASE(user);

    if (NULL != pw) {
        user = pmix_server_user_create(pw->pw_uid);
        report("the rule: a user whose record lists no groups is refused - nothing is "
               "looked up",
               PMIX_ERR_NO_PERMISSIONS == pmix_server_access_check(user, &job) &&
               0 == user->ngids);
        user->gids = (gid_t *) malloc(sizeof(gid_t));
        user->gids[0] = pw->pw_gid;
        user->ngids = 1;
        report("the rule: a member of a listed group, as its record says, is allowed",
               PMIX_SUCCESS == pmix_server_access_check(user, &job));
        /* the record is the host's word - a list that no longer names the
         * group is not looked up again */
        user->gids[0] = (gid_t) bogus;
        report("the rule: a record that does not name the group is refused, not refreshed",
               PMIX_ERR_NO_PERMISSIONS == pmix_server_access_check(user, &job) &&
               1 == user->ngids && (gid_t) bogus == user->gids[0]);
        user->gids[0] = pw->pw_gid;

        /* groups count only for a job that names them */
        pmix_server_access_construct(&bare);
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &owner, PMIX_UINT32);
        (void) pmix_server_access_load(&bare, info, 1);
        PMIX_INFO_DESTRUCT(&info[0]);
        report("the rule: groups do not count for a job that names none",
               PMIX_ERR_NO_PERMISSIONS == pmix_server_access_check(user, &bare));
        pmix_server_access_destruct(&bare);
        PMIX_RELEASE(user);

        /* names are resolved */
        pmix_server_access_construct(&bare);
        PMIX_INFO_LOAD(&info[0], PMIX_ACCESS_USERIDS, pw->pw_name, PMIX_STRING);
        report("a user named in an access list is resolved to its number",
               PMIX_SUCCESS == pmix_server_access_load(&bare, info, 1) && 1 == bare.nuids &&
               (uint32_t) pw->pw_uid == bare.uids[0]);
        PMIX_INFO_DESTRUCT(&info[0]);
        pmix_server_access_destruct(&bare);
    } else {
        fprintf(stdout, "  SKIP: group membership - no \"nobody\" account\n");
    }

    /* a job with no owner known is ours */
    pmix_server_access_construct(&bare);
    user = pmix_server_user_create(ACC_OWNER);
    report("the rule: with no owner known, only root and our own user are allowed",
           PMIX_ERR_NO_PERMISSIONS == pmix_server_access_check(user, &bare));
    PMIX_RELEASE(user);
    pmix_server_access_destruct(&bare);
    pmix_server_access_destruct(&job);
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_status_t rc;

    (void) argc;
    (void) argv;

    fprintf(stdout, "server_access: access by user and group unit tests\n");

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    test_registered_policy();
    test_job_info_array();
    test_perms_owner();
    test_names();
    test_malformed();
    test_owner_fallback();
    test_users();
    test_check();

    PMIx_server_finalize();

    fprintf(stdout, "server_access: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
