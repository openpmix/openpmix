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
 * Copyright (c) 2015-2016 Los Alamos National Security, LLC. All rights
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

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "pmix_common.h"
#include "src/util/keyval/keyval_lex.h"
#include "src/util/pmix_keyval_parse.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_string_copy.h"
#include "src/threads/pmix_threads.h"

int pmix_util_keyval_parse_lineno = 0;

static char *key_buffer = NULL;
static size_t key_buffer_len = 0;
static pmix_mutex_t keyval_mutex;

static int parse_line(const char *filename, pmix_keyval_parse_fn_t callback);
static int parse_line_new(const char *filename, int first_val,
                          pmix_keyval_parse_fn_t callback);
static void parse_error(int num, const char *filename);

static char *env_str = NULL;
#define PMIX_KEYVAL_ENV_STR_INIT 1024
static size_t envsize = PMIX_KEYVAL_ENV_STR_INIT;
/* strlen(env_str), kept so an append need not measure the string */
static size_t envlen = 0;
/* false while parsing a stream - a file read for someone else, whose
 * -x directives do not belong in this process's list */
static bool collect_env = true;

void pmix_util_keyval_parse_finalize(void)
{
    free(key_buffer);
    key_buffer = NULL;
    key_buffer_len = 0;
    free(env_str);
    env_str = NULL;
    envsize = PMIX_KEYVAL_ENV_STR_INIT;
    envlen = 0;

    PMIX_DESTRUCT(&keyval_mutex);
}

int pmix_util_keyval_parse_init(void)
{
    PMIX_CONSTRUCT(&keyval_mutex, pmix_mutex_t);

    return PMIX_SUCCESS;
}

/* run the scanner over the input it has been given. Called with
 * keyval_mutex held */
static void scan(const char *filename, pmix_keyval_parse_fn_t callback)
{
    int val;

    while (!pmix_util_keyval_parse_done) {
        val = pmix_util_keyval_yylex();
        switch (val) {
            case PMIX_UTIL_KEYVAL_PARSE_DONE:
                /* This will also set pmix_util_keyval_parse_done to true, so just
                 break here */
                break;

            case PMIX_UTIL_KEYVAL_PARSE_NEWLINE:
                /* blank line!  ignore it */
                break;

            case PMIX_UTIL_KEYVAL_PARSE_SINGLE_WORD:
                parse_line(filename, callback);
                break;

            case PMIX_UTIL_KEYVAL_PARSE_MCAVAR:
            case PMIX_UTIL_KEYVAL_PARSE_ENVVAR:
            case PMIX_UTIL_KEYVAL_PARSE_ENVEQL:
                parse_line_new(filename, val, callback);
                break;

            default:
                /* anything else is an error */
                parse_error(1, filename);
                break;
        }
    }
    pmix_util_keyval_yylex_destroy();
}

/* read fp to its end. Called with keyval_mutex held */
static void parse_stream(FILE *fp, const char *filename, pmix_keyval_parse_fn_t callback)
{
    pmix_util_keyval_yyin = fp;
    pmix_util_keyval_parse_done = false;
    pmix_util_keyval_yynewlines = 1;
    pmix_util_keyval_init_buffer(pmix_util_keyval_yyin);
    scan(filename, callback);
}

/* Read all of fp into memory, as long as that is no more than maxbytes:
 * the scanner reads ahead in blocks and keeps a token whole however long
 * it is, so the bound is applied here, to what is read, before it sees
 * any of it. */
static int read_bounded(FILE *fp, size_t maxbytes, char **bytes, size_t *len)
{
    char *buf = NULL, *tmp;
    size_t used = 0, size = 0, want, got;
    /* room for one byte past the limit - enough to see a stream is over it */
    size_t cap = (SIZE_MAX == maxbytes) ? SIZE_MAX : maxbytes + 1;

    *bytes = NULL;
    *len = 0;
    for (;;) {
        if (used == size) {
            if (cap == size) {
                /* read a byte past the limit */
                free(buf);
                return PMIX_ERR_BAD_PARAM;
            }
            if (0 == size) {
                size = 4096;
            } else if (size > SIZE_MAX / 2) {
                size = cap;
            } else {
                size *= 2;
            }
            if (size > cap) {
                size = cap;
            }
            tmp = (char *) realloc(buf, size);
            if (NULL == tmp) {
                free(buf);
                return PMIX_ERR_OUT_OF_RESOURCE;
            }
            buf = tmp;
        }
        want = size - used;
        got = fread(buf + used, 1, want, fp);
        used += got;
        if (got < want) {
            if (ferror(fp)) {
                free(buf);
                return PMIX_ERROR;
            }
            /* end of the stream */
            break;
        }
    }
    if (used > maxbytes) {
        free(buf);
        return PMIX_ERR_BAD_PARAM;
    }
    *bytes = buf;
    *len = used;
    return PMIX_SUCCESS;
}

int pmix_util_keyval_parse_stream(FILE *fp, const char *filename, size_t maxbytes,
                                  pmix_keyval_parse_fn_t callback)
{
    char *bytes = NULL;
    size_t len = 0;
    int rc;

    if (NULL == fp || NULL == filename) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (0 < maxbytes) {
        rc = read_bounded(fp, maxbytes, &bytes, &len);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    pmix_mutex_lock(&keyval_mutex);
    collect_env = false;
    if (0 == maxbytes) {
        parse_stream(fp, filename, callback);
    } else if (0 < len) {
        pmix_util_keyval_parse_done = false;
        pmix_util_keyval_yynewlines = 1;
        if (0 == pmix_util_keyval_init_buffer_bytes(bytes, len)) {
            scan(filename, callback);
        }
    }
    collect_env = true;
    pmix_mutex_unlock(&keyval_mutex);

    free(bytes);
    return PMIX_SUCCESS;
}

int pmix_util_keyval_parse(const char *filename, pmix_keyval_parse_fn_t callback)
{
    FILE *fp;
    int ret = PMIX_SUCCESS;

    pmix_mutex_lock(&keyval_mutex);

    /* Open the pmix */
    fp = fopen(filename, "r");
    if (NULL == fp) {
        ret = PMIX_ERR_NOT_FOUND;
        goto cleanup;
    }

    /* A process running as root takes its settings only from a file root
     * controls: one owned by root that no group or other user can write.
     * Anything else is passed over, as a file that is not there would be,
     * but said so. */
    if (0 == geteuid()) {
        struct stat st;

        if (0 != fstat(fileno(fp), &st) || 0 != st.st_uid ||
            0 != (st.st_mode & (S_IWGRP | S_IWOTH))) {
            pmix_output(0, "keyval parser: ignoring file %s: running as root, and it is not "
                           "a file only root can write", filename);
            fclose(fp);
            ret = PMIX_ERR_NOT_FOUND;
            goto cleanup;
        }
    }

    parse_stream(fp, filename, callback);
    fclose(fp);

cleanup:
    pmix_mutex_unlock(&keyval_mutex);
    return ret;
}

static int parse_line(const char *filename, pmix_keyval_parse_fn_t callback)
{
    int val;

    pmix_util_keyval_parse_lineno = pmix_util_keyval_yylineno;

    /* Save the name name */
    if (key_buffer_len < strlen(pmix_util_keyval_yytext) + 1) {
        char *tmp;
        key_buffer_len = strlen(pmix_util_keyval_yytext) + 1;
        tmp = (char *) realloc(key_buffer, key_buffer_len);
        if (NULL == tmp) {
            free(key_buffer);
            key_buffer_len = 0;
            key_buffer = NULL;
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        key_buffer = tmp;
    }

    pmix_string_copy(key_buffer, pmix_util_keyval_yytext, key_buffer_len);

    /* The first thing we have to see is an "=" */

    val = pmix_util_keyval_yylex();
    if (pmix_util_keyval_parse_done || PMIX_UTIL_KEYVAL_PARSE_EQUAL != val) {
        parse_error(2, filename);
        return PMIX_ERROR;
    }

    /* Next we get the value */

    val = pmix_util_keyval_yylex();
    if (PMIX_UTIL_KEYVAL_PARSE_SINGLE_WORD == val || PMIX_UTIL_KEYVAL_PARSE_VALUE == val) {
        callback(filename, 0, key_buffer, pmix_util_keyval_yytext);

        /* Now we need to see the newline */

        val = pmix_util_keyval_yylex();
        if (PMIX_UTIL_KEYVAL_PARSE_NEWLINE == val || PMIX_UTIL_KEYVAL_PARSE_DONE == val) {
            return PMIX_SUCCESS;
        }
    }

    /* Did we get an EOL or EOF? */

    else if (PMIX_UTIL_KEYVAL_PARSE_DONE == val || PMIX_UTIL_KEYVAL_PARSE_NEWLINE == val) {
        callback(filename, 0, key_buffer, NULL);
        return PMIX_SUCCESS;
    }

    /* Nope -- we got something unexpected.  Bonk! */
    parse_error(3, filename);
    return PMIX_ERROR;
}

static void parse_error(int num, const char *filename)
{
    /* JMS need better error/warning message here */
    pmix_output(0, "keyval parser: error %d reading file %s at line %d:\n  %s\n", num, filename,
                pmix_util_keyval_yynewlines, pmix_util_keyval_yytext);
}

static void trim_name(char *buffer, const char *prefix, const char *suffix)
{
    char *pchr, *echr;
    size_t buffer_len;

    if (NULL == buffer) {
        return;
    }

    buffer_len = strlen(buffer);

    pchr = buffer;
    if (NULL != prefix) {
        size_t prefix_len = strlen(prefix);

        if (0 == strncmp(buffer, prefix, prefix_len)) {
            pchr += prefix_len;
        }
    }

    /* trim spaces at the beginning (cast to unsigned char: passing a
     * possibly-negative char to isspace() is undefined behavior) */
    while (isspace((unsigned char) *pchr)) {
        pchr++;
    }

    /* trim spaces at the end */
    echr = buffer + buffer_len;
    while (echr > buffer && isspace((unsigned char) *(echr - 1))) {
        echr--;
    }
    echr[0] = '\0';

    if (NULL != suffix && (uintptr_t)(echr - buffer) > strlen(suffix)) {
        size_t suffix_len = strlen(suffix);

        echr -= suffix_len;

        if (0 == strncmp(echr, suffix, strlen(suffix))) {
            /* bound the back-scan at buffer[0] so a value that is all
             * whitespace up to the suffix cannot step before the buffer */
            do {
                echr--;
            } while (echr > buffer && isspace((unsigned char) *echr));
            echr[1] = '\0';
        }
    }

    if (buffer != pchr) {
        /* move the trimmed string to the beginning of the buffer */
        memmove(buffer, pchr, strlen(pchr) + 1);
    }
}

static int save_param_name(void)
{
    if (key_buffer_len < strlen(pmix_util_keyval_yytext) + 1) {
        char *tmp;
        key_buffer_len = strlen(pmix_util_keyval_yytext) + 1;
        tmp = (char *) realloc(key_buffer, key_buffer_len);
        if (NULL == tmp) {
            free(key_buffer);
            key_buffer_len = 0;
            key_buffer = NULL;
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        key_buffer = tmp;
    }

    pmix_string_copy(key_buffer, pmix_util_keyval_yytext, key_buffer_len);

    return PMIX_SUCCESS;
}

static int add_to_env_str(char *var, char *val)
{
    size_t varsz, valsz = 0, sz, new_envsize;
    char *tmp, *p;

    if (NULL == var) {
        return PMIX_ERR_BAD_PARAM;
    }

    varsz = strlen(var);
    if (NULL != val) {
        /* account for '=' */
        valsz = strlen(val) + 1;
    }
    /* what is there, a ';' if anything is, the new entry and a NUL */
    sz = envlen + ((0 < envlen) ? 1 : 0) + varsz + valsz + 1;

    /* make sure we have sufficient space */
    new_envsize = envsize;
    while (new_envsize < sz) {
        new_envsize *= 2;
    }

    if (NULL == env_str) {
        env_str = (char *) malloc(new_envsize);
        if (NULL == env_str) {
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        envlen = 0;
    } else if (new_envsize > envsize) {
        tmp = (char *) realloc(env_str, new_envsize);
        if (NULL == tmp) {
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        env_str = tmp;
    }
    envsize = new_envsize;

    /* append at the end we know rather than searching for it */
    p = env_str + envlen;
    if (0 < envlen) {
        *p++ = ';';
    }
    memcpy(p, var, varsz);
    p += varsz;
    if (NULL != val) {
        *p++ = '=';
        memcpy(p, val, valsz - 1);
        p += valsz - 1;
    }
    *p = '\0';
    envlen = (size_t) (p - env_str);

    return PMIX_SUCCESS;
}

static int parse_line_new(const char *filename, int first_val,
                          pmix_keyval_parse_fn_t callback)
{
    int val;
    char *tmp;
    int rc;

    val = first_val;
    while (PMIX_UTIL_KEYVAL_PARSE_NEWLINE != val && PMIX_UTIL_KEYVAL_PARSE_DONE != val) {
        rc = save_param_name();
        if (PMIX_SUCCESS != rc) {
            return rc;
        }

        if (PMIX_UTIL_KEYVAL_PARSE_MCAVAR == val) {
            trim_name(key_buffer, "-mca", NULL);
            trim_name(key_buffer, "--mca", NULL);

            val = pmix_util_keyval_yylex();
            if (PMIX_UTIL_KEYVAL_PARSE_VALUE == val) {
                if (NULL != pmix_util_keyval_yytext) {
                    tmp = strdup(pmix_util_keyval_yytext);
                    if ('\'' == tmp[0] || '\"' == tmp[0]) {
                        trim_name(tmp, "\'", "\'");
                        trim_name(tmp, "\"", "\"");
                    }
                    callback(filename, 0, key_buffer, tmp);
                    free(tmp);
                }
            } else {
                parse_error(4, filename);
                return PMIX_ERROR;
            }
        } else if (PMIX_UTIL_KEYVAL_PARSE_ENVEQL == val) {
            trim_name(key_buffer, "-x", "=");
            trim_name(key_buffer, "--x", NULL);

            val = pmix_util_keyval_yylex();
            if (PMIX_UTIL_KEYVAL_PARSE_VALUE == val) {
                /* the -x directives are not delivered as they are read:
                 * they pile up in one string that is handed over by
                 * pmix_util_keyval_save_internal_envars(). A stream is a
                 * file read for someone else, and its directives are not
                 * ours */
                if (collect_env) {
                    add_to_env_str(key_buffer, pmix_util_keyval_yytext);
                }
            } else {
                parse_error(5, filename);
                return PMIX_ERROR;
            }
        } else if (PMIX_UTIL_KEYVAL_PARSE_ENVVAR == val) {
            trim_name(key_buffer, "-x", "=");
            trim_name(key_buffer, "--x", NULL);
            if (collect_env) {
                add_to_env_str(key_buffer, NULL);
            }
        } else {
            /* we got something unexpected.  Bonk! */
            parse_error(6, filename);
            return PMIX_ERROR;
        }

        val = pmix_util_keyval_yylex();
    }

    return PMIX_SUCCESS;
}

int pmix_util_keyval_save_internal_envars(pmix_keyval_parse_fn_t callback)
{
    if (NULL != env_str && 0 < envlen) {
        callback(NULL, 0, "mca_base_env_list_internal", env_str);
        free(env_str);
        env_str = NULL;
        envlen = 0;
    }
    return PMIX_SUCCESS;
}
