/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 *
 * NOTE: THE MUNGE CLIENT LIBRARY (libmunge) IS LICENSED AS LGPL
 *
 * Copyright (c) 2021-2022 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include "pmix_common.h"

#include "src/include/pmix_globals.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_output.h"

#include <unistd.h>
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#include <munge.h>

#include "psec_munge.h"
#include "src/mca/psec/base/base.h"
#include "src/threads/pmix_threads.h"

static pmix_status_t munge_init(void);
static void munge_finalize(void);
static pmix_status_t create_cred(struct pmix_peer_t *peer, const pmix_info_t directives[],
                                 size_t ndirs, pmix_info_t **info, size_t *ninfo,
                                 pmix_byte_object_t *cred);
static pmix_status_t validate_cred(struct pmix_peer_t *peer, const pmix_info_t directives[],
                                   size_t ndirs, pmix_info_t **info, size_t *ninfo,
                                   const pmix_byte_object_t *cred);

pmix_psec_module_t pmix_munge_module = {.name = "munge",
                                        .init = munge_init,
                                        .finalize = munge_finalize,
                                        .create_cred = create_cred,
                                        .validate_cred = validate_cred};

static pmix_lock_t lock;
static char *mycred = NULL;
static bool initialized = false;
static bool refresh = false;

static pmix_status_t munge_init(void)
{
    int rc;

    pmix_output_verbose(2, pmix_globals.debug_output, "psec: munge init");

    PMIX_CONSTRUCT_LOCK(&lock);
    lock.active = false;

    /* attempt to get a credential as a way of checking that
     * the munge server is available - cache the credential
     * for later use */

    if (EMUNGE_SUCCESS != (rc = munge_encode(&mycred, NULL, NULL, 0))) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "psec: munge failed to create credential: %s", munge_strerror(rc));
        return PMIX_ERR_SERVER_NOT_AVAIL;
    }

    initialized = true;

    return PMIX_SUCCESS;
}

static void munge_finalize(void)
{
    pmix_output_verbose(2, pmix_globals.debug_output, "psec: munge finalize");

    PMIX_ACQUIRE_THREAD(&lock);
    if (NULL != mycred) {
        free(mycred);
        mycred = NULL;
    }
    /* reset our state so that a subsequent re-init of the library
     * starts from a clean slate rather than from a cached credential
     * that no longer exists */
    initialized = false;
    refresh = false;
    PMIX_RELEASE_THREAD(&lock);
    PMIX_DESTRUCT_LOCK(&lock);
}

static pmix_status_t create_cred(struct pmix_peer_t *peer, const pmix_info_t directives[],
                                 size_t ndirs, pmix_info_t **info, size_t *ninfo,
                                 pmix_byte_object_t *cred)
{
    int rc;
    PMIX_HIDE_UNUSED_PARAMS(peer);

    pmix_output_verbose(2, pmix_globals.debug_output, "psec: munge create_cred");

    /* ensure initialization */
    PMIX_BYTE_OBJECT_CONSTRUCT(cred);

    /* if we are responding to a local request to create a credential,
     * then see if they specified a mechanism */
    if (!pmix_psec_base_check_directives("munge", directives, ndirs)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    PMIX_ACQUIRE_THREAD(&lock);
    if (!initialized) {
        /* we have no munged daemon to issue a credential, so we cannot
         * hand back an empty one and call it success */
        PMIX_RELEASE_THREAD(&lock);
        return PMIX_ERR_NOT_SUPPORTED;
    }

    if (!refresh) {
        refresh = true;
    } else {
        /* munge does not allow reuse of a credential, so we have to
         * refresh it for every use. Drop our reference before asking
         * for a new one so a failed encode cannot leave us holding a
         * pointer to freed memory */
        if (NULL != mycred) {
            free(mycred);
            mycred = NULL;
        }
        if (EMUNGE_SUCCESS != (rc = munge_encode(&mycred, NULL, NULL, 0))) {
            pmix_output_verbose(2, pmix_globals.debug_output,
                                "psec: munge failed to create credential: %s",
                                munge_strerror(rc));
            PMIX_RELEASE_THREAD(&lock);
            return PMIX_ERR_NOT_SUPPORTED;
        }
    }
    if (NULL == mycred) {
        PMIX_RELEASE_THREAD(&lock);
        return PMIX_ERR_NOT_SUPPORTED;
    }
    cred->bytes = strdup(mycred);
    if (NULL != cred->bytes) {
        cred->size = strlen(mycred) + 1;
    }
    PMIX_RELEASE_THREAD(&lock);
    if (NULL == cred->bytes) {
        return PMIX_ERR_NOMEM;
    }

    if (NULL != info) {
        /* mark that this came from us */
        PMIX_INFO_CREATE(*info, 1);
        if (NULL == *info) {
            /* our caller only reclaims the credential when we report
             * success, so release it here rather than stranding it */
            PMIX_BYTE_OBJECT_DESTRUCT(cred);
            return PMIX_ERR_NOMEM;
        }
        *ninfo = 1;
        PMIX_INFO_LOAD(&(*info)[0], PMIX_CRED_TYPE, "munge", PMIX_STRING);
    }
    return PMIX_SUCCESS;
}

static pmix_status_t validate_cred(struct pmix_peer_t *peer, const pmix_info_t directives[],
                                   size_t ndirs, pmix_info_t **info, size_t *ninfo,
                                   const pmix_byte_object_t *cred)
{
    pmix_peer_t *pr = (pmix_peer_t *) peer;
    uid_t euid;
    gid_t egid;
    munge_err_t rc;
    uint32_t u32;

    pmix_output_verbose(2, pmix_globals.debug_output, "psec: munge validate_cred %s",
                        (NULL == cred) ? "NULL" : "NON-NULL");

    /* if we are responding to a local request to validate a credential,
     * then see if they specified a mechanism */
    if (!pmix_psec_base_check_directives("munge", directives, ndirs)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    /* munge_decode takes a NUL-terminated string. The credential reaches
     * us as a counted byte object that a remote peer supplied, so we
     * cannot assume it is terminated - hand it on only once we have
     * confirmed that it is */
    if (NULL == cred || NULL == cred->bytes || 0 == cred->size
        || '\0' != cred->bytes[cred->size - 1]) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "psec: munge given a malformed credential");
        return PMIX_ERR_INVALID_CRED;
    }

    /* parse the inbound string */
    if (EMUNGE_SUCCESS != (rc = munge_decode(cred->bytes, NULL, NULL, NULL, &euid, &egid))) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "psec: munge failed to decode credential: %s", munge_strerror(rc));
        return PMIX_ERR_INVALID_CRED;
    }

    /* A credential that came with a connection must be from the user and
     * group that connected. One handed to PMIx_Validate_credential has no
     * connection - it is checked by munge alone, and the identity it
     * carries is what we report */
    if (0 <= pr->sd) {
        if (NULL == pr->info) {
            return PMIX_ERR_INVALID_CRED;
        }
        if (euid != pr->info->uid || egid != pr->info->gid) {
            return PMIX_ERR_INVALID_CRED;
        }
    }

    pmix_output_verbose(2, pmix_globals.debug_output, "psec: munge credential valid");
    if (NULL != info) {
        PMIX_INFO_CREATE(*info, 3);
        if (NULL == *info) {
            return PMIX_ERR_NOMEM;
        }
        *ninfo = 3;
        /* mark that this came from us */
        PMIX_INFO_LOAD(&(*info)[0], PMIX_CRED_TYPE, "munge", PMIX_STRING);
        /* provide the uid it contained */
        u32 = euid;
        PMIX_INFO_LOAD(&(*info)[1], PMIX_USERID, &u32, PMIX_UINT32);
        /* provide the gid it contained */
        u32 = egid;
        PMIX_INFO_LOAD(&(*info)[2], PMIX_GRPID, &u32, PMIX_UINT32);
    }
    return PMIX_SUCCESS;
}
