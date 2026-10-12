/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2013      Los Alamos National Security, LLC. All rights
 *                         reserved.
 * Copyright (c) 2016-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2022 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include <stdio.h>
#include <string.h>

#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_list.h"
#include "src/include/pmix_globals.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/base/pmix_mca_base_vari.h"
#include "src/mca/mca.h"
#include "src/util/pmix_keyval_parse.h"

static void save_value(const char *file, int lineno,
                       const char *name, const char *value);

static char *file_being_read;
static pmix_list_t *_param_list;
/* An index of _param_list by name. A name seen again replaces the value
 * it already has, and finding it by walking the list made a parse
 * quadratic in the number of names. */
static pmix_hash_table_t param_index;
static bool param_indexed = false;

/* index what the list already holds - the caller may parse several
 * files into one list. Without an index, save_value walks the list */
static void index_setup(void)
{
    pmix_mca_base_var_file_value_t *fv;

    PMIX_CONSTRUCT(&param_index, pmix_hash_table_t);
    param_indexed = (PMIX_SUCCESS == pmix_hash_table_init(&param_index, 64));
    if (NULL == _param_list) {
        return;
    }
    PMIX_LIST_FOREACH (fv, _param_list, pmix_mca_base_var_file_value_t) {
        if (!param_indexed) {
            break;
        }
        if (PMIX_SUCCESS != pmix_hash_table_set_value_ptr(&param_index, fv->mbvfv_var,
                                                          strlen(fv->mbvfv_var), fv)) {
            param_indexed = false;
        }
    }
}

static void index_done(void)
{
    PMIX_DESTRUCT(&param_index);
    param_indexed = false;
}

int pmix_mca_base_parse_paramfile(const char *paramfile, pmix_list_t *list)
{
    int rc;

    file_being_read = (char *) paramfile;
    _param_list = list;

    index_setup();
    rc = pmix_util_keyval_parse(paramfile, save_value);
    index_done();
    return rc;
}

int pmix_mca_base_parse_paramfile_stream(FILE *fp, const char *paramfile, size_t maxbytes,
                                         pmix_list_t *list)
{
    int rc;

    file_being_read = (char *) paramfile;
    _param_list = list;

    index_setup();
    rc = pmix_util_keyval_parse_stream(fp, paramfile, maxbytes, save_value);
    index_done();
    return rc;
}

int pmix_mca_base_internal_env_store(void)
{
    int rc;

    index_setup();
    rc = pmix_util_keyval_save_internal_envars(save_value);
    index_done();
    return rc;
}

static void save_value(const char *file, int lineno,
                       const char *name, const char *value)
{
    pmix_mca_base_var_file_value_t *fv = NULL;
    void *ptr;
    PMIX_HIDE_UNUSED_PARAMS(file, lineno);

    if (NULL == _param_list) {
        return;
    }

    /* If we already have a param of this name, just replace the
       value. */
    if (param_indexed) {
        if (PMIX_SUCCESS == pmix_hash_table_get_value_ptr(&param_index, name,
                                                          strlen(name), &ptr)) {
            fv = (pmix_mca_base_var_file_value_t *) ptr;
        }
    } else {
        PMIX_LIST_FOREACH (fv, _param_list, pmix_mca_base_var_file_value_t) {
            if (0 == strcmp(name, fv->mbvfv_var)) {
                break;
            }
        }
        if (pmix_list_get_end(_param_list) == &fv->super) {
            fv = NULL;
        }
    }

    if (NULL != fv) {
        if (NULL != fv->mbvfv_value) {
            free(fv->mbvfv_value);
        }
    } else {
        /* We didn't already have the param, so append it to the list */
        fv = PMIX_NEW(pmix_mca_base_var_file_value_t);
        if (NULL == fv) {
            return;
        }

        fv->mbvfv_var = strdup(name);
        pmix_list_append(_param_list, &fv->super);
        /* a name the index could not take is found by walking the list
         * from now on */
        if (param_indexed && (NULL == fv->mbvfv_var ||
            PMIX_SUCCESS != pmix_hash_table_set_value_ptr(&param_index, fv->mbvfv_var,
                                                          strlen(fv->mbvfv_var), fv))) {
            param_indexed = false;
        }
    }

    fv->mbvfv_value = value ? strdup(value) : NULL;
    fv->mbvfv_file = file_being_read;
    fv->mbvfv_lineno = pmix_util_keyval_parse_lineno;
}
