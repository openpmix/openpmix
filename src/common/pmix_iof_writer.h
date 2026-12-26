/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_IOF_WRITER_H
#define PMIX_IOF_WRITER_H

#include "src/include/pmix_config.h"
#include "pmix_common.h"

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include "src/common/pmix_user_worker.h"

BEGIN_C_DECLS

/* A job's output files are opened and written on the thread of the user
 * who owns the job (pmix_user_worker.h), not on the progress thread: a
 * regular file ignores O_NONBLOCK, so opening or writing one on a file
 * system that does not respond blocks the thread doing it.
 *
 * The progress thread puts what is to be written on the file's queue. The
 * file is opened in a child that has become the owner
 * (pmix_util_run_as_child), then checked - a regular file with one name,
 * owned by the owner - before anything is written to it. */

typedef struct pmix_iof_file_t pmix_iof_file_t;

/* What the files of one job have in common: once opening one of them has
 * timed out, no other is tried; and only the first that cannot be opened is
 * reported. Shared by the job and its files, and gone with the last of
 * them - a file can fail to open after its job has ended */
typedef struct pmix_iof_jobfiles_t pmix_iof_jobfiles_t;
PMIX_EXPORT pmix_iof_jobfiles_t *pmix_iof_jobfiles_new(const char *nspace);
PMIX_EXPORT void pmix_iof_jobfiles_release(pmix_iof_jobfiles_t *job);

/* A file could not be opened, or is not one we may write. "path" is what
 * the file was called, and "first" says none of the job's failed before.
 * "file" is NULL if it has been closed already */
typedef void (*pmix_iof_file_failed_fn_t)(pmix_iof_file_t *file, const char *nspace,
                                          const char *path, uid_t uid, bool first);

/* Start opening a file. open(arg) runs as uid, gid and gids in the child,
 * and returns a descriptor or -1; see pmix_runas.h for what it may do.
 * "arg" is plain allocated memory given back with free(). gids is copied
 * and "path" names the file in what is said of it.
 *
 * If that fails, failed() is called on the progress thread. What is put to
 * the file is then discarded.
 *
 * Returns NULL, with arg still the caller's, if no memory or thread is to
 * be had. All of these are for the progress thread only. */
PMIX_EXPORT pmix_iof_file_t *pmix_iof_writer_open(uid_t uid, gid_t gid, const gid_t *gids,
                                                  size_t ngids, int (*open)(void *arg),
                                                  void *arg, bool *append, const char *path,
                                                  pmix_iof_jobfiles_t *job,
                                                  pmix_iof_file_failed_fn_t failed);

/* Write len bytes at data, which the file takes and frees. Returns false
 * if they were dropped because pmix_iof_writer_limit() chunks were waiting
 * already. Never waits */
PMIX_EXPORT bool pmix_iof_writer_put(pmix_iof_file_t *file, char *data, size_t len);

/* No more is coming. What was put is written, then the file is closed -
 * with the last to close it, when it is shared (pmix_iof_names_share()).
 * The caller has no file after this. pmix_user_worker_flush() says when it
 * is done */
PMIX_EXPORT void pmix_iof_writer_close(pmix_iof_file_t *file);

/* The output files whose names a job was given to use as they are
 * (PMIX_IOF_FILE_PATTERN), and those of the jobs that write to the same
 * ones because they inherited them. Two processes given one name share the
 * file, rather than each open and empty it, and a name that was closed is
 * added to when it is used again. Held by each of the jobs, and gone with
 * the last of them. For the progress thread only, as is all of the above */
typedef struct pmix_iof_names_t pmix_iof_names_t;
PMIX_EXPORT pmix_iof_names_t *pmix_iof_names_new(void);
PMIX_EXPORT void pmix_iof_names_retain(pmix_iof_names_t *names);
PMIX_EXPORT void pmix_iof_names_release(pmix_iof_names_t *names);

/* The open file of that name, now the caller's to close as well, or NULL
 * if there is none. *before says the name was used before, so what is in
 * the file is ours to keep */
PMIX_EXPORT pmix_iof_file_t *pmix_iof_names_share(pmix_iof_names_t *names, const char *path,
                                                  bool *before);

/* The name has been opened, as file. If this cannot be recorded, the file
 * is simply not shared */
PMIX_EXPORT void pmix_iof_names_record(pmix_iof_names_t *names, const char *path,
                                       pmix_iof_file_t *file);

/* The chunks that may wait for a file, past which more is dropped rather
 * than held: pmix_iof_writer_backlog (MCA iof_writer_backlog) for a file of
 * another user, and what any other output of ours is held to
 * (MCA iof_output_limit, by default no limit) for one of our own user */
PMIX_EXPORT size_t pmix_iof_writer_limit(const pmix_iof_file_t *file);
PMIX_EXPORT extern size_t pmix_iof_writer_backlog;

/* TESTING ONLY. How many output files may be open at once, in place of half
 * the descriptors the process may have. test/unit only */
PMIX_EXPORT extern size_t pmix_iof_writer_max_open;

/* TESTING ONLY. The files of this user are not written until it is set
 * back to (uid_t) -1 - which is what a file on a file system that does not
 * answer looks like from the server. test/unit only */
PMIX_EXPORT extern volatile uid_t pmix_iof_writer_test_stall;

END_C_DECLS

#endif
