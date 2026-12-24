/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_TEST_USER_WORK_H
#define PMIX_TEST_USER_WORK_H

#include <unistd.h>

#include "src/common/pmix_user_worker.h"

/* Wait until every thread doing a user's work has done what it was given,
 * and the progress thread has been told - 20 seconds at most. What the
 * progress thread then does about it may still be under way: a caller who
 * looks at that needs a barrier of its own after this */
static inline void pmix_test_user_work_wait(void)
{
    int n;

    for (n = 0; n < 2000 && 0 < pmix_user_worker_count(true); n++) {
        usleep(10000);
    }
}

#endif
