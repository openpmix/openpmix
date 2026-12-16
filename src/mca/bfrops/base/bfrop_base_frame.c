/* -*- Mode: C; c-basic-offset:4 ; -*- */
/*
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2009 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2012-2013 Los Alamos National Security, Inc.  All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2020 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting.  All rights reserved.
 * Copyright (c) 2023      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 *
 */
#include "src/include/pmix_config.h"

#include "pmix_common.h"

#ifdef HAVE_STRING_H
#    include <string.h>
#endif

#include "src/class/pmix_list.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/base/pmix_mca_base_var.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/bfrops/base/bfrop_base_tma.h"
#include "src/mca/mca.h"
#include "src/util/pmix_show_help.h"

/*
 * The following file was created by configure.  It contains extern
 * statements and the definition of an array of pointers to each
 * component's public mca_base_component_t struct.
 */

#include "src/mca/bfrops/base/static-components.h"

/* Instantiate the global vars */
pmix_bfrops_globals_t pmix_bfrops_globals = {
    .actives = PMIX_LIST_STATIC_INIT(pmix_bfrops_globals.actives),
    .initialized = false,
    .initial_size = 0,
    .threshold_size = 0,
    .max_array_depth = PMIX_BFROP_DEFAULT_MAX_ARRAY_DEPTH,
    .max_unpack_expansion = PMIX_BFROP_DEFAULT_MAX_UNPACK_EXPANSION,
    .max_unpack_size = PMIX_BFROP_DEFAULT_MAX_UNPACK_SIZE,
#if PMIX_ENABLE_DEBUG
    .default_type = PMIX_BFROP_BUFFER_FULLY_DESC
#else
    .default_type = PMIX_BFROP_BUFFER_NON_DESC
#endif
};
int pmix_bfrops_base_output = 0;

size_t pmix_bfrop_size_limit(size_t own)
{
    size_t cap = pmix_bfrops_globals.max_unpack_size;

    return (0 < cap && cap < own) ? cap : own;
}

void pmix_bfrop_size_param_deprecated(int idx)
{
    /* a registration can run more than once in a process - a framework
     * registered but never opened is registered again by the next open -
     * so remember which parameters have been reported */
    static int said[8];
    static int nsaid = 0;
    pmix_mca_base_var_source_t source = PMIX_MCA_BASE_VAR_SOURCE_DEFAULT;
    const pmix_mca_base_var_t *var = NULL;
    int n;

    if (0 > idx || PMIX_SUCCESS != pmix_mca_base_var_get_value(idx, NULL, &source, NULL) ||
        PMIX_MCA_BASE_VAR_SOURCE_DEFAULT == source ||
        PMIX_SUCCESS != pmix_mca_base_var_get(idx, &var) || NULL == var) {
        return;
    }
    for (n = 0; n < nsaid; n++) {
        if (said[n] == idx) {
            return;
        }
    }
    if (nsaid < (int) (sizeof(said) / sizeof(said[0]))) {
        said[nsaid++] = idx;
    }
    pmix_show_help("help-pmix-runtime.txt", "deprecated-size-limit", true, var->mbv_full_name);
}

static int pmix_bfrop_register(pmix_mca_base_register_flag_t flags)
{
    int idx;

    PMIX_HIDE_UNUSED_PARAMS(flags);

    if (PMIX_MCA_BASE_REGISTER_DEFAULT == flags) {
        /* do something to silence warning */
    }
    pmix_bfrops_globals.initial_size = PMIX_BFROP_DEFAULT_INITIAL_SIZE;
    pmix_mca_base_var_register("pmix", "bfrops", "base", "initial_size", "Initial size of a buffer",
                               PMIX_MCA_BASE_VAR_TYPE_SIZE_T,
                               &pmix_bfrops_globals.initial_size);

    pmix_bfrops_globals.threshold_size = PMIX_BFROP_DEFAULT_THRESHOLD_SIZE;
    pmix_mca_base_var_register("pmix", "bfrops", "base", "threshold_size",
                               "Size at which we switch from extending a buffer by doubling to "
                               "extending by a smaller value",
                               PMIX_MCA_BASE_VAR_TYPE_SIZE_T,
                               &pmix_bfrops_globals.threshold_size);

    pmix_bfrops_globals.max_array_depth = PMIX_BFROP_DEFAULT_MAX_ARRAY_DEPTH;
    pmix_mca_base_var_register("pmix", "bfrops", "base", "max_array_depth",
                               "Maximum depth to which data arrays, queries and info "
                               "arrays may be nested inside one another when packed or "
                               "unpacked (0 = no limit)",
                               PMIX_MCA_BASE_VAR_TYPE_UNSIGNED_INT,
                               &pmix_bfrops_globals.max_array_depth);

    pmix_bfrops_globals.max_unpack_expansion = PMIX_BFROP_DEFAULT_MAX_UNPACK_EXPANSION;
    idx = pmix_mca_base_var_register("pmix", "bfrops", "base", "max_unpack_expansion",
                                     "Deprecated: bfrops_base_max_unpack_size is the one "
                                     "size limit to set. Maximum memory one call to unpack "
                                     "may allocate, as a multiple of the bytes still unread "
                                     "when it begins. The default admits every well-formed "
                                     "message; a lower value saves memory at the cost of "
                                     "refusing messages dense in small info structures "
                                     "(0 = no limit)",
                                     PMIX_MCA_BASE_VAR_TYPE_UNSIGNED_INT,
                                     &pmix_bfrops_globals.max_unpack_expansion);
    pmix_bfrop_size_param_deprecated(idx);

    pmix_bfrops_globals.max_unpack_size = PMIX_BFROP_DEFAULT_MAX_UNPACK_SIZE;
    pmix_mca_base_var_register("pmix", "bfrops", "base", "max_unpack_size",
                               "Optional ceiling on every size read from another "
                               "process: the most memory one call to unpack may "
                               "allocate, and the largest client/server message, "
                               "compressed blob or decompressed total accepted. Not "
                               "needed for memory to follow what is received - it "
                               "does without one. Give it with an M or G suffix "
                               "(e.g., 512M, 32G), not as a bare number: a bare "
                               "number is bytes, and a setting below 1M is refused "
                               "(0 = no limit, the default)",
                               PMIX_MCA_BASE_VAR_TYPE_SIZE_T,
                               &pmix_bfrops_globals.max_unpack_size);
    if (0 < pmix_bfrops_globals.max_unpack_size &&
        PMIX_BFROP_MIN_UNPACK_SIZE > pmix_bfrops_globals.max_unpack_size) {
        pmix_show_help("help-pmix-runtime.txt", "size-limit-too-small", true,
                       (unsigned long) pmix_bfrops_globals.max_unpack_size);
        return PMIX_ERR_BAD_PARAM;
    }

#if PMIX_ENABLE_DEBUG
    pmix_bfrops_globals.default_type = PMIX_BFROP_BUFFER_FULLY_DESC;
#else
    pmix_bfrops_globals.default_type = PMIX_BFROP_BUFFER_NON_DESC;
#endif
    pmix_mca_base_var_register("pmix", "bfrops", "base", "default_type", "Default type for buffers",
                               PMIX_MCA_BASE_VAR_TYPE_INT,
                               &pmix_bfrops_globals.default_type);
    return PMIX_SUCCESS;
}

static pmix_status_t pmix_bfrop_close(void)
{
    if (!pmix_bfrops_globals.initialized) {
        return PMIX_SUCCESS;
    }
    pmix_bfrops_globals.initialized = false;
    pmix_bfrops_globals.selected = false;

    /* the components will cleanup when closed */
    PMIX_LIST_DESTRUCT(&pmix_bfrops_globals.actives);

    return pmix_mca_base_framework_components_close(&pmix_bfrops_base_framework, NULL);
}

static pmix_status_t pmix_bfrop_open(pmix_mca_base_open_flag_t flags)
{
    pmix_status_t rc;

    /* initialize globals */
    pmix_bfrops_globals.initialized = true;
    PMIX_CONSTRUCT(&pmix_bfrops_globals.actives, pmix_list_t);

    /* Open up all available components */
    rc = pmix_mca_base_framework_components_open(&pmix_bfrops_base_framework, flags);
    pmix_bfrops_base_output = pmix_bfrops_base_framework.framework_output;
    return rc;
}

PMIX_MCA_BASE_VERSIONED_FRAMEWORK_DECLARE(pmix, bfrops, "PMIx Buffer Operations", pmix_bfrop_register,
                                pmix_bfrop_open, pmix_bfrop_close,
                                pmix_mca_bfrops_base_static_components,
                                PMIX_MCA_BASE_FRAMEWORK_FLAG_DEFAULT);

static void moddes(pmix_bfrops_base_active_module_t *p)
{
    if (NULL != p->module->finalize) {
        p->module->finalize();
    }
}
PMIX_CLASS_INSTANCE(pmix_bfrops_base_active_module_t, pmix_list_item_t, NULL, moddes);

/**
 * Object constructors, destructors, and instantiations
 */
/** Value **/
static void pmix_buffer_construct(pmix_buffer_t *buffer)
{
    /** set the buffer type  to UNDEF so the first pack operation
     * can correctly set it */
    buffer->type = PMIX_BFROP_BUFFER_UNDEF;

    /* Make everything NULL to begin with */
    buffer->base_ptr = buffer->pack_ptr = buffer->unpack_ptr = NULL;
    buffer->bytes_allocated = buffer->bytes_used = 0;
    buffer->fds = NULL;
    buffer->fdrefs = NULL;
    buffer->nfds = 0;
}

static void pmix_buffer_destruct(pmix_buffer_t *buffer)
{
    if (NULL != buffer->base_ptr) {
        free(buffer->base_ptr);
    }
    pmix_bfrops_base_buffer_close_fds(buffer);
}

PMIX_CLASS_INSTANCE(pmix_buffer_t, pmix_object_t, pmix_buffer_construct, pmix_buffer_destruct);

static void pmix_bfrop_type_info_construct(pmix_bfrop_type_info_t *obj)
{
    obj->odti_type = PMIX_UNDEF;
    obj->odti_name = NULL;
    obj->odti_pack_fn = NULL;
    obj->odti_unpack_fn = NULL;
    obj->odti_copy_fn = NULL;
    obj->odti_print_fn = NULL;
}

static void pmix_bfrop_type_info_destruct(pmix_bfrop_type_info_t *obj)
{
    if (NULL != obj->odti_name) {
        free(obj->odti_name);
    }
}

PMIX_CLASS_INSTANCE(pmix_bfrop_type_info_t, pmix_object_t, pmix_bfrop_type_info_construct,
                    pmix_bfrop_type_info_destruct);

static void kvcon(pmix_kval_t *k)
{
    k->key = NULL;
    k->value = NULL;
}
static void kvdes(pmix_kval_t *k)
{
    pmix_tma_t *const tma = pmix_obj_get_tma(&k->super.super);

    if (NULL != k->key) {
        pmix_tma_free(tma, k->key);
    }
    if (NULL != k->value) {
        pmix_bfrops_base_tma_value_destruct(k->value, tma);
        pmix_tma_free(tma, k->value);
        k->value = NULL;
    }
}
PMIX_CLASS_INSTANCE(pmix_kval_t, pmix_list_item_t, kvcon, kvdes);
