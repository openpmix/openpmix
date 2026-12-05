/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * A structure made by PMIx_<Type>_construct must be the structure its
 * PMIX_<TYPE>_STATIC_INIT makes. Each pair here differed:
 *
 *   - PMIx_Proc_info_construct and PMIx_Pdata_construct zeroed the
 *     whole structure, leaving the rank of the pmix_proc_t inside it at
 *     0 - a real rank - where the initializers, like
 *     PMIx_Proc_construct, give it PMIX_RANK_UNDEF;
 *   - PMIx_Proc_stats_construct did nothing at all.
 *
 * Both structures of a pair have static storage, so every byte of each
 * - padding too - starts at zero, and the comparison is byte for byte.
 * The construct functions write over memory filled with a pattern
 * first, so one that leaves a field alone cannot pass by finding it
 * already zero.
 */

#include "src/include/pmix_config.h"
#include "include/pmix.h"

#include <stdio.h>
#include <string.h>

static int nfail = 0;

static void same(const char *name, const void *init, const void *made, size_t n)
{
    if (0 != memcmp(init, made, n)) {
        fprintf(stdout, "FAIL: %s differs from its static initializer\n", name);
        nfail++;
    } else {
        fprintf(stdout, "PASS: %s\n", name);
    }
}

int main(void)
{
    static pmix_proc_t proc_init = PMIX_PROC_STATIC_INIT, proc;
    static pmix_proc_info_t info_init = PMIX_PROC_INFO_STATIC_INIT, info;
    static pmix_pdata_t pdata_init = PMIX_LOOKUP_STATIC_INIT, pdata;
    static pmix_proc_stats_t stats_init = PMIX_PROC_STATS_STATIC_INIT, stats;

    memset(&proc, 0xa5, sizeof(proc));
    PMIx_Proc_construct(&proc);
    same("PMIx_Proc_construct", &proc_init, &proc, sizeof(proc));

    memset(&info, 0xa5, sizeof(info));
    PMIx_Proc_info_construct(&info);
    same("PMIx_Proc_info_construct", &info_init, &info, sizeof(info));

    memset(&pdata, 0xa5, sizeof(pdata));
    PMIx_Pdata_construct(&pdata);
    same("PMIx_Pdata_construct", &pdata_init, &pdata, sizeof(pdata));

    memset(&stats, 0xa5, sizeof(stats));
    PMIx_Proc_stats_construct(&stats);
    same("PMIx_Proc_stats_construct", &stats_init, &stats, sizeof(stats));

    return (0 == nfail) ? 0 : 1;
}
