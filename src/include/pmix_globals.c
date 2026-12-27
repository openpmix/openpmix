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
 * Copyright (c) 2026      Jeff Squyres  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* THIS FILE IS INCLUDED SOLELY TO INSTANTIATE AND INIT/FINALIZE THE GLOBAL CLASSES */

#include "src/include/pmix_config.h"

#include <pthread.h>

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

#include "pmix_common.h"

#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_list.h"
#include "src/common/pmix_iof.h"
#include "src/common/pmix_iof_writer.h"
#include "src/common/pmix_user_worker.h"
#include "src/mca/bfrops/bfrops_types.h"
#include "src/mca/bfrops/base/bfrop_base_tma.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_runas.h"
#include "src/server/pmix_server_ops.h"

const char* PMIX_PROXY_VERSION = PMIX_PROXY_VERSION_STRING;
const char* PMIX_PROXY_BUGREPORT = PMIX_PROXY_BUGREPORT_STRING;


static void nsenvcon(pmix_nspace_env_cache_t *p)
{
    /* Not redundant with the zeroing PMIX_NEW does: the destructor below
     * releases this reference and has to tell "never assigned" from
     * "assigned", and a member whose correctness rests on the allocator
     * is one the next reader has to go and check. */
    p->ns = NULL;
    PMIX_CONSTRUCT(&p->envars, pmix_list_t);
}
static void nsenvdes(pmix_nspace_env_cache_t *p)
{
    PMIX_LIST_DESTRUCT(&p->envars);
    /* whoever hands this object a namespace retains it for us (pnet and
     * pgpu both do), so the reference is ours to give back - without this
     * the namespace object outlived the server's own release of it, and
     * every job leaked one */
    if (NULL != p->ns) {
        PMIX_RELEASE(p->ns);
    }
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
    p->holder = NULL;
}
static void cfdes(pmix_cleanup_file_t *p)
{
    if (NULL != p->holder) {
        --p->holder->ncleanups;
        p->holder->nbytes -= strlen(p->path) + 1;
        PMIX_RELEASE(p->holder);
    }
    if (NULL != p->path) {
        free(p->path);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_cleanup_file_t, pmix_list_item_t, cfcon, cfdes);

static void cdcon(pmix_cleanup_dir_t *p)
{
    p->path = NULL;
    p->recurse = false;
    p->empty = false;
    p->leave_topdir = false;
    p->uid = (uid_t) -1;
    p->gid = (gid_t) -1;
    p->holder = NULL;
}
static void cddes(pmix_cleanup_dir_t *p)
{
    if (NULL != p->holder) {
        --p->holder->ncleanups;
        p->holder->nbytes -= strlen(p->path) + 1;
        PMIX_RELEASE(p->holder);
    }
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
    p->was_all_here = false;
    p->all_registered = false;
    p->version_stored = false;
    p->job_info_recvd = false;
    p->jobbkt = NULL;
    p->ndelivered = 0;
    p->gds_in_use = false;
    p->nfinalized = 0;
    p->local_app_fini_fired = false;
    p->self_started = false;
    p->jobdata_hash_valid = false;
    p->jobdata_hash = 0;
    p->grow_room = 0;
    PMIX_CONSTRUCT(&p->room, pmix_list_t);
    p->sessionid = UINT32_MAX;
    PMIX_CONSTRUCT(&p->ranks, pmix_list_t);
    memset(&p->compat, 0, sizeof(p->compat));
    PMIX_CONSTRUCT(&p->epilog.cleanup_dirs, pmix_list_t);
    PMIX_CONSTRUCT(&p->epilog.cleanup_files, pmix_list_t);
    PMIX_CONSTRUCT(&p->epilog.ignores, pmix_list_t);
    PMIX_CONSTRUCT(&p->setup_data, pmix_list_t);
    PMIX_CONSTRUCT(&p->departed, pmix_list_t);
    pmix_iof_init_flags(&p->iof_flags);
    PMIX_CONSTRUCT(&p->sinks, pmix_list_t);
    memset(&p->fwd_files, 0, sizeof(p->fwd_files));
    p->fwd_dirs = NULL;
    p->nfwd_dirs = 0;
    PMIX_LOAD_PROCID(&p->fwd_parent, NULL, PMIX_RANK_UNDEF);
    p->fwd_parent_given = false;
    p->fwd_told = false;
    p->writer_told = false;
    p->files_refused = false;
    p->jobfiles = NULL;
    p->filenames = NULL;
    p->files_owner = (uid_t) -1;
    p->iof_refused = false;
    p->iof_files_refused = false;
    p->iof_refusal_told = false;
    /* no owner until the host names one or registers a client; until
     * then the server's own identity stands in (see pmix_access_t) */
    p->access.registered = false;
    p->access.source = PMIX_OWNER_UNKNOWN;
    p->access.uid = geteuid();
    p->access.gid = getegid();
    p->owner_gid_known = false;
    p->access.uids = NULL;
    p->access.nuids = 0;
    p->access.gids = NULL;
    p->access.ngids = 0;
    p->access.apv_uids = NULL;
    p->access.apv_gids = NULL;
    p->access.napv = 0;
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
    PMIX_LIST_DESTRUCT(&p->departed);
    PMIX_LIST_DESTRUCT(&p->room);
    /* perform any epilog */
    pmix_execute_epilog(&p->epilog, NULL);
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
    free(p->fwd_files.file);
    free(p->fwd_files.directory);
    if (NULL != p->fwd_dirs) {
        PMIx_Info_free(p->fwd_dirs, p->nfwd_dirs);
    }
    PMIX_LIST_DESTRUCT(&p->sinks);
    pmix_iof_jobfiles_release(p->jobfiles);
    pmix_iof_names_release(p->filenames);
    if (NULL != p->access.uids) {
        free(p->access.uids);
    }
    if (NULL != p->access.gids) {
        free(p->access.gids);
    }
    if (NULL != p->access.apv_uids) {
        free(p->access.apv_uids);
    }
    if (NULL != p->access.apv_gids) {
        free(p->access.apv_gids);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_namespace_t,
                                pmix_list_item_t,
                                nscon, nsdes);

static void grmcon(pmix_grow_room_t *p)
{
    p->epoch = 0;
    p->n = 0;
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_grow_room_t,
                                pmix_list_item_t,
                                grmcon, NULL);

static void ncdcon(pmix_nspace_caddy_t *p)
{
    p->ns = NULL;
    p->grow_epoch = 0;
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

/* Constructs an EMPTY index - pmix_keyindex_init() builds the children,
 * because only the caller knows how many keys this one will hold. That
 * makes the constructed form identical to PMIX_KEYINDEX_STATIC_INIT,
 * which is what pmix_globals.keyindex carries before pmix_init() runs;
 * the two used to disagree, so a lookup was safe against one and a
 * NULL dereference against the other. */
static void keyindex_construct(pmix_keyindex_t *ki)
{
    ki->table = NULL;
    ki->lookup = NULL;

    /* Non-reserved keys are numbered from the top of the reserved range
     * upward, so an id says which half it came from. That matters for a
     * key index living in a gds/shmem3 segment: it carries only the
     * non-reserved keys, because the reserved ones already have ids
     * every process agrees on, and lookup_key() tells the two apart by
     * comparing against PMIX_INDEX_BOUNDARY. Matches
     * PMIX_KEYINDEX_STATIC_INIT. */
    ki->next_id = PMIX_INDEX_BOUNDARY;
    /* what THIS index's ids are numbered against - see the note on the
     * field. A reader of a segment we built uses this, not its own. */
    ki->boundary = PMIX_INDEX_BOUNDARY;
}

/* The pointer array allocates max(nkeys, block_size) slots, so a caller
 * asking for fewer than a block still gets a block - and the estimate
 * has to say the same thing. One place, used by both. */
static inline size_t keyindex_table_slots(size_t nkeys)
{
    return (nkeys < PMIX_KEYINDEX_TABLE_BLOCK) ? PMIX_KEYINDEX_TABLE_BLOCK
                                               : nkeys;
}

pmix_status_t pmix_keyindex_init(pmix_keyindex_t *ki, size_t nkeys)
{
    pmix_tma_t *const tma = pmix_obj_get_tma(&ki->super);
    const size_t slots = keyindex_table_slots(nkeys);
    int rc;

    if (NULL != ki->table || NULL != ki->lookup) {
        /* already built - sizing it twice would strand the first pair in
         * a bump allocator that cannot take them back */
        return PMIX_ERR_RESOURCE_BUSY;
    }

    ki->table = PMIX_NEW(pmix_pointer_array_t, tma);
    if (NULL == ki->table) {
        return PMIX_ERR_NOMEM;
    }
    rc = pmix_pointer_array_init(ki->table, (int) slots, INT_MAX,
                                 PMIX_KEYINDEX_TABLE_BLOCK);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    /* the string -> entry side */
    ki->lookup = PMIX_NEW(pmix_hash_table_t, tma);
    if (NULL == ki->lookup) {
        return PMIX_ERR_NOMEM;
    }
    return pmix_hash_table_init(ki->lookup, slots);
}

size_t pmix_keyindex_sizeof_storage(size_t nkeys)
{
    /* Mirror pmix_keyindex_init() above: the object, its pointer array
     * and that array's slots and free-bit map, its lookup table and that
     * table's elements. Keep the two in step - a caller reserving this
     * out of a gds/shmem3 segment and then calling init() has no other
     * way to learn the answer, and being short there is an abort rather
     * than a slow path. */
    const size_t bits_per_word = 8 * sizeof(uint64_t);
    const size_t slots = keyindex_table_slots(nkeys);

    return sizeof(pmix_keyindex_t)
           + sizeof(pmix_pointer_array_t)
           + slots * sizeof(void *)
           + ((slots + bits_per_word - 1) / bits_per_word) * sizeof(uint64_t)
           + sizeof(pmix_hash_table_t)
           + pmix_hash_table_sizeof_storage(slots);
}

static void keyindex_destruct(pmix_keyindex_t *ki)
{
    pmix_tma_t *const tma = pmix_obj_get_tma(&ki->super);

    /* An index that was constructed but never sized has no children -
     * see keyindex_construct(). */
    for (int i = 0; NULL != ki->table && i < ki->table->size; i++) {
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
    /* the lookup table holds borrowed pointers to the entries just
     * freed above, so it only needs its own storage released */
    if (NULL != ki->lookup) {
        PMIX_RELEASE(ki->lookup);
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
    info->pid_from_kernel = false;
    info->realuid = 0;
    info->uid = 0;
    info->realgid = 0;
    info->gid = 0;
    info->pname.nspace = NULL;
    info->pname.rank = PMIX_RANK_UNDEF;
    info->modex_recvd = false;
    info->proc_cnt = 0;
    info->connecting = 0;
    info->lost = false;
    info->returned = false;
    info->server_object = NULL;
    info->host_registered = false;
    info->registered_by_host = false;
    info->jobdata_counted = false;
    PMIX_CONSTRUCT(&info->modex_log, pmix_list_t);
    PMIX_CONSTRUCT(&info->modex_keys, pmix_hash_table_t);
    info->modex_next_id = 0;
    info->modex_ntomb = 0;
    info->modex_dropped = false;
    PMIX_CONSTRUCT(&info->modex_marks, pmix_list_t);
    info->grow_epoch = 0;
    info->ngets = 0;
    info->nbytes = 0;
    info->ncleanups = 0;
    info->ngroups = 0;
}
static void info_des(pmix_rank_info_t *info)
{
    if (NULL != info->pname.nspace) {
        free(info->pname.nspace);
    }
    /* the index points into the log and owns nothing, so it goes
     * first */
    PMIX_DESTRUCT(&info->modex_keys);
    PMIX_LIST_DESTRUCT(&info->modex_log);
    PMIX_LIST_DESTRUCT(&info->modex_marks);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_rank_info_t,
                                pmix_list_item_t,
                                info_con, info_des);

static void mecon(pmix_modex_entry_t *e)
{
    e->id = 0;
    e->key = NULL;
    e->deleted = false;
    e->kv = NULL;
}
static void medes(pmix_modex_entry_t *e)
{
    free(e->key);
    if (NULL != e->kv) {
        PMIX_RELEASE(e->kv);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_modex_entry_t,
                                pmix_list_item_t,
                                mecon, medes);

static void mmcon(pmix_modex_mark_t *m)
{
    m->sig = 0;
    m->watermark = 0;
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_modex_mark_t,
                                pmix_list_item_t,
                                mmcon, NULL);

static void pcon(pmix_peer_t *p)
{
    p->nptr = NULL;
    p->jobdata_gds = NULL;
    p->jobdata_fallback = false;
    p->proc_type.type = PMIX_PROC_UNDEF;
    p->proc_type.major = PMIX_MAJOR_WILDCARD;
    p->proc_type.minor = PMIX_MINOR_WILDCARD;
    p->proc_type.release = PMIX_RELEASE_WILDCARD;
    p->proc_type.flag = 0;
    p->protocol = PMIX_PROTOCOL_UNDEF;
    p->transport = NULL;
    memset(&p->kgroups, 0, sizeof(p->kgroups));
    p->tcp_owner_asked = false;
    p->tcp_owner_rc = PMIX_ERR_NOT_FOUND;
    p->tcp_owner = (uid_t) -1;
    p->finalized = false;
    p->finalize_counted = false;
    p->deregistered = false;
    p->fin_gate = NULL;
    p->closed = false;
    p->stdin_producer = false;
    p->upstream = false;
    p->info = NULL;
    p->proc_cnt = 0;
    p->index = 0;
    p->sd = -1;
    /* the send/recv events are assigned to this peer's socket when the
     * connection is established - until then they are simply unarmed,
     * which is what a zeroed event is */
    memset(&p->send_event, 0, sizeof(p->send_event));
    p->send_ev_active = false;
    memset(&p->recv_event, 0, sizeof(p->recv_event));
    p->recv_ev_active = false;
    PMIX_CONSTRUCT(&p->send_queue, pmix_list_t);
    p->send_msg = NULL;
    p->queued_bytes = 0;
    p->queued_fd_msgs = 0;
    p->queue_overflowed = false;
    p->recv_msg = NULL;
    p->commit_cnt = 0;
    PMIX_CONSTRUCT(&p->epilog.cleanup_dirs, pmix_list_t);
    PMIX_CONSTRUCT(&p->epilog.cleanup_files, pmix_list_t);
    PMIX_CONSTRUCT(&p->epilog.ignores, pmix_list_t);
    p->dyn_tags_start = PMIX_PTL_TAG_DYNAMIC;
    p->dyn_tags_current = PMIX_PTL_TAG_DYNAMIC;
    p->dyn_tags_end = UINT32_MAX;
}

static void pdes(pmix_peer_t *p)
{
    if (NULL != p->nptr) {
        PMIX_RELEASE(p->nptr);
    }
    /* This is the destructor that runs with no event base left - a role
     * releases its peers after pmix_rte_finalize() has freed it - so the
     * deletes below are the ones pmix_event_del_checked() exists for.
     * The flags are cleared either way, so the state a released peer
     * leaves behind says what is true of it.
     *
     * The events go before the socket does. Deleting an event after its
     * descriptor is closed aims epoll_ctl(EPOLL_CTL_DEL) at a descriptor
     * NUMBER that may already belong to a different socket - and with the
     * close first, libevent also spends the interval believing that number
     * is still watched, so a new socket given the same number is never
     * added. See remove_client() in pmix_server_registration.c. */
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
    free(p->kgroups.gids);
    p->kgroups.gids = NULL;

    PMIX_LIST_DESTRUCT(&p->send_queue);
    if (NULL != p->send_msg) {
        PMIX_RELEASE(p->send_msg);
    }
    if (NULL != p->recv_msg) {
        PMIX_RELEASE(p->recv_msg);
    }
    /* perform any epilog */
    pmix_execute_epilog(&p->epilog, NULL);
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
    PMIX_CONSTRUCT_LOCK(&p->lock);
    p->status = PMIX_SUCCESS;
    p->requestor = NULL;
    p->local_id = 0;
    p->remote_id = 0;
    p->procs = NULL;
    p->nprocs = 0;
    pmix_iof_init_flags(&p->flags);
    p->channels = PMIX_FWD_NO_CHANNELS;
    p->directives = NULL;
    p->ndirs = 0;
    p->cbfunc = NULL;
    p->regcbfunc = NULL;
    p->cbdata = NULL;
    p->jobdirs_sent = NULL;
    PMIX_LOAD_PROCID(&p->inherited_from, NULL, PMIX_RANK_UNDEF);
    p->inherited = false;
    p->hosts_sent = NULL;
}
static void iofreqdes(pmix_iof_req_t *p)
{
    if (NULL != p->hosts_sent) {
        PMIX_RELEASE(p->hosts_sent);
    }
    PMIX_DESTRUCT_LOCK(&p->lock);
    if (NULL != p->jobdirs_sent) {
        PMIx_Argv_free(p->jobdirs_sent);
    }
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
    /* Every field gets a value here. PMIX_NEW zeroes the object first,
     * so a skipped one is repeatable rather than random - but zero is
     * PMIX_SUCCESS, and a caddy that reports success because nobody
     * assigned its status is worse than one that reports garbage. */
    p->status = PMIX_SUCCESS;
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
    p->infocopy = false;
    p->info = NULL;
    p->ninfo = 0;
    p->dircopy = false;
    p->directives = NULL;
    p->ndirs = 0;
    p->pdata = NULL;
    p->npdata = 0;
    p->range = PMIX_RANGE_UNDEF;
    p->bo = NULL;
    p->buf = NULL;
    p->dist = NULL;
    p->ndist = 0;
    p->evhdlr = NULL;
    p->iofreq = NULL;
    p->kv = NULL;
    p->vptr = NULL;
    p->cd = NULL;
    p->tracker = NULL;
    p->enviro = false;
    p->cbfunc.relfn = NULL;
    p->cbdata = NULL;
    p->relcbdata = NULL;
    p->ref = 0;
}
static void scdes(pmix_shift_caddy_t *p)
{
    PMIX_DESTRUCT_LOCK(&p->lock);
    if (NULL != p->key) {
        free((char *) p->key);
    }
    if (NULL != p->peer) {
        PMIX_RELEASE(p->peer);
    }
    if (NULL != p->pname.nspace) {
        free(p->pname.nspace);
    }
    if (p->infocopy) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
    if (p->dircopy) {
        PMIX_INFO_FREE(p->directives, p->ndirs);
    }
    if (NULL != p->kv) {
        PMIX_RELEASE(p->kv);
    }
    if (NULL != p->buf) {
        PMIX_RELEASE(p->buf);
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
    p->refresh_cache = false;
    p->scope = PMIX_SCOPE_UNDEF;
    p->realm = PMIX_REALM_UNDEF;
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
    /* false until process_request() has looked at the request and said
     * otherwise: a caddy that never got that far must not be treated as
     * answerable on the caller's thread */
    p->plain = false;
    p->sent_hash = false;
    p->sent_hash_value = 0;
}
static void lgdes(pmix_get_logic_t *p)
{
    if (NULL != p->hostname) {
        free(p->hostname);
        p->hostname = NULL;
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_get_logic_t,
                                pmix_object_t,
                                lgcon, lgdes);

static void cbcon(pmix_cb_t *p)
{
    PMIX_CONSTRUCT_LOCK(&p->lock);
    p->status = PMIX_SUCCESS;
    p->pstatus = PMIX_SUCCESS;
    p->checked = false;
    p->tries = 0;
    PMIX_CONSTRUCT(&p->data, pmix_buffer_t);
    p->cbfunc.ptlfn = NULL;
    p->errhandler_ref = SIZE_MAX; // no handler
    p->cbdata = NULL;
    p->pname.nspace = NULL;
    p->pname.rank = PMIX_RANK_UNDEF;
    p->scope = PMIX_SCOPE_UNDEF;
    p->key = NULL;
    p->value = NULL;
    p->proc = NULL;
    p->procs = NULL;
    p->nprocs = 0;
    p->info = NULL;
    p->ninfo = 0;
    p->directives = NULL;
    p->ndirs = 0;
    p->dist = NULL;
    p->bo = NULL;
    p->infocopy = false;
    p->dircopy = false;
    p->nvals = 0;
    PMIX_CONSTRUCT(&p->kvs, pmix_list_t);
    p->copy = false;
    /* not computed yet - PMIX_GDS_FETCH_KV fills it in if the caller
     * has not, so no caller can forget and no fetch computes it twice */
    p->realm = PMIX_REALM_UNDEF;
    p->get_visibility = false;
    p->scope_exact = false;
    p->lg = NULL;
    p->timer_running = false;
    p->fabric = NULL;
    p->topo = NULL;
    p->held.info = NULL;
    p->held.nbytes = 0;
}
static void cbdes(pmix_cb_t *p)
{
    if (NULL != p->held.info) {
        p->held.info->nbytes -= p->held.nbytes;
        PMIX_RELEASE(p->held.info);
    }
    /* cbcon() constructs this lock unconditionally, so the destructor
     * has to take it down unconditionally - every sibling caddy class
     * in this file does. pthread_mutex_init/pthread_cond_init are
     * allowed to allocate, and on the implementations that do, a
     * pmix_cb_t is the worst possible place to leak: there is one per
     * PMIx_Get, PMIx_Put, PMIx_Commit, PMIx_Fence and query. */
    PMIX_DESTRUCT_LOCK(&p->lock);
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
    /* the directives are borrowed from the caller in every path that
     * simply passes an API's argument down, so only an owner that says
     * so gets them freed - see pmix_server_monitor, which unpacks them
     * off the wire and therefore owns them */
    if (p->dircopy) {
        PMIX_INFO_FREE(p->directives, p->ndirs);
    }
    /* device distances are always our own copy: a caller is only lent
     * them until it calls its release function, and one that keeps them
     * (PMIx_Compute_distances) takes them off the caddy first */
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

PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_peerlist_t,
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

static void ilcon(pmix_ilist_t *p)
{
    p->status = PMIX_SUCCESS;
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_ilist_t,
                                pmix_list_t,
                                ilcon, NULL);

static void qlcon(pmix_querylist_t *p)
{
    PMIX_QUERY_CONSTRUCT(&p->query);
}
static void qldes(pmix_querylist_t *p)
{
    PMIX_QUERY_DESTRUCT(&p->query);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_querylist_t,
                                pmix_list_item_t,
                                qlcon, qldes);

static void qcon(pmix_query_caddy_t *p)
{
    PMIX_CONSTRUCT_LOCK(&p->lock);
    /* every field gets a value here - see the note in scon() */
    p->status = PMIX_SUCCESS;
    p->host_called = false;
    p->incomplete = false;
    p->queries = NULL;
    p->nqueries = 0;
    p->targets = NULL;
    p->ntargets = 0;
    p->info = NULL;
    p->ninfo = 0;
    p->dirs = NULL;
    p->ndirs = 0;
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
    p->requestor = NULL;
    p->reqpeer = NULL;
}
static void qdes(pmix_query_caddy_t *p)
{
    PMIX_DESTRUCT_LOCK(&p->lock);
    PMIX_PROC_FREE(p->requestor, 1);
    if (NULL != p->reqpeer) {
        PMIX_RELEASE(p->reqpeer);
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&p->bo);
    PMIX_QUERY_FREE(p->queries, p->nqueries);
    PMIX_PROC_FREE(p->targets, p->ntargets);
    PMIX_INFO_FREE(p->info, p->ninfo);
    PMIX_LIST_DESTRUCT(&p->results);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_query_caddy_t,
                                pmix_object_t,
                                qcon, qdes);

static void ncon(pmix_notify_caddy_t *p)
{
    p->proxy = false;
    p->size = 0;
    p->order = 0;
    PMIX_CONSTRUCT_LOCK(&p->lock);
    p->room = -1;
    p->status = PMIX_SUCCESS;
    memset(p->source.nspace, 0, PMIX_MAX_NSLEN + 1);
    p->source.rank = PMIX_RANK_UNDEF;
    p->range = PMIX_RANGE_UNDEF;
    p->staylocal = false;
    p->targets = NULL;
    p->ntargets = 0;
    p->nleft = SIZE_MAX;
    p->notified = NULL;
    p->nnotified = 0;
    p->affected = NULL;
    p->naffected = 0;
    p->nondefault = false;
    p->info = NULL;
    p->ninfo = 0;
    p->buf = NULL;
    p->cbfunc = NULL;
    p->cbdata = NULL;
    p->raiser_gids = NULL;
    p->raiser_ngids = 0;
    p->from_tool = false;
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
    if (NULL != p->notified) {
        free(p->notified);
    }
    free(p->raiser_gids);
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
    p->ctxid = SIZE_MAX;
    p->members = NULL;
    p->nmbrs = 0;
    p->notterm = false;
    p->holder = NULL;
}
static void grdes(pmix_group_t *p)
{
    if (NULL != p->holder) {
        --p->holder->ngroups;
        PMIX_RELEASE(p->holder);
    }
    if (NULL != p->grpid) {
        free(p->grpid);
        p->grpid = NULL;
    }
    p->ctxid = SIZE_MAX;
    if (NULL != p->members) {
        PMIX_PROC_FREE(p->members, p->nmbrs);
        p->members = NULL;
    }
}
PMIX_CLASS_INSTANCE(pmix_group_t,
                    pmix_list_item_t,
                    grcon, grdes);

/* What one identity asked to have removed, for that user's thread. It can
 * outlive the epilog it was made from, and us, so it holds copies and no
 * objects */
typedef struct {
    const char *path;
    bool recurse;
    bool empty;
    bool leave_topdir;
} epilog_dir_t;

typedef struct {
    uid_t uid;
    gid_t gid;
    gid_t *gids;
    size_t ngids;
    const char **files;
    size_t nfiles;
    epilog_dir_t *dirs;
    size_t ndirs;
    const char **ignores; /* sorted */
    size_t nignores;
    size_t nheld;         /* how many paths epilog_hold() has for it */
    size_t nbytes;        /* and their size */
    char *strings;        /* what all of the above point into */
    pmix_user_gate_t *gate; /* progress thread only */
} epilog_walk_t;

static void dirpath_destroy_at(int fd, const char *path, const epilog_dir_t *cd,
                               const epilog_walk_t *w);

static int path_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *) a, *(const char *const *) b);
}

/* Is this path one we were told to leave alone? Asked of every path about
 * to be removed, registered files included: a client that names a file to
 * keep means it whichever list the file also reached. pmix_server_job_ctrl
 * refuses the reverse order with PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES,
 * which is what says the two lists are meant to be exclusive; an ignore
 * arriving second is the one way a path can reach both, and it is the
 * ignore that has to win. */
static bool epilog_ignored(const epilog_walk_t *w, const char *path)
{
    return 0 < w->nignores &&
           NULL != bsearch(&path, w->ignores, w->nignores, sizeof(char *), path_cmp);
}

/* The removals one identity asked for. Runs either directly or inside a
 * forked child that has dropped to that identity - see
 * pmix_execute_epilog below - so it must touch nothing but the
 * filesystem. In the child it keeps to the rules in
 * src/util/pmix_runas.h. */
static int epilog_walk(void *arg)
{
    const epilog_walk_t *w = (const epilog_walk_t *) arg;
    size_t n;
    int fd;

    /* Every entry carries exactly one path. pmix_server_job_ctrl is the
     * only thing in the tree that builds one, and it expands the
     * comma-delimited value the client sent before anything is compared
     * against it - which is what makes the ignore test here a whole-path
     * comparison that can actually match. Do not re-split here: a second
     * expansion point is how those comparisons came to be made against a
     * string no constructed path ever equals. */

    /* start with any specified files */
    for (n = 0; n < w->nfiles; n++) {
        if (!epilog_ignored(w, w->files[n]) && 0 > unlink(w->files[n])) {
            pmix_output_verbose(10, pmix_globals.debug_output, "File %s failed to unlink: %s",
                                w->files[n], PMIX_RUNAS_STRERROR(errno));
        }
    }

    /* now cleanup the directories. Each is opened without following a
     * symlink at its final component, and walked through descriptors -
     * see dirpath_destroy_at */
    for (n = 0; n < w->ndirs; n++) {
        if (epilog_ignored(w, w->dirs[n].path)) {
            continue;
        }
        fd = open(w->dirs[n].path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (0 > fd) {
            continue;
        }
        dirpath_destroy_at(fd, w->dirs[n].path, &w->dirs[n], w);
        /* rmdir removes only an empty directory, and never follows a
         * symlink at the final component */
        if (!w->dirs[n].leave_topdir) {
            (void) rmdir(w->dirs[n].path);
        }
    }
    return 0;
}

static void epilog_drain(pmix_epilog_t *epi)
{
    pmix_list_item_t *item;

    /* the walks have been handed out, so take the lists down - every
     * caller of pmix_execute_epilog either destructs the epilog
     * immediately afterwards or may reach it again through a later
     * teardown, and the second visit must find nothing rather than
     * removing the same paths a second time */
    while (NULL != (item = pmix_list_remove_first(&epi->cleanup_files))) {
        PMIX_RELEASE(item);
    }
    while (NULL != (item = pmix_list_remove_first(&epi->cleanup_dirs))) {
        PMIX_RELEASE(item);
    }
}

static void epilog_work(void *arg)
{
    epilog_walk_t *w = (epilog_walk_t *) arg;

    /* no limit on how long: this thread has nothing to do but this user's
     * work, and whoever waits for the cleanup waits on a gate */
    if (0 != pmix_util_run_as_unbounded(w->uid, w->gid, w->gids, w->ngids, epilog_walk, w)) {
        /* the child could not become the requester and so removed
         * nothing. That is the correct outcome, but it is also the one
         * that looks exactly like a cleanup that quietly did not happen,
         * so say so */
        pmix_output_verbose(10, pmix_globals.debug_output,
                            "epilog: could not assume uid %lu gid %lu - nothing removed",
                            (unsigned long) w->uid, (unsigned long) w->gid);
    }
}

static void epilog_done(void *arg)
{
    pmix_user_gate_drop(((epilog_walk_t *) arg)->gate);
}

/* The paths each user's walks hold, for those that have any. An entry is
 * off its process's count once its walk has been handed out, and a walk can
 * be held up for as long as the file system it is on. The last reference to
 * a walk can go on its own thread, hence the lock. */
typedef struct epilog_held_t {
    struct epilog_held_t *next;
    uid_t uid;
    size_t npaths;
    size_t nbytes;
} epilog_held_t;
static epilog_held_t *epilog_held = NULL;
static pthread_mutex_t epilog_held_lock = PTHREAD_MUTEX_INITIALIZER;

static bool epilog_hold(uid_t uid, size_t npaths, size_t nbytes)
{
    epilog_held_t *h;

    pthread_mutex_lock(&epilog_held_lock);
    for (h = epilog_held; NULL != h && uid != h->uid; h = h->next) {
        continue;
    }
    if (NULL == h) {
        h = (epilog_held_t *) calloc(1, sizeof(epilog_held_t));
        if (NULL != h) {
            h->uid = uid;
            h->next = epilog_held;
            epilog_held = h;
        }
    }
    if (NULL != h) {
        h->npaths += npaths;
        h->nbytes += nbytes;
    }
    pthread_mutex_unlock(&epilog_held_lock);
    return (NULL != h);
}

static void epilog_let_go(uid_t uid, size_t npaths, size_t nbytes)
{
    epilog_held_t *h, **p;

    pthread_mutex_lock(&epilog_held_lock);
    for (p = &epilog_held; NULL != (h = *p); p = &h->next) {
        if (uid == h->uid) {
            h->npaths -= npaths;
            h->nbytes -= nbytes;
            if (0 == h->npaths) {
                *p = h->next;
                free(h);
            }
            break;
        }
    }
    pthread_mutex_unlock(&epilog_held_lock);
}

static void epilog_get_held(uid_t uid, size_t *npaths, size_t *nbytes)
{
    epilog_held_t *h;

    *npaths = 0;
    *nbytes = 0;
    pthread_mutex_lock(&epilog_held_lock);
    for (h = epilog_held; NULL != h; h = h->next) {
        if (uid == h->uid) {
            *npaths = h->npaths;
            *nbytes = h->nbytes;
            break;
        }
    }
    pthread_mutex_unlock(&epilog_held_lock);
}

size_t pmix_epilog_under_way(uid_t uid)
{
    size_t npaths, nbytes;

    epilog_get_held(uid, &npaths, &nbytes);
    return npaths;
}

size_t pmix_epilog_bytes_under_way(uid_t uid)
{
    size_t npaths, nbytes;

    epilog_get_held(uid, &npaths, &nbytes);
    return nbytes;
}

static void epilog_release(void *arg)
{
    epilog_walk_t *w = (epilog_walk_t *) arg;

    if (0 < w->nheld) {
        epilog_let_go(w->uid, w->nheld, w->nbytes);
    }
    free(w->gids);
    free(w->files);
    free(w->dirs);
    free(w->ignores);
    free(w->strings);
    free(w);
}

static const char *add_string(char **at, const char *str)
{
    size_t len = strlen(str) + 1;
    char *start = *at;

    memcpy(start, str, len);
    *at += len;
    return start;
}

/* Gather what this identity asked for, and hand it to the user's thread */
static void epilog_run_as(pmix_epilog_t *epi, uid_t uid, gid_t gid, pmix_user_gate_t *gate)
{
    epilog_walk_t *w;
    pmix_cleanup_file_t *cf;
    pmix_cleanup_dir_t *cd;
    size_t len = 1;
    char *at;

    if ((uid_t) -1 == uid || (gid_t) -1 == gid) {
        /* nobody vouched for these entries - see below */
        return;
    }
    w = (epilog_walk_t *) calloc(1, sizeof(epilog_walk_t));
    if (NULL == w) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    w->uid = uid;
    w->gid = gid;
    PMIX_LIST_FOREACH (cf, &epi->cleanup_files, pmix_cleanup_file_t) {
        len += (NULL == cf->path) ? 0 : strlen(cf->path) + 1;
    }
    PMIX_LIST_FOREACH (cd, &epi->cleanup_dirs, pmix_cleanup_dir_t) {
        len += (NULL == cd->path) ? 0 : strlen(cd->path) + 1;
    }
    PMIX_LIST_FOREACH (cf, &epi->ignores, pmix_cleanup_file_t) {
        len += (NULL == cf->path) ? 0 : strlen(cf->path) + 1;
    }
    w->strings = (char *) malloc(len);
    w->files = (const char **) calloc(1 + pmix_list_get_size(&epi->cleanup_files),
                                      sizeof(char *));
    w->dirs = (epilog_dir_t *) calloc(1 + pmix_list_get_size(&epi->cleanup_dirs),
                                      sizeof(epilog_dir_t));
    w->ignores = (const char **) calloc(1 + pmix_list_get_size(&epi->ignores), sizeof(char *));
    /* the groups the host registered for the user, else its one group.
     * Taking the user's own groups, rather than none, lets the walk
     * remove what the user reaches through a supplementary group, and no
     * more */
    if (NULL == w->strings || NULL == w->files || NULL == w->dirs || NULL == w->ignores ||
        PMIX_SUCCESS != pmix_server_user_groups(uid, gid, &w->gids, &w->ngids)) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        epilog_release(w);
        return;
    }
    at = w->strings;
    PMIX_LIST_FOREACH (cf, &epi->cleanup_files, pmix_cleanup_file_t) {
        if (uid == cf->uid && gid == cf->gid && NULL != cf->path) {
            w->files[w->nfiles++] = add_string(&at, cf->path);
        }
    }
    PMIX_LIST_FOREACH (cd, &epi->cleanup_dirs, pmix_cleanup_dir_t) {
        if (uid == cd->uid && gid == cd->gid && NULL != cd->path) {
            w->dirs[w->ndirs].path = add_string(&at, cd->path);
            w->dirs[w->ndirs].recurse = cd->recurse;
            w->dirs[w->ndirs].empty = cd->empty;
            w->dirs[w->ndirs].leave_topdir = cd->leave_topdir;
            ++w->ndirs;
        }
    }
    PMIX_LIST_FOREACH (cf, &epi->ignores, pmix_cleanup_file_t) {
        if (NULL != cf->path) {
            w->ignores[w->nignores++] = add_string(&at, cf->path);
        }
    }
    qsort(w->ignores, w->nignores, sizeof(char *), path_cmp);
    w->nbytes = at - w->strings;
    if (!epilog_hold(uid, w->nfiles + w->ndirs + w->nignores, w->nbytes)) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        epilog_release(w);
        return;
    }
    w->nheld = w->nfiles + w->ndirs + w->nignores;

    w->gate = gate;
    pmix_user_gate_hold(gate);
    if (PMIX_SUCCESS != pmix_user_worker_submit(uid, PMIX_USER_WORKER_FILES, epilog_work,
                                                epilog_done, epilog_release, w)) {
        PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
        pmix_user_gate_drop(gate);
        epilog_release(w);
    }
}

/* The identities an epilog has given walks to. There are few: every one is
 * a user the job's owner lets act on it, or one of that user's groups */
typedef struct {
    uid_t uid;
    gid_t gid;
} epilog_id_t;

typedef struct {
    epilog_id_t *ids;
    size_t n, size;
} epilog_ids_t;

/* Is this identity new? It is not after this. One that cannot be noted is
 * passed over: its walk could not be built either */
static bool epilog_new_identity(epilog_ids_t *seen, uid_t uid, gid_t gid)
{
    epilog_id_t *tmp;
    size_t n;

    for (n = 0; n < seen->n; n++) {
        if (uid == seen->ids[n].uid && gid == seen->ids[n].gid) {
            return false;
        }
    }
    if (seen->n == seen->size) {
        tmp = (epilog_id_t *) realloc(seen->ids, 2 * (seen->size + 1) * sizeof(epilog_id_t));
        if (NULL == tmp) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return false;
        }
        seen->ids = tmp;
        seen->size = 2 * (seen->size + 1);
    }
    seen->ids[seen->n].uid = uid;
    seen->ids[seen->n].gid = gid;
    ++seen->n;
    return true;
}

/* Remove what each peer asked us to remove, as that peer.
 *
 * The paths come off the wire, and every entry records the authenticated
 * uid and gid of the peer whose request put it there
 * (pmix_server_job_ctrl). The entries on one epilog can come from several
 * peers - a job's epilog takes requests from anyone permitted to act on
 * the job - so each identity gets a walk of its own, over its own entries
 * only. An entry with no recorded identity is never acted on: the epilog
 * used to carry one identity for everything on it, defaulting to the
 * server's own, so a request on a job no client had connected from ran
 * as the server - as root, on a root server.
 *
 * Each walk is done on the thread of the user it is for
 * (pmix_user_worker.h), and this returns without waiting for any. A caller
 * that has something to do afterwards passes a gate, which is held until
 * they are over.
 *
 * Doing the walk under the client's own identity hands the decision to
 * the kernel, which is the only thing that gets symlinks, "..", and every
 * other traversal right without a check of our own racing the filesystem.
 * There are two ways to get there and pmix_util_run_as() takes the cheap
 * one when it applies:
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
 */
void pmix_execute_epilog(pmix_epilog_t *epi, struct pmix_user_gate_t *gate)
{
    epilog_ids_t seen = {NULL, 0, 0};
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
        if (epilog_new_identity(&seen, cf->uid, cf->gid)) {
            epilog_run_as(epi, cf->uid, cf->gid, gate);
        }
    }
    PMIX_LIST_FOREACH (cd, &epi->cleanup_dirs, pmix_cleanup_dir_t) {
        if (epilog_new_identity(&seen, cd->uid, cd->gid)) {
            epilog_run_as(epi, cd->uid, cd->gid, gate);
        }
    }
    free(seen.ids);

    epilog_drain(epi);
}

/* Empty the directory fd refers to, as far as cd asks. Takes ownership
 * of fd. Every entry is classified and removed relative to the open
 * descriptor (fstatat/openat/unlinkat), never by re-resolving its path,
 * so a symlink is removed as a link rather than followed, and an entry
 * swapped between being classified and being acted on is left alone.
 * path is used only to compare against the ignore list. */
static void dirpath_destroy_at(int fd, const char *path, const epilog_dir_t *cd,
                               const epilog_walk_t *w)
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
        if (epilog_ignored(w, filenm)) {
            free(filenm);
            continue;
        }

        if (0 != fstatat(dirfd(dp), ep->d_name, &buf, AT_SYMLINK_NOFOLLOW)) {
            free(filenm);
            continue;
        }

        if (!S_ISDIR(buf.st_mode)) {
            /* Files - and symlinks, whatever they point at - are removed
             * right here, except under PMIX_CLEANUP_EMPTY, where the files
             * are precisely what we were told to leave behind. Note this
             * is also what stops that mode from emptying a directory and
             * then removing it: a directory is only removed once it is
             * already empty. */
            if (!cd->empty) {
                (void) unlinkat(dirfd(dp), ep->d_name, 0);
            }
            free(filenm);
            continue;
        }

        /* Both flags descend, for different reasons:
         * PMIX_CLEANUP_RECURSIVE to destroy the subdirectory, and
         * PMIX_CLEANUP_EMPTY because the empty directories it is looking
         * for may be at any depth - and because a directory holding
         * nothing but empty ones becomes empty itself once they are gone,
         * which is what makes the walk bottom-up. Given neither, we were
         * not told to touch a subdirectory at all, so it is left where it
         * is. */
        if (!(cd->recurse || cd->empty) || buf.st_dev != dirbuf.st_dev) {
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
                dirpath_destroy_at(childfd, filenm, cd, w);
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
    event_assign(ev, evbase, fd, arg, cbfn, cbd);
    return 0;
}

pmix_event_t *pmix_event_new(pmix_event_base_t *b, int fd, short fg, event_callback_fn cbfn,
                             void *cbd)
{
    pmix_event_t *ev = NULL;

    ev = event_new(b, fd, fg, (event_callback_fn) cbfn, cbd);
    return ev;
}

/* An object that owns an event normally dies before the base that event
 * is registered on, and then this is just event_del(). Some cannot: each
 * role releases its peers *after* pmix_rte_finalize(), because the
 * two-reference arrangement on mypeer described in
 * src/runtime/pmix_finalize.c requires it - and pmix_rte_finalize() is
 * what stops the progress thread and frees the base. So the peer
 * destructor below, and everything it reaches (its namespace, that
 * namespace's IOF sinks, and each sink's write event), can run with no
 * base left.
 *
 * There is nothing for them to delete by then: libevent tore every event
 * off the base when it freed it. What event_del() does instead is take
 * the base's lock, which is memory that has been handed back. Usually
 * the bytes there still read as an unheld mutex and nobody notices; when
 * they do not, the process blocks on a mutex no thread will ever release
 * and the only symptom is a hang with no output. That is a defect whose
 * appearance depends on what the allocator happens to reuse, so it comes
 * and goes with unrelated changes elsewhere.
 *
 * Rather than leave each such destructor to remember, decline here for
 * all of them: no base, nothing registered, nothing to delete.
 * pmix_rte_finalize() NULLs both pointers once the base is gone, and
 * they are NULL before the first init as well - a window in which no
 * event can have been added either. */
int pmix_event_del_checked(struct event *ev)
{
    if (NULL == pmix_globals.evbase && NULL == pmix_globals.evauxbase) {
        return 0;
    }
    return event_del(ev);
}

static void tcon(pmix_timer_t *p)
{
    p->tv.tv_sec = 0;
    p->tv.tv_usec = 0;
    p->active = false;
    p->payload = NULL;
}
static void tdes(pmix_timer_t *p)
{
    if (p->active) {
        pmix_event_del(&p->ev);
        p->active = false;
    }
}
PMIX_CLASS_INSTANCE(pmix_timer_t,
                    pmix_object_t,
                    tcon, tdes);

#if PMIX_PICKY_COMPILERS
void pmix_hide_unused_params(int x, ...)
{
    va_list ap;
    (void)x;
    va_start(ap, x);
    va_end(ap);
}
#endif
