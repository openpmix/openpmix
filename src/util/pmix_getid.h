/*
 * Copyright (c) 2016-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_GETID_H
#define PMIX_GETID_H

#include "src/include/pmix_config.h"
#include "pmix_common.h"

#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif

BEGIN_C_DECLS

/* Ask the kernel for the credentials of the process on the far end of
 * the connected socket `sd`, and write them to *uid and *gid.
 *
 * Returns PMIX_SUCCESS, in which case both out-parameters have been
 * written; PMIX_ERR_INVALID_CRED if the descriptor has no credentials
 * to report, in which case neither has; or PMIX_ERR_NOT_SUPPORTED on a
 * platform that offers no way to ask. Only a connected AF_UNIX socket
 * gives a meaningful answer. */
PMIX_EXPORT pmix_status_t pmix_util_getid(int sd, uid_t *uid, gid_t *gid);

/* Ask the kernel which user owns the far end of the connected TCP
 * socket `sd`, and write it to *uid. This works only when that far end
 * is a socket on this host: the answer comes from the kernel's own table
 * of TCP connections, looked up by the connection's addresses and ports,
 * so it is the uid that created the peer's socket - not anything the
 * peer said. The kernel does not record a group, so none is returned.
 *
 * macOS shows a process that is not root only its own connections in
 * that table. There the peer's socket is found instead among the
 * descriptors of the processes this one may describe - its own user's,
 * or every one as root - and the uid is the one its holder runs as.
 *
 * Returns:
 *   PMIX_SUCCESS            *uid holds the owner
 *   PMIX_ERR_NOT_FOUND      no established connection with that address
 *                           pair exists in this host's table - the peer is
 *                           on another host or in another network
 *                           namespace, or has already gone away. On macOS
 *                           also: no process this one may describe holds
 *                           it, the holder runs set-user-id, or processes
 *                           of more than one user hold it
 *   PMIX_ERR_NOT_SUPPORTED  this platform offers no way to ask
 *   PMIX_ERR_OUT_OF_RESOURCE  it does, but this process could not ask it
 *                           now - it is out of descriptors or memory, or
 *                           the table kept growing past the buffer. No
 *                           answer, and not to be taken for the one above
 *   PMIX_ERR_BAD_PARAM      `sd` is not a connected IPv4/IPv6 socket
 *
 * *uid is written only on PMIX_SUCCESS. */
PMIX_EXPORT pmix_status_t pmix_util_getid_tcp(int sd, uid_t *uid);

/* Map `id`, an id of this process's user namespace, to the id it has in
 * the parent namespace.
 *
 * The kernel reports a peer's ids translated into the reader's namespace,
 * by the mapping in `mapfile` (/proc/self/uid_map or gid_map): lines of
 * "<first id inside> <first id outside> <count>". In the initial
 * namespace that mapping is the identity.
 *
 * Returns PMIX_SUCCESS with *out written; PMIX_ERR_NOT_FOUND if no line
 * maps `id`; PMIX_ERR_NOT_SUPPORTED where there is no such file - a
 * platform without user namespaces. */
PMIX_EXPORT pmix_status_t pmix_util_id_to_parent(const char *mapfile, uint32_t id,
                                                 uint32_t *out);

/* The uid the kernel reports for an id not mapped into this process's
 * user namespace: /proc/sys/kernel/overflowuid, 65534 where that cannot
 * be read */
PMIX_EXPORT uint32_t pmix_util_overflow_uid(void);

/* Whether `id`, as the kernel reported it for a peer, is the `overflow`
 * id and `mapfile` (as for pmix_util_id_to_parent) has no line for it -
 * so that it names no id of this process's user namespace. False where
 * the map has a line for the overflow id (a subordinate-id range that
 * covers it), and where there is no map file */
PMIX_EXPORT bool pmix_util_id_from_outside(const char *mapfile, uint32_t id, uint32_t overflow);

END_C_DECLS

#endif /* PMIX_PRINTF_H */
