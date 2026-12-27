/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for the pmix_object_t class system:
 *   PMIX_NEW, PMIX_RETAIN, PMIX_RELEASE, PMIX_CONSTRUCT, PMIX_DESTRUCT,
 *   reference counting, and class hierarchy.
 *
 * pmix_object_t is a pure base class with no constructor or destructor of
 * its own, so most tests use pmix_list_item_t, the simplest derived class,
 * as a concrete subject.
 *
 * Exit 0 if all tests pass, 1 otherwise.
 */

#include "src/include/pmix_config.h"
#include "src/include/pmix_globals.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/class/pmix_list.h"
#include "src/class/pmix_object.h"

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        npass++;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        nfail++;
    }
}

/* ------------------------------------------------------------------ */
/* PMIX_NEW / PMIX_RELEASE                                             */
/* ------------------------------------------------------------------ */

static void test_new_not_null(void)
{
    pmix_list_item_t *obj = PMIX_NEW(pmix_list_item_t);
    report("PMIX_NEW returns non-NULL", NULL != obj);
    if (NULL != obj) {
        PMIX_RELEASE(obj);
    }
}

static void test_new_refcount_one(void)
{
    pmix_list_item_t *obj = PMIX_NEW(pmix_list_item_t);
    if (NULL == obj) {
        report("PMIX_NEW refcount: alloc failed", 0);
        return;
    }
    report("PMIX_NEW sets refcount to 1", 1 == ((pmix_object_t *) obj)->obj_reference_count);
    PMIX_RELEASE(obj);
}

static void test_release_sets_null(void)
{
    pmix_list_item_t *obj = PMIX_NEW(pmix_list_item_t);
    if (NULL == obj) {
        report("PMIX_RELEASE sets NULL: alloc failed", 0);
        return;
    }
    PMIX_RELEASE(obj);
    report("PMIX_RELEASE sets pointer to NULL", NULL == obj);
}

/* ------------------------------------------------------------------ */
/* PMIX_RETAIN                                                         */
/* ------------------------------------------------------------------ */

static void test_retain_increments_refcount(void)
{
    pmix_list_item_t *obj = PMIX_NEW(pmix_list_item_t);
    if (NULL == obj) {
        report("PMIX_RETAIN: alloc failed", 0);
        return;
    }
    PMIX_RETAIN(obj);
    report("PMIX_RETAIN increments refcount to 2", 2 == ((pmix_object_t *) obj)->obj_reference_count);
    PMIX_RELEASE(obj);
    report("PMIX_RELEASE after retain: refcount back to 1",
           NULL != obj && 1 == ((pmix_object_t *) obj)->obj_reference_count);
    PMIX_RELEASE(obj);
}

static void test_retain_release_multiple(void)
{
    pmix_list_item_t *obj = PMIX_NEW(pmix_list_item_t);
    if (NULL == obj) {
        report("multi retain/release: alloc failed", 0);
        return;
    }
    PMIX_RETAIN(obj);
    PMIX_RETAIN(obj);
    report("double retain: refcount is 3", 3 == ((pmix_object_t *) obj)->obj_reference_count);
    PMIX_RELEASE(obj);
    if (NULL != obj) {
        PMIX_RELEASE(obj);
    }
    report("double release: refcount is 1",
           NULL != obj && 1 == ((pmix_object_t *) obj)->obj_reference_count);
    PMIX_RELEASE(obj);
}

/* ------------------------------------------------------------------ */
/* PMIX_CONSTRUCT / PMIX_DESTRUCT (stack allocation)                   */
/* ------------------------------------------------------------------ */

static void test_construct_destruct(void)
{
    pmix_list_item_t obj;
    PMIX_CONSTRUCT(&obj, pmix_list_item_t);
    report("PMIX_CONSTRUCT: refcount is 1", 1 == ((pmix_object_t *) &obj)->obj_reference_count);
    report("PMIX_CONSTRUCT: class pointer is non-NULL", NULL != ((pmix_object_t *) &obj)->obj_class);
    PMIX_DESTRUCT(&obj);
}

/* ------------------------------------------------------------------ */
/* pmix_list_t (deeper subclass)                                        */
/* ------------------------------------------------------------------ */

static void test_list_object(void)
{
    pmix_list_t *lst = PMIX_NEW(pmix_list_t);
    report("PMIX_NEW(pmix_list_t): non-NULL", NULL != lst);
    if (NULL != lst) {
        report("PMIX_NEW(pmix_list_t): refcount is 1",
               1 == ((pmix_object_t *) lst)->obj_reference_count);
        PMIX_RELEASE(lst);
    }
}

/* ------------------------------------------------------------------ */
/* Class hierarchy: class name and depth                                */
/* ------------------------------------------------------------------ */

static void test_class_name(void)
{
    pmix_list_item_t *obj = PMIX_NEW(pmix_list_item_t);
    if (NULL == obj) {
        report("class name: alloc failed", 0);
        return;
    }
    report("pmix_list_item_t: class name matches",
           0 == strcmp(((pmix_object_t *) obj)->obj_class->cls_name, "pmix_list_item_t"));
    PMIX_RELEASE(obj);
}

static void test_class_parent(void)
{
    pmix_list_item_t *obj = PMIX_NEW(pmix_list_item_t);
    if (NULL == obj) {
        report("class parent: alloc failed", 0);
        return;
    }
    pmix_class_t *cls = ((pmix_object_t *) obj)->obj_class;
    report("pmix_list_item_t: parent class is non-NULL", NULL != cls->cls_parent);
    report("pmix_list_item_t: parent class name is pmix_object_t",
           NULL != cls->cls_parent &&
           0 == strcmp(cls->cls_parent->cls_name, "pmix_object_t"));
    PMIX_RELEASE(obj);
}

static void test_hierarchy_depth(void)
{
    pmix_list_item_t *item = PMIX_NEW(pmix_list_item_t);
    if (NULL == item) {
        report("hierarchy depth: alloc failed", 0);
        return;
    }
    report("pmix_list_item_t: hierarchy depth >= 2",
           ((pmix_object_t *) item)->obj_class->cls_depth >= 2);
    PMIX_RELEASE(item);
}

/* ------------------------------------------------------------------ */
/* pmix_class_t sizeof field                                            */
/* ------------------------------------------------------------------ */

static void test_class_sizeof(void)
{
    pmix_list_item_t *obj = PMIX_NEW(pmix_list_item_t);
    if (NULL == obj) {
        report("class sizeof: alloc failed", 0);
        return;
    }
    report("cls_sizeof matches sizeof(pmix_list_item_t)",
           ((pmix_object_t *) obj)->obj_class->cls_sizeof == sizeof(pmix_list_item_t));
    PMIX_RELEASE(obj);
}

/* ------------------------------------------------------------------ */
/* Regressions                                                          */
/* ------------------------------------------------------------------ */

/* An object names its allocator by number, and zero is the heap. PMIX_NEW
 * and PMIX_CONSTRUCT record it through one shared helper; both have to
 * leave a heap object saying so. */
static void test_new_is_a_heap_object(void)
{
    pmix_list_item_t *obj = PMIX_NEW(pmix_list_item_t);
    pmix_object_t *base = (pmix_object_t *) obj;

    report("PMIX_NEW: allocation succeeded", NULL != obj);
    if (NULL == obj) {
        return;
    }

    report("PMIX_NEW: allocator number is zero", 0 == base->obj_tma_id);
    report("PMIX_NEW: has no custom allocator", !pmix_obj_has_tma(base));
    report("PMIX_NEW: reports no custom allocator", NULL == pmix_obj_get_tma(base));

    PMIX_RELEASE(obj);
}

static void test_construct_is_a_heap_object(void)
{
    pmix_list_item_t item;
    pmix_object_t *base = (pmix_object_t *) &item;

    memset(&item, 0xa5, sizeof(item)); /* poison, so "zero" means set */
    PMIX_CONSTRUCT(&item, pmix_list_item_t);

    report("PMIX_CONSTRUCT: allocator number is zero", 0 == base->obj_tma_id);
    report("PMIX_CONSTRUCT: reports no custom allocator", NULL == pmix_obj_get_tma(base));
    report("PMIX_CONSTRUCT: refcount is 1", 1 == base->obj_reference_count);

    PMIX_DESTRUCT(&item);
}

/* ------------------------------------------------------------------ */
/* Objects with an allocator                                            */
/* ------------------------------------------------------------------ */

static int ntma_free = 0;

static void *t_malloc(pmix_tma_t *tma, size_t size)
{
    PMIX_HIDE_UNUSED_PARAMS(tma);
    return malloc(size);
}
static void *t_calloc(pmix_tma_t *tma, size_t n, size_t size)
{
    PMIX_HIDE_UNUSED_PARAMS(tma);
    return calloc(n, size);
}
static void *t_realloc(pmix_tma_t *tma, void *ptr, size_t size)
{
    PMIX_HIDE_UNUSED_PARAMS(tma);
    return realloc(ptr, size);
}
static char *t_strdup(pmix_tma_t *tma, const char *str)
{
    PMIX_HIDE_UNUSED_PARAMS(tma);
    return strdup(str);
}
static void t_free(pmix_tma_t *tma, void *ptr)
{
    PMIX_HIDE_UNUSED_PARAMS(tma);
    ++ntma_free;
    free(ptr);
}
#define T_TMA {.tma_malloc = t_malloc, .tma_calloc = t_calloc, .tma_realloc = t_realloc, \
               .tma_strdup = t_strdup, .tma_free = t_free}

typedef struct {
    pmix_object_t super;
    int value;
} counted_t;
static int nctor = 0, ndtor = 0;
static void counted_con(counted_t *p)
{
    p->value = 42;
    ++nctor;
}
static void counted_des(counted_t *p)
{
    PMIX_HIDE_UNUSED_PARAMS(p);
    ++ndtor;
}
static PMIX_CLASS_INSTANCE(counted_t, pmix_object_t, counted_con, counted_des);

static void test_allocator_numbers(void)
{
    pmix_tma_t many[20], one = T_TMA;
    const pmix_tma_t init = T_TMA;
    uint32_t first, dropped;
    bool ok = true;

    report("allocators: number zero is none", NULL == pmix_tma_lookup(0));
    report("allocators: registered", PMIX_SUCCESS == pmix_tma_register(&one));
    first = one.id;
    report("allocators: its number is not zero", 0 != first);
    report("allocators: found by its number", &one == pmix_tma_lookup(first));
    report("allocators: not registered twice", PMIX_ERR_BAD_PARAM == pmix_tma_register(&one));

    for (int n = 0; n < 20; n++) {
        many[n] = init;
        ok = ok && PMIX_SUCCESS == pmix_tma_register(&many[n]);
    }
    for (int n = 0; n < 20; n++) {
        ok = ok && &many[n] == pmix_tma_lookup(many[n].id);
    }
    report("allocators: many at once are each found", ok);

    dropped = many[3].id;
    pmix_tma_deregister(&many[3]);
    report("allocators: a forgotten one is not found", NULL == pmix_tma_lookup(dropped));
    report("allocators: the last still is", &many[19] == pmix_tma_lookup(many[19].id));
    pmix_tma_register(&many[3]);
    report("allocators: a number is not used again", dropped != many[3].id);
    for (int n = 0; n < 20; n++) {
        pmix_tma_deregister(&many[n]);
    }
    pmix_tma_deregister(&one);
    report("allocators: none left", NULL == pmix_tma_lookup(first));
}

static void test_object_with_allocator(void)
{
    pmix_tma_t tma = T_TMA;
    pmix_object_t *base;
    counted_t *obj;

    nctor = ndtor = ntma_free = 0;
    pmix_tma_register(&tma);
    obj = PMIX_NEW(counted_t, &tma);
    if (NULL == obj) {
        report("allocator object: created", 0);
        pmix_tma_deregister(&tma);
        return;
    }
    base = &obj->super;
    report("allocator object: constructor ran", 1 == nctor && 42 == obj->value);
    report("allocator object: records the allocator's number", tma.id == base->obj_tma_id);
    report("allocator object: finds its allocator", &tma == pmix_obj_get_tma(base));
    report("allocator object: holds no class pointer", NULL == base->obj_class);
#if PMIX_ENABLE_DEBUG
    report("allocator object: holds no file name", NULL == base->cls_init_file_name);
#endif
    /* through a second pointer: a release that frees clears the one it
     * is given */
    counted_t *other = obj;
    PMIX_RETAIN(obj);
    PMIX_RELEASE(other);
    report("allocator object: retain and release", NULL != other && 0 == ntma_free);
    PMIX_RELEASE(obj);
    report("allocator object: given back to its allocator", NULL == obj && 1 == ntma_free);
    report("allocator object: destructor did not run", 0 == ndtor);
    pmix_tma_deregister(&tma);
}

/* A statically initialized object has to describe the same state that
 * PMIX_CONSTRUCT would produce -- PMIX_OBJ_STATIC_INIT no longer carries a
 * PTHREAD_MUTEX_INITIALIZER now that the count is a C11 atomic. */
static pmix_list_item_t static_item = PMIX_LIST_ITEM_STATIC_INIT;

static void test_static_init(void)
{
    pmix_object_t *base = (pmix_object_t *) &static_item;

    report("static init: refcount is 1", 1 == base->obj_reference_count);
    report("static init: class is set", NULL != base->obj_class);
    report("static init: no custom allocator", NULL == pmix_obj_get_tma(base));

    /* retain/release still has to work on it */
    PMIX_RETAIN(&static_item);
    report("static init: retain reaches 2", 2 == base->obj_reference_count);
    pmix_obj_update(base, -1);
    report("static init: back to 1", 1 == base->obj_reference_count);
}

/* pmix_obj_update() returns the *new* count in both directions. That is
 * what PMIX_RELEASE tests against zero to decide whether to run the
 * destructors, so an off-by-one here is a leak or a double free. */
static void test_obj_update_returns_new_value(void)
{
    pmix_list_item_t *obj = PMIX_NEW(pmix_list_item_t);

    report("obj_update: +1 returns 2", 2 == pmix_obj_update((pmix_object_t *) obj, 1));
    report("obj_update: +1 again returns 3", 3 == pmix_obj_update((pmix_object_t *) obj, 1));
    report("obj_update: -1 returns 2", 2 == pmix_obj_update((pmix_object_t *) obj, -1));
    report("obj_update: -2 returns 0", 0 == pmix_obj_update((pmix_object_t *) obj, -2));

    /* count is back to 0; put it back to 1 so PMIX_RELEASE frees it once */
    pmix_obj_update((pmix_object_t *) obj, 1);
    PMIX_RELEASE(obj);
    report("obj_update: object released cleanly", NULL == obj);
}

/* ------------------------------------------------------------------ */

/* Every PMIX_*_STATIC_INIT expands to PMIX_OBJ_STATIC_INIT(pmix_object_t),
 * which tags the object with the *base* class descriptor rather than the
 * derived one. That descriptor is pre-marked initialized, so
 * pmix_class_initialize() never runs for it and never builds its
 * constructor/destructor arrays -- they stayed NULL, and
 * pmix_obj_run_destructors() walks its array with "while (NULL != *p)".
 *
 * So PMIX_DESTRUCT on a statically initialized object that had not yet
 * been PMIX_CONSTRUCT'ed dereferenced NULL and took SIGSEGV: exactly the
 * "defined state, so an early failure path can tear it down" case those
 * macros exist for. The base class now carries empty, terminated arrays,
 * making it the correct no-op.
 *
 * (all builds -- this is a NULL dereference, not an assert) */
static void test_destruct_of_static_init_object(void)
{
    /* Deliberately NOT PMIX_CONSTRUCT'ed: that is the whole point. */
    pmix_list_t sl = PMIX_LIST_STATIC_INIT(sl);
    pmix_object_t so = PMIX_OBJ_STATIC_INIT(pmix_object_t);

    report("base class carries a non-NULL constructor array",
           NULL != pmix_object_t_class.cls_construct_array);
    report("base class carries a non-NULL destructor array",
           NULL != pmix_object_t_class.cls_destruct_array);
    report("base class constructor array is empty (immediate end marker)",
           NULL == *pmix_object_t_class.cls_construct_array);
    report("base class destructor array is empty (immediate end marker)",
           NULL == *pmix_object_t_class.cls_destruct_array);

    /* The payoff: neither of these used to return. */
    PMIX_DESTRUCT(&sl);
    report("PMIX_DESTRUCT of a never-constructed STATIC_INIT list survives", true);

    PMIX_DESTRUCT(&so);
    report("PMIX_DESTRUCT of a never-constructed static pmix_object_t survives", true);
}

/* A pmix_cb_t owns the device distances it carries. PMIx_Compute_distances_nb
 * lends them to its callback, whose release function only releases the caddy,
 * so they are freed with it or not at all. It is the leak check CI runs on
 * this directory that fails here if they are not: nothing else can tell */
static void test_cb_frees_distances(void)
{
    pmix_cb_t *cb = PMIX_NEW(pmix_cb_t);

    if (NULL == cb) {
        report("pmix_cb_t with distances: alloc failed", 0);
        return;
    }
    cb->dist = PMIx_Device_distance_create(2);
    if (NULL == cb->dist) {
        report("pmix_cb_t with distances: alloc failed", 0);
        PMIX_RELEASE(cb);
        return;
    }
    cb->nvals = 2;
    cb->dist[0].uuid = strdup("fab://one");
    cb->dist[0].osname = strdup("one");
    cb->dist[1].uuid = strdup("fab://two");
    PMIX_RELEASE(cb);
    report("pmix_cb_t released with the distances it carries", NULL == cb);
}

int main(int argc, char **argv)
{
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fprintf(stdout, "\n=== pmix_object_t (class system) unit tests ===\n\n");

    test_new_not_null();
    test_new_refcount_one();
    test_release_sets_null();
    test_retain_increments_refcount();
    test_retain_release_multiple();
    test_construct_destruct();
    test_list_object();
    test_class_name();
    test_class_parent();
    test_hierarchy_depth();
    test_class_sizeof();
    test_new_is_a_heap_object();
    test_construct_is_a_heap_object();
    test_allocator_numbers();
    test_object_with_allocator();
    test_static_init();
    test_obj_update_returns_new_value();
    test_destruct_of_static_init_object();
    test_cb_frees_distances();

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);
    return (nfail > 0) ? 1 : 0;
}
