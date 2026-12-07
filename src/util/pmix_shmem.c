/*
 * Copyright (c) 2021-2023 Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2022-2025 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/util/pmix_shmem.h"

#include "pmix_common.h"
#include "pmix_output.h"
#include "src/include/pmix_globals.h"
#include "src/mca/gds/base/base.h"
#include "src/util/pmix_basename.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_string_copy.h"

#ifdef HAVE_FCNTL_H
#include <fcntl.h>
#endif
#include <sys/mman.h>

typedef struct pmix_shmem_header_t {
    /** Reference count. */
    pmix_atomic_int32_t ref_count;
} pmix_shmem_header_t;

static void *
data_addr_from_base(
    void *base_addr
) {
    const size_t header_offset = pmix_shmem_utils_pad_to_page(
        sizeof(pmix_shmem_header_t)
    );
    return (void *)((uintptr_t)base_addr + header_offset);
}

static inline void
inc_ref_count(
    pmix_shmem_header_t *header
) {
    (void)pmix_atomic_fetch_add_32(&header->ref_count, 1);
}

static inline bool
dec_ref_count(
    pmix_shmem_header_t *header
) {
    return pmix_atomic_sub_fetch_32(&header->ref_count, 1) == 0;
}

static pmix_status_t
segment_attach(
    pmix_shmem_t *shmem,
    uintptr_t desired_base_address,
    pmix_shmem_flags_t flags
) {
    pmix_status_t rc = PMIX_SUCCESS;
    void *mmap_addr = MAP_FAILED;

    /* opened relative to its directory rather than by name - see
     * pmix_os_dirpath_open_file() - so a symlink at the backing path
     * does not send the attach at some unrelated file */
    const int fd = pmix_os_dirpath_open_file(shmem->backing_path, O_RDWR, 0);
    if (fd == -1) {
        rc = PMIX_ERR_FILE_OPEN_FAILURE;
        if (0 < pmix_output_get_verbosity(pmix_gds_base_framework.framework_output)) {
            pmix_show_help("help-pmix-util.txt", "failed-file-open", true,
                           shmem->backing_path, strerror(errno));
        }
        goto out;
    }

    mmap_addr = mmap(
        (void *)desired_base_address, shmem->size,
        PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0
    );
    if (MAP_FAILED == mmap_addr) {
        rc = PMIX_ERR_NOMEM;
        goto out;
    }
    // Check flags.
    // The caller wants memory mapped at their requested address.
    if ((flags & PMIX_SHMEM_MUST_MAP_AT_RADDR) &&
         desired_base_address != (uintptr_t)NULL) {
        if (desired_base_address != (uintptr_t)mmap_addr) {
            rc = PMIX_ERR_NOT_AVAILABLE;
            goto out;
        }
    }
out:
    if (-1 != fd) {
        (void)close(fd);
    }
    if (PMIX_SUCCESS != rc) {
        (void)pmix_shmem_segment_detach(shmem);
    }
    else {
        shmem->attached = true;
    }
    // Always set base addresses. On error it is useful for reporting.
    shmem->hdr_address = mmap_addr;
    shmem->data_address = data_addr_from_base(mmap_addr);
    return rc;
}

static pmix_status_t
add_internal_segment_header(
    pmix_shmem_t *shmem
) {
    int rc = PMIX_SUCCESS;
    // The base address here is inconsequential because this is a temporary,
    // internal attachment site that should not be exposed to the caller.
    rc = segment_attach(shmem, (uintptr_t)NULL, 0);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    // Add the header.
    pmix_shmem_header_t shmem_header = {
        .ref_count = 0
    };
    memmove(shmem->hdr_address, &shmem_header, sizeof(shmem_header));
    // Done with internal mapping, so detach.
    return pmix_shmem_segment_detach(shmem);
}

/**
 * The final component of a backing path: what the segment is called
 * within the directory backing_dirfd holds.
 */
static const char *
backing_name(
    const char *path
) {
    const char *base = strrchr(path, PMIX_PATH_SEP[0]);
    return (NULL == base) ? path : base + 1;
}

// TODO(skg) Add network FS warning?
pmix_status_t
pmix_shmem_segment_create(
    pmix_shmem_t *shmem,
    size_t size,
    const char *backing_path
) {
    int rc = PMIX_SUCCESS;
    struct stat created_st;
    // Real size of the segment. The data region begins a full page in
    // (data_addr_from_base() rounds the header up to a page boundary), so
    // the segment must reserve that page-aligned header offset PLUS a
    // page-rounded data region of the requested size. Rounding
    // "size + sizeof(header)" as a single quantity would under-allocate the
    // data region whenever size is not a page multiple, leaving the tail of
    // the requested range past the end of the mapping.
    const size_t real_size = pmix_shmem_utils_pad_to_page(sizeof(pmix_shmem_header_t))
                             + pmix_shmem_utils_pad_to_page(size);

    /* This process composes the whole of backing_path out of its own
     * naming scheme, so anything already sitting there is a file left
     * over from an earlier run - the name carries a pid, and pids get
     * reused - or something this code did not put there. Either way it
     * is not ours to open: the create is exclusive, and a leftover is
     * removed once and the create retried.
     *
     * The exclusive create is also what makes "a freshly created segment
     * reads as zero" a guarantee rather than an assumption. Reusing a
     * leftover would not do even if it were ours: ftruncate() to the same
     * or a smaller size leaves its bytes in place, and only an extension
     * past the old end reads as zero. */
    const char *base = backing_name(backing_path);
    char *dir = pmix_dirname(backing_path);
    const int dirfd = (NULL == dir) ? -1 : pmix_os_dirpath_open_dir(dir);
    free(dir);
    const int fd = (0 > dirfd) ? -1
                 : pmix_os_dirpath_create_file_at(dirfd, base, O_RDWR, 0600,
                                                  NULL, NULL);
    if (-1 == fd) {
        if (0 <= dirfd) {
            (void)close(dirfd);
        }
        rc = PMIX_ERR_FILE_OPEN_FAILURE;
        goto out;
    }
    /* the handle holds the directory from here on; a handle being reused
     * gives up the one it had */
    if (0 <= shmem->backing_dirfd) {
        (void)close(shmem->backing_dirfd);
    }
    shmem->backing_dirfd = dirfd;
    /* What this file is, as distinct from what it is called: chown and
     * chmod later act only on this device and inode (see
     * open_created_file() below), because the name can come to lead
     * somewhere else in the meantime. */
    if (0 != fstat(fd, &created_st)) {
        rc = PMIX_ERROR;
        (void)close(fd);
        (void)unlinkat(dirfd, base, 0);
        (void)close(dirfd);
        shmem->backing_dirfd = -1;
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* A freshly created file is empty, so this only extends it - and an
     * extension reads as zero. */
    if (0 != ftruncate(fd, real_size)) {
        rc = PMIX_ERROR;
        goto out;
    }
    // Update segment properties.
    shmem->size = real_size;
    pmix_string_copy(shmem->backing_path, backing_path, PMIX_PATH_MAX);
    // Add internal segment header.
    rc = add_internal_segment_header(shmem);
    if (PMIX_SUCCESS == rc) {
        shmem->backing_dev = created_st.st_dev;
        shmem->backing_ino = created_st.st_ino;
        shmem->have_backing_id = true;
    }
out:
    if (-1 != fd) {
        (void)close(fd);
    }
    if (PMIX_SUCCESS != rc) {
        if (0 <= shmem->backing_dirfd) {
            (void)close(shmem->backing_dirfd);
            shmem->backing_dirfd = -1;
        }
        PMIX_ERROR_LOG(rc);
    }
    return rc;
}

pmix_status_t
pmix_shmem_segment_attach(
    pmix_shmem_t *shmem,
    uintptr_t desired_base_address,
    pmix_shmem_flags_t flags
) {
    const pmix_status_t rc = segment_attach(
        shmem, desired_base_address, flags
    );

    if (PMIX_SUCCESS == rc) {
        inc_ref_count(shmem->hdr_address);
    }
    return rc;
}

pmix_status_t
pmix_shmem_segment_detach(
    pmix_shmem_t *shmem
) {
    int rc = 0;

    if (shmem && shmem->attached) {
        rc = munmap(shmem->hdr_address, shmem->size);
        shmem->attached = false;
        shmem->hdr_address = NULL;
        shmem->data_address = NULL;
    }

    return (0 == rc) ? PMIX_SUCCESS : PMIX_ERROR;
}

/**
 * Open the file this handle created, and nothing else.
 *
 * lchown(2) - and O_NOFOLLOW - decline a symlink at the last component of
 * the path and nothing else. The directories above it are resolved
 * normally, the name under them is predictable, and a hard link needs no
 * symlink at all; any of those makes the path lead to some other file,
 * and a server running as root would re-own or re-permission whatever
 * that was. So the path only finds a candidate. What decides is the
 * descriptor: it is bound to its inode at open time, so the file
 * inspected here is the file the caller then changes, and it has to be
 * the regular file pmix_shmem_segment_create() made, under no name but
 * this one.
 *
 * O_NONBLOCK so that a FIFO put at the name cannot hold the open up; it
 * means nothing for a regular file, which is all that gets past fstat().
 */
static pmix_status_t
open_created_file(
    pmix_shmem_t *shmem,
    int *fdp,
    struct stat *st
) {
    if (NULL == shmem || !shmem->have_backing_id) {
        return PMIX_ERR_BAD_PARAM;
    }
    const int fd = (0 <= shmem->backing_dirfd)
        ? openat(shmem->backing_dirfd, backing_name(shmem->backing_path),
                 O_RDONLY | O_NONBLOCK | O_NOFOLLOW)
        : pmix_os_dirpath_open_file(shmem->backing_path, O_RDONLY | O_NONBLOCK, 0);
    if (0 > fd) {
        return PMIX_ERR_FILE_OPEN_FAILURE;
    }
    if (0 != fstat(fd, st)) {
        (void)close(fd);
        return PMIX_ERROR;
    }
    if (!S_ISREG(st->st_mode) ||
        1 != st->st_nlink ||
        shmem->backing_dev != st->st_dev ||
        shmem->backing_ino != st->st_ino) {
        (void)close(fd);
        return PMIX_ERR_NO_PERMISSIONS;
    }
    *fdp = fd;
    return PMIX_SUCCESS;
}

pmix_status_t
pmix_shmem_segment_chown(
    pmix_shmem_t *shmem,
    uid_t owner,
    gid_t group
) {
    struct stat st;
    int fd;

    pmix_status_t rc = open_created_file(shmem, &fd, &st);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* Already as asked is success, and is not touched: the caller sets
     * permissions on every segment it makes, and has no reason to know
     * whether an earlier call got there first. */
    const bool owner_ok = ((uid_t)-1 == owner || st.st_uid == owner);
    const bool group_ok = ((gid_t)-1 == group || st.st_gid == group);
    if (!(owner_ok && group_ok) && 0 != fchown(fd, owner, group)) {
        rc = PMIX_ERROR;
        PMIX_ERROR_LOG(rc);
    }
    (void)close(fd);
    return rc;
}

pmix_status_t
pmix_shmem_segment_chmod(
    pmix_shmem_t *shmem,
    mode_t mode
) {
    struct stat st;
    int fd;

    /* Under the same rule as chown above. A descriptor on the leaf alone
     * was not enough here either: it declined a symlink at the name, but
     * not a directory swapped in above it. */
    pmix_status_t rc = open_created_file(shmem, &fd, &st);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    if (fchmod(fd, mode) != 0) {
        rc = PMIX_ERROR;
        PMIX_ERROR_LOG(rc);
    }
    (void)close(fd);
    return rc;
}

pmix_status_t
pmix_shmem_segment_unlink(
    pmix_shmem_t *shmem
) {
    /* the creator removes it from the directory it made it in; anyone
     * else has only the name */
    const int rc = (0 <= shmem->backing_dirfd)
        ? unlinkat(shmem->backing_dirfd, backing_name(shmem->backing_path), 0)
        : unlink(shmem->backing_path);
    if (0 <= shmem->backing_dirfd) {
        (void)close(shmem->backing_dirfd);
        shmem->backing_dirfd = -1;
    }
    memset(shmem->backing_path, 0, PMIX_PATH_MAX);
    shmem->have_backing_id = false;

    return (0 == rc) ? PMIX_SUCCESS : PMIX_ERROR;
}

/**
 * Returns page size.
 */
static size_t
get_page_size(void)
{
    const long i = sysconf(_SC_PAGE_SIZE);
    if (-1 == i) {
        PMIX_ERROR_LOG(PMIX_ERROR);
        return 0;
    }
    return i;
}

size_t
pmix_shmem_utils_pad_to_page(
    size_t size
) {
    const size_t page_size = get_page_size();
    const size_t pad = ((~size) + page_size + 1) & (page_size - 1);
    return size + pad;
}

static void
shmem_construct(
    pmix_shmem_t *s
) {
    s->attached = false;
    s->size = 0;
    s->hdr_address = NULL;
    s->data_address = NULL;
    memset(s->backing_path, 0, PMIX_PATH_MAX);
    s->have_backing_id = false;
    s->backing_dev = 0;
    s->backing_ino = 0;
    s->backing_dirfd = -1;
}

static void
shmem_destruct(
    pmix_shmem_t *s
) {
    // We don't have access to a reference count unless attached.
    if (s->attached) {
        // If our reference count has reached zero, then unlink the backing file.
        if (dec_ref_count(s->hdr_address)) {
            (void)pmix_shmem_segment_unlink(s);
        }
        (void)pmix_shmem_segment_detach(s);
    }
    /* a segment that was created but never unlinked by us - the last
     * holder may have been some other process - leaves the directory */
    if (0 <= s->backing_dirfd) {
        (void)close(s->backing_dirfd);
        s->backing_dirfd = -1;
    }
}

PMIX_EXPORT PMIX_CLASS_INSTANCE(
    pmix_shmem_t,
    pmix_object_t,
    shmem_construct,
    shmem_destruct
);
