/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * What an update to a registered namespace changes in the job's LAYOUT -
 * where its processes are, and what is known about each node, app and
 * process - as opposed to its job-level values.
 *
 * A job-level value is one key at PMIX_RANK_WILDCARD, and each datastore
 * can tell for itself whether an update changes it. The layout is not
 * like that. The node and process maps are not stored as given: the
 * registration expands them into per-node values (PMIX_LOCAL_PEERS,
 * PMIX_LOCAL_SIZE, PMIX_LOCALLDR, the node's PMIX_NODEID) and per-process
 * ones (PMIX_HOSTNAME, PMIX_NODEID, PMIX_LOCAL_RANK, PMIX_NODE_RANK), and
 * that expansion is what every reader of the job uses. So a revised map
 * means nothing to a datastore until it is turned into the values it
 * changes - and only the server can do that once, for every datastore
 * holding the job, against the description it already holds.
 *
 * This works out those values and hands them back as the standard
 * PMIX_NODE_INFO_ARRAY, PMIX_APP_INFO_ARRAY and PMIX_PROC_INFO_ARRAY
 * entries, plus the job-level values the maps imply (PMIX_NODE_LIST and,
 * unless the host gave it, PMIX_NUM_NODES). PMIX_GDS_ADD_JOB_DATA then
 * applies them like any other addition.
 *
 * Three rules shape it:
 *
 *  - The library never decides where a process is. Placement comes from
 *    the maps the host supplies; this only derives what registration
 *    would have derived from those same maps.
 *
 *  - A value the host gave wins. Arrays and lone node or app keys in the
 *    same update are laid over what the maps imply. And per-process
 *    values are derived only for a rank that is new or whose node or
 *    position on it changed: a rank that has not moved keeps what it has,
 *    which may be the host's own word from the first registration.
 *
 *  - A restatement costs nothing. Everything is compared with what the
 *    server's own datastore answers, and only a node, app or process with
 *    something different is handed on. A node or app goes out whole - its
 *    current entries with the changes laid over them - so that a datastore
 *    keeping the new copy beside the old (gds/shmem3 does) has one that
 *    answers for the node on its own. A process goes out with only what
 *    changed: per-process values are read one key at a time everywhere.
 *
 * Session data is not handled here: PMIx_server_register_session(3)
 * revises it.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_common.h"

#include <stdlib.h>
#include <string.h>

#include "src/class/pmix_list.h"
#include "src/include/pmix_globals.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/gds/gds.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_output.h"

typedef enum {
    LAYOUT_NODE,
    LAYOUT_APP,
    LAYOUT_PROC
} layout_kind_t;

/* one node, app or process this update says something about */
typedef struct {
    pmix_list_item_t super;
    layout_kind_t kind;
    char *hostname;  // a node's name, when known
    uint32_t id;     // node id, app number or rank; UINT32_MAX when not known
    pmix_list_t kvs; // pmix_kval_t - what the update says about it
} layout_obj_t;

static void lcon(layout_obj_t *p)
{
    p->kind = LAYOUT_NODE;
    p->hostname = NULL;
    p->id = UINT32_MAX;
    PMIX_CONSTRUCT(&p->kvs, pmix_list_t);
}
static void ldes(layout_obj_t *p)
{
    if (NULL != p->hostname) {
        free(p->hostname);
    }
    PMIX_LIST_DESTRUCT(&p->kvs);
}
static PMIX_CLASS_INSTANCE(layout_obj_t, pmix_list_item_t, lcon, ldes);

/* ------------------------------------------------------------------ */
/* what the server holds now                                           */
/* ------------------------------------------------------------------ */

/* Read from the server's own datastore - the description the job's
 * datastores were all built from, and so the one to compare against. */
static void fetch_current(const char *nspace, pmix_rank_t rank, const char *key,
                          pmix_info_t *quals, size_t nquals, pmix_realm_t realm,
                          pmix_list_t *kvs)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nspace, rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.info = quals;
    cb.ninfo = nquals;
    cb.scope = PMIX_INTERNAL;
    cb.copy = true;
    cb.realm = realm;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    if (PMIX_SUCCESS == rc) {
        while (NULL != (kv = (pmix_kval_t *) pmix_list_remove_first(&cb.kvs))) {
            pmix_list_append(kvs, &kv->super);
        }
    }
    /* all three were borrowed */
    cb.proc = NULL;
    cb.key = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    PMIX_DESTRUCT(&cb);
}

/* the first result of a fetch, or NULL - pmix_list_get_first() hands
 * back the list's sentinel when it is empty */
static pmix_kval_t *first_kv(pmix_list_t *kvs)
{
    if (0 == pmix_list_get_size(kvs)) {
        return NULL;
    }
    return (pmix_kval_t *) pmix_list_get_first(kvs);
}

/* the current value of one of a node's keys, as a string, or NULL */
static char *node_string(const char *nspace, const char *host, const char *key)
{
    pmix_info_t q;
    pmix_list_t kvs;
    pmix_kval_t *kv;
    char *s = NULL;

    PMIX_INFO_LOAD(&q, PMIX_HOSTNAME, host, PMIX_STRING);
    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    fetch_current(nspace, PMIX_RANK_UNDEF, key, &q, 1, PMIX_REALM_NODE, &kvs);
    kv = first_kv(&kvs);
    if (NULL != kv && NULL != kv->value && PMIX_STRING == kv->value->type &&
        NULL != kv->value->data.string) {
        s = strdup(kv->value->data.string);
    }
    PMIX_LIST_DESTRUCT(&kvs);
    PMIX_INFO_DESTRUCT(&q);
    return s;
}

/* A node's id, or UINT32_MAX. Asked for as the node's whole array: a
 * datastore may keep the id as part of the node's identity rather than
 * among its keys - gds/hash does - and then a keyed request misses. */
static uint32_t node_id(const char *nspace, const char *host)
{
    pmix_info_t q, *iptr;
    pmix_list_t kvs;
    pmix_kval_t *kv;
    size_t n, size;
    uint32_t nid = UINT32_MAX;

    PMIX_INFO_LOAD(&q, PMIX_HOSTNAME, host, PMIX_STRING);
    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    fetch_current(nspace, PMIX_RANK_UNDEF, NULL, &q, 1, PMIX_REALM_NODE, &kvs);
    kv = first_kv(&kvs);
    if (NULL != kv && NULL != kv->value && pmix_gds_base_info_array(kv->value, &iptr, &size)) {
        for (n = 0; n < size; n++) {
            if (PMIX_CHECK_KEY(&iptr[n], PMIX_NODEID)) {
                if (PMIX_SUCCESS != PMIx_Value_get_number(&iptr[n].value, &nid, PMIX_UINT32)) {
                    nid = UINT32_MAX;
                }
                break;
            }
        }
    }
    PMIX_LIST_DESTRUCT(&kvs);
    PMIX_INFO_DESTRUCT(&q);
    return nid;
}

static int rank_order(const void *a, const void *b)
{
    const pmix_rank_t ra = *(const pmix_rank_t *) a, rb = *(const pmix_rank_t *) b;

    return (ra < rb) ? -1 : ((ra > rb) ? 1 : 0);
}

/* The ranks the host's maps place on the job's nodes - the union of
 * each node's PMIX_LOCAL_PEERS - sorted and without repeats. Zero if
 * the job has no node list here. */
static pmix_status_t mapped_ranks(pmix_namespace_t *nptr, pmix_rank_t **ranks, size_t *nranks)
{
    pmix_list_t kvs;
    pmix_kval_t *kv;
    char **nodes = NULL, **peers, *s, *end;
    pmix_rank_t *r = NULL, *tmp;
    size_t n, m, cnt = 0, cap = 0;
    unsigned long v;

    *ranks = NULL;
    *nranks = 0;
    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    fetch_current(nptr->nspace, PMIX_RANK_WILDCARD, PMIX_NODE_LIST, NULL, 0,
                  PMIX_REALM_JOB, &kvs);
    kv = first_kv(&kvs);
    if (NULL != kv && NULL != kv->value && PMIX_STRING == kv->value->type &&
        NULL != kv->value->data.string) {
        nodes = PMIx_Argv_split(kv->value->data.string, ',');
    }
    PMIX_LIST_DESTRUCT(&kvs);

    for (n = 0; NULL != nodes && NULL != nodes[n]; n++) {
        s = node_string(nptr->nspace, nodes[n], PMIX_LOCAL_PEERS);
        if (NULL == s) {
            continue;
        }
        peers = PMIx_Argv_split(s, ',');
        free(s);
        for (m = 0; NULL != peers && NULL != peers[m]; m++) {
            v = strtoul(peers[m], &end, 10);
            if (end == peers[m] || '\0' != *end || !PMIX_RANK_IS_VALID(v)) {
                continue;
            }
            if (cnt == cap) {
                cap = (0 == cap) ? 64 : 2 * cap;
                tmp = (pmix_rank_t *) realloc(r, cap * sizeof(pmix_rank_t));
                if (NULL == tmp) {
                    free(r);
                    PMIx_Argv_free(peers);
                    PMIx_Argv_free(nodes);
                    return PMIX_ERR_NOMEM;
                }
                r = tmp;
            }
            r[cnt++] = (pmix_rank_t) v;
        }
        PMIx_Argv_free(peers);
    }
    PMIx_Argv_free(nodes);

    if (0 < cnt) {
        qsort(r, cnt, sizeof(pmix_rank_t), rank_order);
        for (n = 1, m = 1; n < cnt; n++) {
            if (r[n] != r[m - 1]) {
                r[m++] = r[n];
            }
        }
        cnt = m;
    }
    *ranks = r;
    *nranks = cnt;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_job_ranks(pmix_namespace_t *nptr, pmix_rank_t **ranks,
                                    size_t *nranks)
{
    pmix_rank_t *r;
    size_t n, cnt;
    pmix_status_t rc;

    *ranks = NULL;
    *nranks = 0;
    if (0 == nptr->nprocs) {
        return PMIX_SUCCESS;
    }
    rc = mapped_ranks(nptr, &r, &cnt);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* Maps that do not account for the whole job - a host that revised
     * only the size, or a job with no maps here - say nothing about
     * which ranks it has, so take them to be 0 through the size less one */
    if (cnt != nptr->nprocs) {
        free(r);
        cnt = nptr->nprocs;
        r = (pmix_rank_t *) malloc(cnt * sizeof(pmix_rank_t));
        if (NULL == r) {
            return PMIX_ERR_NOMEM;
        }
        for (n = 0; n < cnt; n++) {
            r[n] = (pmix_rank_t) n;
        }
    }
    *ranks = r;
    *nranks = cnt;
    return PMIX_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* the objects this update describes                                   */
/* ------------------------------------------------------------------ */

static layout_obj_t *obj_get(pmix_list_t *objs, layout_kind_t kind,
                             const char *hostname, uint32_t id)
{
    layout_obj_t *obj;

    /* A node is found by its name first: an id may be one the maps
     * implied for a node new to the job, and matching on it ahead of the
     * name lays one node's values over another's */
    if (LAYOUT_NODE == kind && NULL != hostname) {
        PMIX_LIST_FOREACH (obj, objs, layout_obj_t) {
            if (obj->kind == kind && NULL != obj->hostname &&
                0 == strcmp(hostname, obj->hostname)) {
                goto found;
            }
        }
    }
    PMIX_LIST_FOREACH (obj, objs, layout_obj_t) {
        if (obj->kind != kind) {
            continue;
        }
        if (UINT32_MAX != id && id == obj->id) {
            break;
        }
    }
found:
    if (&obj->super == pmix_list_get_end(objs)) {
        obj = PMIX_NEW(layout_obj_t);
        if (NULL == obj) {
            return NULL;
        }
        obj->kind = kind;
        pmix_list_append(objs, &obj->super);
    }
    /* whichever half of a node's identity we did not have yet */
    if (NULL == obj->hostname && NULL != hostname) {
        obj->hostname = strdup(hostname);
    }
    if (UINT32_MAX == obj->id && UINT32_MAX != id) {
        obj->id = id;
    }
    return obj;
}

/* say this about the object, replacing whatever was said before - a
 * later word from the host is laid over what the maps implied */
static pmix_status_t obj_set(layout_obj_t *obj, const char *key, const pmix_value_t *val)
{
    pmix_kval_t *kv, *old;

    PMIX_KVAL_NEW(kv, key);
    if (NULL == kv) {
        return PMIX_ERR_NOMEM;
    }
    if (PMIX_SUCCESS != PMIx_Value_xfer(kv->value, val)) {
        PMIX_RELEASE(kv);
        return PMIX_ERR_NOMEM;
    }
    PMIX_LIST_FOREACH (old, &obj->kvs, pmix_kval_t) {
        if (PMIX_CHECK_KEY(old, key)) {
            pmix_list_remove_item(&obj->kvs, &old->super);
            PMIX_RELEASE(old);
            break;
        }
    }
    pmix_list_append(&obj->kvs, &kv->super);
    return PMIX_SUCCESS;
}

static pmix_status_t obj_set_data(layout_obj_t *obj, const char *key, const void *data,
                                  pmix_data_type_t type)
{
    pmix_value_t val;
    pmix_status_t rc;

    PMIX_VALUE_LOAD(&val, data, type);
    rc = obj_set(obj, key, &val);
    PMIX_VALUE_DESTRUCT(&val);
    return rc;
}

/* ------------------------------------------------------------------ */
/* what the maps imply                                                 */
/* ------------------------------------------------------------------ */

static bool id_used(const uint32_t *used, size_t nused, uint32_t id)
{
    size_t n;

    for (n = 0; n < nused; n++) {
        if (used[n] == id) {
            return true;
        }
    }
    return false;
}

/* the node id the host gives a node in this update's node arrays */
static uint32_t host_node_id(pmix_list_t *later, const char *host)
{
    pmix_info_caddy_t *icd;
    pmix_info_t *iptr;
    size_t size, j;
    uint32_t id;
    bool match;

    PMIX_LIST_FOREACH (icd, later, pmix_info_caddy_t) {
        if (!PMIX_CHECK_KEY(icd->info, PMIX_NODE_INFO_ARRAY) ||
            !pmix_gds_base_info_array(&icd->info->value, &iptr, &size)) {
            continue;
        }
        id = UINT32_MAX;
        match = false;
        for (j = 0; j < size; j++) {
            if (PMIX_CHECK_KEY(&iptr[j], PMIX_HOSTNAME) && PMIX_STRING == iptr[j].value.type &&
                NULL != iptr[j].value.data.string) {
                match = (0 == strcmp(host, iptr[j].value.data.string));
            } else if (PMIX_CHECK_KEY(&iptr[j], PMIX_NODEID)) {
                if (PMIX_SUCCESS != PMIx_Value_get_number(&iptr[j].value, &id, PMIX_UINT32)) {
                    id = UINT32_MAX;
                }
            }
        }
        if (match) {
            return id;
        }
    }
    return UINT32_MAX;
}

static pmix_status_t derive_from_maps(pmix_namespace_t *nptr, const pmix_value_t *nodemap,
                                      const pmix_value_t *procmap, bool numnodes_given,
                                      pmix_list_t *later, pmix_list_t *objs, pmix_list_t *jobvals)
{
    char **nodes = NULL, **ppn = NULL, **oldnodes = NULL;
    char **oldranks, **newranks;
    char *old, *s;
    uint32_t *used = NULL, nid, maxid = 0, u32;
    size_t nused = 0, n, m, nnodes, noldranks;
    uint16_t u16;
    pmix_rank_t rank;
    layout_obj_t *obj;
    pmix_infolist_t *il;
    pmix_status_t rc;

    rc = pmix_gds_base_parse_nodemap(nodemap, &nodes);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    rc = pmix_gds_base_parse_procmap(procmap, &ppn);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIx_Argv_free(nodes);
        return rc;
    }
    nnodes = PMIx_Argv_count(nodes);
    if (nnodes != (size_t) PMIx_Argv_count(ppn)) {
        /* registration refuses the same mismatch */
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto done;
    }

    /* the nodes the job was on until now */
    {
        pmix_list_t kvs;
        pmix_kval_t *kv;

        PMIX_CONSTRUCT(&kvs, pmix_list_t);
        fetch_current(nptr->nspace, PMIX_RANK_WILDCARD, PMIX_NODE_LIST, NULL, 0,
                      PMIX_REALM_JOB, &kvs);
        kv = first_kv(&kvs);
        if (NULL != kv && NULL != kv->value && PMIX_STRING == kv->value->type &&
            NULL != kv->value->data.string) {
            oldnodes = PMIx_Argv_split(kv->value->data.string, ',');
        }
        PMIX_LIST_DESTRUCT(&kvs);
    }

    /* The node ids already given out, so that a node new to the job is
     * not handed one of them. Registration numbers nodes by their place
     * in the map, which an earlier node leaving can make collide. */
    used = (uint32_t *) calloc(nnodes + PMIx_Argv_count(oldnodes) + 1, sizeof(uint32_t));
    if (NULL == used) {
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    for (n = 0; NULL != oldnodes && NULL != oldnodes[n]; n++) {
        nid = node_id(nptr->nspace, oldnodes[n]);
        if (UINT32_MAX != nid && !id_used(used, nused, nid)) {
            used[nused++] = nid;
            maxid = (nid > maxid) ? nid : maxid;
        }
    }
    for (n = 0; n < nnodes; n++) {
        nid = node_id(nptr->nspace, nodes[n]);
        if (UINT32_MAX == nid) {
            nid = host_node_id(later, nodes[n]);
        }
        if (UINT32_MAX != nid && !id_used(used, nused, nid)) {
            used[nused++] = nid;
            maxid = (nid > maxid) ? nid : maxid;
        }
    }

    for (n = 0; n < nnodes; n++) {
        old = node_string(nptr->nspace, nodes[n], PMIX_LOCAL_PEERS);
        if (NULL != old && 0 == strcmp(old, ppn[n])) {
            /* nothing about this node, or the ranks on it, has changed */
            free(old);
            continue;
        }
        nid = node_id(nptr->nspace, nodes[n]);
        if (UINT32_MAX == nid) {
            /* new to the job - the id the host gives it in this update,
             * which is the one its processes are told */
            nid = host_node_id(later, nodes[n]);
        }
        if (UINT32_MAX == nid) {
            /* else its place in the map, as registration would number
             * it, unless a node already has that */
            nid = (uint32_t) n;
            if (id_used(used, nused, nid)) {
                nid = maxid + 1;
            }
            used[nused++] = nid;
            maxid = (nid > maxid) ? nid : maxid;
        }
        obj = obj_get(objs, LAYOUT_NODE, nodes[n], nid);
        if (NULL == obj) {
            free(old);
            rc = PMIX_ERR_NOMEM;
            goto done;
        }
        newranks = PMIx_Argv_split(ppn[n], ',');
        oldranks = (NULL == old) ? NULL : PMIx_Argv_split(old, ',');
        noldranks = PMIx_Argv_count(oldranks);
        free(old);
        rc = obj_set_data(obj, PMIX_LOCAL_PEERS, ppn[n], PMIX_STRING);
        if (PMIX_SUCCESS == rc) {
            u32 = (uint32_t) PMIx_Argv_count(newranks);
            rc = obj_set_data(obj, PMIX_LOCAL_SIZE, &u32, PMIX_UINT32);
        }
        if (PMIX_SUCCESS == rc && NULL != newranks) {
            rank = strtoul(newranks[0], NULL, 10);
            rc = obj_set_data(obj, PMIX_LOCALLDR, &rank, PMIX_PROC_RANK);
        }
        /* A rank that is new here, or not where it was on this node:
         * what registration derives for a rank from its place. A rank
         * still where it was keeps what it has, which may be the host's
         * own word about it. */
        for (m = 0; PMIX_SUCCESS == rc && NULL != newranks && NULL != newranks[m]; m++) {
            if (m < noldranks && 0 == strcmp(oldranks[m], newranks[m])) {
                continue;
            }
            rank = strtoul(newranks[m], NULL, 10);
            obj = obj_get(objs, LAYOUT_PROC, NULL, rank);
            if (NULL == obj) {
                rc = PMIX_ERR_NOMEM;
                break;
            }
            u16 = (uint16_t) m;
            rc = obj_set_data(obj, PMIX_HOSTNAME, nodes[n], PMIX_STRING);
            if (PMIX_SUCCESS == rc) {
                rc = obj_set_data(obj, PMIX_NODEID, &nid, PMIX_UINT32);
            }
            if (PMIX_SUCCESS == rc) {
                rc = obj_set_data(obj, PMIX_LOCAL_RANK, &u16, PMIX_UINT16);
            }
            if (PMIX_SUCCESS == rc) {
                /* as registration does: as though no other job were on
                 * the node */
                rc = obj_set_data(obj, PMIX_NODE_RANK, &u16, PMIX_UINT16);
            }
        }
        PMIx_Argv_free(newranks);
        PMIx_Argv_free(oldranks);
        if (PMIX_SUCCESS != rc) {
            goto done;
        }
    }

    /* A node the job has left keeps its entry - nothing is ever taken
     * out of a datastore - but none of the job's processes are on it
     * any more. */
    for (n = 0; NULL != oldnodes && NULL != oldnodes[n]; n++) {
        if (0 <= PMIx_Argv_idx(nodes, oldnodes[n])) {
            continue;
        }
        obj = obj_get(objs, LAYOUT_NODE, oldnodes[n], node_id(nptr->nspace, oldnodes[n]));
        if (NULL == obj) {
            rc = PMIX_ERR_NOMEM;
            goto done;
        }
        u32 = 0;
        rc = obj_set_data(obj, PMIX_LOCAL_PEERS, "", PMIX_STRING);
        if (PMIX_SUCCESS == rc) {
            rc = obj_set_data(obj, PMIX_LOCAL_SIZE, &u32, PMIX_UINT32);
        }
        if (PMIX_SUCCESS != rc) {
            goto done;
        }
    }

    /* and what the job as a whole has, from the node map */
    s = PMIx_Argv_join(nodes, ',');
    il = PMIX_NEW(pmix_infolist_t);
    if (NULL == s || NULL == il) {
        free(s);
        if (NULL != il) {
            PMIX_RELEASE(il);
        }
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    PMIX_INFO_LOAD(&il->info, PMIX_NODE_LIST, s, PMIX_STRING);
    free(s);
    pmix_list_append(jobvals, &il->super);
    if (!numnodes_given) {
        il = PMIX_NEW(pmix_infolist_t);
        if (NULL == il) {
            rc = PMIX_ERR_NOMEM;
            goto done;
        }
        u32 = (uint32_t) nnodes;
        PMIX_INFO_LOAD(&il->info, PMIX_NUM_NODES, &u32, PMIX_UINT32);
        pmix_list_append(jobvals, &il->super);
    }
    rc = PMIX_SUCCESS;

done:
    if (NULL != used) {
        free(used);
    }
    PMIx_Argv_free(nodes);
    PMIx_Argv_free(ppn);
    PMIx_Argv_free(oldnodes);
    return rc;
}

/* ------------------------------------------------------------------ */
/* what the host said itself                                           */
/* ------------------------------------------------------------------ */

static pmix_status_t merge_array(pmix_list_t *objs, layout_kind_t kind, const pmix_value_t *val)
{
    pmix_info_t *iptr;
    size_t size, j, idpos = SIZE_MAX, hostpos = SIZE_MAX;
    char *host = NULL;
    uint32_t id = UINT32_MAX;
    pmix_rank_t rank;
    layout_obj_t *obj;
    pmix_status_t rc;

    if (!pmix_gds_base_info_array(val, &iptr, &size)) {
        return PMIX_ERR_TYPE_MISMATCH;
    }
    switch (kind) {
    case LAYOUT_PROC:
        rc = pmix_gds_base_proc_array_id(iptr, size, &rank, &idpos);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        id = rank;
        break;
    case LAYOUT_APP:
        for (j = 0; j < size; j++) {
            if (PMIX_CHECK_KEY(&iptr[j], PMIX_APPNUM)) {
                if (PMIX_SUCCESS != PMIx_Value_get_number(&iptr[j].value, &id, PMIX_UINT32)) {
                    return PMIX_ERR_TYPE_MISMATCH;
                }
                idpos = j;
                break;
            }
        }
        if (SIZE_MAX == idpos) {
            /* registration takes an app array without one as app 0 */
            id = 0;
        }
        break;
    case LAYOUT_NODE:
        for (j = 0; j < size; j++) {
            if (PMIX_CHECK_KEY(&iptr[j], PMIX_NODEID)) {
                if (PMIX_SUCCESS != PMIx_Value_get_number(&iptr[j].value, &id, PMIX_UINT32)) {
                    return PMIX_ERR_TYPE_MISMATCH;
                }
                idpos = j;
            } else if (PMIX_CHECK_KEY(&iptr[j], PMIX_HOSTNAME)) {
                if (PMIX_STRING != iptr[j].value.type || NULL == iptr[j].value.data.string) {
                    return PMIX_ERR_TYPE_MISMATCH;
                }
                host = iptr[j].value.data.string;
                hostpos = j;
            }
        }
        if (NULL == host && UINT32_MAX == id) {
            /* nothing says which node */
            return PMIX_ERR_BAD_PARAM;
        }
        break;
    }
    obj = obj_get(objs, kind, host, id);
    if (NULL == obj) {
        return PMIX_ERR_NOMEM;
    }
    /* the host's word on which id the node has wins over one the maps
     * implied - the job's processes are told the same id */
    if (LAYOUT_NODE == kind && UINT32_MAX != id) {
        obj->id = id;
    }
    for (j = 0; j < size; j++) {
        if (j == idpos || j == hostpos || 0 == strlen(iptr[j].key)) {
            continue;
        }
        rc = obj_set(obj, iptr[j].key, &iptr[j].value);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* what changes                                                        */
/* ------------------------------------------------------------------ */

static bool is_identity(layout_kind_t kind, const char *key)
{
    if (LAYOUT_NODE == kind) {
        return (0 == strcmp(key, PMIX_HOSTNAME) || 0 == strcmp(key, PMIX_NODEID));
    }
    if (LAYOUT_APP == kind) {
        return (0 == strcmp(key, PMIX_APPNUM));
    }
    return (0 == strcmp(key, PMIX_RANK) || 0 == strcmp(key, PMIX_PROCID));
}

static pmix_status_t emit(pmix_list_t *out, const char *key, pmix_info_t *array, size_t n)
{
    pmix_infolist_t *il;
    pmix_data_array_t *darray;

    il = PMIX_NEW(pmix_infolist_t);
    if (NULL == il) {
        PMIX_INFO_FREE(array, n);
        return PMIX_ERR_NOMEM;
    }
    darray = (pmix_data_array_t *) calloc(1, sizeof(pmix_data_array_t));
    if (NULL == darray) {
        PMIX_RELEASE(il);
        PMIX_INFO_FREE(array, n);
        return PMIX_ERR_NOMEM;
    }
    darray->type = PMIX_INFO;
    darray->size = n;
    darray->array = array;
    PMIX_LOAD_KEY(il->info.key, key);
    il->info.value.type = PMIX_DATA_ARRAY;
    il->info.value.data.darray = darray;
    pmix_list_append(out, &il->super);
    return PMIX_SUCCESS;
}

/* A node or app, whole, if anything about it changes */
static pmix_status_t emit_whole(pmix_namespace_t *nptr, layout_obj_t *obj, pmix_list_t *out)
{
    pmix_info_t q, *cur = NULL, *array;
    size_t ncur = 0, n, j, k;
    pmix_list_t kvs;
    pmix_kval_t *kv, *ckv;
    pmix_realm_t realm;
    bool changed = false, found;
    char *host = obj->hostname;
    uint32_t id = obj->id;
    pmix_status_t rc;

    if (LAYOUT_NODE == obj->kind) {
        realm = PMIX_REALM_NODE;
        if (NULL != obj->hostname) {
            PMIX_INFO_LOAD(&q, PMIX_HOSTNAME, obj->hostname, PMIX_STRING);
        } else {
            PMIX_INFO_LOAD(&q, PMIX_NODEID, &obj->id, PMIX_UINT32);
        }
    } else {
        realm = PMIX_REALM_APP;
        PMIX_INFO_LOAD(&q, PMIX_APPNUM, &obj->id, PMIX_UINT32);
    }
    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    fetch_current(nptr->nspace, PMIX_RANK_UNDEF, NULL, &q, 1, realm, &kvs);
    PMIX_INFO_DESTRUCT(&q);
    ckv = first_kv(&kvs);
    if (NULL != ckv && NULL != ckv->value &&
        !pmix_gds_base_info_array(ckv->value, &cur, &ncur)) {
        cur = NULL;
        ncur = 0;
    }

    /* anything new or different? */
    PMIX_LIST_FOREACH (kv, &obj->kvs, pmix_kval_t) {
        found = false;
        for (j = 0; j < ncur; j++) {
            if (PMIX_CHECK_KEY(&cur[j], kv->key)) {
                found = (PMIX_EQUAL == PMIx_Value_compare(&cur[j].value, kv->value));
                break;
            }
        }
        if (!found) {
            changed = true;
            break;
        }
    }
    if (!changed) {
        PMIX_LIST_DESTRUCT(&kvs);
        return PMIX_SUCCESS;
    }

    /* its identity as the server holds it, where the update left any of
     * it out */
    for (j = 0; j < ncur; j++) {
        if (LAYOUT_NODE == obj->kind) {
            if (NULL == host && PMIX_CHECK_KEY(&cur[j], PMIX_HOSTNAME) &&
                PMIX_STRING == cur[j].value.type) {
                host = cur[j].value.data.string;
            } else if (UINT32_MAX == id && PMIX_CHECK_KEY(&cur[j], PMIX_NODEID)) {
                (void) PMIx_Value_get_number(&cur[j].value, &id, PMIX_UINT32);
            }
        }
    }

    PMIX_INFO_CREATE(array, 2 + ncur + pmix_list_get_size(&obj->kvs));
    if (NULL == array) {
        PMIX_LIST_DESTRUCT(&kvs);
        return PMIX_ERR_NOMEM;
    }
    n = 0;
    if (LAYOUT_NODE == obj->kind) {
        if (NULL != host) {
            PMIX_INFO_LOAD(&array[n], PMIX_HOSTNAME, host, PMIX_STRING);
            n++;
        }
        if (UINT32_MAX != id) {
            PMIX_INFO_LOAD(&array[n], PMIX_NODEID, &id, PMIX_UINT32);
            n++;
        }
    } else {
        PMIX_INFO_LOAD(&array[n], PMIX_APPNUM, &id, PMIX_UINT32);
        n++;
    }
    /* what it has now that this does not replace */
    for (j = 0; j < ncur; j++) {
        if (is_identity(obj->kind, cur[j].key)) {
            continue;
        }
        found = false;
        PMIX_LIST_FOREACH (kv, &obj->kvs, pmix_kval_t) {
            if (PMIX_CHECK_KEY(&cur[j], kv->key)) {
                found = true;
                break;
            }
        }
        if (found) {
            continue;
        }
        PMIX_LOAD_KEY(array[n].key, cur[j].key);
        rc = PMIx_Value_xfer(&array[n].value, &cur[j].value);
        if (PMIX_SUCCESS != rc) {
            PMIX_INFO_FREE(array, 2 + ncur + pmix_list_get_size(&obj->kvs));
            PMIX_LIST_DESTRUCT(&kvs);
            return rc;
        }
        n++;
    }
    /* and what this says */
    PMIX_LIST_FOREACH (kv, &obj->kvs, pmix_kval_t) {
        PMIX_LOAD_KEY(array[n].key, kv->key);
        rc = PMIx_Value_xfer(&array[n].value, kv->value);
        if (PMIX_SUCCESS != rc) {
            PMIX_INFO_FREE(array, 2 + ncur + pmix_list_get_size(&obj->kvs));
            PMIX_LIST_DESTRUCT(&kvs);
            return rc;
        }
        n++;
    }
    /* trim the unused tail so the array says how many it holds */
    k = 2 + ncur + pmix_list_get_size(&obj->kvs);
    for (j = n; j < k; j++) {
        PMIX_INFO_DESTRUCT(&array[j]);
    }
    PMIX_LIST_DESTRUCT(&kvs);
    return emit(out, (LAYOUT_NODE == obj->kind) ? PMIX_NODE_INFO_ARRAY : PMIX_APP_INFO_ARRAY,
                array, n);
}

/* A process, with only what changes for it */
static pmix_status_t emit_proc(pmix_namespace_t *nptr, layout_obj_t *obj, pmix_list_t *out)
{
    pmix_list_t kvs, changed;
    pmix_kval_t *kv, *ckv, *cp;
    pmix_info_t *array;
    pmix_rank_t rank = obj->id;
    size_t n;
    pmix_status_t rc;
    bool same;

    PMIX_CONSTRUCT(&changed, pmix_list_t);
    PMIX_LIST_FOREACH (kv, &obj->kvs, pmix_kval_t) {
        PMIX_CONSTRUCT(&kvs, pmix_list_t);
        fetch_current(nptr->nspace, rank, kv->key, NULL, 0, PMIX_REALM_UNDEF, &kvs);
        ckv = first_kv(&kvs);
        same = (NULL != ckv && NULL != ckv->value &&
                PMIX_EQUAL == PMIx_Value_compare(ckv->value, kv->value));
        PMIX_LIST_DESTRUCT(&kvs);
        if (same) {
            continue;
        }
        cp = PMIX_NEW(pmix_kval_t);
        if (NULL == cp) {
            PMIX_LIST_DESTRUCT(&changed);
            return PMIX_ERR_NOMEM;
        }
        /* borrowed for the length of this function */
        cp->key = kv->key;
        cp->value = kv->value;
        pmix_list_append(&changed, &cp->super);
    }
    if (0 == pmix_list_get_size(&changed)) {
        PMIX_DESTRUCT(&changed);
        return PMIX_SUCCESS;
    }
    PMIX_INFO_CREATE(array, 1 + pmix_list_get_size(&changed));
    if (NULL == array) {
        rc = PMIX_ERR_NOMEM;
        goto out;
    }
    PMIX_INFO_LOAD(&array[0], PMIX_RANK, &rank, PMIX_PROC_RANK);
    n = 1;
    PMIX_LIST_FOREACH (cp, &changed, pmix_kval_t) {
        PMIX_LOAD_KEY(array[n].key, cp->key);
        rc = PMIx_Value_xfer(&array[n].value, cp->value);
        if (PMIX_SUCCESS != rc) {
            PMIX_INFO_FREE(array, 1 + pmix_list_get_size(&changed));
            goto out;
        }
        n++;
    }
    rc = emit(out, PMIX_PROC_INFO_ARRAY, array, n);

out:
    /* the borrowed fields go back before the list is released */
    PMIX_LIST_FOREACH (cp, &changed, pmix_kval_t) {
        cp->key = NULL;
        cp->value = NULL;
    }
    PMIX_LIST_DESTRUCT(&changed);
    return rc;
}

/* ------------------------------------------------------------------ */

typedef struct {
    const pmix_value_t *nodemap;
    const pmix_value_t *procmap;
    bool numnodes;
} layout_maps_t;

/* Note what an entry contributes. Arrays and lone keys go straight onto
 * the objects; the maps are only noted, because what they imply has to
 * be laid down before what the host says is laid over it. */
static pmix_status_t gather(pmix_info_t *entry, layout_maps_t *maps, pmix_list_t *later,
                            bool nested)
{
    pmix_info_t *iptr;
    size_t size, j;
    pmix_info_caddy_t *icd;
    pmix_status_t rc;

    if (PMIX_CHECK_KEY(entry, PMIX_NODE_MAP)) {
        maps->nodemap = &entry->value;
        return PMIX_SUCCESS;
    }
    if (PMIX_CHECK_KEY(entry, PMIX_PROC_MAP)) {
        maps->procmap = &entry->value;
        return PMIX_SUCCESS;
    }
    if (PMIX_CHECK_KEY(entry, PMIX_NUM_NODES)) {
        maps->numnodes = true;
        return PMIX_SUCCESS;
    }
    if (!nested && PMIX_CHECK_KEY(entry, PMIX_JOB_INFO_ARRAY)) {
        if (!pmix_gds_base_info_array(&entry->value, &iptr, &size)) {
            return PMIX_ERR_TYPE_MISMATCH;
        }
        for (j = 0; j < size; j++) {
            rc = gather(&iptr[j], maps, later, true);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
        }
        return PMIX_SUCCESS;
    }
    if (PMIX_CHECK_KEY(entry, PMIX_NODE_INFO_ARRAY) ||
        PMIX_CHECK_KEY(entry, PMIX_APP_INFO_ARRAY) ||
        PMIX_CHECK_KEY(entry, PMIX_PROC_INFO_ARRAY) ||
        (pmix_check_node_info(entry->key) &&
         !PMIX_CHECK_KEY(entry, PMIX_HOSTNAME) && !PMIX_CHECK_KEY(entry, PMIX_NODEID)) ||
        pmix_check_app_info(entry->key)) {
        /* the host's word - laid over the maps', so kept for later */
        icd = PMIX_NEW(pmix_info_caddy_t);
        if (NULL == icd) {
            return PMIX_ERR_NOMEM;
        }
        icd->info = entry;
        icd->ninfo = 1;
        pmix_list_append(later, &icd->super);
    }
    /* anything else is a job-level value, which the caller handles */
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_job_layout_update(pmix_namespace_t *nptr, pmix_info_t info[],
                                            size_t ninfo, pmix_list_t *out)
{
    layout_maps_t maps = {NULL, NULL, false};
    pmix_list_t objs, later;
    pmix_info_caddy_t *icd;
    pmix_info_t *entry;
    layout_obj_t *obj;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n;

    if (NULL == nptr || NULL == info || 0 == ninfo) {
        return PMIX_SUCCESS;
    }
    PMIX_CONSTRUCT(&objs, pmix_list_t);
    PMIX_CONSTRUCT(&later, pmix_list_t);

    for (n = 0; n < ninfo; n++) {
        rc = gather(&info[n], &maps, &later, false);
        if (PMIX_SUCCESS != rc) {
            goto done;
        }
    }

    /* what the maps imply, first */
    if (NULL != maps.nodemap && NULL != maps.procmap) {
        rc = derive_from_maps(nptr, maps.nodemap, maps.procmap, maps.numnodes, &later, &objs, out);
        if (PMIX_SUCCESS != rc) {
            goto done;
        }
    } else if (NULL != maps.nodemap || NULL != maps.procmap) {
        /* registration needs both to place anything, and so does this */
        pmix_output_verbose(2, pmix_server_globals.base_output,
                            "pmix:server update of %s carries only the %s map - ignored",
                            nptr->nspace, (NULL != maps.nodemap) ? "node" : "proc");
    }

    /* then the host's own word over it */
    PMIX_LIST_FOREACH (icd, &later, pmix_info_caddy_t) {
        entry = icd->info;
        if (PMIX_CHECK_KEY(entry, PMIX_NODE_INFO_ARRAY)) {
            rc = merge_array(&objs, LAYOUT_NODE, &entry->value);
        } else if (PMIX_CHECK_KEY(entry, PMIX_APP_INFO_ARRAY)) {
            rc = merge_array(&objs, LAYOUT_APP, &entry->value);
        } else if (PMIX_CHECK_KEY(entry, PMIX_PROC_INFO_ARRAY)) {
            rc = merge_array(&objs, LAYOUT_PROC, &entry->value);
        } else if (pmix_check_node_info(entry->key)) {
            /* a lone node key is about this node, as at registration */
            obj = obj_get(&objs, LAYOUT_NODE, pmix_globals.hostname, UINT32_MAX);
            rc = (NULL == obj) ? PMIX_ERR_NOMEM : obj_set(obj, entry->key, &entry->value);
        } else {
            /* and a lone app key about the one app */
            obj = obj_get(&objs, LAYOUT_APP, NULL, 0);
            rc = (NULL == obj) ? PMIX_ERR_NOMEM : obj_set(obj, entry->key, &entry->value);
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto done;
        }
    }

    /* and only what differs from what the server holds */
    PMIX_LIST_FOREACH (obj, &objs, layout_obj_t) {
        if (LAYOUT_PROC == obj->kind) {
            rc = emit_proc(nptr, obj, out);
        } else {
            rc = emit_whole(nptr, obj, out);
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto done;
        }
    }

done:
    /* the caddies point into the caller's array */
    PMIX_LIST_FOREACH (icd, &later, pmix_info_caddy_t) {
        icd->info = NULL;
        icd->ninfo = 0;
    }
    PMIX_LIST_DESTRUCT(&later);
    PMIX_LIST_DESTRUCT(&objs);
    return rc;
}
