/*
 * Copyright (c) 2021-2023 Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2022-2026 Nanook Consulting.  All rights reserved.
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
    PMIX_SHMEM_MUST_MAP_AT_RADDR = 0x01,
    /**
     * Indicates that the caller already owns the requested address range
     * - it holds a reservation covering it (see pmix_vmem_reserve()) -
     * and the mapping is to be placed over that reservation.
     *
     * This turns the attach from "map here if the address happens to be
     * free" into "map here", which is the whole reason a caller goes to
     * the trouble of reserving: the address cannot have been taken by
     * anything else in the meantime, because the reservation is what was
     * holding it.
     *
     * Only pass this for a range the caller genuinely reserved. It maps
     * MAP_FIXED, which silently replaces whatever is at the address,
     * so a wrong address here unmaps something that mattered.
     *
     * Implies PMIX_SHMEM_MUST_MAP_AT_RADDR.
     */
    PMIX_SHMEM_MAP_OVER_RESERVATION = 0x02
} pmix_shmem_flag_t;

typedef struct pmix_shmem_t {
    /** Parent class. */
    pmix_object_t super;
    /** Flag indicating if attached to segment. */
    volatile bool attached;
    /** True if this mapping was placed over a caller-held reservation,
     *  and so must be given back to it rather than simply unmapped. */
    bool in_reservation;
    /** Size of shared-memory segment. */
    size_t size;
    /** Address of shared memory segment header. */
    void *hdr_address;
    /** Base data address of shared memory segment. */
    void *data_address;
    /** The segment's name. A segment is a memfd, so this names nothing on
     *  disk: it is what the creator called the segment, and what a reader
     *  tells one segment from another by. */
    char backing_path[PMIX_PATH_MAX];
    /** True in the process that created the segment: the only one that
     *  ever maps it writable, and only until it seals it. */
    bool creator;
    /** True once the creator has sealed the segment: from then on no one,
     *  the creator included, can write it, map it writable or resize it.
     *  Only a sealed segment's descriptor is handed out. */
    bool sealed;
    /** A read-only descriptor on the segment. The creator holds one from
     *  the create until it seals the segment, when it moves to reader; a
     *  reader holds the one it was handed until it has mapped the
     *  segment. -1 when there is none. */
    int fd;
    /** The creator's writable descriptor, held from the create until it
     *  seals the segment. -1 otherwise. */
    int wfd;
    /** The creator's read-only descriptor once the segment is sealed,
     *  for the segment's life: what it hands to the processes that are to
     *  read it. A message that carries it takes a reference on the holder
     *  rather than a copy of the descriptor (see
     *  pmix_bfrops_base_buffer_add_fd_ref()), so the descriptor lasts
     *  until this handle and every such message are gone. NULL otherwise. */
    struct pmix_fd_holder_t *reader;
} pmix_shmem_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_shmem_t);

/**
 * Create a segment, stamping it with the caller's layout ID.
 *
 * The layout ID identifies the in-memory shape of whatever the caller
 * intends to store in the segment. A segment is shared between processes
 * that read those structures *in place*, so the two ends must agree on that
 * shape exactly; if they do not, every field the reader touches is at the
 * wrong offset. pmix_shmem_segment_attach() refuses a segment whose stamp
 * does not match what the attaching process expects, which is the only
 * thing standing between a layout disagreement and silent corruption.
 *
 * The ID is opaque here - only the caller knows what it stores - but it
 * must be derived from the layout itself (sizeof/offsetof of the types that
 * go in), not hand-maintained. A number someone has to remember to bump is
 * a number that will not get bumped.
 *
 * A created segment is NOT attached: its header is stamped and nothing
 * is mapped. The creator attaches it with pmix_shmem_segment_attach()
 * like anybody else, and gets the only writable mapping; once it has
 * written what the segment holds it seals it (pmix_shmem_segment_seal()),
 * and only then hands it out.
 *
 * The segment is a memfd, so it has no name anyone can open, and it is
 * made readable by its owner only (mode 0400) before anything else is
 * done with it: a reopen through /proc/<pid>/fd of a process holding
 * one of its descriptors gives write access to no one but a privileged
 * process. The handle
 * holds two descriptors on it: the writable one (shmem->wfd) until the
 * seal, and a read-only one (shmem->fd) that is the only way in for
 * anyone else - a process is given a copy of it to read the segment. The
 * memory goes back to the system when the last mapping and the last
 * descriptor are gone. backing_path is only a name: the last component
 * of it names the memfd.
 *
 * Returns PMIX_ERR_NOT_SUPPORTED where a sealable memfd cannot be made,
 * or no read-only descriptor can be opened on one (that takes
 * /proc/self/fd): the caller is to keep its data some other way. On
 * failure the handle holds nothing. A handle that is attached is refused
 * with PMIX_ERR_BAD_PARAM; one that is not gives up any descriptors it
 * held from an earlier, failed, create or attach.
 */
PMIX_EXPORT pmix_status_t
pmix_shmem_segment_create(
    pmix_shmem_t *shmem,
    size_t size,
    const char *backing_path,
    uint32_t layout_id
);

/**
 * Attach to a segment, requiring its stamp to equal expected_layout_id.
 *
 * Returns PMIX_ERR_NOT_SUPPORTED if the segment was written by a process
 * whose layout differs from ours - distinct from the PMIX_ERR_NOT_AVAILABLE
 * a failed fixed-address map returns, so the caller can say which happened.
 * Callers are expected to treat either as "this datastore is unusable to
 * me" and fall back, not as fatal.
 *
 * Two fields of the handle are INPUTS here, and a process attaching to a
 * segment somebody else created has to fill them in itself: fd, the
 * descriptor it was given, and size. "size" is the mapped footprint - the
 * value the CREATOR's handle carries once it has trimmed and sealed the
 * segment, which is pmix_shmem_utils_segment_footprint() of the data
 * kept, not the size of the data. A size from before the trim reaches
 * past the end of the segment. Pass the size of the data and the mapping ends a
 * page short of the data region, which nothing here can detect: the tail
 * of the segment is simply not there, and the reader faults on it later.
 * gds/shmem3 puts the creator's shmem->size on the wire for exactly this
 * reason.
 *
 * The creator's handle maps the segment read-write, from its writable
 * descriptor, which it keeps until it seals the segment. Any other handle
 * maps it read-only from the read-only descriptor it was given, and
 * closes that once the mapping is made: the segment is sealed, and the
 * descriptor read-only, so no mapping made from it can be writable. A
 * reader with no descriptor gets PMIX_ERR_FILE_OPEN_FAILURE, and is
 * expected to get the data some other way. A failed attach keeps the
 * descriptor, so it can be tried again.
 *
 * Undo with pmix_shmem_segment_detach() or by releasing the handle. On
 * failure nothing is mapped and the address fields read NULL.
 *
 * A handle maps one segment at a time: this refuses a handle that is
 * already attached with PMIX_ERR_BAD_PARAM rather than replacing what
 * it holds. Detach first.
 */
PMIX_EXPORT pmix_status_t
pmix_shmem_segment_attach(
    pmix_shmem_t *shmem,
    uintptr_t desired_base_address,
    pmix_shmem_flags_t flags,
    uint32_t expected_layout_id
);

/**
 * Drop this process's mapping of the segment. Other processes' mappings
 * are unaffected. The descriptors the handle holds stay with it until it
 * is released.
 *
 * Detaching a handle that never completed a public attach - including
 * one whose attach failed - releases nothing, so it is safe to call on
 * an error path without knowing how far the attach got.
 */
PMIX_EXPORT pmix_status_t
pmix_shmem_segment_detach(
    pmix_shmem_t *shmem
);

/**
 * Cut a segment its creator has finished writing to "size" bytes of data,
 * giving back the address space and the length past them. A segment is
 * created before it is known what it will hold, so it is usually made far
 * larger. The part past the cut goes back to the reservation the segment
 * was mapped over, if it was mapped over one, and the handle's size
 * becomes the new footprint - what a reader has to be told.
 *
 * Only the creator, attached, before it seals; anything else is refused
 * with PMIX_ERR_BAD_PARAM. A size the segment does not exceed changes
 * nothing. On failure the segment is as it was, and can still be sealed.
 */
PMIX_EXPORT pmix_status_t
pmix_shmem_segment_trim(
    pmix_shmem_t *shmem,
    size_t size
);

/**
 * Seal a segment its creator has finished writing: the creator's own
 * mapping becomes read-only, in place, and the segment is sealed against
 * every write, writable mapping and resize, by anyone, for good. The
 * writable descriptor is closed. A segment's contents are written once,
 * before anyone else can see it, so nothing needs to write it after this.
 *
 * Only the creator, attached, can seal; anything else is refused with
 * PMIX_ERR_BAD_PARAM. On failure the segment must not be handed out.
 *
 * The kernel refuses the seal while anyone holds a writable mapping, as
 * a child forked while the segment was being mapped does until it execs.
 * This waits for that to end, for up to a second, so it can block.
 */
PMIX_EXPORT pmix_status_t
pmix_shmem_segment_seal(
    pmix_shmem_t *shmem
);

/**
 * Whether segments can be made here: a sealable memfd created, reopened
 * read-only, mapped and sealed, as every segment is. PMIX_SUCCESS if so,
 * else the status of the step that failed - a kernel without memfd or
 * its seals, or no /proc to reopen one through. A caller that cannot
 * have segments keeps its data some other way.
 */
PMIX_EXPORT pmix_status_t
pmix_shmem_probe(void);

/**
 * What to hand a reader: the holder of the read-only descriptor, once the
 * segment is sealed. NULL before that - an unsealed segment is never
 * handed out. The handle keeps its reference; a caller that keeps the
 * holder takes one of its own.
 */
PMIX_EXPORT struct pmix_fd_holder_t *
pmix_shmem_segment_reader(
    const pmix_shmem_t *shmem
);

/**
 * The descriptor pmix_shmem_segment_reader() holds, or -1. Still the
 * handle's: a caller that keeps it duplicates it.
 */
PMIX_EXPORT int
pmix_shmem_segment_reader_fd(
    const pmix_shmem_t *shmem
);

/**
 * Drop write access to the segment's data region.
 *
 * A reader's mapping is read-only already, so for it this changes
 * nothing. For a writable mapping whose holder is done writing it turns
 * "nothing here writes to the segment" from an assumption into something
 * the MMU enforces - a stray write becomes a SIGSEGV at the instruction
 * that did it, rather than corruption another process trips over later.
 * It is one-way: there is no unprotect. The header page is left as it
 * was.
 *
 * The geometry lives here rather than at the call site on purpose. The
 * data region does not start at the mapping's base - it begins a
 * page-aligned header in - so its length is not the segment size, and
 * getting that wrong either leaves the tail writable or walks off the
 * end of the mapping.
 */
PMIX_EXPORT pmix_status_t
pmix_shmem_segment_protect_data(
    pmix_shmem_t *shmem
);

/**
 * Returns size padded to page boundary, or SIZE_MAX - a size no mapping
 * can have - when the padded size cannot be represented.
 */
PMIX_EXPORT size_t
pmix_shmem_utils_pad_to_page(
    size_t size
);

/**
 * How much address space a segment created for "size" bytes of data
 * actually occupies once mapped.
 *
 * This is NOT "size", and the difference has teeth: a segment carries an
 * internal header ahead of the data region, and the data region begins on
 * the page after it, so the mapping runs a page longer than the caller
 * asked for. A caller that has to know where the segment ENDS - one
 * placing segments next to each other in a range it is managing - must
 * ask, or it will overlap the next one by that page and find out later,
 * somewhere else, as corruption.
 *
 * Kept here, beside pmix_shmem_segment_create()'s own arithmetic, so the
 * two cannot drift. Returns SIZE_MAX when the footprint cannot be
 * represented; pmix_shmem_segment_create() refuses that size.
 */
PMIX_EXPORT size_t
pmix_shmem_utils_segment_footprint(
    size_t size
);

#endif
