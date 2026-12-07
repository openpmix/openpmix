/*
 * Copyright (c) 2021-2023 Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2022      Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_UTIL_SHMEM_H
#define PMIX_UTIL_SHMEM_H

#include "src/include/pmix_config.h"
#include "include/pmix_common.h"
#include "src/class/pmix_object.h"

#include <sys/stat.h>

/**
 * Bitmap container for pmix_shmem flags.
 */
typedef uint8_t pmix_shmem_flags_t;

typedef enum {
    /**
     * Indicates that during attach the requested address
     * must match the address returned by memory mapping.
     */
    PMIX_SHMEM_MUST_MAP_AT_RADDR = 0x01
} pmix_shmem_flag_t;

typedef struct pmix_shmem_t {
    /** Parent class. */
    pmix_object_t super;
    /** Flag indicating if attached to segment. */
    volatile bool attached;
    /** Size of shared-memory segment. */
    size_t size;
    /** Address of shared memory segment header. */
    void *hdr_address;
    /** Base data address of shared memory segment. */
    void *data_address;
    /** Buffer holding path to backing store. */
    char backing_path[PMIX_PATH_MAX];
    /** True once pmix_shmem_segment_create() has recorded the identity of
     *  the file it made, below. The name in backing_path can come to mean
     *  some other file afterwards; this is what the file really was. */
    bool have_backing_id;
    dev_t backing_dev;
    ino_t backing_ino;
    /** In the process that created the segment, a descriptor on the
     *  directory it was created in, so it is re-opened and removed there
     *  rather than wherever backing_path comes to lead. -1 elsewhere: a
     *  process that only attached knows the segment by its path. */
    int backing_dirfd;
} pmix_shmem_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_shmem_t);

PMIX_EXPORT pmix_status_t
pmix_shmem_segment_create(
    pmix_shmem_t *shmem,
    size_t size,
    const char *backing_path
);

PMIX_EXPORT pmix_status_t
pmix_shmem_segment_attach(
    pmix_shmem_t *shmem,
    uintptr_t desired_base_address,
    pmix_shmem_flags_t flags
);

PMIX_EXPORT pmix_status_t
pmix_shmem_segment_detach(
    pmix_shmem_t *shmem
);

PMIX_EXPORT pmix_status_t
pmix_shmem_segment_unlink(
    pmix_shmem_t *shmem
);

/**
 * Change ownership of the segment's backing file.
 *
 * Acts only on the file this handle created. Refusing a symlink at the
 * name - which lchown(2) did, and all it did - protects the last
 * component of the path and nothing else: every directory above it is
 * resolved normally, and the path sits under a predictable name, so a
 * directory swapped in along the way, or a hard link, pointed the change
 * at some other file.
 *
 * So the file is opened, and changed through that descriptor only if it
 * is the regular file pmix_shmem_segment_create() made - same device and
 * inode - and has no other name. A file already owned as requested
 * answers success without being touched, so this can be repeated.
 * (uid_t)-1 and (gid_t)-1 leave that half unchanged, as for chown(2).
 *
 * @retval PMIX_ERR_NO_PERMISSIONS The name no longer leads to that file.
 * @retval PMIX_ERR_BAD_PARAM      The handle did not create a segment.
 */
PMIX_EXPORT pmix_status_t
pmix_shmem_segment_chown(
    pmix_shmem_t *shmem,
    uid_t owner,
    gid_t group
);

/**
 * Change permissions of the segment's backing file.
 *
 * Under the same rule as pmix_shmem_segment_chown(), and with the same
 * answers: only the file this handle created, reached through a
 * descriptor, is changed.
 */
PMIX_EXPORT pmix_status_t
pmix_shmem_segment_chmod(
    pmix_shmem_t *shmem,
    mode_t mode
);

/**
 * Returns size padded to page boundary.
 */
PMIX_EXPORT size_t
pmix_shmem_utils_pad_to_page(
    size_t size
);

#endif
