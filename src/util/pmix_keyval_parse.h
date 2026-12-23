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
 * pair.  Both key and value point into the parser's own line buffer.
 * They must not be free()ed, and their contents are overwritten as soon
 * as the next line is read - so a callback that needs to keep either one
 * must copy it.  The \c file and \c lineno
 * parameters identify where the pair came from, and \c cbdata is the
 * opaque pointer the caller handed to the parser - the callback must
 * take its context from these parameters rather than from any state
 * shared with the caller.
 */
typedef void (*pmix_keyval_parse_fn_t)(const char *file, int lineno,
                                       const char *name,
                                       const char *value,
                                       void *cbdata);

/**
 * Parse \c filename, made up of key = value pairs.
 *
 * Parse \c filename, made up of key = value pairs.  For each line
 * that appears to contain a key = value pair, \c callback will be
 * called exactly once, with \c cbdata passed through untouched.  In a
 * multithreaded context, calls to pmix_util_keyval_parse() will
 * serialize multiple calls.
 *
 * The callback runs with that serializing lock held, so it must not
 * call back into any function declared here - the lock is not
 * recursive and doing so deadlocks the caller against itself.
 *
 * @return PMIX_SUCCESS if the file was read to the end.  A malformed
 *         line does not change this: it is reported on stderr, is
 *         skipped, and parsing continues, because a typo in an
 *         optional parameter file has never been allowed to abort
 *         startup.
 * @return PMIX_ERR_NOT_FOUND if the file could not be opened.  This is
 *         the ordinary answer for the default parameter files, most of
 *         which do not exist; a file that is present but unreadable is
 *         reported on stderr before answering the same way.
 * @return PMIX_ERR_OUT_OF_RESOURCE if the parse ran out of memory, in
 *         which case the remainder of the file was not read.
 */
PMIX_EXPORT int pmix_util_keyval_parse(const char *filename, pmix_keyval_parse_fn_t callback,
                                       void *cbdata);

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
 * @param maxbytes Most bytes to read, 0 for no limit. A larger stream
 *                 ends the parse with PMIX_ERR_BAD_PARAM, after the
 *                 callback has seen some of it - a caller that wants all
 *                 or nothing discards what it collected.
 *
 * @return PMIX_SUCCESS, PMIX_ERR_BAD_PARAM for a stream past maxbytes,
 *         or PMIX_ERR_OUT_OF_RESOURCE as for pmix_util_keyval_parse().
 */
PMIX_EXPORT int pmix_util_keyval_parse_stream(FILE *fp, const char *filename,
                                              size_t maxbytes,
                                              pmix_keyval_parse_fn_t callback,
                                              void *cbdata);

/**
 * Whether a directory may be searched for components, by the rule a
 * parameter file is held to: only root, the user we run as, those who
 * could have changed the library we run and - unless we are root - our own
 * groups may be able to write it, or the directory holding it.
 *
 * @return NULL if it may, or if there is no such directory; else what is
 *         wrong with it, for a message.
 */
PMIX_EXPORT const char *pmix_util_plugin_dir_unsound(const char *dir);

/**
 * Ready this file's process-global state (the serializing lock).
 * Must be called before the first pmix_util_keyval_parse(); paired
 * with pmix_util_keyval_parse_finalize(), which releases the lock and
 * the accumulated "-x" directives, and may be called again afterwards.
 */
PMIX_EXPORT int pmix_util_keyval_parse_init(void);

PMIX_EXPORT void pmix_util_keyval_parse_finalize(void);

/**
 * Hand off the environment variables named by the "-x" directives of
 * every file parsed so far.
 *
 * The parser accumulates them into one ';'-separated string rather
 * than reporting each as it is seen.  This delivers that string to
 * \c callback as a single pair under the name
 * "mca_base_env_list_internal", then releases it - so a second call
 * with no intervening parse delivers nothing.  It is a no-op, and
 * still PMIX_SUCCESS, when no "-x" directive has been seen.
 */
PMIX_EXPORT int pmix_util_keyval_save_internal_envars(pmix_keyval_parse_fn_t callback,
                                                      void *cbdata);

END_C_DECLS

#endif
