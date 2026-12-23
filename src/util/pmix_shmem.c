/*
 * Copyright (c) 2021-2023 Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2022-2026 Nanook Consulting  All rights reserved.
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
#include "src/util/pmix_error.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/pmix_vmem.h"

#ifdef HAVE_FCNTL_H
#include <fcntl.h>
#endif
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <time.h>

// MAP_FIXED_NOREPLACE (Linux 4.17+) may be unavailable on older systems; fall
// back to a plain address hint, which the post-mmap address check validates.
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0
#endif

/* Marks a segment as one of ours, so a stale or foreign backing file is
 * rejected rather than interpreted. */
#define PMIX_SHMEM_HEADER_MAGIC 0x504d5853u /* "PMXS" */

/* This header sits at the segment base and is the ONE structure both ends
 * must agree on before anything else can be trusted. Keep every field
 * fixed-width and keep it free of any type whose layout can change - no
 * pmix_object_t, no class-derived type, nothing behind PMIX_ENABLE_DEBUG.
 * If this struct can shift, it cannot be used to detect a shift. */
typedef struct pmix_shmem_header_t {
    /** Unused. Readers once kept a shared reference count here, which
     *  meant every reader had to be able to write the segment. Kept so the
     *  layout does not move. */
    pmix_atomic_int32_t ref_count;
    /** Identifies this as a PMIx segment. */
    uint32_t magic;
    /** Layout of what the creator stored - see pmix_shmem_segment_create. */
    uint32_t layout_id;
} pmix_shmem_header_t;

/* Where a segment's data starts: a page past its header. SIZE_MAX if
 * the page size cannot be had - see pmix_shmem_utils_pad_to_page(). */
static size_t
data_offset(void)
{
    return pmix_shmem_utils_pad_to_page(sizeof(pmix_shmem_header_t));
}

/* Make an inaccessible shared mapping writable, once it is marked not to
 * be inherited. A child forked while the creator holds a writable
 * mapping - a host launching something while a segment is being built -
 * would hold a writable mapping of its own until it execs, and the seal
 * is refused while any exists. Marked first, the mapping is never
 * writable in a child. A child forked between the mmap() and the mark
 * still inherits it, inaccessible, and that is enough to refuse the
 * seal: the kernel counts every shared mapping made through a writable
 * descriptor. There is no way to make a mapping already marked, so
 * add_seals() waits such a child out. 0, or -1 with errno */
static int writable_dontfork(void *addr, size_t size)
{
#ifdef MADV_DONTFORK
    if (0 != madvise(addr, size, MADV_DONTFORK)) {
        return -1;
    }
#endif
    return mprotect(addr, size, PROT_READ | PROT_WRITE);
}

/* Only the process that creates a segment writes to it. Everyone else
 * maps it read-only from a read-only descriptor, so a reader cannot
 * change what every other reader sees. The descriptor is the caller's:
 * it is not closed here. */
static pmix_status_t
segment_attach(
    pmix_shmem_t *shmem,
    uintptr_t desired_base_address,
    pmix_shmem_flags_t flags,
    int fd,
    bool writable
) {
    pmix_status_t rc = PMIX_SUCCESS;
    void *mmap_addr = MAP_FAILED;
    size_t doff = SIZE_MAX;

    /* A handle maps one segment at a time, and re-using an attached one
     * has to be refused rather than absorbed. The failure path below
     * hands the handle to pmix_shmem_segment_detach(), so a second attach
     * that merely failed to find an address would have unmapped the
     * segment the caller was already holding. Detach first, then attach
     * again. */
    if (shmem->attached) {
        return PMIX_ERR_BAD_PARAM;
    }

    if (0 > fd) {
        /* nobody handed us the segment */
        rc = PMIX_ERR_FILE_OPEN_FAILURE;
        goto out;
    }
    /* without a page size there is no saying where the data starts */
    doff = data_offset();
    if (PMIX_UNLIKELY(SIZE_MAX == doff)) {
        rc = PMIX_ERROR;
        goto out;
    }

    // When the caller requires a specific base address (gds/shmem3 stores
    // absolute pointers, so every process must map the segment at the same
    // address), use MAP_FIXED_NOREPLACE: the kernel either honors the address
    // exactly or fails with EEXIST. A bare address is only a hint that the
    // kernel may silently relocate even when the target range is free.
    //
    // Unless, that is, the caller is mapping over a range it already
    // reserved. Then the address is not a request that might be refused -
    // the range is held, by the caller, for exactly this - so MAP_FIXED
    // takes it back with no chance of EEXIST. This is the one path that is
    // immune to the address having been claimed by something else while
    // the process was busy, which is the whole point of reserving.
    int mmap_flags = MAP_SHARED;
    const int over_reservation =
        (flags & PMIX_SHMEM_MAP_OVER_RESERVATION) &&
        (uintptr_t) NULL != desired_base_address;
    const int must_map_at_raddr =
        over_reservation ||
        ((flags & PMIX_SHMEM_MUST_MAP_AT_RADDR) &&
         (uintptr_t) NULL != desired_base_address);
    if (over_reservation) {
        mmap_flags |= MAP_FIXED;
    }
    else if (must_map_at_raddr) {
        mmap_flags |= MAP_FIXED_NOREPLACE;
    }
    // A writable mapping is made inaccessible, marked not to be inherited
    // and only then opened for writing, so that no child forked meanwhile
    // has a writable mapping of its own - see writable_dontfork()
    mmap_addr = mmap(
        (void *)desired_base_address, shmem->size,
        writable ? PROT_NONE : PROT_READ, mmap_flags, fd, 0
    );
    if (MAP_FAILED == mmap_addr) {
        // EEXIST: the requested address is occupied. Report it as "not
        // available" so the caller can retry at a different address.
        rc = (must_map_at_raddr && EEXIST == errno)
                 ? PMIX_ERR_NOT_AVAILABLE : PMIX_ERR_NOMEM;
        goto out;
    }
    // Fallback for kernels that ignore MAP_FIXED_NOREPLACE and treat the
    // address as a hint: reject a mapping that did not land where required.
    if (must_map_at_raddr && desired_base_address != (uintptr_t)mmap_addr) {
        // The mapping succeeded, just at the wrong address; unmap it here.
        // The error path below calls pmix_shmem_segment_detach(), which only
        // unmaps once shmem->attached is set (success only), so the mapping
        // would otherwise leak -- once per attempt under the gds/shmem3 retry.
        (void)munmap(mmap_addr, shmem->size);
        mmap_addr = MAP_FAILED;
        rc = PMIX_ERR_NOT_AVAILABLE;
        goto out;
    }
    if (writable && 0 != writable_dontfork(mmap_addr, shmem->size)) {
        (void)munmap(mmap_addr, shmem->size);
        mmap_addr = MAP_FAILED;
        rc = PMIX_ERR_NOMEM;
        goto out;
    }
out:
    if (PMIX_SUCCESS != rc) {
        (void)pmix_shmem_segment_detach(shmem);
    }
    else {
        shmem->attached = true;
        /* Remember how we got here: detach has to hand this range back to
         * the reservation it came out of, not simply drop it. */
        shmem->in_reservation = (0 != over_reservation);
    }
    if (PMIX_SUCCESS != rc) {
        /* Nothing is mapped, so say so with the pointer that means it.
         * Writing MAP_FAILED through here instead left the handle
         * carrying (void *)-1, and data_address carrying that plus a
         * page - which wraps to a small non-NULL address. A caller
         * screening the handle with "NULL == hdr_address", as
         * note_slot_in_use() in gds/shmem3 does, would not have caught
         * either one. Reporting reads backing_path, not these. */
        shmem->hdr_address = NULL;
        shmem->data_address = NULL;
        return rc;
    }
    shmem->hdr_address = mmap_addr;
    shmem->data_address = (void *)((uintptr_t)mmap_addr + doff);
    return rc;
}

#if PMIX_HAVE_MEMFD
/* Stamp a new segment's header through the creator's writable
 * descriptor. */
static pmix_status_t
add_internal_segment_header(
    int wfd,
    uint32_t layout_id
) {
    /* Written through the descriptor, not through a mapping: a writable
     * shared mapping made here would be inherited by a child another
     * thread forks before it is gone, and the only writable mapping a
     * segment has is the one pmix_shmem_segment_attach() makes and marks
     * MADV_DONTFORK. The rest of the header's page reads as zero, as
     * every fresh memfd does. */
    const pmix_shmem_header_t shmem_header = {
        .ref_count = 0,
        .magic = PMIX_SHMEM_HEADER_MAGIC,
        .layout_id = layout_id
    };
    const char *src = (const char *)&shmem_header;
    size_t done = 0;
    while (done < sizeof(shmem_header)) {
        const ssize_t nb = pwrite(wfd, src + done, sizeof(shmem_header) - done,
                                  (off_t)done);
        if (0 > nb && EINTR == errno) {
            continue;
        }
        if (0 >= nb) {
            PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        done += (size_t)nb;
    }
    return PMIX_SUCCESS;
}

/**
 * The final component of a segment's name: what its memfd is called.
 */
static const char *
backing_name(
    const char *path
) {
    const char *base = strrchr(path, PMIX_PATH_SEP[0]);
    return (NULL == base) ? path : base + 1;
}
#endif

/* The most of a segment's name that names its memfd: memfd_create()
 * takes no more than 249 bytes */
#define PMIX_SHMEM_MEMFD_NAME_MAX 240

pmix_status_t
pmix_shmem_segment_create(
    pmix_shmem_t *shmem,
    size_t size,
    const char *backing_path,
    uint32_t layout_id
) {
    // Real size of the segment: the data region begins a full page in
    // (data_offset() rounds the header up to a page boundary), so
    // this is larger than what the caller asked to store. The arithmetic
    // is in pmix_shmem_utils_segment_footprint() because callers placing
    // segments adjacently need the same answer, and two copies of it
    // would drift.
    const size_t real_size = pmix_shmem_utils_segment_footprint(size);

    /* A handle that is mapping a segment cannot be given another. One
     * that is not - an earlier create or attach on it failed - lets go of
     * whatever it still held. */
    if (shmem->attached) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (0 <= shmem->fd) {
        (void)close(shmem->fd);
        shmem->fd = -1;
    }
    if (0 <= shmem->wfd) {
        (void)close(shmem->wfd);
        shmem->wfd = -1;
    }
    if (NULL != shmem->reader) {
        PMIX_RELEASE(shmem->reader);
        shmem->reader = NULL;
    }
    shmem->creator = false;
    shmem->sealed = false;

    /* a footprint that cannot be represented - see
     * pmix_shmem_utils_segment_footprint() */
    if (PMIX_UNLIKELY(SIZE_MAX == real_size)) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }

#if !PMIX_HAVE_MEMFD
    (void)real_size;
    (void)backing_path;
    (void)layout_id;
    return PMIX_ERR_NOT_SUPPORTED;
#else
    pmix_status_t rc = PMIX_SUCCESS;
    struct stat wst, rst;
    char name[PMIX_SHMEM_MEMFD_NAME_MAX + 1], proc[64];
    int rfd = -1;

    /* A memfd has no name in any directory, so there is nothing to
     * collide with, nothing left behind if this process dies, and
     * nothing anyone can open: the descriptors are the only way in. It
     * is sealable, so that once written it can be made unwritable for
     * good (pmix_shmem_segment_seal()). A fresh memfd reads as zero,
     * which is the guarantee gds/shmem3's allocator relies on (see
     * tma_carve() there) so that it need not memset what it hands out. */
    pmix_string_copy(name, backing_name(backing_path), sizeof(name));
    int wfd = -1;
#ifdef MFD_NOEXEC_SEAL
    /* Not executable, and sealed that way: a kernel configured to refuse
     * an executable memfd (vm.memfd_noexec=2) refuses one made without
     * this, and others warn. One that predates the flag says EINVAL. */
    wfd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (0 > wfd && EINVAL == errno)
#endif
    {
        wfd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    }
    if (0 > wfd) {
        const int err = errno;
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "shmem: cannot make a sealable memfd for %s: %s",
                            backing_path, strerror(err));
        return (EMFILE == err || ENFILE == err || ENOMEM == err) ? PMIX_ERR_OUT_OF_RESOURCE
                                                                 : PMIX_ERR_NOT_SUPPORTED;
    }
    /* Readable by its owner only, and writable by no one through a name.
     * A memfd starts out 0666 or 0777, and the writable descriptor is not
     * the only way to it: /proc/<pid>/fd/N of any process holding either
     * descriptor opens it again, to whoever may read that process's
     * descriptor table - which includes the user a child of ours becomes.
     * With the mode cleared, that open is refused for writing to all but
     * a privileged process, and for reading to all but the owner; the
     * owner's own read-only reopen below still works. The descriptors
     * already open are unaffected. Done before anything else happens to
     * the memfd, and refused outright if it cannot be done. */
    if (0 != fchmod(wfd, S_IRUSR)) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "shmem: cannot restrict the mode of %s: %s",
                            backing_path, strerror(errno));
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto out;
    }
    if (0 != ftruncate(wfd, real_size)) {
        rc = PMIX_ERR_OUT_OF_RESOURCE;
        goto out;
    }
    rc = add_internal_segment_header(wfd, layout_id);
    if (PMIX_SUCCESS != rc) {
        goto out;
    }
    /* The read-only descriptor readers are given. A memfd has no other
     * name, so it is reopened through /proc - and a read-only one is
     * needed, not a copy of the writable one: a shared mapping made
     * through a writable descriptor counts as a writable mapping even
     * when it is read-only, and kernels before 6.7 refuse one of a
     * sealed memfd. It must be the memfd just made. */
    (void)snprintf(proc, sizeof(proc), "/proc/self/fd/%d", wfd);
    rfd = open(proc, O_RDONLY | PMIX_O_CLOEXEC);
    if (0 > rfd) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "shmem: cannot open %s read-only through %s: %s",
                            backing_path, proc, strerror(errno));
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto out;
    }
    if (0 != fstat(wfd, &wst) || 0 != fstat(rfd, &rst) ||
        wst.st_dev != rst.st_dev || wst.st_ino != rst.st_ino) {
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto out;
    }
out:
    if (PMIX_SUCCESS != rc) {
        (void)close(wfd);
        if (0 <= rfd) {
            (void)close(rfd);
        }
        return rc;
    }
    shmem->size = real_size;
    pmix_string_copy(shmem->backing_path, backing_path, PMIX_PATH_MAX);
    shmem->creator = true;
    shmem->wfd = wfd;
    shmem->fd = rfd;
    return PMIX_SUCCESS;
#endif
}

pmix_status_t
pmix_shmem_segment_attach(
    pmix_shmem_t *shmem,
    uintptr_t desired_base_address,
    pmix_shmem_flags_t flags,
    uint32_t expected_layout_id
) {
    /* the creator writes what it stores, until it seals it; everyone
     * else only reads */
    const bool writable = shmem->creator && !shmem->sealed;
    int *const fdp = writable ? &shmem->wfd : &shmem->fd;
#if PMIX_HAVE_MEMFD
    /* A reader maps only a segment that is sealed: nothing can change it
     * under the mapping, whoever else holds a descriptor on it. A
     * segment that is not is declined, as one of another layout is. */
    if (!shmem->creator && 0 <= *fdp) {
        const int need = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
        const int seals = fcntl(*fdp, F_GET_SEALS);
        if (0 > seals || need != (seals & need)) {
            pmix_output_verbose(2, pmix_globals.debug_output,
                                "shmem: refusing segment %s - it is not sealed",
                                shmem->backing_path);
            return PMIX_ERR_NOT_SUPPORTED;
        }
    }
#endif
    pmix_status_t rc = segment_attach(
        shmem, desired_base_address, flags, *fdp, writable
    );
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* A reader's mapping holds the segment now, so the descriptor it was
     * made from is done with. The creator keeps both of its own: the
     * writable one to seal with, the read-only one to hand out. */
    if (!shmem->creator) {
        (void)close(*fdp);
        *fdp = -1;
    }

    // The mapping succeeded, which says nothing about whether we can read
    // what is in it. Check the stamp BEFORE letting the caller near the
    // data: the whole point is to reject a segment
    // written by a process that lays these structures out differently, and
    // every read past this point assumes they match.
    const pmix_shmem_header_t *header = (pmix_shmem_header_t *)shmem->hdr_address;
    if (PMIX_SHMEM_HEADER_MAGIC != header->magic ||
        expected_layout_id != header->layout_id) {
        pmix_output_verbose(
            2, pmix_globals.debug_output,
            "shmem: refusing segment %s - magic 0x%08x (want 0x%08x), "
            "layout 0x%08x (want 0x%08x)",
            shmem->backing_path, header->magic, PMIX_SHMEM_HEADER_MAGIC,
            header->layout_id, expected_layout_id
        );
        (void)pmix_shmem_segment_detach(shmem);
        return PMIX_ERR_NOT_SUPPORTED;
    }
    return rc;
}

pmix_status_t
pmix_shmem_segment_detach(
    pmix_shmem_t *shmem
) {
    int rc = 0;

    if (shmem && shmem->attached) {
        if (shmem->in_reservation) {
            /* This range was carved out of a reservation the caller is
             * still holding, and it expects to be able to place something
             * here again. Unmapping would give the address back to the
             * system - and the next thing to ask for one could take it,
             * which is the failure the reservation exists to prevent. Put
             * the placeholder back in the same call that removes us. */
            rc = (PMIX_SUCCESS == pmix_vmem_restore(
                      (uintptr_t)shmem->hdr_address, shmem->size)) ? 0 : -1;
        }
        else {
            rc = munmap(shmem->hdr_address, shmem->size);
        }
        shmem->attached = false;
        shmem->in_reservation = false;
        shmem->hdr_address = NULL;
        shmem->data_address = NULL;
    }

    return (0 == rc) ? PMIX_SUCCESS : PMIX_ERROR;
}

pmix_status_t
pmix_shmem_segment_trim(
    pmix_shmem_t *shmem,
    size_t size
) {
    if (NULL == shmem || !shmem->creator || !shmem->attached || shmem->sealed ||
        0 > shmem->wfd) {
        return PMIX_ERR_BAD_PARAM;
    }
    const size_t keep = pmix_shmem_utils_segment_footprint(size);
    if (keep >= shmem->size) {
        return PMIX_SUCCESS;
    }
    /* The mapping first: were the file cut first and this then failed,
     * part of the mapping would have nothing behind it. */
    void *const tail = (void *)((uintptr_t)shmem->hdr_address + keep);
    const size_t ntail = shmem->size - keep;
    if (shmem->in_reservation) {
        /* back to a placeholder, as pmix_shmem_segment_detach() does */
        if (PMIX_SUCCESS != pmix_vmem_restore((uintptr_t)tail, ntail)) {
            return PMIX_ERROR;
        }
    }
    else if (0 != munmap(tail, ntail)) {
        return PMIX_ERROR;
    }
    shmem->size = keep;
    /* Nothing maps past the cut now, and no one is told of it, so a file
     * that stays long is only untidy: its unused pages hold no memory. */
    if (0 != ftruncate(shmem->wfd, (off_t)keep)) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "shmem: cannot shorten %s to %zu B: %s",
                            shmem->backing_path, keep, strerror(errno));
    }
    return PMIX_SUCCESS;
}

#if PMIX_HAVE_MEMFD
/* How long to wait for what refuses a seal to go away, and the longest
 * pause between two attempts, in nanoseconds */
#define PMIX_SHMEM_SEAL_WAIT_NS  1000000000LL
#define PMIX_SHMEM_SEAL_PAUSE_NS 5000000L

/* Seal a segment: no write, no writable mapping, no resize, and no
 * taking any of that back - for anyone, this process included.
 *
 * The kernel answers EBUSY while a writable mapping exists, and a child
 * that another thread forked as the segment was being mapped holds one
 * until it execs or exits - see writable_dontfork(). That is a matter of
 * milliseconds, so try again until it is gone. The wait is bounded, as
 * it holds up the progress thread and something else might hold the
 * mapping for good. 0, or -1 with errno */
static int add_seals(int wfd)
{
    struct timespec start, now, pause = {.tv_sec = 0, .tv_nsec = 100000};
    long long waited;

    (void)clock_gettime(CLOCK_MONOTONIC, &start);
    while (0 != fcntl(wfd, F_ADD_SEALS,
                      F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) {
        if (EBUSY != errno) {
            return -1;
        }
        (void)clock_gettime(CLOCK_MONOTONIC, &now);
        waited = (long long)(now.tv_sec - start.tv_sec) * 1000000000LL +
                 (now.tv_nsec - start.tv_nsec);
        if (PMIX_SHMEM_SEAL_WAIT_NS <= waited) {
            errno = EBUSY;
            return -1;
        }
        (void)nanosleep(&pause, NULL);
        if (PMIX_SHMEM_SEAL_PAUSE_NS > pause.tv_nsec) {
            pause.tv_nsec *= 2;
        }
    }
    return 0;
}
#endif

/* Seal a segment, saying why if it cannot be. A probe only asks whether
 * segments can be had here, so for it that is not an error to print. */
static pmix_status_t
segment_seal(
    pmix_shmem_t *shmem,
    bool probing
) {
    if (NULL == shmem || !shmem->creator || !shmem->attached || shmem->sealed ||
        0 > shmem->wfd || 0 > shmem->fd) {
        return PMIX_ERR_BAD_PARAM;
    }
#if !PMIX_HAVE_MEMFD
    PMIX_HIDE_UNUSED_PARAMS(probing);
    return PMIX_ERR_NOT_SUPPORTED;
#else
    /* what the verbose stream is told of a probe, everyone is told of a
     * segment that was to be used */
    const int stream = probing ? pmix_globals.debug_output : 0;
    const int level = probing ? 2 : 0;
    /* What will hold the read-only descriptor once the segment is
     * sealed, made first so that nothing has changed if it cannot be */
    pmix_fd_holder_t *reader = PMIX_NEW(pmix_fd_holder_t);
    if (NULL == reader) {
        return PMIX_ERR_NOMEM;
    }
    /* First our own mapping becomes read-only, and it has to be remade
     * from the read-only descriptor: the seal is refused while any
     * writable mapping exists, and one made through the writable
     * descriptor counts as writable whatever its protection. MAP_FIXED
     * replaces the mapping in one step, so the range is never free for
     * anything else to take. */
    void *addr = mmap(shmem->hdr_address, shmem->size, PROT_READ,
                      MAP_SHARED | MAP_FIXED, shmem->fd, 0);
    if (MAP_FAILED == addr || addr != shmem->hdr_address) {
        pmix_output_verbose(level, stream,
                            "shmem: cannot remap %s read-only: %s",
                            shmem->backing_path, strerror(errno));
        PMIX_RELEASE(reader);
        return PMIX_ERROR;
    }
    /* Then the seals */
    if (0 != add_seals(shmem->wfd)) {
        pmix_output_verbose(level, stream,
                            "shmem: cannot seal %s: %s",
                            shmem->backing_path, strerror(errno));
        PMIX_RELEASE(reader);
        /* The seal is all or nothing: put the writable mapping back, so
         * the handle is what it was - unsealed, its creator's to write -
         * rather than read-only while it still says it may be written.
         * If even that fails, it is not left mapped at all. */
        addr = mmap(shmem->hdr_address, shmem->size, PROT_NONE,
                    MAP_SHARED | MAP_FIXED, shmem->wfd, 0);
        if (MAP_FAILED == addr || addr != shmem->hdr_address ||
            0 != writable_dontfork(addr, shmem->size)) {
            (void)pmix_shmem_segment_detach(shmem);
        }
        return PMIX_ERROR;
    }
    (void)close(shmem->wfd);
    shmem->wfd = -1;
    reader->fd = shmem->fd;
    shmem->fd = -1;
    shmem->reader = reader;
    shmem->sealed = true;
    return PMIX_SUCCESS;
#endif
}

pmix_status_t
pmix_shmem_segment_seal(
    pmix_shmem_t *shmem
) {
    return segment_seal(shmem, false);
}

pmix_status_t
pmix_shmem_probe(void)
{
    pmix_shmem_t *shmem = PMIX_NEW(pmix_shmem_t);
    pmix_status_t rc;

    if (NULL == shmem) {
        return PMIX_ERR_NOMEM;
    }
    rc = pmix_shmem_segment_create(shmem, 1, "pmix-shmem-probe", 0);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_shmem_segment_attach(shmem, 0, 0, 0);
    }
    if (PMIX_SUCCESS == rc) {
        rc = segment_seal(shmem, true);
    }
    PMIX_RELEASE(shmem);
    return rc;
}

pmix_fd_holder_t *
pmix_shmem_segment_reader(
    const pmix_shmem_t *shmem
) {
    return (NULL != shmem && shmem->sealed) ? shmem->reader : NULL;
}

int
pmix_shmem_segment_reader_fd(
    const pmix_shmem_t *shmem
) {
    const pmix_fd_holder_t *reader = pmix_shmem_segment_reader(shmem);
    return (NULL == reader) ? -1 : reader->fd;
}

pmix_status_t
pmix_shmem_segment_protect_data(
    pmix_shmem_t *shmem
) {
    if (NULL == shmem || !shmem->attached) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* A reader maps the segment read-only to begin with, so for it this
     * changes nothing; it is kept for a writable mapping whose holder is
     * done writing. The header page is left as it was. */
    const size_t header_offset = pmix_shmem_utils_pad_to_page(
        sizeof(pmix_shmem_header_t)
    );
    if (shmem->size <= header_offset) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (0 != mprotect(shmem->data_address, shmem->size - header_offset, PROT_READ)) {
        return PMIX_ERROR;
    }
    return PMIX_SUCCESS;
}

/**
 * Returns page size.
 */
static size_t
get_page_size(void)
{
    const long i = sysconf(_SC_PAGE_SIZE);
    if (0 > i) {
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
    if (PMIX_UNLIKELY(0 == page_size)) {
        return SIZE_MAX;
    }
    const size_t pad = ((~size) + page_size + 1) & (page_size - 1);
    if (PMIX_UNLIKELY(size > SIZE_MAX - pad)) {
        return SIZE_MAX;
    }
    return size + pad;
}

size_t
pmix_shmem_utils_segment_footprint(
    size_t size
) {
    /* The two paddings are deliberately separate. Rounding
     * "size + sizeof(header)" as a single quantity would under-allocate
     * the data region whenever size is not a page multiple, leaving the
     * tail of the requested range past the end of the mapping. */
    const size_t hdr = pmix_shmem_utils_pad_to_page(sizeof(pmix_shmem_header_t));
    const size_t data = pmix_shmem_utils_pad_to_page(size);
    if (PMIX_UNLIKELY(data > SIZE_MAX - hdr)) {
        return SIZE_MAX;
    }
    return hdr + data;
}

static void
shmem_construct(
    pmix_shmem_t *s
) {
    s->attached = false;
    s->in_reservation = false;
    s->size = 0;
    s->hdr_address = NULL;
    s->data_address = NULL;
    memset(s->backing_path, 0, PMIX_PATH_MAX);
    s->creator = false;
    s->sealed = false;
    s->fd = -1;
    s->wfd = -1;
    s->reader = NULL;
}

static void
shmem_destruct(
    pmix_shmem_t *s
) {
    (void)pmix_shmem_segment_detach(s);
    if (0 <= s->fd) {
        (void)close(s->fd);
        s->fd = -1;
    }
    if (0 <= s->wfd) {
        (void)close(s->wfd);
        s->wfd = -1;
    }
    if (NULL != s->reader) {
        PMIX_RELEASE(s->reader);
        s->reader = NULL;
    }
}

PMIX_EXPORT PMIX_CLASS_INSTANCE(
    pmix_shmem_t,
    pmix_object_t,
    shmem_construct,
    shmem_destruct
);
