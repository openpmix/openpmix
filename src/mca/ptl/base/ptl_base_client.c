/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2010-2011 Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2011-2014 Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2011-2013 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2018      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

#include "src/include/pmix_config.h"
#include "src/include/pmix_globals.h"

#include <ctype.h>
#include <string.h>
#ifdef HAVE_FCNTL_H
#    include <fcntl.h>
#endif
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_SOCKET_H
#    include <sys/socket.h>
#endif
#ifdef HAVE_SYS_UIO_H
#    include <sys/uio.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#ifdef HAVE_DIRENT_H
#    include <dirent.h>
#endif

#include "src/client/pmix_client_ops.h"
#include "src/common/pmix_idenv.h"
#include "src/include/pmix_socket_errno.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/gds/gds.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"

#include "src/mca/ptl/base/base.h"

/* a singleton the system server refuses is told so once */
static bool singleton_refusal_shown = false;

/* Whether a PMIX_SERVER_URI directive's text after its first ';' starts
 * with a URI - "<scheme>://" - so that what precedes it is the server's
 * "nspace.rank", as PMIX_SERVER_URI is stored and given to a tool, rather
 * than the URI variables naming the server's release */
static bool starts_with_uri(const char *str)
{
    const char *p = str;

    while (isalnum((unsigned char) *p) || '+' == *p || '-' == *p || '.' == *p) {
        ++p;
    }
    return p != str && 0 == strncmp(p, "://", 3);
}

#if !PMIX_ENABLE_LEGACY_SERVERS
/* Whether `name` is the PMIX_SERVER_URIxx variable of a wire format of a
 * release before PMIX_PTL_LOCAL_MAJOR - and which */
static bool legacy_var(const char *name, uint8_t *major, uint8_t *minor)
{
    const char *d = name + strlen("PMIX_SERVER_URI");

    if (0 != strncmp(name, "PMIX_SERVER_URI", strlen("PMIX_SERVER_URI")) ||
        !isdigit((unsigned char) d[0]) ||
        ('\0' != d[1] && (!isdigit((unsigned char) d[1]) || '\0' != d[2]))) {
        return false;
    }
    *major = (uint8_t) (d[0] - '0');
    *minor = ('\0' == d[1]) ? 0 : (uint8_t) (d[1] - '0');
    return PMIX_PTL_LOCAL_MAJOR > *major;
}

/* Whether a PMIX_SERVER_URI directive's list of variables, ':'-separated,
 * names only earlier releases' wire formats - by the first */
static bool legacy_server_named(const char *list, uint8_t *major, uint8_t *minor)
{
    char **names = PMIx_Argv_split(list, ':');
    bool legacy = (NULL != names && NULL != names[0] &&
                   legacy_var(names[0], major, minor));

    PMIx_Argv_free(names);
    return legacy;
}

/* Whether the server that started us is of an earlier release, by the
 * variables it set: its PMIX_VERSION, else one of the PMIX_SERVER_URIxx
 * names of the wire formats before v70, which pmix_ptl_base_set_peer
 * reads only for a format this PMIx has */
static bool legacy_server_env(uint8_t *major, uint8_t *minor)
{
    static const char *const older[] = {"PMIX_SERVER_URI61", "PMIX_SERVER_URI51",
                                        "PMIX_SERVER_URI41", "PMIX_SERVER_URI4",
                                        "PMIX_SERVER_URI3",  "PMIX_SERVER_URI21",
                                        "PMIX_SERVER_URI2"};
    const char *vrs;
    uint8_t release;
    size_t n;

    vrs = pmix_idenv_get("PMIX_VERSION");
    if (NULL != vrs) {
        if ('v' == vrs[0]) {
            ++vrs;
        }
        return (PMIX_SUCCESS == pmix_ptl_base_parse_version(vrs, major, minor, &release) &&
                0 != *major && PMIX_PTL_LOCAL_MAJOR > *major);
    }
    for (n = 0; n < sizeof(older) / sizeof(older[0]); n++) {
        if (NULL != pmix_idenv_get(older[n])) {
            return legacy_var(older[n], major, minor);
        }
    }
    return false;
}
#endif

/* A client connects to the server named in its environment, or in a
 * PMIX_SERVER_URI directive - or, with neither, looks for a system
 * server and is a singleton if it finds none */
pmix_status_t pmix_ptl_base_client_connect_to_peer(struct pmix_peer_t *pr,
                                                   pmix_info_t *info, size_t ninfo,
                                                   char **suriout)
{
    char *evar = NULL, *suri = NULL, *urispec = NULL, *localuri = NULL;
    char *nspace = NULL;
    pmix_rank_t rank = PMIX_RANK_WILDCARD;
    char *rendfile = NULL, **dirs = NULL;
    pmix_status_t rc;
    pmix_peer_t *peer = (pmix_peer_t *) pr;
    size_t m, n;
    char **tmp, *mycmd;
    void *ilist;
    pid_t mypid;
    pmix_info_t *iptr = NULL;
    size_t niptr = 0;
    pmix_data_array_t darray;
    pmix_list_t connections;
    pmix_connection_t *cn;
    /* Whether we were told where a server is - by a PMIX_SERVER_URI
     * directive or by the launcher's environment - as opposed to going
     * looking for one on our own. See the end of this function. */
    bool given = false;
    /* a directive naming the server and its URI alone */
    bool named = false;
#if !PMIX_ENABLE_LEGACY_SERVERS
    /* the release of a server this PMIx cannot talk to */
    uint8_t major, minor;
#endif
    struct sockaddr_storage addr;
    size_t addrlen;
    pmix_ptl_module_t *transport = NULL;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:tcp: connecting to server");

    *suriout = NULL;
    PMIX_CONSTRUCT(&connections, pmix_list_t);

    /* see if we were given one */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_URI)) {
            given = true;
            /* a string, and one naming at least one URI variable before
             * the URI itself */
            if (PMIX_STRING != info[n].value.type || NULL == info[n].value.data.string ||
                ';' == info[n].value.data.string[0]) {
                PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                rc = PMIX_ERR_BAD_PARAM;
                goto error;
            }
            /* separate out the server URI version(s). Work on a copy -
             * the info array belongs to our caller and must come back
             * unmodified */
            urispec = strdup(info[n].value.data.string);
            if (NULL == urispec) {
                rc = PMIX_ERR_NOMEM;
                goto error;
            }
            suri = strchr(urispec, ';');
            if (NULL == suri) {
                rc = PMIX_ERR_BAD_PARAM;
                goto error;
            }
            if (starts_with_uri(suri + 1)) {
                /* "nspace.rank;uri": the server's local socket, whose
                 * handshake settles the wire format and security */
                suri = NULL;
                named = true;
                PMIX_SET_PEER_TYPE(peer, PMIX_PROC_SERVER);
                pmix_globals.mypeer->protocol = PMIX_PROTOCOL_V2;
                peer->protocol = PMIX_PROTOCOL_V2;
                peer->nptr->compat.bfrops = pmix_bfrops_base_assign_module(NULL);
                pmix_ptl_base.server_release_vouched = true;
                evar = urispec;
                break;
            }
            *suri = '\0';
            ++suri;
            evar = urispec;
            /* set the peer's module and type */
            tmp = PMIx_Argv_split(evar, ':');
            rc = PMIX_ERR_BAD_PARAM;
            for (m = 0; NULL != tmp && NULL != tmp[m]; m++) {
                rc = pmix_ptl_base_set_peer(peer, &tmp[m]);
                if (PMIX_SUCCESS == rc) {
                    break;
                }
            }
            PMIx_Argv_free(tmp);
            if (PMIX_SUCCESS != rc) {
                /* suri points into urispec, which is freed on the way out */
                suri = NULL;
#if !PMIX_ENABLE_LEGACY_SERVERS
                /* a variable of an earlier release's wire format, which
                 * this PMIx does not have - say why */
                if (legacy_server_named(evar, &major, &minor)) {
                    pmix_show_help("help-ptl-base.txt", "legacy-servers-not-built", true,
                                   pmix_globals.hostname, (int) major, (int) minor);
                    rc = PMIX_ERR_NOT_SUPPORTED;
                }
#endif
                goto error;
            }
            /* setup to process the URI */
            evar = suri;
            suri = NULL;
            break;
        }
    }

    /* provide our cmd line and PID */
    PMIX_INFO_LIST_START(ilist);
    mypid = getpid();
    PMIX_INFO_LIST_ADD(rc, ilist, PMIX_PROC_PID, &mypid, PMIX_PID);
    mycmd = pmix_ptl_base_get_cmd_line();
    if (NULL != mycmd) {
        PMIX_INFO_LIST_ADD(rc, ilist, PMIX_CMD_LINE, mycmd, PMIX_STRING);
        free(mycmd);
    }
    PMIX_INFO_LIST_CONVERT(rc, ilist, &darray);
    if (PMIX_ERR_EMPTY == rc) {
        iptr = NULL;
        niptr = 0;
    } else if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        /* the conversion creates its array before filling it, so a failure
         * partway leaves one here that iptr never took over */
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        PMIX_INFO_LIST_RELEASE(ilist);
        goto error;
    } else {
        iptr = (pmix_info_t *) darray.array;
        niptr = darray.size;
    }
    PMIX_INFO_LIST_RELEASE(ilist);

    if (NULL == evar) {
        /* check the environment */
        rc = pmix_ptl_base_set_peer(peer, &evar);
        if (PMIX_SUCCESS == rc) {
            given = true;
            /* the server's local transport, when it named one - with who
             * the kernel must say the server is */
            rc = pmix_ptl_base_use_local_env(evar, &localuri);
            if (PMIX_SUCCESS == rc) {
                evar = localuri;
            } else if (PMIX_ERR_NOT_FOUND != rc) {
                goto error;
            }
        } else if (NULL != pmix_idenv_get("PMIX_NAMESPACE")) {
#if !PMIX_ENABLE_LEGACY_SERVERS
            /* a server of an earlier release named itself in variables
             * only its wire formats are named for, and this PMIx has none
             * of those to recognize them by - say why, not that there are
             * none */
            if (legacy_server_env(&major, &minor)) {
                pmix_show_help("help-ptl-base.txt", "legacy-servers-not-built", true,
                               pmix_globals.hostname, (int) major, (int) minor);
                rc = PMIX_ERR_NOT_SUPPORTED;
                goto error;
            }
#endif
            /* a process its server named has to be told how to reach it */
            pmix_show_help("help-ptl-base.txt", "client-namespace-no-uri", true,
                           pmix_globals.hostname, pmix_idenv_get("PMIX_NAMESPACE"));
            rc = PMIX_ERR_COMM_FAILURE;
            goto error;
        } else {
            /* we must be a singleton */
            PMIX_SET_PEER_TYPE(pmix_globals.mypeer, PMIX_PROC_SINGLETON);
            /* if we weren't given one and don't have one
             * in the environment, we are allowed to check
             * for a system server */
            pmix_globals.mypeer->nptr->compat.bfrops = pmix_bfrops_base_assign_module(NULL);
            pmix_client_globals.myserver->nptr->compat.bfrops = pmix_bfrops_base_assign_module(NULL);
            /* the system server's file, in the directories a system
             * server writes it in - and, only with legacy servers on, at the
             * system tmpdir, where one of an earlier release does */
            dirs = pmix_ptl_base_rndz_dirs(true);
            if (pmix_ptl_base_legacy_walk() && !pmix_ptl_base.system_tmpdir_given) {
                PMIx_Argv_append_unique_nosize(&dirs, pmix_ptl_base.system_tmpdir);
            }
            rc = PMIX_ERR_NOT_FOUND;
            for (m = 0; NULL != dirs && NULL != dirs[m] && PMIX_SUCCESS != rc; m++) {
                if (0 > pmix_asprintf(&rendfile, "%s/pmix.sys.%s", dirs[m],
                                      pmix_globals.hostname)) {
                    PMIx_Argv_free(dirs);
                    rc = PMIX_ERR_NOMEM;
                    goto error;
                }
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "ptl:client looking for system server at %s", rendfile);
                rc = pmix_ptl_base_parse_rndz_file(rendfile, true, &connections);
                if (PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&connections) &&
                    !pmix_ptl_base_system_owner_ok(
                        (pmix_connection_t *) pmix_list_get_first(&connections))) {
                    /* not a system server we take - nor its owner's to
                     * name: look in the next directory */
                    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                        "ptl:client: %s is not root's, our user's, or a "
                                        "listed user's", rendfile);
                    PMIX_LIST_DESTRUCT(&connections);
                    PMIX_CONSTRUCT(&connections, pmix_list_t);
                    rc = PMIX_ERR_NOT_FOUND;
                }
                free(rendfile);
                rendfile = NULL;
            }
            PMIx_Argv_free(dirs);
            if (PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&connections)) {
                cn = (pmix_connection_t *) pmix_list_get_first(&connections);
                /* its server must be the file's owner */
                pmix_ptl_base.rndz_owner_given = true;
                pmix_ptl_base.rndz_owner = cn->owner;
                /* set our protocol to V2 as that is all we support */
                pmix_globals.mypeer->protocol = PMIX_PROTOCOL_V2;
                peer->protocol = PMIX_PROTOCOL_V2;
                PMIX_SET_PEER_VERSION(peer, cn->version, 2, 0);
                pmix_ptl_base.server_release_vouched = cn->vouched;
                /* speak a wire format and security mechanism it accepts,
                 * then go ahead and try to connect */
                rc = pmix_ptl_base_select_compat((struct pmix_peer_t *) peer, cn);
                if (PMIX_SUCCESS == rc) {
                    /* the token our rank was given, if it is this server's */
                    rc = pmix_ptl_base_add_token(&iptr, &niptr, cn->nspace, cn->rank);
                }
                if (PMIX_SUCCESS == rc) {
                    /* its local socket, when the file names one */
                    pmix_ptl_base.server_refusal = PMIX_SUCCESS;
                    rc = pmix_ptl_base_make_connection(peer,
                                                       (NULL != cn->local_uri) ? cn->local_uri
                                                                               : cn->uri,
                                                       iptr, niptr);
                    if (PMIX_SUCCESS != rc && PMIX_SUCCESS != pmix_ptl_base.server_refusal &&
                        !singleton_refusal_shown) {
                        /* the server answered, and did not take us */
                        singleton_refusal_shown = true;
                        pmix_show_help("help-ptl-base.txt", "singleton-refused", true,
                                       pmix_globals.hostname, cn->nspace,
                                       PMIx_Error_string(pmix_ptl_base.server_refusal));
                    }
                }
                if (PMIX_SUCCESS == rc) {
                    /* don't free nspace/uri - we will use them below */
                    nspace = cn->nspace;
                    rank = cn->rank;
                    if (NULL != cn->local_uri) {
                        suri = cn->local_uri;
                        cn->local_uri = NULL;
                    } else {
                        suri = cn->uri;
                        cn->uri = NULL;
                    }
                    cn->nspace = NULL;
                    goto complete;
                }
            }
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:tcp:client is singleton");
            rc = PMIX_ERR_UNREACH;
            goto error;
        }
    }

    /* the URI consists of the following elements:
     *    - server nspace.rank
     *    - ptl rendezvous URI
     */
    rc = pmix_ptl_base_parse_uri(evar, &nspace, &rank, &suri);
    if (PMIX_SUCCESS != rc) {
        goto error;
    }
    if (named) {
        /* only a local socket's handshake says what the server speaks */
        rc = pmix_ptl_base_uri_to_addr(suri, &addr, &addrlen, &transport);
        if (PMIX_SUCCESS != rc || NULL == transport->peer_identity) {
            pmix_show_help("help-ptl-base.txt", "client-uri-not-local", true, evar);
            rc = PMIX_ERR_NOT_SUPPORTED;
            goto error;
        }
    }
    /* the token our rank was given, if it is this server's */
    rc = pmix_ptl_base_add_token(&iptr, &niptr, nspace, rank);
    if (PMIX_SUCCESS != rc) {
        goto error;
    }

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:tcp:client attempt connect to %s:%u at %s", nspace, rank, suri);

    /* the address we were given, should the server not take us there -
     * a URI, never a file, on this path */
    free(pmix_ptl_base.source_file);
    pmix_ptl_base.source_file = NULL;
    free(pmix_ptl_base.source_uri);
    pmix_ptl_base.source_uri = strdup(evar);

    rc = pmix_ptl_base_make_connection(peer, suri, iptr, niptr);
    if (PMIX_SUCCESS != rc) {
        if (NULL != localuri && PMIX_ERR_UNREACH == rc) {
            /* there is no falling back to another transport: a process of
             * this release on this host uses the local one */
            pmix_show_help("help-ptl-base.txt", "local-unreachable", true,
                           pmix_globals.hostname, suri,
                           (0 == pmix_ptl_base.last_connect_errno)
                               ? "the server closed the connection before it answered"
                               : strerror(pmix_ptl_base.last_connect_errno));
        }
        goto error;
    }

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:client connection to %s:%u succeeded", nspace, rank);

complete:
    /* mark the connection as made */
    rc = pmix_ptl_base_complete_connection(peer, nspace, rank);
    if (PMIX_SUCCESS != rc) {
        goto error;
    }
    /* the caller takes ownership of the server URI */
    *suriout = suri;
    suri = NULL;
    rc = PMIX_SUCCESS;

error:
    /* PMIX_ERR_UNREACH is how PMIx_Init learns it is a singleton, and it
     * is only true when nobody told us where a server is: the no-server
     * branch above is the one place it means that. A process that WAS
     * given a server - launched by one, whose environment says so, or
     * handed a PMIX_SERVER_URI - and could not reach it is not a
     * singleton. It is a process that failed to make the connection it
     * was set up to make. Reporting that as UNREACH turned it into a
     * singleton carrying the launcher's namespace and rank but none of its
     * job data, which then failed somewhere far from the cause: under
     * Open MPI, as an MPI_Init that could not pair its TCP interfaces
     * with those of peers on its own node. Say what happened. */
    if (given && PMIX_ERR_UNREACH == rc) {
        rc = PMIX_ERR_COMM_FAILURE;
    }
    /* an identity we were told to expect was for this connect alone */
    pmix_ptl_base.server_expect_given = false;
    pmix_ptl_base_uid_list_clear(&pmix_ptl_base.server_uids);
    pmix_ptl_base.server_expect_userns = PMIX_PTL_USERNS_UNSTATED;
    pmix_ptl_base.server_release_vouched = false;
    pmix_ptl_base.rndz_owner_given = false;
    free(localuri);
    PMIX_LIST_DESTRUCT(&connections);
    if (NULL != urispec) {
        free(urispec);
    }
    if (NULL != nspace) {
        free(nspace);
    }
    if (NULL != suri) {
        free(suri);
    }
    if (NULL != iptr) {
        pmix_ptl_base_wipe_token_info(iptr, niptr);
        PMIX_INFO_FREE(iptr, niptr);
    }
    return rc;
}
