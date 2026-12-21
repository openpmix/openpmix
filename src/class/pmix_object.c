/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2007 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/**
 * @file
 *
 * Implementation of pmix_object_t, the base pmix foundation class
 */

#include "src/include/pmix_config.h"
/* Symbol transforms */

#include <pthread.h>
#include <stdio.h>

#include "src/class/pmix_object.h"

/*
 * Empty (NULL-terminated) constructor and destructor arrays for the base
 * class.
 *
 * These have to be real, terminated arrays rather than NULL. Because
 * pmix_object_t_class is pre-marked initialized, pmix_class_initialize()
 * never runs for it and never fills these in -- so whatever is here is
 * what pmix_obj_run_constructors()/_destructors() will walk, and both walk
 * with "while (NULL != *array)". A NULL array meant they dereferenced NULL
 * instead of finding an immediate end marker.
 *
 * That is reachable: every PMIX_*_STATIC_INIT macro expands to
 * PMIX_OBJ_STATIC_INIT(pmix_object_t), which tags the object with *this*
 * descriptor rather than the derived one. So PMIX_DESTRUCT (or a
 * PMIX_RELEASE that reaches zero) on a statically initialized object that
 * has not yet been PMIX_CONSTRUCT'ed segfaulted -- precisely the "give a
 * file-scope object a defined state so an early failure path can tear it
 * down" case those macros exist for. With an empty array it is the correct
 * no-op: a statically initialized object owns nothing to release.
 *
 * Note this does not make PMIX_DESTRUCT run the *derived* destructor for
 * such an object -- obj_class still says pmix_object_t. Once the object
 * has been PMIX_CONSTRUCT'ed the class descriptor is the real one and the
 * full destructor chain runs as usual.
 */
static pmix_construct_t pmix_object_t_construct_array[] = {NULL};
static pmix_destruct_t pmix_object_t_destruct_array[] = {NULL};

/*
 * Instantiation of class descriptor for the base class.  This is
 * special, since be mark it as already initialized, with no parent
 * and no constructor or destructor.
 */
PMIX_EXPORT pmix_class_t pmix_object_t_class = {
    "pmix_object_t",                /* name */
    NULL,                           /* parent class */
    NULL,                           /* constructor */
    NULL,                           /* destructor */
    1,                              /* initialized  -- this class is preinitialized */
    0,                              /* class hierarchy depth */
    pmix_object_t_construct_array,  /* array of constructors (empty) */
    pmix_object_t_destruct_array,   /* array of destructors (empty) */
    sizeof(pmix_object_t)           /* size of the pmix object */
};

pmix_atomic_int32_t pmix_class_init_epoch = 1;

/*
 * Local variables
 */
static pthread_mutex_t class_mutex = PTHREAD_MUTEX_INITIALIZER;
static void **classes = NULL;
static int num_classes = 0;
static int max_classes = 0;
static const int increment = 10;

/* The allocators this process has at work, found by number. There are
 * only as many as there are segments being built, so a search is short.
 * The lock is for the lookup: a thread that builds nothing can still ask
 * for the allocator of an object it holds. */
static pthread_mutex_t tma_mutex = PTHREAD_MUTEX_INITIALIZER;
static pmix_tma_t **tmas = NULL;
static size_t num_tmas = 0;
static size_t max_tmas = 0;
static uint32_t last_tma_id = 0;

/*
 * Local functions
 */
static void save_class(pmix_class_t *cls);
static void expand_array(void);

/*
 * Lazy initialization of class descriptor.
 */
void pmix_class_initialize(pmix_class_t *cls)
{
    pmix_class_t *c;
    pmix_construct_t *cls_construct_array;
    pmix_destruct_t *cls_destruct_array;
    int cls_construct_array_count;
    int cls_destruct_array_count;
    int i;

    assert(cls);

    pthread_mutex_lock(&class_mutex);

    /* If another thread initializing this same class came in at
       roughly the same time, it may have gotten the lock and
       initialized.  So check again.  Relaxed is enough here: we hold the
       mutex, so the winner's release store already happened-before this
       point by way of the lock. */

    if (atomic_load_explicit(&cls->cls_initialized, memory_order_relaxed)
        == atomic_load_explicit(&pmix_class_init_epoch, memory_order_relaxed)) {
        pthread_mutex_unlock(&class_mutex);
        return;
    }

    /*
     * First calculate depth of class hierarchy
     * And the number of constructors and destructors
     */

    cls->cls_depth = 0;
    cls_construct_array_count = 0;
    cls_destruct_array_count = 0;
    for (c = cls; c; c = c->cls_parent) {
        if (NULL != c->cls_construct) {
            cls_construct_array_count++;
        }
        if (NULL != c->cls_destruct) {
            cls_destruct_array_count++;
        }
        cls->cls_depth++;
    }

    /*
     * Allocate arrays for hierarchy of constructors and destructors
     * plus for each a NULL-sentinel
     */

    cls->cls_construct_array = (void (**)(pmix_object_t *)) malloc(
        (cls_construct_array_count + cls_destruct_array_count + 2) * sizeof(pmix_construct_t));
    if (NULL == cls->cls_construct_array) {
        perror("Out of memory");
        exit(-1);
    }
    cls->cls_destruct_array = cls->cls_construct_array + cls_construct_array_count + 1;

    /*
     * The constructor array is reversed, so start at the end
     */

    cls_construct_array = cls->cls_construct_array + cls_construct_array_count;
    cls_destruct_array = cls->cls_destruct_array;

    c = cls;
    *cls_construct_array = NULL; /* end marker for the constructors */
    for (i = 0; i < cls->cls_depth; i++) {
        if (NULL != c->cls_construct) {
            --cls_construct_array;
            *cls_construct_array = c->cls_construct;
        }
        if (NULL != c->cls_destruct) {
            *cls_destruct_array = c->cls_destruct;
            cls_destruct_array++;
        }
        c = c->cls_parent;
    }
    *cls_destruct_array = NULL; /* end marker for the destructors */

    /* Publish LAST, and with release semantics.  This is the store the
       unlocked PMIX_CLASS_IS_INITIALIZED() fast path acquires: every write
       above -- cls_depth, cls_construct_array, cls_destruct_array and the
       entries in them -- must be visible to any thread that observes this
       epoch, or that thread calls through a half-built array.  Unlocking
       the mutex below is not sufficient: the fast-path reader never takes
       it. */
    atomic_store_explicit(&cls->cls_initialized,
                          atomic_load_explicit(&pmix_class_init_epoch, memory_order_relaxed),
                          memory_order_release);
    save_class(cls);

    /* All done */

    pthread_mutex_unlock(&class_mutex);
}

/*
 * Note that this is finalize for *all* classes.
 */
int pmix_class_finalize(void)
{
    int i;
    int32_t epoch;

    /* Documented as the absolute last call in a role, so there is no
       contention to order against here -- but the fast path reads this
       without the mutex, so the update is still an atomic store. */
    epoch = atomic_load_explicit(&pmix_class_init_epoch, memory_order_relaxed);
    if (INT_MAX == epoch) {
        epoch = 1;
    } else {
        epoch++;
    }
    atomic_store_explicit(&pmix_class_init_epoch, epoch, memory_order_relaxed);

    if (NULL != classes) {
        for (i = 0; i < num_classes; ++i) {
            if (NULL != classes[i]) {
                free(classes[i]);
            }
        }
        free(classes);
        classes = NULL;
        num_classes = 0;
        max_classes = 0;
    }

    return 0;
}

static void save_class(pmix_class_t *cls)
{
    if (num_classes >= max_classes) {
        expand_array();
    }

    classes[num_classes] = cls->cls_construct_array;
    ++num_classes;
}

static void expand_array(void)
{
    int i;

    max_classes += increment;
    if (NULL == classes) {
        classes = (void **) pmix_calloc(max_classes, sizeof(void *));
    } else {
        classes = (void **) realloc(classes, sizeof(void *) * max_classes);
    }
    if (NULL == classes) {
        perror("class malloc failed");
        exit(-1);
    }
    for (i = num_classes; i < max_classes; ++i) {
        classes[i] = NULL;
    }
}

/* call with tma_mutex held */
static pmix_tma_t *find_tma(uint32_t id)
{
    for (size_t n = 0; n < num_tmas; n++) {
        if (id == tmas[n]->id) {
            return tmas[n];
        }
    }
    return NULL;
}

int pmix_tma_register(pmix_tma_t *tma)
{
    if (NULL == tma || 0 != tma->id) {
        return PMIX_ERR_BAD_PARAM;
    }

    pthread_mutex_lock(&tma_mutex);
    if (num_tmas == max_tmas) {
        const size_t n = max_tmas + 8;
        pmix_tma_t **grown = (pmix_tma_t **) realloc(tmas, n * sizeof(pmix_tma_t *));
        if (NULL == grown) {
            pthread_mutex_unlock(&tma_mutex);
            return PMIX_ERR_NOMEM;
        }
        tmas = grown;
        max_tmas = n;
    }
    /* zero is the heap, and should the count ever come around, a number
     * still in use is passed over */
    do {
        ++last_tma_id;
    } while (0 == last_tma_id || NULL != find_tma(last_tma_id));
    tma->id = last_tma_id;
    tmas[num_tmas++] = tma;
    pthread_mutex_unlock(&tma_mutex);
    return PMIX_SUCCESS;
}

void pmix_tma_deregister(pmix_tma_t *tma)
{
    if (NULL == tma || 0 == tma->id) {
        return;
    }

    pthread_mutex_lock(&tma_mutex);
    for (size_t n = 0; n < num_tmas; n++) {
        if (tma == tmas[n]) {
            tmas[n] = tmas[--num_tmas];
            break;
        }
    }
    if (0 == num_tmas) {
        free(tmas);
        tmas = NULL;
        max_tmas = 0;
    }
    pthread_mutex_unlock(&tma_mutex);
    tma->id = 0;
}

pmix_tma_t *pmix_tma_lookup(uint32_t id)
{
    pmix_tma_t *tma = NULL;

    if (0 != id) {
        pthread_mutex_lock(&tma_mutex);
        tma = find_tma(id);
        pthread_mutex_unlock(&tma_mutex);
    }
    return tma;
}
