/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Does the cost of something grow in step with its input, or with the
 * square of it?
 *
 * Handling COST_FACTOR * n things at once is compared with handling n of
 * them COST_FACTOR times. If the cost follows the input, the two are about
 * the same. If it follows the square, the first is COST_FACTOR times the
 * second. Nothing here depends on how fast the machine is: what is measured
 * is processor time of this process, both are measured in turn, and the
 * line is drawn well away from either answer.
 *
 * "n" has to be large enough for the square to be most of the cost if there
 * is one. Check that by taking the fix out.
 */

#ifndef PMIX_TEST_COST_H
#define PMIX_TEST_COST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>

#define COST_FACTOR 16

typedef void (*cost_fn_t)(size_t n, void *arg);

static inline bool cost_follows_input(const char *name, cost_fn_t fn, size_t n, void *arg)
{
    double many = 0, one = 0, t;
    int k, m;

    for (k = 0; k < 3; k++) {
        t = (double) clock();
        for (m = 0; m < COST_FACTOR; m++) {
            fn(n, arg);
        }
        t = (double) clock() - t;
        many = (0 == k || t < many) ? t : many;

        t = (double) clock();
        fn(COST_FACTOR * n, arg);
        t = (double) clock() - t;
        one = (0 == k || t < one) ? t : one;
    }
    /* one tick at least, so that nothing at all does not pass or fail by
     * the resolution of the clock */
    many += CLOCKS_PER_SEC / 1000;
    fprintf(stdout, "    %s: %zu at once costs %.1f times what %d times %zu does\n", name,
            COST_FACTOR * n, one / many, COST_FACTOR, n);
    return one < 5 * many;
}

#endif
