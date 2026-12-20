/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * The size arithmetic behind a shared-memory segment.
 *
 * pmix_shmem_utils_pad_to_page() and pmix_shmem_utils_segment_footprint()
 * say how much a segment occupies, and callers size mappings from them -
 * including a client mapping a segment the server described. Both used to
 * wrap for a size within a page of SIZE_MAX and hand back a small number.
 * They now return SIZE_MAX, a size no mapping can have, and
 * pmix_shmem_segment_create() refuses it before making anything.
 *
 * On Linux the create case alone would also pass without that refusal,
 * since resizing a memfd to SIZE_MAX fails as well; what it catches there
 * is the old arithmetic, which made a segment with no room for its own
 * header. Where there is no memfd, it catches a missing refusal.
 *
 * Exit 0 if all tests pass, 1 otherwise.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_common.h"
#include "src/util/pmix_shmem.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static int npass = 0;
static int nfail = 0;

static void report(const char *name, bool passed)
{
    fprintf(stdout, "  %s: %s\n", passed ? "PASS" : "FAIL", name);
    if (passed) {
        ++npass;
    } else {
        ++nfail;
    }
}

int main(void)
{
    const size_t page = (size_t) sysconf(_SC_PAGE_SIZE);
    const size_t hdr = pmix_shmem_utils_pad_to_page(1);
    pmix_shmem_t *shmem;
    pmix_status_t rc;

    fprintf(stdout, "=== shmem size arithmetic ===\n");

    /* what an ordinary size comes to */
    report("a page-multiple is unchanged", page == pmix_shmem_utils_pad_to_page(page));
    report("a size just over a page rounds up to two",
           2 * page == pmix_shmem_utils_pad_to_page(page + 1));
    report("a footprint is the header page plus the padded data",
           hdr + 2 * page == pmix_shmem_utils_segment_footprint(page + 1));

    /* the largest size that still rounds */
    const size_t top = SIZE_MAX - (SIZE_MAX % page);
    report("the last page-multiple is unchanged", top == pmix_shmem_utils_pad_to_page(top));

    /* past it, rounding cannot be represented */
    report("a size past the last page-multiple gives SIZE_MAX",
           SIZE_MAX == pmix_shmem_utils_pad_to_page(top + 1));
    report("SIZE_MAX gives SIZE_MAX", SIZE_MAX == pmix_shmem_utils_pad_to_page(SIZE_MAX));
    report("a footprint whose header does not fit gives SIZE_MAX",
           SIZE_MAX == pmix_shmem_utils_segment_footprint(top));
    report("a footprint of SIZE_MAX gives SIZE_MAX",
           SIZE_MAX == pmix_shmem_utils_segment_footprint(SIZE_MAX));

    /* and nothing is made for it */
    shmem = PMIX_NEW(pmix_shmem_t);
    if (NULL == shmem) {
        report("a handle allocates", false);
    } else {
        rc = pmix_shmem_segment_create(shmem, top, "shmem-footprint", 0);
        report("a segment whose footprint cannot be represented is refused",
               PMIX_ERR_OUT_OF_RESOURCE == rc);
        report("...and holds no descriptor", 0 > shmem->fd && 0 > shmem->wfd);
        PMIX_RELEASE(shmem);
    }

    fprintf(stdout, "=== %d passed, %d failed ===\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
