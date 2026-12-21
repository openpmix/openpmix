/* -*- Mode: C; c-basic-offset:4 ; -*- */
/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2007 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2006 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007      Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2021-2023 Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/**
 * @file:
 *
 * A simple C-language object-oriented system with single inheritance
 * and ownership-based memory management using a retain/release model.
 *
 * A class consists of a struct and singly-instantiated class
 * descriptor.  The first element of the struct must be the parent
 * class's struct.  The class descriptor must be given a well-known
 * name based upon the class struct name (if the struct is sally_t,
 * the class descriptor should be sally_t_class) and must be
 * statically initialized as discussed below.
 *
 * (a) To define a class
 *
 * In a interface (.h) file, define the class.  The first element
 * should always be the parent class, for example
 * @code
 *   struct sally_t
 *   {
 *     parent_t parent;
 *     void *first_member;
 *     ...
 *   };
 *   typedef struct sally_t sally_t;
 *
 *   PMIX_CLASS_DECLARATION(sally_t);
 * @endcode
 * All classes must have a parent which is also class.
 *
 * In an implementation (.c) file, instantiate a class descriptor for
 * the class like this:
 * @code
 *   PMIX_CLASS_INSTANCE(sally_t, parent_t, sally_construct, sally_destruct);
 * @endcode
 * This macro actually expands to
 * @code
 *   pmix_class_t sally_t_class = {
 *     "sally_t",
 *     PMIX_CLASS(parent_t),  // pointer to parent_t_class
 *     sally_construct,
 *     sally_destruct,
 *     0, 0, NULL, NULL,
 *     sizeof ("sally_t")
 *   };
 * @endcode
 * This variable should be declared in the interface (.h) file using
 * the PMIX_CLASS_DECLARATION macro as shown above.
 *
 * sally_construct, and sally_destruct are function pointers to the
 * constructor and destructor for the class and are best defined as
 * static functions in the implementation file.  NULL pointers maybe
 * supplied instead.
 *
 * Other class methods may be added to the struct.
 *
 * (b) Class instantiation: dynamic
 *
 * To create a instance of a class (an object) use PMIX_NEW:
 * @code
 *   sally_t *sally = PMIX_NEW(sally_t);
 * @endcode
 * which allocates memory of sizeof(sally_t) and runs the class's
 * constructors.
 *
 * Use PMIX_RETAIN, PMIX_RELEASE to do reference-count-based
 * memory management:
 * @code
 *   PMIX_RETAIN(sally);
 *   PMIX_RELEASE(sally);
 *   PMIX_RELEASE(sally);
 * @endcode
 * When the reference count reaches zero, the class's destructor, and
 * those of its parents, are run and the memory is freed.
 *
 * N.B. There is no explicit free/delete method for dynamic objects in
 * this model.
 *
 * (c) Class instantiation: static
 *
 * For an object with static (or stack) allocation, it is only
 * necessary to initialize the memory, which is done using
 * PMIX_CONSTRUCT:
 * @code
 *   sally_t sally;
 *
 *   PMIX_CONSTRUCT(&sally, sally_t);
 * @endcode
 * The retain/release model is not necessary here, but before the
 * object goes out of scope, PMIX_DESTRUCT should be run to release
 * initialized resources:
 * @code
 *   PMIX_DESTRUCT(&sally);
 * @endcode
 */

#ifndef PMIX_OBJECT_H
#define PMIX_OBJECT_H

#include "src/include/pmix_config.h"
#include "pmix_common.h"
#include "src/include/pmix_atomic.h"

#include <assert.h>
#ifdef HAVE_STDLIB_H
#    include <stdlib.h>
#endif /* HAVE_STDLIB_H */
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>   /* memset, for the zeroing in PMIX_NEW/PMIX_CONSTRUCT */

BEGIN_C_DECLS

#if PMIX_ENABLE_DEBUG
/* Any kind of unique ID should do the job */
#    define PMIX_OBJ_MAGIC_ID ((0xdeafbeedULL << 32) + 0xdeafbeedULL)
#endif

/*
 * Macros for variadic object instantiation: w/wout custom memory allocator.
 *
 * NOTE(skg) There is probably a nicer way to implement this functionality. In
 * particular, with further macro magic we can probably unify a lot of the
 * common code here, but that is for another day.
 */

/**
 * Takes in at least three arguments, eats all of them except the third.
 * This allows us to do things like:
 * PMIX_NEW_HAS_ARITY_HELPER(sally_t, TMA, NO_TMA, ERROR) --> NO_TMA
 * PMIX_NEW_HAS_ARITY_HELPER(sally_t, a_tma, TMA, NO_TMA, ERROR) --> TMA
 */
#define PMIX_NEW_HAS_ARITY_HELPER(_1, _2, N, ...) N

#define PMIX_NEW_HAS_ARITY_IMPL(...) \
    PMIX_NEW_HAS_ARITY_HELPER(__VA_ARGS__)
/*
 * PMIX_CONSTRUCT() takes a maximum of three arguments:
 * Two arguments means caller does not want a custom memory allocator.
 * Three arguments means caller wants a custom (TMA) memory allocator.
 *
 * Please see PMIX_NEW_HAS_ARITY_HELPER's description above for more details
 * about how this macro functions.
 */
#define PMIX_CONSTRUCT_HAS_ARITY_HELPER(_1, _2, _3, N, ...) N

#define PMIX_CONSTRUCT_HAS_ARITY_IMPL(...) \
    PMIX_CONSTRUCT_HAS_ARITY_HELPER(__VA_ARGS__)

/*
 * Macro suffix naming convention must be _TMA or _NO_TMA.
 *
 * These are the displacement mode lists used in the PMIX_NEW_HAS_ARITY_HELPER
 * example above.
 */
#define PMIX_NEW_HAS_ARGS_SOURCE() TMA, NO_TMA, ERROR

#define PMIX_CONSTRUCT_HAS_ARGS_SOURCE() TMA, NO_TMA, ERROR, ERROR

#define PMIX_OBJ_HAS_ARGS(...) \
    PMIX_NEW_HAS_ARITY_IMPL(__VA_ARGS__, PMIX_NEW_HAS_ARGS_SOURCE())

#define PMIX_CONSTRUCT_HAS_ARGS(...) \
    PMIX_CONSTRUCT_HAS_ARITY_IMPL(__VA_ARGS__, PMIX_CONSTRUCT_HAS_ARGS_SOURCE())
/*
 * These are used to generate the proper macro name and forward the relevant
 * arguments depending on the number of arguments used.
 */
#define PMIX_NEW_DISAMBIGUATE2(has_args, ...) \
    PMIX_NEW_ ## has_args (__VA_ARGS__)

#define PMIX_NEW_DISAMBIGUATE(has_args, ...) \
    PMIX_NEW_DISAMBIGUATE2(has_args, __VA_ARGS__)

#define PMIX_CONSTRUCT_DISAMBIGUATE2(has_args, ...) \
    PMIX_CONSTRUCT_ ## has_args (__VA_ARGS__)

#define PMIX_CONSTRUCT_DISAMBIGUATE(has_args, ...) \
    PMIX_CONSTRUCT_DISAMBIGUATE2(has_args, __VA_ARGS__)

/* typedefs ***********************************************************/

typedef struct pmix_object_t pmix_object_t;
typedef struct pmix_class_t pmix_class_t;
typedef void (*pmix_construct_t)(pmix_object_t *);
typedef void (*pmix_destruct_t)(pmix_object_t *);

/* types **************************************************************/

/** Memory allocator for objects.
 *
 * An allocator is private to the process that made it. What it allocates
 * may be mapped by others, so nothing it builds refers to it by address:
 * an object records only the number pmix_tma_register() gave its
 * allocator, and the allocator is found from that. */
typedef struct pmix_tma {
    /** Pointer to the TMA's malloc() function. */
    void *(*tma_malloc)(struct pmix_tma *, size_t);
    /** Pointer to the TMA's calloc() function. */
    void *(*tma_calloc)(struct pmix_tma *, size_t, size_t);
    /** Pointer to the TMA's realloc() function. */
    void *(*tma_realloc)(struct pmix_tma *, void *, size_t);
    /*
     * NOTE: The seemingly unnecessary name mangling here is in response to
     * certain compilers not liking the use of a function pointer named strdup.
     */
    /** Pointer to the TMA's strdup() function. */
    char *(*tma_strdup)(struct pmix_tma *, const char *s);
    /** Pointer to the TMA's free() function. */
    void (*tma_free)(struct pmix_tma *, void *);
    /** Points to a user-defined TMA context. */
    void *data_context;
    /**
     * Points to generic data used by a TMA. An example includes a pointer to a
     * value that maintains the next available address.
     */
    void **data_ptr;
    /** The number pmix_tma_register() gave this allocator, zero until it
     *  has one. */
    uint32_t id;
} pmix_tma_t;

/**
 * Give an allocator a number, which the objects built with it record.
 * The allocator is not copied: it must stay where it is until
 * pmix_tma_deregister(). A number is not given out again, so an object
 * that outlives its allocator finds none rather than someone else's.
 *
 * @return PMIX_SUCCESS, PMIX_ERR_BAD_PARAM for one that has a number
 *         already, or PMIX_ERR_NOMEM
 */
PMIX_EXPORT int pmix_tma_register(pmix_tma_t *tma);

/** Forget an allocator. Nothing may allocate through it, or through an
 *  object built with it, after this. */
PMIX_EXPORT void pmix_tma_deregister(pmix_tma_t *tma);

/** The allocator of that number in this process, NULL if there is none. */
PMIX_EXPORT pmix_tma_t *pmix_tma_lookup(uint32_t id);

static inline void *pmix_tma_malloc(pmix_tma_t *tma, size_t size)
{
    if (NULL != tma) {
        return tma->tma_malloc(tma, size);
    } else {
        return malloc(size);
    }
}

static inline void *pmix_tma_calloc(pmix_tma_t *tma, size_t nmemb, size_t size)
{
    if (NULL != tma) {
        return tma->tma_calloc(tma, nmemb, size);
    } else {
        return pmix_calloc(nmemb, size);
    }
}

static inline void *pmix_tma_realloc(pmix_tma_t *tma, void *ptr, size_t size)
{
    if (NULL != tma) {
        return tma->tma_realloc(tma, ptr, size);
    } else {
        return realloc(ptr, size);
    }
}

static inline char *pmix_tma_strdup(pmix_tma_t *tma, const char *src)
{
    if (NULL != tma) {
        return tma->tma_strdup(tma, src);
    } else {
        return strdup(src);
    }
}

static inline void pmix_tma_free(pmix_tma_t *tma, void *ptr)
{
    if (NULL != tma) {
        tma->tma_free(tma, ptr);
    } else {
        free(ptr);
    }
}

/**
 * Class descriptor.
 *
 * There should be a single instance of this descriptor for each class
 * definition.
 */
struct pmix_class_t {
    const char *cls_name;           /**< symbolic name for class */
    pmix_class_t *cls_parent;       /**< parent class descriptor */
    pmix_construct_t cls_construct; /**< class constructor */
    pmix_destruct_t cls_destruct;   /**< class destructor */
    /**
     * Is this class initialized, and for which epoch.
     *
     * Atomic because this is the flag of a double-checked lock: every
     * PMIX_NEW/PMIX_CONSTRUCT reads it *without* the class mutex to decide
     * whether pmix_class_initialize() needs to run at all. That fast-path
     * read has to synchronize-with the initializing thread's write, or a
     * reader can observe the updated epoch while still seeing a stale
     * cls_construct_array and then call through it. Always read it with
     * PMIX_CLASS_IS_INITIALIZED() (acquire) and write it only in
     * pmix_class_initialize() (release).
     */
    pmix_atomic_int32_t cls_initialized;
    int cls_depth;                  /**< depth of class hierarchy tree */
    pmix_construct_t *cls_construct_array;
    /**< array of parent class constructors */
    pmix_destruct_t *cls_destruct_array;
    /**< array of parent class destructors */
    size_t cls_sizeof; /**< size of an object instance */
};

/**
 * Bumped by pmix_class_finalize() so every class lazily re-initializes.
 * Atomic for the same reason cls_initialized is: it is read on the
 * unlocked fast path below.
 */
PMIX_EXPORT extern pmix_atomic_int32_t pmix_class_init_epoch;

/**
 * The fast-path test behind the double-checked lock: has this class been
 * initialized for the current epoch?
 *
 * The acquire on cls_initialized pairs with the release store at the end
 * of pmix_class_initialize(), so a thread that sees "yes" is guaranteed to
 * see the constructor/destructor arrays that thread built. The epoch load
 * can be relaxed -- it is only ever changed by pmix_class_finalize(),
 * which is documented as the absolute last call in a role.
 */
#define PMIX_CLASS_IS_INITIALIZED(cls)                                          \
    (atomic_load_explicit(&(cls)->cls_initialized, memory_order_acquire)        \
     == atomic_load_explicit(&pmix_class_init_epoch, memory_order_relaxed))

/**
 * For static initializations of OBJects.
 *
 * @param NAME   Name of the class to initialize
 */
#if PMIX_ENABLE_DEBUG
#    define PMIX_OBJ_STATIC_INIT(BASE_CLASS)        \
        {                                           \
            .obj_magic_id = PMIX_OBJ_MAGIC_ID,      \
            .obj_class = PMIX_CLASS(BASE_CLASS),    \
            .obj_reference_count = 1,               \
            .obj_tma_id = 0,                        \
            .cls_init_file_name = __FILE__,         \
            .cls_init_lineno = __LINE__             \
        }
#else
#    define PMIX_OBJ_STATIC_INIT(BASE_CLASS)        \
        {                                           \
            .obj_class = PMIX_CLASS(BASE_CLASS),    \
            .obj_reference_count = 1,               \
            .obj_tma_id = 0                         \
        }
#endif

/**
 * Base object.
 *
 * This is special and does not follow the pattern for other classes.
 */
struct pmix_object_t {
#if PMIX_ENABLE_DEBUG
    /** Magic ID -- want this to be the very first item in the
        struct's memory */
    uint64_t obj_magic_id;
#endif
    pmix_class_t *obj_class;                 /**< class descriptor, NULL if the
                                                  object has an allocator */
    pmix_atomic_int32_t obj_reference_count; /**< reference count */
    uint32_t obj_tma_id;                     /**< number of this object's allocator,
                                                  zero for the heap */
#if PMIX_ENABLE_DEBUG
    const char *cls_init_file_name; /**< In debug mode store the file where the object get constructed */
    int cls_init_lineno; /**< In debug mode store the line number where the object get constructed */
#endif                   /* PMIX_ENABLE_DEBUG */
};

/**
 * Was this object built with an allocator of its own? Such an object may
 * be in memory another process mapped, so it holds no address outside
 * that memory: not its class descriptor's, nor (in a debug build) that
 * of a file name. A process that only reads the object can ask this,
 * where pmix_obj_get_tma() answers only the one that built it.
 */
static inline bool pmix_obj_has_tma(const pmix_object_t *obj)
{
    return 0 != obj->obj_tma_id;
}

/* macros ************************************************************/

/**
 * Return a pointer to the class descriptor associated with a
 * class type.
 *
 * @param NAME          Name of class
 * @return              Pointer to class descriptor
 */
#define PMIX_CLASS(NAME) (&(NAME##_class))

/**
 * Static initializer for a class descriptor
 *
 * @param NAME          Name of class
 * @param PARENT        Name of parent class
 * @param CONSTRUCTOR   Pointer to constructor
 * @param DESTRUCTOR    Pointer to destructor
 *
 * Put this in NAME.c
 */
#define PMIX_CLASS_INSTANCE(NAME, PARENT, CONSTRUCTOR, DESTRUCTOR) \
    pmix_class_t NAME##_class = {#NAME,                            \
                                 PMIX_CLASS(PARENT),               \
                                 (pmix_construct_t) CONSTRUCTOR,   \
                                 (pmix_destruct_t) DESTRUCTOR,     \
                                 0,                                \
                                 0,                                \
                                 NULL,                             \
                                 NULL,                             \
                                 sizeof(NAME)}

/**
 * Declaration for class descriptor
 *
 * @param NAME          Name of class
 *
 * Put this in NAME.h
 */
#define PMIX_CLASS_DECLARATION(NAME) extern pmix_class_t NAME##_class

/**
 * Create an object: dynamically allocate storage and run the class
 * constructor.
 *
 * @param type          Type (class) of the object
 * @return              Pointer to the object
 */
static inline pmix_object_t *pmix_obj_new_tma(pmix_class_t *cls, pmix_tma_t *tma);
#if PMIX_ENABLE_DEBUG
static inline pmix_object_t *pmix_obj_new_debug_tma(pmix_class_t *type, pmix_tma_t *tma,
                                                    const char *file, int line)
{
    pmix_object_t *object = pmix_obj_new_tma(type, tma);
    if (NULL != object) {
        object->obj_magic_id = PMIX_OBJ_MAGIC_ID;
        object->cls_init_file_name = pmix_obj_has_tma(object) ? NULL : file;
        object->cls_init_lineno = line;
    }
    return object;
}

#define PMIX_NEW_NO_TMA(type) \
    ((type *)pmix_obj_new_debug_tma(PMIX_CLASS(type), NULL, __FILE__, __LINE__))

#define PMIX_NEW_TMA(type, tma) \
    ((type *)pmix_obj_new_debug_tma(PMIX_CLASS(type), (tma), __FILE__, __LINE__))

#else
#define PMIX_NEW_NO_TMA(type)   ((type *)pmix_obj_new_tma(PMIX_CLASS(type), NULL))

#define PMIX_NEW_TMA(type, tma) ((type *)pmix_obj_new_tma(PMIX_CLASS(type), (tma)))

#endif /* PMIX_ENABLE_DEBUG */

/**
 * PMIX_NEW() takes a maximum of two arguments:
 * One argument means caller does not want a custom memory allocator, namely the
 * common case.
 * Two arguments means caller wants a custom (TMA) memory allocator.
 */
#define PMIX_NEW(...) \
    PMIX_NEW_DISAMBIGUATE(PMIX_OBJ_HAS_ARGS(__VA_ARGS__), __VA_ARGS__)

/**
 * Retain an object (by incrementing its reference count)
 *
 * @param object        Pointer to the object
 */
#if PMIX_ENABLE_DEBUG
#    define PMIX_RETAIN(object)                                                      \
        do {                                                                         \
            assert(NULL != ((pmix_object_t *) (object))->obj_class ||                \
                   pmix_obj_has_tma((pmix_object_t *) (object)));                    \
            assert(PMIX_OBJ_MAGIC_ID == ((pmix_object_t *) (object))->obj_magic_id); \
            pmix_obj_update((pmix_object_t *) (object), 1);                          \
            assert(((pmix_object_t *) (object))->obj_reference_count >= 0);          \
        } while (0)
#else
#    define PMIX_RETAIN(object) pmix_obj_update((pmix_object_t *) (object), 1)
#endif

/**
 * Helper macro for the debug mode to store the locations where the status of
 * an object change.
 */
#if PMIX_ENABLE_DEBUG
#    define PMIX_REMEMBER_FILE_AND_LINENO(OBJECT, FILE, LINENO)              \
        do {                                                                 \
            ((pmix_object_t *) (OBJECT))->cls_init_file_name                 \
                = pmix_obj_has_tma((pmix_object_t *) (OBJECT)) ? NULL : FILE; \
            ((pmix_object_t *) (OBJECT))->cls_init_lineno = LINENO;          \
        } while (0)
#    define PMIX_SET_MAGIC_ID(OBJECT, VALUE)                      \
        do {                                                      \
            ((pmix_object_t *) (OBJECT))->obj_magic_id = (VALUE); \
        } while (0)
#else
#    define PMIX_REMEMBER_FILE_AND_LINENO(OBJECT, FILE, LINENO)
#    define PMIX_SET_MAGIC_ID(OBJECT, VALUE)
#endif /* PMIX_ENABLE_DEBUG */

/**
 * Release an object (by decrementing its reference count).  If the
 * reference count reaches zero, destruct (finalize) the object and
 * free its storage.
 *
 * Note: If the object is freed, then the value of the pointer is set
 * to NULL.
 *
 * Note: No destructor is run for an object built with an allocator. What
 * such an object holds is given back with the memory its allocator
 * manages, all at once.
 *
 * @param object        Pointer to the object
 */
#if PMIX_ENABLE_DEBUG
#    define PMIX_RELEASE(object)                                           \
        do {                                                               \
            pmix_object_t *_obj = (pmix_object_t *) object;                \
            assert(NULL != _obj->obj_class || pmix_obj_has_tma(_obj));     \
            assert(PMIX_OBJ_MAGIC_ID == _obj->obj_magic_id);               \
            if (0 == pmix_obj_update(_obj, -1)) {                          \
                PMIX_SET_MAGIC_ID((object), 0);                            \
                pmix_obj_run_destructors(_obj);                            \
                PMIX_REMEMBER_FILE_AND_LINENO(object, __FILE__, __LINE__); \
                pmix_obj_free(_obj);                                       \
                object = NULL;                                             \
            }                                                              \
        } while (0)
#else
#    define PMIX_RELEASE(object)                            \
        do {                                                \
            pmix_object_t *_obj = (pmix_object_t *) object; \
            if (0 == pmix_obj_update(_obj, -1)) {           \
                pmix_obj_run_destructors(_obj);             \
                pmix_obj_free(_obj);                        \
                object = NULL;                              \
            }                                               \
        } while (0)
#endif

/**
 * Record what an object being initialized is and what allocates for it.
 * The one place that does, for PMIX_NEW and PMIX_CONSTRUCT alike.
 */
static inline void pmix_obj_set_class(pmix_object_t *obj, pmix_class_t *cls, pmix_tma_t *tma)
{
    if (NULL == tma) {
        obj->obj_class = cls;
        obj->obj_tma_id = 0;
    } else {
        /* an unregistered allocator would make this a heap object */
        assert(0 != tma->id);
        obj->obj_class = NULL;
        obj->obj_tma_id = tma->id;
    }
}

/**
 * Construct (initialize) objects that are not dynamically allocated.
 *
 * @param object        Pointer to the object
 * @param type          The object type
 */
#define PMIX_CONSTRUCT_INTERNAL_TMA(object, type, t)               \
    do {                                                           \
        /* Start from zero, before anything below writes.  A        \
         * constructor that forgets a member otherwise leaves it    \
         * holding whatever the stack or the enclosing struct had,  \
         * which is a bug that reproduces only sometimes - see the  \
         * note on pmix_obj_new_tma. Necessarily first: everything  \
         * after this line is initialization this would erase. */   \
        memset((object), 0, (type)->cls_sizeof);                   \
        PMIX_SET_MAGIC_ID((object), PMIX_OBJ_MAGIC_ID);            \
        if (!PMIX_CLASS_IS_INITIALIZED(type)) {                    \
            pmix_class_initialize((type));                         \
        }                                                          \
        pmix_obj_set_class((pmix_object_t *) (object), (type), (t)); \
        ((pmix_object_t *) (object))->obj_reference_count = 1;     \
        pmix_obj_run_constructors((pmix_object_t *) (object), (type)); \
        PMIX_REMEMBER_FILE_AND_LINENO(object, __FILE__, __LINE__); \
    } while (0)


#define PMIX_CONSTRUCT_TMA(object, type, t)                           \
    do {                                                              \
        PMIX_CONSTRUCT_INTERNAL_TMA((object), PMIX_CLASS(type), (t)); \
    } while (0)


#define PMIX_CONSTRUCT_NO_TMA(object, type)     \
    do {                                        \
        PMIX_CONSTRUCT_TMA(object, type, NULL); \
    } while (0)

#define PMIX_CONSTRUCT(...) \
    PMIX_CONSTRUCT_DISAMBIGUATE(PMIX_CONSTRUCT_HAS_ARGS(__VA_ARGS__), __VA_ARGS__)

/**
 * Destruct (finalize) an object that is not dynamically allocated.
 *
 * @param object        Pointer to the object
 */
#if PMIX_ENABLE_DEBUG
#    define PMIX_DESTRUCT(object)                                                    \
        do {                                                                         \
            assert(PMIX_OBJ_MAGIC_ID == ((pmix_object_t *) (object))->obj_magic_id); \
            PMIX_SET_MAGIC_ID((object), 0);                                          \
            pmix_obj_run_destructors((pmix_object_t *) (object));                    \
            PMIX_REMEMBER_FILE_AND_LINENO(object, __FILE__, __LINE__);               \
        } while (0)
#else
#    define PMIX_DESTRUCT(object)                                      \
        do {                                                           \
            pmix_obj_run_destructors((pmix_object_t *) (object));      \
            PMIX_REMEMBER_FILE_AND_LINENO(object, __FILE__, __LINE__); \
        } while (0)
#endif

PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_object_t);

/* declarations *******************************************************/

/**
 * Lazy initialization of class descriptor.
 *
 * Specifically cache arrays of function pointers for the constructor
 * and destructor hierarchies for this class.
 *
 * @param class    Pointer to class descriptor
 */
PMIX_EXPORT void pmix_class_initialize(pmix_class_t *cls);

/**
 * Shut down the class system and release all memory
 *
 * This function should be invoked as the ABSOLUTE LAST function to
 * use the class subsystem.  It frees all associated memory with ALL
 * classes, rendering all of them inoperable.  It is here so that
 * tools like valgrind and purify don't report still-reachable memory
 * upon process termination.
 */
PMIX_EXPORT int pmix_class_finalize(void);

/**
 * Run the hierarchy of class constructors for this object, in a
 * parent-first order.
 *
 * Do not use this function directly: use PMIX_CONSTRUCT() instead.
 *
 * The constructor pointers are stored in a NULL-terminated array on the
 * class descriptor, built lazily by pmix_class_initialize() from the full
 * parent chain, so this walks the entire inheritance hierarchy regardless
 * of its depth.
 *
 * @param object        Pointer to the object.
 * @param cls           Its class, which an object with an allocator does
 *                      not record
 */
static inline void pmix_obj_run_constructors(pmix_object_t *object, pmix_class_t *cls)
{
    pmix_construct_t *cls_construct;

    cls_construct = cls->cls_construct_array;
    while (NULL != *cls_construct) {
        (*cls_construct)(object);
        cls_construct++;
    }
}

/**
 * Run the hierarchy of class destructors for this object, in a
 * parent-last order.
 *
 * Do not use this function directly: use PMIX_DESTRUCT() instead.
 *
 * An object with an allocator has none run - see PMIX_RELEASE().
 *
 * @param size          Pointer to the object.
 */
static inline void pmix_obj_run_destructors(pmix_object_t *object)
{
    pmix_destruct_t *cls_destruct;

    if (pmix_obj_has_tma(object)) {
        return;
    }
    assert(NULL != object->obj_class);

    cls_destruct = object->obj_class->cls_destruct_array;
    while (NULL != *cls_destruct) {
        (*cls_destruct)(object);
        cls_destruct++;
    }
}

/**
 * Create new object: dynamically allocate storage and run the class
 * constructor.
 *
 * Do not use this function directly: use PMIX_NEW() instead.
 *
 * @param size          Size of the object
 * @param cls           Pointer to the class descriptor of this object
 * @return              Pointer to the object
 */
static inline pmix_object_t *pmix_obj_new_tma(pmix_class_t *cls, pmix_tma_t *tma)
{
    pmix_object_t *object;
    assert(cls->cls_sizeof >= sizeof(pmix_object_t));

    object = (pmix_object_t *) pmix_tma_malloc(tma, cls->cls_sizeof);

    if (!PMIX_CLASS_IS_INITIALIZED(cls)) {
        pmix_class_initialize(cls);
    }
    if (NULL != object) {
        /* Zero before anything is initialized.
         *
         * A constructor sets the members it knows about, and a member it
         * forgets is left holding whatever the allocator handed back. That
         * is a bug which reproduces only when the heap happens to be dirty
         * there, so it survives review, survives unit tests, and turns up
         * later as a wrong value on the wire or a pointer that is garbage
         * only sometimes.
         *
         * Zeroing does not make a forgotten member *correct* - a default
         * that should not be zero still has to be set, and several here
         * deliberately are not (a count that must start at SIZE_MAX, a
         * sentinel that is UINT32_MAX). What it buys is that the mistake
         * behaves the same way every time, which is the difference between
         * a bug that can be chased and one that cannot.
         *
         * It has to be here rather than in each constructor: constructors
         * run base-class first, so by the time a derived one executes the
         * object header is already set up and a memset there would erase
         * it. This is the one point where nothing has been initialized. */
        memset(object, 0, cls->cls_sizeof);
        pmix_obj_set_class(object, cls, tma);
        atomic_init(&object->obj_reference_count, 1);
        pmix_obj_run_constructors(object, cls);
    }
    return object;
}

/**
 * Atomically update the object's reference count by some increment.
 *
 * This function should not be used directly: it is called via the
 * macros PMIX_RETAIN and PMIX_RELEASE
 *
 * PMIx requires C11 atomics (configure refuses to build without them), so
 * this is a single lock-free read-modify-write rather than a mutex
 * acquire/release pair. The ordering is acq_rel because this one function
 * serves both directions: the release side must publish everything the
 * dropping thread wrote before the count reaches zero, and the thread that
 * observes zero (and therefore runs the destructors) must acquire those
 * writes. Anything weaker races the destructor against the last user.
 *
 * Being lock-free also makes the count correct for objects that live in a
 * TMA-backed shared-memory segment, where a plain (non PROCESS_SHARED)
 * mutex embedded in the object was never valid across processes.
 *
 * @param object        Pointer to the object
 * @param inc           Increment by which to update reference count
 * @return              New value of the reference count
 */
static inline int pmix_obj_update(pmix_object_t *object, int inc) __pmix_attribute_always_inline__;
static inline int pmix_obj_update(pmix_object_t *object, int inc)
{
    return (int) atomic_fetch_add_explicit(&object->obj_reference_count, (int32_t) inc,
                                           memory_order_acq_rel)
           + inc;
}

/**
 * The allocator an object was built with, NULL for the heap.
 *
 * Only the process that built the object can ask, and only while it is
 * still building: the number means nothing in another process, and the
 * allocator is forgotten once there is nothing left to allocate. Code
 * that only reads an object uses pmix_obj_has_tma().
 */
static inline pmix_tma_t *pmix_obj_get_tma(pmix_object_t *obj)
{
    return pmix_obj_has_tma(obj) ? pmix_tma_lookup(obj->obj_tma_id) : NULL;
}

/** Give back an object's own storage - see PMIX_RELEASE(). */
static inline void pmix_obj_free(pmix_object_t *obj)
{
    if (!pmix_obj_has_tma(obj)) {
        free(obj);
        return;
    }
    pmix_tma_t *tma = pmix_tma_lookup(obj->obj_tma_id);
    if (NULL != tma) {
        pmix_tma_free(tma, obj);
    }
}

END_C_DECLS

#endif
