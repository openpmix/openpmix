/* -*- Mode: C; c-basic-offset:4 ; -*- */
/*
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2009 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2012-2013 Los Alamos National Security, Inc.  All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2020 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 *
 */
#include "src/include/pmix_config.h"

#include "pmix_common.h"

#ifdef HAVE_STRING_H
#    include <string.h>
#endif
#ifdef HAVE_STRINGS_H
#    include <strings.h>
#endif
#ifdef HAVE_FCNTL_H
#    include <fcntl.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif

#include "src/class/pmix_list.h"
#include "src/client/pmix_client_ops.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/base/pmix_mca_base_var.h"
#include "src/mca/mca.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_basename.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_show_help.h"

#include "src/mca/ptl/base/base.h"
#include "src/mca/ptl/ptl_types.h"

/*
 * The following file was created by configure.  It contains extern
 * statements and the definition of an array of pointers to each
 * component's public mca_base_component_t struct.
 */

#include "src/mca/ptl/base/static-components.h"

/* Instantiate the global vars */
pmix_ptl_base_t pmix_ptl_base = {
    .initialized = false,
    .selected = false,
    .posted_recvs = PMIX_LIST_STATIC_INIT,
    .unexpected_msgs = PMIX_LIST_STATIC_INIT,
    .listener = PMIX_LISTENER_STATIC_INIT,
    .pending_connections = PMIX_LIST_STATIC_INIT,
    .connection = NULL,
    .current_tag = 0,
    .max_msg_size = 0,
    .session_tmpdir = NULL,
    .system_tmpdir = NULL,
    .report_uri = NULL,
    .uri = NULL,
    .urifile = NULL,
    .sysctrlr_filename = NULL,
    .scheduler_filename = NULL,
    .system_filename = NULL,
    .session_filename = NULL,
    .nspace_filename = NULL,
    .pid_filename = NULL,
    .rendezvous_filename = NULL,
    .rendezvous_dir = PMIX_PTL_MADE_DIR_STATIC_INIT,
    .session_dir = PMIX_PTL_MADE_DIR_STATIC_INIT,
    .system_dir = PMIX_PTL_MADE_DIR_STATIC_INIT,
    .created_rendezvous_file = false,
    .created_sysctrlr_filename = false,
    .created_scheduler_filename = false,
    .created_system_filename = false,
    .created_session_filename = false,
    .created_nspace_filename = false,
    .created_pid_filename = false,
    .created_urifile = false,
    .rendezvous_dirfd = -1,
    .sysctrlr_dirfd = -1,
    .scheduler_dirfd = -1,
    .system_dirfd = -1,
    .session_dirfd = -1,
    .nspace_dirfd = -1,
    .pid_dirfd = -1,
    .urifile_dirfd = -1,
    .urifile_fd = -1,
    .remote_connections = false,
    .connections_specified = false,
    .system_tool = false,
    .allow_foreign_tools = false,
    .session_tool = false,
    .tool_support = false,
    .if_include = NULL,
    .if_exclude = NULL,
    .ipv4_port = 0,
    .disable_ipv4_family = false,
    .ipv6_port = 0,
    .disable_ipv6_family = true,
    .max_retries = 0,
    .wait_to_connect = 0,
    .handshake_wait_time = 60,
    .connect_wait = 0,
    .handshake_max_retries = 0,
    .search_depth = 8,
    .connect_ack_timeout = 5,
    .max_pending_connections = 0,
    .pending_cap = 0,
    .peer_owner_check = PMIX_PTL_OWNER_CHECK_MISMATCH
};
int pmix_ptl_base_output = -1;
pmix_ptl_module_t pmix_ptl = {
    .name = NULL,
    .init = NULL,
    .finalize = NULL,
    .recv = NULL,
    .cancel = NULL,
    .connect_to_peer = NULL,
    .query_servers = NULL,
    .setup_listener = NULL,
    .setup_fork = NULL
};

static size_t max_msg_size = 0;
static char *peer_owner_check = NULL;

static int pmix_ptl_register(pmix_mca_base_register_flag_t flags)
{
    int idx;

    (void) flags;
    pmix_mca_base_var_register("pmix", "ptl", "base", "max_msg_size",
                               "Max size (in Mbytes) of a client/server msg",
                               PMIX_MCA_BASE_VAR_TYPE_SIZE_T,
                               &max_msg_size);
    /* a value too large to express in bytes means "no limit", as zero
     * does - the multiplication would otherwise wrap, and a 4096 MB
     * limit on a 32-bit size_t wraps to an arbitrary smaller limit */
    if (SIZE_MAX / (1024 * 1024) < max_msg_size) {
        pmix_ptl_base.max_msg_size = 0;
    } else {
        pmix_ptl_base.max_msg_size = max_msg_size * 1024 * 1024;
    }

    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "if_include",
                                     "Comma-delimited list of devices and/or CIDR notation of TCP networks "
                                     "(e.g., \"eth0,192.168.0.0/16\").  Mutually exclusive with ptl_tcp_if_exclude.",
                                     PMIX_MCA_BASE_VAR_TYPE_STRING,
                                     &pmix_ptl_base.if_include);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "if_include",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "if_exclude",
                                     "Comma-delimited list of devices and/or CIDR notation of TCP networks to NOT use "
                                     "-- all devices not matching these specifications will be used (e.g., "
                                     "\"eth0,192.168.0.0/16\"). "
                                     "If set to a non-default value, it is mutually exclusive with ptl_tcp_if_include.",
                                     PMIX_MCA_BASE_VAR_TYPE_STRING,
                                     &pmix_ptl_base.if_exclude);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "if_exclude",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    /* if_include and if_exclude need to be mutually exclusive */
    if (NULL != pmix_ptl_base.if_include && NULL != pmix_ptl_base.if_exclude) {
        pmix_show_help("help-ptl-base.txt", "include-exclude", true, pmix_ptl_base.if_include,
                       pmix_ptl_base.if_exclude);
        return PMIX_ERR_NOT_AVAILABLE;
    }

    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "ipv4_port", "IPv4 port to be used",
                                     PMIX_MCA_BASE_VAR_TYPE_INT,
                                     &pmix_ptl_base.ipv4_port);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "ipv4_port",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "ipv6_port", "IPv6 port to be used",
                                     PMIX_MCA_BASE_VAR_TYPE_INT,
                                     &pmix_ptl_base.ipv6_port);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "ipv6_port",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "disable_ipv4_family",
                                     "Disable the IPv4 interfaces", PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                     &pmix_ptl_base.disable_ipv4_family);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "disable_ipv4_family",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    pmix_ptl_base.disable_ipv6_family = true;
    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "disable_ipv6_family",
                                     "Disable the IPv6 interfaces (default:disabled)",
                                     PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                     &pmix_ptl_base.disable_ipv6_family);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "disable_ipv6_family",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "connection_wait_time",
                                     "Number of seconds to wait for the server connection file to appear",
                                     PMIX_MCA_BASE_VAR_TYPE_INT,
                                     &pmix_ptl_base.wait_to_connect);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "connection_wait_time",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "max_retries",
                                     "Number of times to look for the connection file before quitting",
                                     PMIX_MCA_BASE_VAR_TYPE_INT,
                                     &pmix_ptl_base.max_retries);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "max_retries",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "handshake_wait_time",
                                     "Seconds a client or tool waits on a server while connecting to it - for the connect "
                                     "itself, for each send of the handshake request, and for each reply to it "
                                     "(0 = wait indefinitely)",
                                     PMIX_MCA_BASE_VAR_TYPE_INT,
                                     &pmix_ptl_base.handshake_wait_time);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "handshake_wait_time",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "handshake_max_retries",
                                     "Number of times to retry the handshake request before giving up",
                                     PMIX_MCA_BASE_VAR_TYPE_INT,
                                     &pmix_ptl_base.handshake_max_retries);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "handshake_max_retries",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    (void) pmix_mca_base_var_register("pmix", "ptl", "base", "search_depth",
                                      "How many directories below the system tmpdir a tool "
                                      "descends when searching for a server's rendezvous file "
                                      "(default: 8)",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &pmix_ptl_base.search_depth);

    (void) pmix_mca_base_var_register("pmix", "ptl", "base", "connect_ack_timeout",
                                      "Number of seconds a server waits for the rest of an incoming "
                                      "connection request once it has started to arrive, before "
                                      "dropping the connection (0 = wait indefinitely)",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &pmix_ptl_base.connect_ack_timeout);

    (void) pmix_mca_base_var_register("pmix", "ptl", "base", "max_pending_connections",
                                      "Most connections a server holds before they have started "
                                      "to send their connection requests; at the limit, the oldest "
                                      "is dropped to make room for a new one (0 = a quarter of the "
                                      "descriptor limit the server starts with, -1 = no limit)",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &pmix_ptl_base.max_pending_connections);

    peer_owner_check = "mismatch";
    (void) pmix_mca_base_var_register("pmix", "ptl", "base", "peer_owner_check",
                                      "How a server uses the operating system's record of which user "
                                      "owns a connecting peer's end of a TCP connection: \"off\" - do "
                                      "not look it up; \"mismatch\" - refuse a peer whose connection "
                                      "belongs to a user other than the one it claims, or that is on "
                                      "this host but no longer connected, and otherwise take the "
                                      "claimed user; \"require\" - also refuse a peer the operating "
                                      "system cannot vouch for (a peer on another host, or a platform "
                                      "with no way to ask)",
                                      PMIX_MCA_BASE_VAR_TYPE_STRING,
                                      &peer_owner_check);
    if (NULL == peer_owner_check || 0 == strcasecmp(peer_owner_check, "mismatch")) {
        pmix_ptl_base.peer_owner_check = PMIX_PTL_OWNER_CHECK_MISMATCH;
    } else if (0 == strcasecmp(peer_owner_check, "off")) {
        pmix_ptl_base.peer_owner_check = PMIX_PTL_OWNER_CHECK_OFF;
    } else if (0 == strcasecmp(peer_owner_check, "require")) {
        pmix_ptl_base.peer_owner_check = PMIX_PTL_OWNER_CHECK_REQUIRE;
    } else {
        pmix_output(0, "ptl_base_peer_owner_check: unrecognized value \"%s\" - "
                    "expected off, mismatch or require", peer_owner_check);
        return PMIX_ERR_BAD_PARAM;
    }

    idx = pmix_mca_base_var_register("pmix", "ptl", "base", "report_uri",
                                     "Output URI [- => stdout, + => stderr, or filename]",
                                     PMIX_MCA_BASE_VAR_TYPE_STRING,
                                     &pmix_ptl_base.report_uri);
    (void) pmix_mca_base_var_register_synonym(idx, "pmix", "ptl", "tcp", "report_uri",
                                              PMIX_MCA_BASE_VAR_SYN_FLAG_DEPRECATED);

    pmix_ptl_base.tmpdir_check = "warn";
    (void) pmix_mca_base_var_register("pmix", "ptl", "base", "tmpdir_check",
                                      "What a server does when another user could change its "
                                      "tmpdirs - a directory on their path is not root's or its "
                                      "own, or others may write it without the sticky bit: "
                                      "\"warn\" and run on (the default), \"refuse\" to start, "
                                      "or \"silent\": do not check - for a container's own "
                                      "world-writable volume, such as a Kubernetes emptyDir. "
                                      "Clients and tools check their server either way",
                                      PMIX_MCA_BASE_VAR_TYPE_STRING,
                                      &pmix_ptl_base.tmpdir_check);

    return PMIX_SUCCESS;
}

/* Keep everything: a directory we made goes only once it is empty */
static bool _keep_all(int dirfd, const char *name)
{
    PMIX_HIDE_UNUSED_PARAMS(dirfd, name);
    return false;
}

/* Keep non-empty files whose name starts with "output-", and remove
 * everything else - asked relative to the directory holding the entry */
static bool _check_file_at(int dirfd, const char *name)
{
    struct stat st;

    if (0 == strncmp(name, "output-", strlen("output-"))) {
        if (0 != fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) || 0 == st.st_size) {
            return true;
        }
        return false;
    }
    return true;
}

/* Remove a directory we made, through the descriptor on the directory
 * that held it, under whatever name it has there now - and only that
 * directory. With recursive false, only if it is empty: everything we
 * put in it has been removed by then, and anything else is another
 * process's - another server may share it - and not ours to remove */
static void remove_made_dir(pmix_ptl_made_dir_t *made, bool recursive)
{
    if (0 <= made->parentfd) {
        (void) pmix_os_dirpath_destroy_at(made->parentfd, made->name, &made->st, recursive,
                                          recursive ? _check_file_at : _keep_all,
                                          made->path);
        close(made->parentfd);
        made->parentfd = -1;
    }
    if (0 <= made->fd) {
        close(made->fd);
        made->fd = -1;
    }
    free(made->name);
    made->name = NULL;
    free(made->path);
    made->path = NULL;
    made->created = false;
}

/* Remove a rendezvous file we created, relative to the descriptor on
 * the directory we created it in, and release everything held for it */
static void remove_rndz_file(char **filename, bool *created, int *dirfd)
{
    const char *base;

    if (NULL != *filename && *created && 0 <= *dirfd) {
        base = strrchr(*filename, PMIX_PATH_SEP[0]);
        base = (NULL == base) ? *filename : base + 1;
        if (0 != unlinkat(*dirfd, base, 0)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "Remove of %s failed: %s", *filename, strerror(errno));
        }
    }
    if (0 <= *dirfd) {
        close(*dirfd);
        *dirfd = -1;
    }
    free(*filename);
    *filename = NULL;
    *created = false;
}

static pmix_status_t pmix_ptl_close(void)
{
    const char *base;
    struct stat there;

    if (!pmix_ptl_base.initialized) {
        return PMIX_SUCCESS;
    }
    pmix_ptl_base.initialized = false;
    pmix_ptl_base.selected = false;

    /* The role flags pmix_ptl_base_setup_listener reads out of its
     * caller's directives are only ever set from the ones it is given,
     * so a flag left over from the previous cycle - remote connections,
     * tool support - would silently apply to a server that never asked
     * for it. Put back the defaults from the initializer. */
    pmix_ptl_base.remote_connections = false;
    pmix_ptl_base.connections_specified = false;
    pmix_ptl_base.system_tool = false;
    pmix_ptl_base.allow_foreign_tools = false;
    pmix_ptl_base.session_tool = false;
    pmix_ptl_base.tool_support = false;
    pmix_ptl_base.pending_cap = 0;

    /* ensure the listen thread has been shut down */
    pmix_ptl_base_stop_listening();

    if (NULL != pmix_client_globals.myserver) {
        if (0 <= pmix_client_globals.myserver->sd) {
            CLOSE_THE_SOCKET(pmix_client_globals.myserver->sd);
            pmix_client_globals.myserver->sd = -1;
        }
    }
    if (NULL != pmix_ptl_base.connection) {
        free(pmix_ptl_base.connection);
    }
    /* the component will cleanup when closed */
    PMIX_LIST_DESTRUCT(&pmix_ptl_base.posted_recvs);
    PMIX_DESTRUCT(&pmix_ptl_base.listener);
    PMIX_LIST_DESTRUCT(&pmix_ptl_base.pending_connections);

    remove_rndz_file(&pmix_ptl_base.scheduler_filename,
                     &pmix_ptl_base.created_scheduler_filename,
                     &pmix_ptl_base.scheduler_dirfd);
    remove_rndz_file(&pmix_ptl_base.sysctrlr_filename,
                     &pmix_ptl_base.created_sysctrlr_filename,
                     &pmix_ptl_base.sysctrlr_dirfd);
    remove_rndz_file(&pmix_ptl_base.system_filename,
                     &pmix_ptl_base.created_system_filename,
                     &pmix_ptl_base.system_dirfd);
    remove_rndz_file(&pmix_ptl_base.session_filename,
                     &pmix_ptl_base.created_session_filename,
                     &pmix_ptl_base.session_dirfd);
    remove_rndz_file(&pmix_ptl_base.nspace_filename,
                     &pmix_ptl_base.created_nspace_filename,
                     &pmix_ptl_base.nspace_dirfd);
    remove_rndz_file(&pmix_ptl_base.pid_filename,
                     &pmix_ptl_base.created_pid_filename,
                     &pmix_ptl_base.pid_dirfd);
    remove_rndz_file(&pmix_ptl_base.rendezvous_filename,
                     &pmix_ptl_base.created_rendezvous_file,
                     &pmix_ptl_base.rendezvous_dirfd);
    /* the directory we made for it goes after the file */
    remove_made_dir(&pmix_ptl_base.rendezvous_dir, false);
    if (NULL != pmix_ptl_base.uri) {
        free(pmix_ptl_base.uri);
        pmix_ptl_base.uri = NULL;
    }
    if (NULL != pmix_ptl_base.urifile) {
        /* the report file we wrote, from the directory we wrote it in,
         * and only while it is still that file */
        if (pmix_ptl_base.created_urifile && 0 <= pmix_ptl_base.urifile_dirfd) {
            base = strrchr(pmix_ptl_base.urifile, PMIX_PATH_SEP[0]);
            base = (NULL == base) ? pmix_ptl_base.urifile : base + 1;
            if (0 == fstatat(pmix_ptl_base.urifile_dirfd, base, &there, AT_SYMLINK_NOFOLLOW) &&
                there.st_dev == pmix_ptl_base.urifile_st.st_dev &&
                there.st_ino == pmix_ptl_base.urifile_st.st_ino &&
                0 != unlinkat(pmix_ptl_base.urifile_dirfd, base, 0)) {
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "Remove of %s failed: %s",
                                    pmix_ptl_base.urifile, strerror(errno));
            }
        }
        free(pmix_ptl_base.urifile);
        pmix_ptl_base.urifile = NULL;
        pmix_ptl_base.created_urifile = false;
    }
    if (0 <= pmix_ptl_base.urifile_dirfd) {
        close(pmix_ptl_base.urifile_dirfd);
        pmix_ptl_base.urifile_dirfd = -1;
    }
    if (0 <= pmix_ptl_base.urifile_fd) {
        close(pmix_ptl_base.urifile_fd);
        pmix_ptl_base.urifile_fd = -1;
    }
    /* the session tmpdir, if we made it, is swept as before - keeping
     * any non-empty output files - but only the directory we made, from
     * where it is now */
    remove_made_dir(&pmix_ptl_base.session_dir, true);
    free(pmix_ptl_base.session_tmpdir);
    pmix_ptl_base.session_tmpdir = NULL;
    /* and the system tmpdir, if we made it, now our files are out of it.
     * Other servers write there too, so it goes only once it is empty */
    remove_made_dir(&pmix_ptl_base.system_dir, false);
    free(pmix_ptl_base.system_tmpdir);
    pmix_ptl_base.system_tmpdir = NULL;

    return pmix_mca_base_framework_components_close(&pmix_ptl_base_framework, NULL);
}

/* Give back what pmix_ptl_open built, when the open fails. pmix_ptl_close
 * cannot do this: pmix_mca_base_framework_open() answers a failed open by
 * closing the framework, and a framework that never reached OPEN is closed
 * without calling its close function. */
static void open_cleanup(void)
{
    free(pmix_ptl_base.connection);
    pmix_ptl_base.connection = NULL;
    free(pmix_ptl_base.session_tmpdir);
    pmix_ptl_base.session_tmpdir = NULL;
    free(pmix_ptl_base.system_tmpdir);
    pmix_ptl_base.system_tmpdir = NULL;
    free(pmix_ptl_base.urifile);
    pmix_ptl_base.urifile = NULL;
    free(pmix_ptl_base.rendezvous_filename);
    pmix_ptl_base.rendezvous_filename = NULL;
    PMIX_LIST_DESTRUCT(&pmix_ptl_base.posted_recvs);
    PMIX_DESTRUCT(&pmix_ptl_base.listener);
    PMIX_LIST_DESTRUCT(&pmix_ptl_base.pending_connections);
    pmix_ptl_base.initialized = false;
}

static pmix_status_t pmix_ptl_open(pmix_mca_base_open_flag_t flags)
{
    pmix_status_t rc;
    const char *tdir;
    bool server;

    /* initialize globals */
    pmix_ptl_base.initialized = true;
    PMIX_CONSTRUCT(&pmix_ptl_base.posted_recvs, pmix_list_t);
    PMIX_CONSTRUCT(&pmix_ptl_base.listener, pmix_listener_t);
    PMIX_CONSTRUCT(&pmix_ptl_base.pending_connections, pmix_list_t);
    pmix_ptl_base.current_tag = PMIX_PTL_TAG_DYNAMIC;
    pmix_ptl_base.connection = (struct sockaddr_storage *)malloc(sizeof(struct sockaddr_storage));
    if (NULL == pmix_ptl_base.connection) {
        rc = PMIX_ERR_NOMEM;
        goto error;
    }
    memset(pmix_ptl_base.connection, 0, sizeof(struct sockaddr_storage));

    /* check for environ-based directives on the tmpdirs to use. A server
     * or launcher has already resolved both in its init, and they can only
     * be NULL here if that copy failed - which is an allocation failure,
     * not an absent directory */
    server = PMIX_PEER_IS_SERVER(pmix_globals.mypeer) || PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer);
    if (server) {
        tdir = pmix_server_globals.tmpdir;
    } else if (NULL == (tdir = getenv("PMIX_SERVER_TMPDIR"))) {
        tdir = pmix_tmp_directory();
    }
    if (NULL == tdir || NULL == (pmix_ptl_base.session_tmpdir = strdup(tdir))) {
        rc = PMIX_ERR_NOMEM;
        goto error;
    }

    if (server) {
        tdir = pmix_server_globals.system_tmpdir;
    } else if (NULL == (tdir = getenv("PMIX_SYSTEM_TMPDIR"))) {
        tdir = pmix_tmp_directory();
    }
    if (NULL == tdir || NULL == (pmix_ptl_base.system_tmpdir = strdup(tdir))) {
        rc = PMIX_ERR_NOMEM;
        goto error;
    }

    if (NULL != pmix_ptl_base.report_uri && 0 != strcmp(pmix_ptl_base.report_uri, "-")
        && 0 != strcmp(pmix_ptl_base.report_uri, "+")) {
        pmix_ptl_base.urifile = strdup(pmix_ptl_base.report_uri);
        if (NULL == pmix_ptl_base.urifile) {
            rc = PMIX_ERR_NOMEM;
            goto error;
        }
    }

    if (server) {
        if (NULL != (tdir = getenv("PMIX_LAUNCHER_RENDEZVOUS_FILE"))) {
            pmix_ptl_base.rendezvous_filename = strdup(tdir);
            if (NULL == pmix_ptl_base.rendezvous_filename) {
                rc = PMIX_ERR_NOMEM;
                goto error;
            }
        }
    }

    /* Open up all available components */
    rc = pmix_mca_base_framework_components_open(&pmix_ptl_base_framework, flags);
    pmix_ptl_base_output = pmix_ptl_base_framework.framework_output;
    if (PMIX_SUCCESS == rc) {
        return PMIX_SUCCESS;
    }

error:
    open_cleanup();
    return rc;
}

PMIX_MCA_BASE_FRAMEWORK_DECLARE(pmix, ptl, "PMIx Transfer Layer", pmix_ptl_register, pmix_ptl_open,
                                pmix_ptl_close, pmix_mca_ptl_base_static_components,
                                PMIX_MCA_BASE_FRAMEWORK_FLAG_DEFAULT);

/***   INSTANTIATE INTERNAL CLASSES   ***/
static void scon(pmix_ptl_send_t *p)
{
    memset(&p->hdr, 0, sizeof(pmix_ptl_hdr_t));
    p->hdr.tag = UINT32_MAX;
    p->hdr.nbytes = 0;
    p->data = NULL;
    p->hdr_sent = false;
    p->sdptr = NULL;
    p->sdbytes = 0;
}
static void sdes(pmix_ptl_send_t *p)
{
    if (NULL != p->data) {
        PMIX_RELEASE(p->data);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_ptl_send_t,
                                pmix_list_item_t,
                                scon, sdes);

static void rcon(pmix_ptl_recv_t *p)
{
    p->peer = NULL;
    memset(&p->hdr, 0, sizeof(pmix_ptl_hdr_t));
    p->hdr.tag = UINT32_MAX;
    p->hdr.nbytes = 0;
    p->data = NULL;
    p->hdr_recvd = false;
    p->rdptr = NULL;
    p->rdbytes = 0;
}
static void rdes(pmix_ptl_recv_t *p)
{
    /* the payload stays ours until pmix_ptl_base_process_msg loads it into
     * a buffer and clears the pointer. Every other way a message ends - no
     * recv posted for its tag, a recv with no callback, or a connection
     * lost part-way through reading it - releases it with the payload
     * still attached */
    if (NULL != p->data) {
        free(p->data);
    }
    if (NULL != p->peer) {
        PMIX_RELEASE(p->peer);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_ptl_recv_t,
                                pmix_list_item_t,
                                rcon, rdes);

static void prcon(pmix_ptl_posted_recv_t *p)
{
    p->peer = NULL;
    p->tag = UINT32_MAX;
    p->cbfunc = NULL;
    p->cbdata = NULL;
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_ptl_posted_recv_t,
                                pmix_list_item_t,
                                prcon, NULL);

static void srcon(pmix_ptl_sr_t *p)
{
    p->peer = NULL;
    p->bfr = NULL;
    p->cbfunc = NULL;
    p->cbdata = NULL;
}
static void srdes(pmix_ptl_sr_t *p)
{
    if (NULL != p->peer) {
        PMIX_RELEASE(p->peer);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_ptl_sr_t,
                                pmix_object_t,
                                srcon, srdes);

static void pccon(pmix_pending_connection_t *p)
{
    p->need_id = false;
    p->nspace_created = false;
    p->rinfo_created = false;
    PMIX_LOAD_PROCID(&p->proc, NULL, PMIX_RANK_UNDEF);
    p->info = NULL;
    p->ninfo = 0;
    p->peer = NULL;
    p->version = NULL;
    p->bfrops = NULL;
    p->psec = NULL;
    p->gds = NULL;
    p->cred = NULL;
    p->proc_type.type = PMIX_PROC_UNDEF;
    p->proc_type.major = PMIX_MAJOR_WILDCARD;
    p->proc_type.minor = PMIX_MINOR_WILDCARD;
    p->proc_type.release = PMIX_RELEASE_WILDCARD;
    p->proc_type.flag = 0;
    p->psecmod = NULL;
    p->validated = false;
    p->owner_known = false;
    p->owner_uid = (uid_t) -1;
}
static void pcdes(pmix_pending_connection_t *p)
{
    if (NULL != p->info) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
    if (NULL != p->version) {
        free(p->version);
    }
    if (NULL != p->bfrops) {
        free(p->bfrops);
    }
    if (NULL != p->psec) {
        free(p->psec);
    }
    if (NULL != p->gds) {
        free(p->gds);
    }
    if (NULL != p->cred) {
        /* a credential: zero it before the memory is released. Through a
         * volatile pointer, so the stores are not dropped as dead */
        volatile unsigned char *v = (volatile unsigned char *) p->cred;
        size_t n = p->len;

        while (0 < n--) {
            *v++ = 0;
        }
        free(p->cred);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_pending_connection_t,
                                pmix_list_item_t,
                                pccon, pcdes);

static void lcon(pmix_listener_t *p)
{
    memset(&p->ev, 0, sizeof(pmix_event_t));
    p->active = false;
    p->socket = -1;
    p->varname = NULL;
    p->uri = NULL;
    p->owner_given = false;
    p->group_given = false;
    p->mode = S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH;
    memset(&p->retry_ev, 0, sizeof(pmix_event_t));
    p->paused = false;
    p->nretries = 0;
    p->warned = false;
}
static void ldes(pmix_listener_t *p)
{
    if (0 <= p->socket) {
        CLOSE_THE_SOCKET(p->socket);
    }
    if (NULL != p->varname) {
        free(p->varname);
    }
    if (NULL != p->uri) {
        free(p->uri);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_listener_t,
                                pmix_list_item_t,
                                lcon, ldes);

static void qcon(pmix_ptl_queue_t *p)
{
    p->peer = NULL;
    p->buf = NULL;
    p->tag = UINT32_MAX;
}
static void qdes(pmix_ptl_queue_t *p)
{
    if (NULL != p->peer) {
        PMIX_RELEASE(p->peer);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_ptl_queue_t,
                                pmix_object_t,
                                qcon, qdes);

static void ccon(pmix_connection_t *p)
{
    p->sd = -1;
    p->nspace = NULL;
    p->rank = PMIX_RANK_INVALID;
    p->uri = NULL;
    p->version = NULL;
}
static void dcon(pmix_connection_t *p)
{
    if (NULL != p->nspace) {
        free(p->nspace);
    }
    if (NULL != p->uri) {
        free(p->uri);
    }
    if (NULL != p->version) {
        free(p->version);
    }
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_connection_t,
                                pmix_list_item_t,
                                ccon, dcon);
