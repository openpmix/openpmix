/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2008 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2006 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2006 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007-2008 Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include "pmix_common.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef HAVE_SYSLOG_H
#    include <syslog.h>
#endif
#include <fcntl.h>
#include <sys/stat.h>
#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_PARAM_H
#    include <sys/param.h>
#endif

#include "src/util/pmix_error.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_runas.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_printf.h"

/*
 * Private data
 */
static int verbose_stream = -1;
static pmix_output_stream_t verbose;
static char *output_dir = NULL;
static char *output_prefix = NULL;

/*
 * Internal data structures and helpers for the generalized output
 * stream mechanism.
 */
/*
 * Private functions
 */
static void construct(pmix_object_t *stream);
static void destruct(pmix_object_t *stream);
static int do_open(int output_id, pmix_output_stream_t *lds);
static int open_file(int i);
static void free_descriptor(int output_id);
static int make_string(char **out, char **no_newline_string, pmix_output_desc_t *ldi, const char *format,
                       va_list arglist);
static int output(int output_id, const char *format, va_list arglist);

/* HAVE_SYSLOG is not a macro anything in this tree defines - configure
 * probes for the *header*, and never for the function - so keying the
 * syslog support off it left every syslog path in the library dead in
 * every build ever shipped. syslog.h is what the include above is
 * guarded on, and POSIX ships openlog/syslog/closelog with it, so that
 * is the honest test. */
#if defined(HAVE_SYSLOG_H)
#    define USE_SYSLOG 1
#else
#    define USE_SYSLOG 0
#endif

/* global state */
bool pmix_output_redirected_to_syslog = false;
int pmix_output_redirected_syslog_pri = 0;
pmix_output_desc_t pmix_output_info[PMIX_OUTPUT_MAX_STREAMS];
/*
 * Local state
 */
static bool initialized = false;
static int default_stderr_fd = -1;

#if USE_SYSLOG
static bool syslog_opened = false;
#endif
static char *redirect_syslog_ident = NULL;

PMIX_CLASS_INSTANCE(pmix_output_stream_t, pmix_object_t, construct, destruct);

/*
 * Setup the output stream infrastructure
 */
bool pmix_output_init(void)
{
    int i;
    char hostname[PMIX_MAXHOSTNAMELEN] = {0};
    char *str;

    if (initialized) {
        return true;
    }

    str = getenv("PMIX_OUTPUT_STDERR_FD");
    if (NULL != str) {
        default_stderr_fd = atoi(str);
    }
    str = getenv("PMIX_OUTPUT_REDIRECT");
    if (NULL != str) {
        if (0 == strcasecmp(str, "syslog")) {
            pmix_output_redirected_to_syslog = true;
        }
    }
    str = getenv("PMIX_OUTPUT_SYSLOG_PRI");
#ifdef HAVE_SYSLOG_H
    if (NULL != str) {
        if (0 == strcasecmp(str, "info")) {
            pmix_output_redirected_syslog_pri = LOG_INFO;
        } else if (0 == strcasecmp(str, "error")) {
            pmix_output_redirected_syslog_pri = LOG_ERR;
        } else if (0 == strcasecmp(str, "warn")) {
            pmix_output_redirected_syslog_pri = LOG_WARNING;
        } else {
            pmix_output_redirected_syslog_pri = LOG_ERR;
        }
    } else {
        pmix_output_redirected_syslog_pri = LOG_ERR;
    }
#endif

    str = getenv("PMIX_OUTPUT_SYSLOG_IDENT");
    if (NULL != str) {
        redirect_syslog_ident = strdup(str);
    }

    PMIX_CONSTRUCT(&verbose, pmix_output_stream_t);
    if (pmix_output_redirected_to_syslog) {
        verbose.lds_want_syslog = true;
        verbose.lds_syslog_priority = pmix_output_redirected_syslog_pri;
        if (NULL != redirect_syslog_ident) {
            verbose.lds_syslog_ident = strdup(redirect_syslog_ident);
        }
        verbose.lds_want_stderr = false;
        verbose.lds_want_stdout = false;
    } else {
        verbose.lds_want_stderr = true;
    }
    gethostname(hostname, sizeof(hostname) - 1);
    hostname[sizeof(hostname) - 1] = '\0';
    if (0 > pmix_asprintf(&verbose.lds_prefix, "[%s:%05d] ", hostname, getpid())) {
        goto failed;
    }

    for (i = 0; i < PMIX_OUTPUT_MAX_STREAMS; ++i) {
        pmix_output_info[i].ldi_used = false;
        pmix_output_info[i].ldi_enabled = false;

        pmix_output_info[i].ldi_syslog = pmix_output_redirected_to_syslog;
        pmix_output_info[i].ldi_file = false;
        pmix_output_info[i].ldi_file_suffix = NULL;
        pmix_output_info[i].ldi_file_want_append = false;
        pmix_output_info[i].ldi_fd = -1;
        pmix_output_info[i].ldi_file_num_lines_lost = 0;
    }

    /* Set some defaults */

    if (0 > pmix_asprintf(&output_prefix, "pmix-output-pid%d-", getpid())) {
        goto failed;
    }
    output_dir = strdup(pmix_tmp_directory());

    initialized = true;

    /* Open the default verbose stream */
    verbose_stream = pmix_output_open(&verbose);
    return true;

failed:
    /* leave nothing behind: every entry point in here re-enters this
     * function while "initialized" is false, so state kept across a
     * failed attempt is leaked once per call, not once */
    free(verbose.lds_prefix);
    verbose.lds_prefix = NULL;
    free(verbose.lds_syslog_ident);
    verbose.lds_syslog_ident = NULL;
    PMIX_DESTRUCT(&verbose);
    free(redirect_syslog_ident);
    redirect_syslog_ident = NULL;
    free(output_prefix);
    output_prefix = NULL;
    return false;
}

/*
 * Open a stream
 */
int pmix_output_open(pmix_output_stream_t *lds)
{
    return do_open(-1, lds);
}

/*
 * Reset the parameters on a stream
 */
int pmix_output_reopen(int output_id, pmix_output_stream_t *lds)
{
    return do_open(output_id, lds);
}

/*
 * Enable and disable output streams
 */
bool pmix_output_switch(int output_id, bool enable)
{
    bool ret = false;

    /* Setup */

    if (!initialized && !pmix_output_init()) {
        return false;
    }

    if (output_id >= 0 && output_id < PMIX_OUTPUT_MAX_STREAMS) {
        ret = pmix_output_info[output_id].ldi_enabled;
        pmix_output_info[output_id].ldi_enabled = enable;
    }

    return ret;
}

/*
 * Reopen all the streams; used during checkpoint/restart.
 */
void pmix_output_reopen_all(void)
{
    char *str;
    char hostname[PMIX_MAXHOSTNAMELEN] = {0};

    str = getenv("PMIX_OUTPUT_STDERR_FD");
    if (NULL != str) {
        default_stderr_fd = atoi(str);
    } else {
        default_stderr_fd = -1;
    }

    gethostname(hostname, sizeof(hostname) - 1);
    hostname[sizeof(hostname) - 1] = '\0';
    if (NULL != verbose.lds_prefix) {
        free(verbose.lds_prefix);
        verbose.lds_prefix = NULL;
    }
    if (0 > pmix_asprintf(&verbose.lds_prefix, "[%s:%05d] ", hostname, getpid())) {
        return;
    }

    /* the descriptor holds its own copy of the prefix, made when the
     * stream was opened, so rebuilding the template alone left the
     * default verbose stream still announcing the pid of the process we
     * were before the restart */
    if (0 <= verbose_stream && verbose_stream < PMIX_OUTPUT_MAX_STREAMS
        && pmix_output_info[verbose_stream].ldi_used) {
        str = strdup(verbose.lds_prefix);
        if (NULL != str) {
            free(pmix_output_info[verbose_stream].ldi_prefix);
            pmix_output_info[verbose_stream].ldi_prefix = str;
            pmix_output_info[verbose_stream].ldi_prefix_len = (int) strlen(str);
        }
    }
}

/*
 * Close a stream
 */
void pmix_output_close(int output_id)
{
    int i;

    /* Setup */

    if (!initialized) {
        return;
    }

    /* If it's valid and used, free the resources associated with the
     * descriptor. Note that a stream that has been disabled with
     * pmix_output_switch() is still open - switching only discards the
     * output - so being disabled must not keep it from being closed. */

    if (output_id >= 0 && output_id < PMIX_OUTPUT_MAX_STREAMS
        && pmix_output_info[output_id].ldi_used) {
        free_descriptor(output_id);

        /* If no one has the syslog open, we should close it */

        for (i = 0; i < PMIX_OUTPUT_MAX_STREAMS; ++i) {
            if (pmix_output_info[i].ldi_used && pmix_output_info[i].ldi_syslog) {
                break;
            }
        }

#if USE_SYSLOG
        if (i >= PMIX_OUTPUT_MAX_STREAMS && syslog_opened) {
            closelog();
        }
#endif
    }
}

/*
 * Main function to send output to a stream
 */
PMIX_EXPORT void pmix_output(int output_id, const char *format, ...)
{
    /* see pmix_util_runas_child */
    if (pmix_util_runas_child) {
        return;
    }
    if (output_id >= 0 && output_id < PMIX_OUTPUT_MAX_STREAMS) {
        va_list arglist;
        va_start(arglist, format);
        output(output_id, format, arglist);
        va_end(arglist);
    }
}


/*
 * Set the verbosity level of a stream
 */
void pmix_output_set_verbosity(int output_id, int level)
{
    if (output_id >= 0 && output_id < PMIX_OUTPUT_MAX_STREAMS) {
        pmix_output_info[output_id].ldi_verbose_level = level;
    }
}

/*
 * Control where output flies will go
 */
void pmix_output_set_output_file_info(const char *dir, const char *prefix, char **olddir,
                                      char **oldprefix)
{
    /* the defaults are established by pmix_output_init(), and this is
     * documented as being callable before any stream exists - so both
     * globals can still be NULL here, and strdup() must not be handed
     * one */
    if (NULL != olddir) {
        *olddir = (NULL == output_dir) ? NULL : strdup(output_dir);
    }
    if (NULL != oldprefix) {
        *oldprefix = (NULL == output_prefix) ? NULL : strdup(output_prefix);
    }

    if (NULL != dir) {
        free(output_dir);
        output_dir = strdup(dir);
    }
    if (NULL != prefix) {
        free(output_prefix);
        output_prefix = strdup(prefix);
    }
}

void pmix_output_hexdump(int verbose_level, int output_id, void *ptr, int buflen)
{
    unsigned char *buf = (unsigned char *) ptr;
    char out_buf[1024];
    int ret = 0;
    int out_pos = 0;
    int i, j;

    if (output_id >= 0 && output_id < PMIX_OUTPUT_MAX_STREAMS
        && pmix_output_info[output_id].ldi_used
        && pmix_output_info[output_id].ldi_verbose_level >= verbose_level) {
        pmix_output_verbose(verbose_level, output_id, "dump data at %p %d bytes\n", ptr, buflen);
        for (i = 0; i < buflen; i += 16) {
            out_pos = 0;
            ret = snprintf(out_buf + out_pos, sizeof(out_buf) - out_pos, "%06x: ", i);
            if (ret < 0) {
                return;
            }
            out_pos += ret;
            for (j = 0; j < 16; j++) {
                if ((int) sizeof(out_buf) - 1 < out_pos + 2) {
                    return;
                }
                if (i + j < buflen) {
                    ret = snprintf(out_buf + out_pos, sizeof(out_buf) - out_pos, "%02x ", buf[i + j]);
                } else {
                    ret = snprintf(out_buf + out_pos, sizeof(out_buf) - out_pos, "   ");
                }
                if (ret < 0) {
                    return;
                }
                out_pos += ret;
            }
            if ((int) sizeof(out_buf) - 1 < out_pos + 1) {
                return;
            }
            ret = snprintf(out_buf + out_pos, sizeof(out_buf) - out_pos, " ");
            if (ret < 0) {
                return;
            }
            out_pos += ret;
            for (j = 0; j < 16; j++) {
                if ((int) sizeof(out_buf) - 1 < out_pos + 1) {
                    return;
                }
                if (i + j < buflen) {
                    ret = snprintf(out_buf + out_pos, sizeof(out_buf) - out_pos, "%c", isprint(buf[i + j]) ? buf[i + j] : '.');
                    if (ret < 0) {
                        return;
                    }
                    out_pos += ret;
                }
            }
            if ((int) sizeof(out_buf) - 1 < out_pos + 1) {
                return;
            }
            ret = snprintf(out_buf + out_pos, sizeof(out_buf) - out_pos, "\n");
            if (ret < 0) {
                return;
            }
            pmix_output_verbose(verbose_level, output_id, "%s", out_buf);
        }
    }
}

/*
 * Shut down the output stream system
 */
void pmix_output_finalize(void)
{
    if (initialized) {
        if (verbose_stream != -1) {
            pmix_output_close(verbose_stream);
        }
        free(verbose.lds_prefix);
        verbose.lds_prefix = NULL;
        /* the class destructor releases only lds_file_suffix - it cannot
         * touch lds_syslog_ident, since a caller is entitled to point
         * that at a string literal (src/mca/base does) - so the one we
         * allocated for our own stream is ours to release */
        free(verbose.lds_syslog_ident);
        verbose.lds_syslog_ident = NULL;
        verbose_stream = -1;

        free(redirect_syslog_ident);
        redirect_syslog_ident = NULL;

        free(output_prefix);
        output_prefix = NULL;
        free(output_dir);
        output_dir = NULL;
        PMIX_DESTRUCT(&verbose);
        initialized = false;
    }
}

/************************************************************************/

/*
 * Constructor
 */
static void construct(pmix_object_t *obj)
{
    pmix_output_stream_t *stream = (pmix_output_stream_t *) obj;

    stream->lds_verbose_level = 0;
    stream->lds_syslog_priority = 0;
    stream->lds_syslog_ident = NULL;
    stream->lds_prefix = NULL;
    stream->lds_suffix = NULL;
    stream->lds_is_debugging = false;
    stream->lds_want_syslog = false;
    stream->lds_want_stdout = false;
    stream->lds_want_stderr = false;
    stream->lds_want_file = false;
    stream->lds_want_file_append = false;
    stream->lds_file_suffix = NULL;
}
static void destruct(pmix_object_t *obj)
{
    pmix_output_stream_t *stream = (pmix_output_stream_t *) obj;

    if (NULL != stream->lds_file_suffix) {
        free(stream->lds_file_suffix);
        stream->lds_file_suffix = NULL;
    }
}

/*
 * Back-end of open() and reopen().
 */
static int do_open(int output_id, pmix_output_stream_t *lds)
{
    int i;
    bool redirect_to_file = false;
    char *str, *sfx;

    /* Setup */

    if (!initialized && !pmix_output_init()) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }

    str = getenv("PMIX_OUTPUT_REDIRECT");
    if (NULL != str && 0 == strcasecmp(str, "file")) {
        redirect_to_file = true;
    }
    sfx = getenv("PMIX_OUTPUT_SUFFIX");

    /* If output_id == -1, find an available stream, or return
     * PMIX_ERROR */

    if (-1 == output_id) {
        for (i = 0; i < PMIX_OUTPUT_MAX_STREAMS; ++i) {
            if (!pmix_output_info[i].ldi_used) {
                break;
            }
        }
        if (i >= PMIX_OUTPUT_MAX_STREAMS) {
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
    }

    /* Otherwise, we're reopening, so we need to free all previous
     * resources, close files, etc. */

    else {
        free_descriptor(output_id);
        i = output_id;
    }

    /* Special case: if we got NULL for lds, then just use the default
     * verbose */

    if (NULL == lds) {
        lds = &verbose;
    }

    /* Got a stream -- now initialize it and open relevant outputs */

    pmix_output_info[i].ldi_used = true;
    pmix_output_info[i].ldi_enabled = lds->lds_is_debugging ? (bool) PMIX_ENABLE_DEBUG : true;
    pmix_output_info[i].ldi_verbose_level = lds->lds_verbose_level;

#if USE_SYSLOG
    if (pmix_output_redirected_to_syslog) {
        pmix_output_info[i].ldi_syslog = true;
        pmix_output_info[i].ldi_syslog_priority = pmix_output_redirected_syslog_pri;
        if (NULL != redirect_syslog_ident) {
            pmix_output_info[i].ldi_syslog_ident = strdup(redirect_syslog_ident);
            openlog(redirect_syslog_ident, LOG_PID, LOG_USER);
        } else {
            pmix_output_info[i].ldi_syslog_ident = NULL;
            openlog("pmix", LOG_PID, LOG_USER);
        }
        syslog_opened = true;
    } else {
        pmix_output_info[i].ldi_syslog = lds->lds_want_syslog;
        if (lds->lds_want_syslog) {
            if (NULL != lds->lds_syslog_ident) {
                pmix_output_info[i].ldi_syslog_ident = strdup(lds->lds_syslog_ident);
                openlog(lds->lds_syslog_ident, LOG_PID, LOG_USER);
            } else {
                pmix_output_info[i].ldi_syslog_ident = NULL;
                openlog("pmix", LOG_PID, LOG_USER);
            }
            syslog_opened = true;
            pmix_output_info[i].ldi_syslog_priority = lds->lds_syslog_priority;
        }
    }
#else
    pmix_output_info[i].ldi_syslog = false;
#endif

    if (NULL != lds->lds_prefix) {
        pmix_output_info[i].ldi_prefix = strdup(lds->lds_prefix);
        pmix_output_info[i].ldi_prefix_len = (int) strlen(lds->lds_prefix);
    } else {
        pmix_output_info[i].ldi_prefix = NULL;
        pmix_output_info[i].ldi_prefix_len = 0;
    }

    if (NULL != lds->lds_suffix) {
        pmix_output_info[i].ldi_suffix = strdup(lds->lds_suffix);
        pmix_output_info[i].ldi_suffix_len = (int) strlen(lds->lds_suffix);
    } else {
        pmix_output_info[i].ldi_suffix = NULL;
        pmix_output_info[i].ldi_suffix_len = 0;
    }

    if (pmix_output_redirected_to_syslog) {
        /* since all is redirected to syslog, ensure
         * we don't duplicate the output to the std places
         */
        pmix_output_info[i].ldi_stdout = false;
        pmix_output_info[i].ldi_stderr = false;
        pmix_output_info[i].ldi_file = false;
        pmix_output_info[i].ldi_fd = -1;
    } else {
        /* since we aren't redirecting to syslog, use what was
         * given to us
         */
        if (redirect_to_file) {
            pmix_output_info[i].ldi_stdout = false;
            pmix_output_info[i].ldi_stderr = false;
            pmix_output_info[i].ldi_fd = -1;
            pmix_output_info[i].ldi_file = true;
        } else {
            pmix_output_info[i].ldi_stdout = lds->lds_want_stdout;
            pmix_output_info[i].ldi_stderr = lds->lds_want_stderr;

            pmix_output_info[i].ldi_fd = -1;
            pmix_output_info[i].ldi_file = lds->lds_want_file;
        }
        if (NULL != sfx) {
            pmix_output_info[i].ldi_file_suffix = strdup(sfx);
        } else {
            pmix_output_info[i].ldi_file_suffix = (NULL == lds->lds_file_suffix) ? NULL
                                                                     : strdup(lds->lds_file_suffix);
        }
        pmix_output_info[i].ldi_file_want_append = lds->lds_want_file_append;
        pmix_output_info[i].ldi_file_num_lines_lost = 0;
    }

    /* Don't open a file in the session directory now -- do that lazily
     * so that if there's no output, we don't have an empty file */

    return i;
}

static int open_file(int i)
{
    int flags;
    char *filename;
    int n;

    /* first check to see if this file is already open
     * on someone else's stream - if so, we don't want
     * to open it twice: a second open would truncate what the other
     * stream has already written, and the two independent file offsets
     * would then overwrite each other. A stream whose name differs from
     * ours is simply not the file we are looking for, so keep looking -
     * giving up on the first mismatch would leave us opening a file a
     * later stream already holds.
     */
    for (n = 0; n < PMIX_OUTPUT_MAX_STREAMS; n++) {
        if (i == n) {
            continue;
        }
        if (!pmix_output_info[n].ldi_used) {
            continue;
        }
        if (!pmix_output_info[n].ldi_file) {
            continue;
        }
        if (NULL != pmix_output_info[i].ldi_file_suffix && NULL != pmix_output_info[n].ldi_file_suffix) {
            if (0 != strcmp(pmix_output_info[i].ldi_file_suffix, pmix_output_info[n].ldi_file_suffix)) {
                continue;
            }
        }
        if (NULL == pmix_output_info[i].ldi_file_suffix && NULL != pmix_output_info[n].ldi_file_suffix) {
            continue;
        }
        if (NULL != pmix_output_info[i].ldi_file_suffix && NULL == pmix_output_info[n].ldi_file_suffix) {
            continue;
        }
        if (pmix_output_info[n].ldi_fd < 0) {
            continue;
        }
        /* same file, and it is already open - take a descriptor of our
         * own onto it rather than aliasing theirs. Both descriptors
         * share one file description, so the offset stays shared and
         * the writes still interleave correctly, but each stream now
         * owns what free_descriptor() closes: aliasing meant whichever
         * stream closed first closed the file out from under the other,
         * which then wrote into whatever descriptor the OS handed out
         * next, and closed it a second time on its own way out.
         */
        pmix_output_info[i].ldi_fd = dup(pmix_output_info[n].ldi_fd);
        if (0 > pmix_output_info[i].ldi_fd) {
            return PMIX_ERR_IN_ERRNO;
        }
        /* dup() does not carry the close-on-exec flag across */
        if (-1 == fcntl(pmix_output_info[i].ldi_fd, F_SETFD, FD_CLOEXEC)) {
            close(pmix_output_info[i].ldi_fd);
            pmix_output_info[i].ldi_fd = -1;
            return PMIX_ERR_IN_ERRNO;
        }
        return PMIX_SUCCESS;
    }

    /* Setup the filename and open flags */

    if (NULL != output_dir) {
        filename = (char *) malloc(PMIX_PATH_MAX);
        if (NULL == filename) {
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        /* assemble dir/prefix+suffix with a single bounded write - the
         * previous strncpy + unbounded strcat chain could overflow the
         * PMIX_PATH_MAX buffer for a pathological output_dir/prefix */
        const char *file_prefix = (NULL != output_prefix) ? output_prefix : "";
        const char *file_suffix;
        if (NULL != pmix_output_info[i].ldi_file_suffix) {
            file_suffix = pmix_output_info[i].ldi_file_suffix;
        } else {
            file_suffix = "output.txt";
        }
        snprintf(filename, PMIX_PATH_MAX, "%s/%s%s", output_dir, file_prefix,
                 file_suffix);

        /* Actually open the file. A new file is created fresh, replacing
         * anything left at the name, and is readable by its owner only.
         * An existing file is appended to only if it is a regular file
         * of ours with a single link. Neither open follows a symbolic
         * link at the name. */
        if (!pmix_output_info[i].ldi_file_want_append) {
            pmix_output_info[i].ldi_fd = pmix_os_dirpath_create_file(filename, O_RDWR, 0600,
                                                                     NULL, NULL);
        } else {
            flags = O_CREAT | O_RDWR | O_APPEND;
            pmix_output_info[i].ldi_fd = pmix_os_dirpath_open_file(filename, flags, 0600);
            if (0 <= pmix_output_info[i].ldi_fd) {
                struct stat st;

                if (0 != fstat(pmix_output_info[i].ldi_fd, &st) || !S_ISREG(st.st_mode) ||
                    st.st_uid != geteuid() || 1 != st.st_nlink) {
                    close(pmix_output_info[i].ldi_fd);
                    pmix_output_info[i].ldi_fd = -1;
                    errno = EPERM;
                }
            }
        }
        free(filename); /* release the filename in all cases */
        if (-1 == pmix_output_info[i].ldi_fd) {
            /* leave the stream in use: the session directory may simply
             * not exist yet, and pmix_output() is documented to keep
             * counting the lost lines and to retry the open on every
             * subsequent write. Releasing the slot here instead both
             * stranded the descriptor's strings and handed its id to
             * the next pmix_output_open() while the original holder was
             * still using it. */
            return PMIX_ERR_IN_ERRNO;
        }

        /* Make the file be close-on-exec to prevent child inheritance
         * problems */
        if (-1 == fcntl(pmix_output_info[i].ldi_fd, F_SETFD, FD_CLOEXEC)) {
            /* we could not make it safe to hold, so do not hold it -
             * the retry path above will try again */
            close(pmix_output_info[i].ldi_fd);
            pmix_output_info[i].ldi_fd = -1;
            return PMIX_ERR_IN_ERRNO;
        }
    }

    /* Return successfully even if the session dir did not exist yet;
     * we'll try opening it later */

    return PMIX_SUCCESS;
}

/*
 * Free all the resources associated with a descriptor.
 */
static void free_descriptor(int output_id)
{
    pmix_output_desc_t *ldi;

    if (output_id >= 0 && output_id < PMIX_OUTPUT_MAX_STREAMS
        && pmix_output_info[output_id].ldi_used) {
        ldi = &pmix_output_info[output_id];

        if (-1 != ldi->ldi_fd) {
            close(ldi->ldi_fd);
        }
        /* the slot outlives us and may be handed to another stream, so
         * it must not be left naming a descriptor we just closed */
        ldi->ldi_fd = -1;
        ldi->ldi_used = false;

        /* If we strduped a prefix, suffix, or syslog ident, free it */

        if (NULL != ldi->ldi_prefix) {
            free(ldi->ldi_prefix);
        }
        ldi->ldi_prefix = NULL;

        if (NULL != ldi->ldi_suffix) {
            free(ldi->ldi_suffix);
        }
        ldi->ldi_suffix = NULL;

        if (NULL != ldi->ldi_file_suffix) {
            free(ldi->ldi_file_suffix);
        }
        ldi->ldi_file_suffix = NULL;

        if (NULL != ldi->ldi_syslog_ident) {
            free(ldi->ldi_syslog_ident);
        }
        ldi->ldi_syslog_ident = NULL;
    }
}

static int make_string(char **out, char **no_newline_string, pmix_output_desc_t *ldi, const char *format,
                       va_list arglist)
{
    size_t len, total_len, temp_str_len;
    bool want_newline = false;
    char *temp_str;

    /* Make the formatted string */
    *out = NULL;
    if (0 > pmix_vasprintf(no_newline_string, format, arglist)) {
        return PMIX_ERR_NOMEM;
    }
    total_len = len = strlen(*no_newline_string);
    /* guard the len-1 index: an empty formatted string has no last
     * character, and should simply get a trailing newline */
    if (0 == len || '\n' != (*no_newline_string)[len - 1]) {
        want_newline = true;
        ++total_len;
    } else if (NULL != ldi->ldi_suffix) {
        /* if we have a suffix, then we don't want a
         * newline to appear before it
         */
        (*no_newline_string)[len - 1] = '\0';
        want_newline = true; /* add newline to end after suffix */
        /* total_len won't change since we just moved the newline
         * to appear after the suffix
         */
    }
    if (NULL != ldi->ldi_prefix) {
        total_len += strlen(ldi->ldi_prefix);
    }
    if (NULL != ldi->ldi_suffix) {
        total_len += strlen(ldi->ldi_suffix);
    }
    temp_str = (char *) pmix_calloc((total_len * 2), sizeof(char));
    if (NULL == temp_str) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    temp_str_len = total_len * 2;
    if (NULL != ldi->ldi_prefix && NULL != ldi->ldi_suffix) {
        if (want_newline) {
            pmix_snprintf(temp_str, temp_str_len, "%s%s%s\n", ldi->ldi_prefix, *no_newline_string,
                     ldi->ldi_suffix);
        } else {
            pmix_snprintf(temp_str, temp_str_len, "%s%s%s", ldi->ldi_prefix, *no_newline_string,
                     ldi->ldi_suffix);
        }
    } else if (NULL != ldi->ldi_prefix) {
        if (want_newline) {
            pmix_snprintf(temp_str, temp_str_len, "%s%s\n", ldi->ldi_prefix, *no_newline_string);
        } else {
            pmix_snprintf(temp_str, temp_str_len, "%s%s", ldi->ldi_prefix, *no_newline_string);
        }
    } else if (NULL != ldi->ldi_suffix) {
        if (want_newline) {
            pmix_snprintf(temp_str, temp_str_len, "%s%s\n", *no_newline_string, ldi->ldi_suffix);
        } else {
            pmix_snprintf(temp_str, temp_str_len, "%s%s", *no_newline_string, ldi->ldi_suffix);
        }
    } else {
        if (want_newline) {
            pmix_snprintf(temp_str, temp_str_len, "%s\n", *no_newline_string);
        } else {
            pmix_snprintf(temp_str, temp_str_len, "%s", *no_newline_string);
        }
    }
    *out = temp_str;
    return PMIX_SUCCESS;
}

/*
 * Deliver one rendered line to one descriptor.
 *
 * write(2) is allowed to accept fewer bytes than it was offered, and a
 * signal that arrives before any byte is written makes it fail with
 * EINTR - neither of which means the line could not be delivered. A
 * single unchecked write() therefore truncated or dropped output for a
 * reason the caller could do nothing about. EAGAIN is deliberately not
 * retried: a non-blocking descriptor would turn that into a spin.
 */
static int write_line(int fd, const char *buf, size_t len)
{
    ssize_t n;

    while (0 < len) {
        n = write(fd, buf, len);
        if (0 > n) {
            if (EINTR == errno) {
                continue;
            }
            return PMIX_ERROR;
        }
        buf += n;
        len -= (size_t) n;
    }
    return PMIX_SUCCESS;
}

/*
 * Do the actual output.  Take a va_list so that we can be called from
 * multiple different places, even functions that took "..." as input
 * arguments.
 */
static int output(int output_id, const char *format, va_list arglist)
{
    int rc = PMIX_SUCCESS;
    char *str = NULL, *out = NULL;
    size_t outlen = 0;
    pmix_output_desc_t *ldi;

    /* Setup */

    if (!initialized && !pmix_output_init()) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }

    /* If it's valid, used, and enabled, output */

    if (output_id >= 0 && output_id < PMIX_OUTPUT_MAX_STREAMS && pmix_output_info[output_id].ldi_used
        && pmix_output_info[output_id].ldi_enabled) {
        ldi = &pmix_output_info[output_id];

        /* Make the strings */
        if (PMIX_SUCCESS != (rc = make_string(&out, &str, ldi, format, arglist))) {
            goto cleanup;
        }
        outlen = strlen(out);

        /* Syslog output -- does not use the newline-appended string */
#if USE_SYSLOG
        if (ldi->ldi_syslog) {
            syslog(ldi->ldi_syslog_priority, "%s", str);
        }
#endif

        /* stdout output. Note that a sink we cannot write to is
         * remembered but does not stop us trying the others: a stream
         * fanned out to several destinations must not fall silent on
         * all of them because one of them was closed. */
        if (ldi->ldi_stdout) {
            if (PMIX_SUCCESS != write_line(fileno(stdout), out, outlen)) {
                rc = PMIX_ERROR;
            }
            fflush(stdout);
        }

        /* stderr output */
        if (ldi->ldi_stderr) {
            if (PMIX_SUCCESS
                != write_line((-1 == default_stderr_fd) ? fileno(stderr) : default_stderr_fd, out,
                              outlen)) {
                rc = PMIX_ERROR;
            }
            fflush(stderr);
        }

        /* File output -- first check to see if the file opening was
         * delayed.  If so, try to open it.  If we failed to open it,
         * then just discard (there are big warnings in the
         * pmix_output.h docs about this!). */

        if (ldi->ldi_file) {
            if (-1 == ldi->ldi_fd) {
                if (PMIX_SUCCESS != open_file(output_id)) {
                    ++ldi->ldi_file_num_lines_lost;
                } else if (0 < ldi->ldi_file_num_lines_lost && 0 <= ldi->ldi_fd) {
                    char buffer[BUFSIZ];
                    memset(buffer, 0, BUFSIZ);
                    pmix_snprintf(buffer, BUFSIZ - 1,
                             "[WARNING: %d lines lost because the PMIx process session directory "
                             "did\n not exist when pmix_output() was invoked]\n",
                             ldi->ldi_file_num_lines_lost);
                    if (PMIX_SUCCESS != write_line(ldi->ldi_fd, buffer, strlen(buffer))) {
                        rc = PMIX_ERROR;
                    }
                    ldi->ldi_file_num_lines_lost = 0;
                }
            }
            if (-1 != ldi->ldi_fd) {
                if (PMIX_SUCCESS != write_line(ldi->ldi_fd, out, outlen)) {
                    rc = PMIX_ERROR;
                }
            }
        }
    }

cleanup:
    if (NULL != str) {
        free(str);
    }
    if (NULL != out) {
        free(out);
    }
    return rc;
}

int pmix_output_get_verbosity(int output_id)
{
    if (output_id >= 0 && output_id < PMIX_OUTPUT_MAX_STREAMS && pmix_output_info[output_id].ldi_used) {
        return pmix_output_info[output_id].ldi_verbose_level;
    } else {
        return -1;
    }
}
