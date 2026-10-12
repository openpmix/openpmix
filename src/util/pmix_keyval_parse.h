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
 * Copyright (c) 2016-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2022 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/** @file */

#ifndef PMIX_UTIL_KEYVAL_PARSE_H
#define PMIX_UTIL_KEYVAL_PARSE_H

#include "src/include/pmix_config.h"

#include <stdio.h>

BEGIN_C_DECLS

PMIX_EXPORT extern int pmix_util_keyval_parse_lineno;

/**
 * Callback triggered for each key = value pair
 *
 * Callback triggered from pmix_util_keyval_parse for each key = value
 * pair.  Both key and value will be pointers into static buffers.
 * The buffers must not be free()ed and contents may be overwritten
 * immediately after the callback returns.
 */
typedef void (*pmix_keyval_parse_fn_t)(const char *file, int lineno,
                                       const char *name,
                                       const char *value);

/**
 * Parse \c filename, made up of key = value pairs.
 *
 * Parse \c filename, made up of key = value pairs.  For each line
 * that appears to contain a key = value pair, \c callback will be
 * called exactly once.  In a multithreaded context, calls to
 * pmix_util_keyval_parse() will serialize multiple calls.
 */
PMIX_EXPORT int pmix_util_keyval_parse(const char *filename, pmix_keyval_parse_fn_t callback);

/**
 * Parse a file the caller has already opened, as pmix_util_keyval_parse()
 * parses a named one. This is for a caller that checks what it opened
 * (with fstat) before reading it: parsing by name would open the path
 * again, and could find something else there - and for one reading a
 * file on someone else's behalf. So a "-x" directive in the stream is
 * passed over: it is not added to this process's environment list (see
 * pmix_util_keyval_save_internal_envars()).
 *
 * @param fp       Stream to read. It is not closed.
 * @param filename Name to report in messages and hand to the callback.
 * @param maxbytes Most bytes to read, 0 for no limit. A stream holding
 *                 more is not parsed at all: the callback is not called
 *                 and PMIX_ERR_BAD_PARAM comes back.
 *
 * @return PMIX_SUCCESS, PMIX_ERR_BAD_PARAM for a stream past maxbytes,
 *         PMIX_ERR_OUT_OF_RESOURCE if it could not be held in memory, or
 *         PMIX_ERROR if reading it failed.
 */
PMIX_EXPORT int pmix_util_keyval_parse_stream(FILE *fp, const char *filename, size_t maxbytes,
                                              pmix_keyval_parse_fn_t callback);

PMIX_EXPORT int pmix_util_keyval_parse_init(void);

PMIX_EXPORT void pmix_util_keyval_parse_finalize(void);

PMIX_EXPORT int pmix_util_keyval_save_internal_envars(pmix_keyval_parse_fn_t callback);

END_C_DECLS

#endif
