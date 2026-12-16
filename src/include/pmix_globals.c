/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2014-2015 Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2019      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2023      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* THIS FILE IS INCLUDED SOLELY TO INSTANTIATE AND INIT/FINALIZE THE GLOBAL CLASSES */

#include "src/include/pmix_config.h"

#include "pmix_common.h"
#include "src/include/pmix_socket_errno.h"
#include "src/include/pmix_stdint.h"
#include "src/include/pmix_types.h"
#include "src/include/pmix_dictionary.h"

#include "src/include/pmix_globals.h"

#ifdef HAVE_STRING_H
#    include <string.h>
#endif
#include <fcntl.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#include <ctype.h>
#include <event.h>
#if HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif /* HAVE_SYS_STAT_H */
#ifdef HAVE_DIRENT_H
#    include <dirent.h>
#endif /* HAVE_DIRENT_H */
#ifdef HAVE_SYS_WAIT_H
#    include <sys/wait.h>
#endif /* HAVE_SYS_WAIT_H */
#ifdef HAVE_GRP_H
#    include <grp.h>
#endif /* HAVE_GRP_H */
#include <pwd.h>

#include "pmix_common.h"

#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_list.h"
#include "src/common/pmix_iof.h"
#include "src/mca/bfrops/bfrops_types.h"
#include "src/mca/bfrops/base/bfrop_base_tma.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_os_path.h"

const char* PMIX_PROXY_VERSION = PMIX_PROXY_VERSION_STRING;
const char* PMIX_PROXY_BUGREPORT = PMIX_PROXY_BUGREPORT_STRING;

static void dirpath_destroy_at(int fd, const char *path, pmix_cleanup_dir_t *cd,
                               pmix_epilog_t *epi);

PMIX_EXPORT pmix_lock_t pmix_global_lock = {.mutex = PMIX_MUTEX_STATIC_INIT,
                                            .cond = PMIX_CONDITION_STATIC_INIT,
                                            .active = false};

static void nsenvcon(pmix_nspace_env_cache_t *p)
{
    PMIX_CONSTRUCT(&p->envars, pmix_list_t);
}
static void nsenvdes(pmix_nspace_env_cache_t *p)
{
    PMIX_LIST_DESTRUCT(&p->envars);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_nspace_env_cache_t,
                                pmix_list_item_t,
                                nsenvcon, nsenvdes);

static void encon(pmix_envar_list_item_t *p)
{
    PMIX_ENVAR_CONSTRUCT(&p->envar);
}
static void endes(pmix_envar_list_item_t *p)
{
    PMIX_ENVAR_DESTRUCT(&p->envar);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_envar_list_item_t,
                                pmix_list_item_t,
                                encon, endes);


PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_namelist_t,
                                pmix_list_item_t,
                                NULL, NULL);

PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_proclist_t,
                                pmix_list_item_t,
                                NULL, NULL);

PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_topo_obj_t,
                                pmix_object_t,
                                NULL, NULL);

static void cfcon(pmix_cleanup_file_t *p)
{
    p->path = NULL;
    p->uid = (uid_t) -1;
    p->gid = (gid_t) -1;
}
static void cfdes(pmix_cleanup_file_t *p)
{
    if (NULL != p->path) {
        free(p->path);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_cleanup_file_t, pmix_list_item_t, cfcon, cfdes);

static void cdcon(pmix_cleanup_dir_t *p)
{
    p->path = NULL;
    p->recurse = false;
    p->leave_topdir = false;
    p->uid = (uid_t) -1;
    p->gid = (gid_t) -1;
}
static void cddes(pmix_cleanup_dir_t *p)
{
    if (NULL != p->path) {
        free(p->path);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_cleanup_dir_t, pmix_list_item_t, cdcon, cddes);

static void nscon(pmix_namespace_t *p)
{
    p->nspace = NULL;
    memset(&p->version, 0, sizeof(p->version));
    p->nprocs = 0;
    p->nlocalprocs = SIZE_MAX;
    p->all_registered = false;
    p->version_stored = false;
    p->jobbkt = NULL;
    p->ndelivered = 0;
    p->nfinalized = 0;
    PMIX_CONSTRUCT(&p->ranks, pmix_list_t);
    memset(&p->compat, 0, sizeof(p->compat));
    PMIX_CONSTRUCT(&p->epilog.cleanup_dirs, pmix_list_t);
    PMIX_CONSTRUCT(&p->epilog.cleanup_files, pmix_list_t);
    PMIX_CONSTRUCT(&p->epilog.ignores, pmix_list_t);
    PMIX_CONSTRUCT(&p->setup_data, pmix_list_t);
    pmix_iof_init_flags(&p->iof_flags);
    PMIX_CONSTRUCT(&p->sinks, pmix_list_t);

}
static void nsdes(pmix_namespace_t *p)
{
    if (NULL != p->nspace) {
        free(p->nspace);
    }
    if (NULL != p->jobbkt) {
        PMIX_RELEASE(p->jobbkt);
    }
    PMIX_LIST_DESTRUCT(&p->ranks);
    /* perform any epilog */
    pmix_execute_epilog(&p->epilog);
    /* cleanup the epilog */
    PMIX_LIST_DESTRUCT(&p->epilog.cleanup_dirs);
    PMIX_LIST_DESTRUCT(&p->epilog.cleanup_files);
    PMIX_LIST_DESTRUCT(&p->epilog.ignores);
    PMIX_LIST_DESTRUCT(&p->setup_data);
    if (NULL != p->iof_flags.file) {
        free(p->iof_flags.file);
    }
    if (NULL != p->iof_flags.directory) {
        free(p->iof_flags.directory);
    }
    PMIX_LIST_DESTRUCT(&p->sinks);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_namespace_t,
                                pmix_list_item_t,
                                nscon, nsdes);

static void ncdcon(pmix_nspace_caddy_t *p)
{
    p->ns = NULL;
}
static void ncddes(pmix_nspace_caddy_t *p)
{
    if (NULL != p->ns) {
        PMIX_RELEASE(p->ns);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_nspace_caddy_t,
                                pmix_list_item_t,
                                ncdcon, ncddes);

static void keyindex_construct(pmix_keyindex_t *ki)
{
    pmix_tma_t *const tma = pmix_obj_get_tma(&ki->super);

    ki->table = PMIX_NEW(pmix_pointer_array_t, tma);
    pmix_pointer_array_init(ki->table, 1024, INT_MAX, 128);

    ki->next_id = 0;
}

static void keyindex_destruct(pmix_keyindex_t *ki)
{
    pmix_tma_t *const tma = pmix_obj_get_tma(&ki->super);

    for (int i = 0; i < ki->table->size; i++) {
        pmix_regattr_input_t *p = (pmix_regattr_input_t *)pmix_pointer_array_get_item(ki->table, i);
        if (NULL != p) {
            if (NULL != p->name) {
                pmix_tma_free(tma, p->name);
            }
            if (NULL != p->string) {
                pmix_tma_free(tma, p->string);
            }
            if (NULL != p->description) {
                pmix_bfrops_base_tma_argv_free(p->description, tma);
            }
            pmix_tma_free(tma, p);
        }
    }
    PMIX_RELEASE(ki->table);
}

PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_keyindex_t,
                                pmix_object_t,
                                keyindex_construct, keyindex_destruct);

static void info_con(pmix_rank_info_t *info)
{
    info->peerid = -1;
    info->pid = -1;
    info->realuid = 0;
    info->uid = 0;
    info->realgid = 0;
    info->gid = 0;
    info->pname.nspace = NULL;
    info->pname.rank = PMIX_RANK_UNDEF;
    info->modex_recvd = false;
    info->proc_cnt = 0;
    info->server_object = NULL;
    info->host_registered = false;
}
static void info_des(pmix_rank_info_t *info)
{
    if (NULL != info->pname.nspace) {
        free(info->pname.nspace);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_rank_info_t,
                                pmix_list_item_t,
                                info_con, info_des);

static void pcon(pmix_peer_t *p)
{
    p->nptr = NULL;
    p->proc_type.type = PMIX_PROC_UNDEF;
    p->proc_type.major = PMIX_MAJOR_WILDCARD;
    p->proc_type.minor = PMIX_MINOR_WILDCARD;
    p->proc_type.release = PMIX_RELEASE_WILDCARD;
    p->proc_type.flag = 0;
    p->protocol = PMIX_PROTOCOL_UNDEF;
    p->finalized = false;
    p->info = NULL;
    p->proc_cnt = 0;
    p->index = 0;
    p->sd = -1;
    p->send_ev_active = false;
    p->recv_ev_active = false;
    PMIX_CONSTRUCT(&p->send_queue, pmix_list_t);
    p->send_msg = NULL;
    p->recv_msg = NULL;
    p->commit_cnt = 0;
    p->upstream = false;
    PMIX_CONSTRUCT(&p->epilog.cleanup_dirs, pmix_list_t);
    PMIX_CONSTRUCT(&p->epilog.cleanup_files, pmix_list_t);
    PMIX_CONSTRUCT(&p->epilog.ignores, pmix_list_t);
}

static void pdes(pmix_peer_t *p)
{
    if (NULL != p->nptr) {
        PMIX_RELEASE(p->nptr);
    }
    /* The events go before the socket does. Deleting an event after its
     * descriptor is closed aims epoll_ctl(EPOLL_CTL_DEL) at a descriptor
     * NUMBER that may already belong to a different socket - and with the
     * close first, libevent also spends the interval believing that number
     * is still watched, so a new socket given the same number is never
     * added. See remove_client() in pmix_server.c. */
    if (p->send_ev_active) {
        pmix_event_del(&p->send_event);
    }
    if (p->recv_ev_active) {
        pmix_event_del(&p->recv_event);
    }
    p->send_ev_active = false;
    p->recv_ev_active = false;
    if (0 <= p->sd) {
        CLOSE_THE_SOCKET(p->sd);
    }

    if (NULL != p->info) {
        PMIX_RELEASE(p->info);
    }

    PMIX_LIST_DESTRUCT(&p->send_queue);
    if (NULL != p->send_msg) {
        PMIX_RELEASE(p->send_msg);
    }
    if (NULL != p->recv_msg) {
        PMIX_RELEASE(p->recv_msg);
    }
    /* perform any epilog */
    pmix_execute_epilog(&p->epilog);
    /* cleanup the epilog */
    PMIX_LIST_DESTRUCT(&p->epilog.cleanup_dirs);
    PMIX_LIST_DESTRUCT(&p->epilog.cleanup_files);
    PMIX_LIST_DESTRUCT(&p->epilog.ignores);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_peer_t,
                                pmix_object_t,
                                pcon, pdes);

static void iofreqcon(pmix_iof_req_t *p)
{
    p->requestor = NULL;
    p->local_id = 0;
    p->remote_id = 0;
    p->procs = NULL;
    p->nprocs = 0;
    pmix_iof_init_flags(&p->flags);
    p->channels = PMIX_FWD_NO_CHANNELS;
    p->cbfunc = NULL;
    p->regcbfunc = NULL;
    p->cbdata = NULL;
}
static void iofreqdes(pmix_iof_req_t *p)
{
    if (NULL != p->requestor) {
        PMIX_RELEASE(p->requestor);
    }
    if (0 < p->nprocs) {
        PMIX_PROC_FREE(p->procs, p->nprocs);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_iof_req_t, pmix_object_t, iofreqcon, iofreqdes);

static void scon(pmix_shift_caddy_t *p)
{
    PMIX_CONSTRUCT_LOCK(&p->lock);
    p->codes = NULL;
    p->ncodes = 0;
    p->sessionid = UINT32_MAX;
    p->peer = NULL;
    p->proc = NULL;
    p->pname.nspace = NULL;
    p->pname.rank = PMIX_RANK_UNDEF;
    p->data = NULL;
    p->ndata = 0;
    p->key = NULL;
    p->info = NULL;
    p->ninfo = 0;
    p->directives = NULL;
    p->ndirs = 0;
    p->evhdlr = NULL;
    p->iofreq = NULL;
    p->kv = NULL;
    p->vptr = NULL;
    p->cd = NULL;
    p->tracker = NULL;
    p->enviro = false;
    p->cbfunc.relfn = NULL;
    p->cbdata = NULL;
    p->ref = 0;
}
static void scdes(pmix_shift_caddy_t *p)
{
    PMIX_DESTRUCT_LOCK(&p->lock);
    if (NULL != p->peer) {
        PMIX_RELEASE(p->peer);
    }
    if (NULL != p->pname.nspace) {
        free(p->pname.nspace);
    }
    if (NULL != p->kv) {
        PMIX_RELEASE(p->kv);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_shift_caddy_t,
                                pmix_object_t,
                                scon, scdes);

static void lgcon(pmix_get_logic_t *p)
{
    memset(&p->p, 0, sizeof(pmix_proc_t));
    p->pntrval = false;
    p->stval = false;
    p->optional = false;
    p->immediate = false;
    p->add_immediate = false;
    p->refresh_cache = false;
    p->scope = PMIX_SCOPE_UNDEF;
    p->sessioninfo = false;
    p->sessiondirective = false;
    p->sessionid = UINT32_MAX;
    p->nodeinfo = false;
    p->nodedirective = false;
    p->hostname = NULL;
    p->nodeid = UINT32_MAX;
    p->appinfo = false;
    p->appdirective = false;
    p->appnum = UINT32_MAX;
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_get_logic_t,
                                pmix_object_t,
                                lgcon, NULL);

static void cbcon(pmix_cb_t *p)
{
    PMIX_CONSTRUCT_LOCK(&p->lock);
    p->checked = false;
    PMIX_CONSTRUCT(&p->data, pmix_buffer_t);
    p->cbfunc.ptlfn = NULL;
    p->cbdata = NULL;
    p->pname.nspace = NULL;
    p->pname.rank = PMIX_RANK_UNDEF;
    p->scope = PMIX_SCOPE_UNDEF;
    p->key = NULL;
    p->value = NULL;
    p->procs = NULL;
    p->nprocs = 0;
    p->info = NULL;
    p->ninfo = 0;
    p->dist = NULL;
    p->infocopy = false;
    p->nvals = 0;
    PMIX_CONSTRUCT(&p->kvs, pmix_list_t);
    p->copy = false;
    p->lg = NULL;
    p->timer_running = false;
    p->fabric = NULL;
    p->topo = NULL;
}
static void cbdes(pmix_cb_t *p)
{
    if (p->timer_running) {
        pmix_event_del(&p->ev);
    }
    if (NULL != p->pname.nspace) {
        free(p->pname.nspace);
    }
    PMIX_DESTRUCT(&p->data);
    if (p->infocopy) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
    if (NULL != p->dist) {
        PMIX_DEVICE_DIST_FREE(p->dist, p->nvals);
    }
    PMIX_LIST_DESTRUCT(&p->kvs);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_cb_t,
                                pmix_list_item_t,
                                cbcon, cbdes);

PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_info_caddy_t,
                                pmix_list_item_t,
                                NULL, NULL);

static void ifcon(pmix_infolist_t *p)
{
    PMIX_INFO_CONSTRUCT(&p->info);
}
static void ifdes(pmix_infolist_t *p)
{
    PMIX_INFO_DESTRUCT(&p->info);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_infolist_t,
                                pmix_list_item_t,
                                ifcon, ifdes);

static void qlcon(pmix_querylist_t *p)
{
    PMIX_QUERY_CONSTRUCT(&p->query);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_querylist_t,
                                pmix_list_item_t,
                                qlcon, NULL);

static void qcon(pmix_query_caddy_t *p)
{
    PMIX_CONSTRUCT_LOCK(&p->lock);
    p->host_called = false;
    p->queries = NULL;
    p->nqueries = 0;
    p->targets = NULL;
    p->ntargets = 0;
    p->info = NULL;
    p->ninfo = 0;
    PMIX_BYTE_OBJECT_CONSTRUCT(&p->bo);
    PMIX_CONSTRUCT(&p->results, pmix_list_t);
    p->nreplies = 0;
    p->nrequests = 0;
    p->cbfunc = NULL;
    p->valcbfunc = NULL;
    p->cbdata = NULL;
    p->relcbfunc = NULL;
    p->credcbfunc = NULL;
    p->validcbfunc = NULL;
}
static void qdes(pmix_query_caddy_t *p)
{
    PMIX_DESTRUCT_LOCK(&p->lock);
    PMIX_BYTE_OBJECT_DESTRUCT(&p->bo);
    PMIX_PROC_FREE(p->targets, p->ntargets);
    PMIX_INFO_FREE(p->info, p->ninfo);
    PMIX_LIST_DESTRUCT(&p->results);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_query_caddy_t,
                                pmix_object_t,
                                qcon, qdes);

static void ncon(pmix_notify_caddy_t *p)
{
    PMIX_CONSTRUCT_LOCK(&p->lock);
#if defined(__linux__) && PMIX_HAVE_CLOCK_GETTIME
    struct timespec tp;
    (void) clock_gettime(CLOCK_MONOTONIC, &tp);
    p->ts = tp.tv_sec;
#else
    /* Fall back to gettimeofday() if we have nothing else */
    struct timeval tv;
    gettimeofday(&tv, NULL);
    p->ts = tv.tv_sec;
#endif
    p->room = -1;
    memset(p->source.nspace, 0, PMIX_MAX_NSLEN + 1);
    p->source.rank = PMIX_RANK_UNDEF;
    p->range = PMIX_RANGE_UNDEF;
    p->targets = NULL;
    p->ntargets = 0;
    p->nleft = SIZE_MAX;
    p->affected = NULL;
    p->naffected = 0;
    p->nondefault = false;
    p->info = NULL;
    p->ninfo = 0;
}
static void ndes(pmix_notify_caddy_t *p)
{
    PMIX_DESTRUCT_LOCK(&p->lock);
    if (NULL != p->info) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
    PMIX_PROC_FREE(p->affected, p->naffected);
    if (NULL != p->targets) {
        free(p->targets);
    }
}
PMIX_CLASS_INSTANCE(pmix_notify_caddy_t,
                    pmix_object_t,
                    ncon, ndes);

pmix_dstor_t *pmix_dstor_new_tma(uint32_t index,
                                 pmix_tma_t *tma)
{
    pmix_dstor_t *d = (pmix_dstor_t *)pmix_tma_malloc(tma, sizeof(pmix_dstor_t));
    if (PMIX_LIKELY(NULL != d)) {
        d->index = index;
        d->qualindex = UINT32_MAX;
        d->value = NULL;
    }
    return d;
}

void pmix_dstor_release_tma(pmix_dstor_t *d,
                            pmix_tma_t *tma)
{
    if (NULL != d->value) {
        pmix_bfrops_base_tma_value_destruct(d->value, tma);
        pmix_tma_free(tma, d->value);
    }
    pmix_tma_free(tma, d);
}

static void grcon(pmix_group_t *p)
{
    p->grpid = NULL;
    p->members = NULL;
    p->nmbrs = 0;
}
static void grdes(pmix_group_t *p)
{
    if (NULL != p->grpid) {
        free(p->grpid);
        p->grpid = NULL;
    }
    if (NULL != p->members) {
        PMIX_PROC_FREE(p->members, p->nmbrs);
        p->members = NULL;
    }
}
PMIX_CLASS_INSTANCE(pmix_group_t,
                    pmix_list_item_t,
                    grcon, grdes);

/* Is this path one the client asked us to leave alone? dirpath_destroy
 * asks the same question of the directory it is descending and of every
 * file inside it; the cleanup_files loop below did not ask it at all,
 * so an ignore naming a path already registered for cleanup was
 * recorded and then had no effect - the epilog went on unlinking a file
 * the client had asked it to keep. pmix_server_job_ctrl refuses the
 * reverse order with PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES, which is
 * what says the two lists are meant to be exclusive; an ignore arriving
 * second is the one way a path can reach both, and it is the ignore
 * that has to win. */
static bool epilog_ignored(pmix_epilog_t *epi, const char *path)
{
    pmix_cleanup_file_t *cf;

    PMIX_LIST_FOREACH (cf, &epi->ignores, pmix_cleanup_file_t) {
        if (0 == strcmp(cf->path, path)) {
            return true;
        }
    }
    return false;
}

/* The removals one identity asked for. Runs either directly or inside a
 * forked child that has dropped to that identity - see
 * pmix_execute_epilog below - so it must touch nothing but the
 * filesystem: no event base, no allocation the parent would have to see,
 * and no change to the lists, which the caller drains once every
 * identity's walk is over so that a second call finds nothing to do. */
static void epilog_walk(pmix_epilog_t *epi, uid_t uid, gid_t gid)
{
    pmix_cleanup_file_t *cf;
    pmix_cleanup_dir_t *cd;
    int fd;

    /* Every entry on these two lists carries exactly one path.
     * pmix_server_job_ctrl is the only thing in the tree that builds
     * one, and it expands the comma-delimited value the client sent
     * before anything is compared against it - which is what makes the
     * ignore test here, and the top-directory test in dirpath_destroy,
     * whole-path comparisons that can actually match. Do not re-split
     * here: a second expansion point is how those comparisons came to be
     * made against a string no constructed path ever equals. */

    /* start with any specified files. Nothing is reported from here: in
     * a forked child, a lock another thread held at the fork would never
     * be released */
    PMIX_LIST_FOREACH (cf, &epi->cleanup_files, pmix_cleanup_file_t) {
        if (uid != cf->uid || gid != cf->gid) {
            continue;
        }
        if (!epilog_ignored(epi, cf->path)) {
            (void) unlink(cf->path);
        }
    }

    /* now cleanup the directories. Each is opened without following a
     * symlink at its final component, and walked through descriptors -
     * see dirpath_destroy_at */
    PMIX_LIST_FOREACH (cd, &epi->cleanup_dirs, pmix_cleanup_dir_t) {
        if (uid != cd->uid || gid != cd->gid) {
            continue;
        }
        if (NULL == cd->path || epilog_ignored(epi, cd->path)) {
            continue;
        }
        fd = open(cd->path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (0 > fd) {
            continue;
        }
        dirpath_destroy_at(fd, cd->path, cd, epi);
        /* rmdir removes only an empty directory, and never follows a
         * symlink at the final component */
        if (!cd->leave_topdir) {
            (void) rmdir(cd->path);
        }
    }
}

static void epilog_drain(pmix_epilog_t *epi)
{
    pmix_list_item_t *item;

    /* the walk is done, so take the lists down - every caller of
     * pmix_execute_epilog either destructs the epilog immediately
     * afterwards or may reach it again through a later teardown, and the
     * second visit must find nothing rather than removing the same paths
     * a second time */
    while (NULL != (item = pmix_list_remove_first(&epi->cleanup_files))) {
        PMIX_RELEASE(item);
    }
    while (NULL != (item = pmix_list_remove_first(&epi->cleanup_dirs))) {
        PMIX_RELEASE(item);
    }
}

/* Remove what each peer asked us to remove, as that peer.
 *
 * The paths come off the wire, and every entry records the authenticated
 * uid and gid of the peer whose request put it there
 * (pmix_server_job_ctrl). The entries on one epilog can come from several
 * peers, so each identity gets a walk of its own, over its own entries
 * only. An entry with no recorded identity is never acted on.
 *
 * Doing the walk under the client's own identity hands the decision to
 * the kernel, which is the only thing that gets symlinks, "..", and every
 * other traversal right without a check of our own racing the filesystem.
 * There are two ways to get there and we take the cheap one when it
 * applies:
 *
 *   - We are already that user. The ordinary case: a per-user PMIx server
 *     has the client's identity to begin with, and the kernel is already
 *     applying exactly the check we want. Walk in place. This compares
 *     our own process credentials rather than anything on disk, so there
 *     is no time-of-check window to lose - only another thread calling
 *     seteuid() could invalidate it, and nothing in this library does.
 *
 *   - We are not, so fork and drop in the child. Only a privileged server
 *     can drop to somebody else, and that is exactly the server this
 *     matters for. An unprivileged server whose identity does not match
 *     fails the drop, which is the right answer: it could not have
 *     removed those paths anyway - the kernel would refuse the unlink -
 *     so the child exits having done nothing.
 *
 * A child rather than seteuid() on the spot because credentials are
 * per-process: glibc implements the POSIX semantics with a broadcast to
 * every thread, so dropping here would run the whole server as the client
 * for the duration of the walk. The epilog runs at job termination and
 * never on a hot path, so a fork per privileged cleanup is affordable and
 * the window simply does not exist.
 *
 * The child takes the requester's supplementary groups, so that it can
 * remove what the requester reaches only through one. They are looked up
 * here, before the fork: a lookup in the child could reach NSS, whose
 * locks another of our threads may hold at the fork. When they cannot
 * be found, the child keeps only the requester's gid, which errs toward
 * removing too little.
 */
#if defined(HAVE_FORK) && defined(HAVE_WAITPID)
static gid_t *epilog_groups(uid_t uid, gid_t gid, int *ngroups)
{
    gid_t *groups = NULL;
#    if defined(HAVE_GETGROUPLIST)
    struct passwd pwd, *pw = NULL;
    char *pwbuf;
    long pwlen;
    int n = 32, have, pass;

    pwlen = sysconf(_SC_GETPW_R_SIZE_MAX);
    if (0 >= pwlen) {
        pwlen = 16384;
    }
    pwbuf = (char *) malloc((size_t) pwlen);
    if (NULL != pwbuf && 0 == getpwuid_r(uid, &pwd, pwbuf, (size_t) pwlen, &pw) &&
        NULL != pw) {
        /* the list may be longer than our first guess - getgrouplist
         * says how long it is when it does not fit */
        for (pass = 0; pass < 2; pass++) {
            groups = (gid_t *) calloc((size_t) n, sizeof(gid_t));
            if (NULL == groups) {
                break;
            }
            have = n;
            /* the list argument is gid_t * on some platforms and int *
             * on others, both the same size */
            if (0 <= getgrouplist(pw->pw_name, gid, (void *) groups, &have)) {
                *ngroups = have;
                free(pwbuf);
                return groups;
            }
            free(groups);
            groups = NULL;
            if (have <= n) {
                break;
            }
            n = have;
        }
    }
    free(pwbuf);
#    else
    PMIX_HIDE_UNUSED_PARAMS(uid);
#    endif
    groups = (gid_t *) malloc(sizeof(gid_t));
    if (NULL != groups) {
        groups[0] = gid;
        *ngroups = 1;
    }
    return groups;
}
#endif

/* One identity's walk: in place when we already are that identity, else
 * in a child that drops to it */
static void epilog_run_as(pmix_epilog_t *epi, uid_t uid, gid_t gid)
{
#if defined(HAVE_FORK) && defined(HAVE_WAITPID)
    pid_t pid, r;
    int status, ngroups = 0;
    gid_t *groups;
#endif

    if ((uid_t) -1 == uid || (gid_t) -1 == gid) {
        /* nobody vouched for these entries - see above */
        return;
    }
    if (geteuid() == uid && getegid() == gid) {
        epilog_walk(epi, uid, gid);
        return;
    }

#if defined(HAVE_FORK) && defined(HAVE_WAITPID)
    groups = epilog_groups(uid, gid, &ngroups);
    if (NULL == groups) {
        return;
    }
    pid = fork();
    if (0 > pid) {
        /* we cannot get to the requester's identity, and doing the
         * removals as ourselves is the behavior this function exists to
         * stop */
        pmix_output_verbose(10, pmix_globals.debug_output,
                            "epilog: cannot fork to drop privileges: %s", strerror(errno));
        free(groups);
        return;
    }
    if (0 == pid) {
        /* Child. Nothing here may return: every path out is _exit(), not
         * exit(), because this is a forked child of a threaded process
         * and running the parent's atexit handlers would tear down a
         * library that is still very much alive in the parent. */
#    if defined(HAVE_SETGROUPS)
        /* setuid() does not touch the supplementary groups, so without
         * this the child keeps *our* group memberships and can reach a
         * file the requester cannot */
        if (0 != setgroups(ngroups, groups)) {
            _exit(1);
        }
#    else
        /* without setgroups() the child would keep our own groups, so
         * do nothing rather than act with them */
        _exit(1);
#    endif
        /* group first: once the uid is gone so is the privilege needed
         * to change the gid */
        if (0 != setgid(gid)) {
            _exit(1);
        }
        if (0 != setuid(uid)) {
            _exit(1);
        }
        /* a drop that silently did not take would have us doing the
         * removals with our original identity, in a child, which is the
         * whole thing we are avoiding */
        if (geteuid() != uid || getuid() != uid) {
            _exit(1);
        }
        epilog_walk(epi, uid, gid);
        _exit(0);
    }
    free(groups);

    /* Parent. Wait for our own child by pid, and only our own. The host
     * process we are embedded in may sweep with waitpid(-1) or set
     * SIGCHLD to SIG_IGN, in which case our child is reaped out from
     * under us and ECHILD means "already gone", not "failed". */
    status = 0;
    do {
        r = waitpid(pid, &status, 0);
    } while (0 > r && EINTR == errno);
    if (pid == r && WIFEXITED(status) && 0 != WEXITSTATUS(status)) {
        /* the child could not become the requester and so removed
         * nothing. That is the correct outcome, but it is also the one
         * that looks exactly like a cleanup that quietly did not happen,
         * so say so */
        pmix_output_verbose(10, pmix_globals.debug_output,
                            "epilog: could not assume uid %lu gid %lu - nothing removed",
                            (unsigned long) uid, (unsigned long) gid);
    }
#else
    PMIX_HIDE_UNUSED_PARAMS(epi);
#endif
}

/* Has an entry ahead of `stop` on the epilog's lists - files first, then
 * directories - already named this identity? Its walk covered them all */
static bool epilog_identity_seen(pmix_epilog_t *epi, pmix_list_item_t *stop, uid_t uid,
                                 gid_t gid)
{
    pmix_cleanup_file_t *cf;
    pmix_cleanup_dir_t *cd;

    PMIX_LIST_FOREACH (cf, &epi->cleanup_files, pmix_cleanup_file_t) {
        if (&cf->super == stop) {
            return false;
        }
        if (uid == cf->uid && gid == cf->gid) {
            return true;
        }
    }
    PMIX_LIST_FOREACH (cd, &epi->cleanup_dirs, pmix_cleanup_dir_t) {
        if (&cd->super == stop) {
            return false;
        }
        if (uid == cd->uid && gid == cd->gid) {
            return true;
        }
    }
    return false;
}

void pmix_execute_epilog(pmix_epilog_t *epi)
{
    pmix_cleanup_file_t *cf;
    pmix_cleanup_dir_t *cd;

    if (0 == pmix_list_get_size(&epi->cleanup_files) &&
        0 == pmix_list_get_size(&epi->cleanup_dirs)) {
        /* nothing registered - do not pay for any of the below */
        return;
    }

    /* one walk per identity that registered anything, in the order the
     * identities first appear */
    PMIX_LIST_FOREACH (cf, &epi->cleanup_files, pmix_cleanup_file_t) {
        if (!epilog_identity_seen(epi, &cf->super, cf->uid, cf->gid)) {
            epilog_run_as(epi, cf->uid, cf->gid);
        }
    }
    PMIX_LIST_FOREACH (cd, &epi->cleanup_dirs, pmix_cleanup_dir_t) {
        if (!epilog_identity_seen(epi, &cd->super, cd->uid, cd->gid)) {
            epilog_run_as(epi, cd->uid, cd->gid);
        }
    }

    epilog_drain(epi);
}

/* Empty the directory fd refers to, as far as cd asks. Takes ownership
 * of fd. Every entry is classified and removed relative to the open
 * descriptor (fstatat/openat/unlinkat), never by re-resolving its path,
 * so a symlink is removed as a link rather than followed, and an entry
 * swapped between being classified and being acted on is left alone.
 * path is used only to compare against the ignore list. */
static void dirpath_destroy_at(int fd, const char *path, pmix_cleanup_dir_t *cd,
                               pmix_epilog_t *epi)
{
    DIR *dp;
    struct dirent *ep;
    struct stat buf, childbuf, dirbuf;
    char *filenm;
    int childfd;

    /* the file system this directory is on: the walk stays on it */
    if (0 != fstat(fd, &dirbuf)) {
        close(fd);
        return;
    }
    dp = fdopendir(fd);
    if (NULL == dp) {
        close(fd);
        return;
    }

    while (NULL != (ep = readdir(dp))) {
        /* skip:
         *  - . and ..
         */
        if ((0 == strcmp(ep->d_name, ".")) || (0 == strcmp(ep->d_name, ".."))) {
            continue;
        }

        /* the ignore list holds whole paths, so build this entry's */
        filenm = pmix_os_path(false, path, ep->d_name, NULL);
        if (NULL == filenm) {
            /* the assembled name is longer than PMIX_PATH_MAX, or we are
             * out of memory - either way we cannot tell whether it is to
             * be ignored, so leave it */
            continue;
        }
        if (epilog_ignored(epi, filenm)) {
            free(filenm);
            continue;
        }

        if (0 != fstatat(dirfd(dp), ep->d_name, &buf, AT_SYMLINK_NOFOLLOW)) {
            free(filenm);
            continue;
        }

        if (!S_ISDIR(buf.st_mode)) {
            /* Files - and symlinks, whatever they point at - are removed
             * right here */
            (void) unlinkat(dirfd(dp), ep->d_name, 0);
            free(filenm);
            continue;
        }

        /* If not recursively descending, then a subdirectory is left
         * where it is - we were not told to remove it */
        if (!cd->recurse || buf.st_dev != dirbuf.st_dev) {
            /* not told to, or something on another file system is
             * mounted here - which is not part of the tree */
            free(filenm);
            continue;
        }
        if (0 == unlinkat(dirfd(dp), ep->d_name, AT_REMOVEDIR) || EBUSY == errno) {
            /* empty, and now gone - or a mount point bound from this
             * same file system, which only this tells apart */
            free(filenm);
            continue;
        }
        childfd = openat(dirfd(dp), ep->d_name,
                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (0 <= childfd) {
            /* O_NOFOLLOW refuses a symlink swapped in since the
             * fstatat, but not another directory renamed into place -
             * so descend only into the one that was classified */
            if (0 == fstat(childfd, &childbuf) &&
                childbuf.st_dev == buf.st_dev &&
                childbuf.st_ino == buf.st_ino) {
                dirpath_destroy_at(childfd, filenm, cd, epi);
                /* removes it only if it is now empty */
                (void) unlinkat(dirfd(dp), ep->d_name, AT_REMOVEDIR);
            } else {
                close(childfd);
            }
        }
        free(filenm);
    }

    /* Done with this directory */
    closedir(dp);
}

int pmix_event_assign(struct event *ev, pmix_event_base_t *evbase, int fd, short arg,
                      event_callback_fn cbfn, void *cbd)
{
#if PMIX_HAVE_LIBEV
    event_set(ev, fd, arg, cbfn, cbd);
    event_base_set(evbase, ev);
#else
    event_assign(ev, evbase, fd, arg, cbfn, cbd);
#endif
    return 0;
}

pmix_event_t *pmix_event_new(pmix_event_base_t *b, int fd, short fg, event_callback_fn cbfn,
                             void *cbd)
{
    pmix_event_t *ev = NULL;

#if PMIX_HAVE_LIBEV
    ev = (pmix_event_t *) calloc(1, sizeof(pmix_event_t));
    ev->ev_base = b;
#else
    ev = event_new(b, fd, fg, (event_callback_fn) cbfn, cbd);
#endif

    return ev;
}

#if PMIX_PICKY_COMPILERS
void pmix_hide_unused_params(int x, ...)
{
    va_list ap;
    (void)x;

    va_start(ap, x);
    va_end(ap);
}
#endif
