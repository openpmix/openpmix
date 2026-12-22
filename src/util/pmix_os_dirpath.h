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
 * Copyright (c) 2019-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/** @file:
 * Creates a directory tree set to the specified permissions.
 *
 * The pmix_os_dirpath_create() function creates a directory
 * tree, with each directory that is created in the tree having the specified
 * access permissions. Existing directories within the tree are left
 * untouched - however, if they do not permit the user to create a directory
 * within them, the function will return an error condition.
 *
 * If the specified full path name already exists, the
 * pmix_os_dirpath_create() function checks only that the final
 * component really is a directory - a plain file at the name is
 * refused, and so is a symlink unless it belongs to this user or to
 * root, in which case the directory it leads to is the one checked.
 * Its permissions are left exactly as found, even
 * when they lack some of the requested bits: the path was named by
 * someone outside PMIx (a user, the host, the environment), and so
 * is the decision about who may see into it.
 **/

#ifndef PMIX_OS_DIRPATH_CREATE_H
#define PMIX_OS_DIRPATH_CREATE_H

#include "src/include/pmix_config.h"

#include <fcntl.h>
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif

/* The flag that opens a directory for *traversal* rather than for
 * reading it.
 *
 * The whole point of a walk by descriptor is to hold a descriptor on every
 * component, and a plain O_RDONLY would demand the read bit on each of
 * them - which would refuse a traverse-only (0711) intermediate
 * directory that the old path-based code handled without complaint.
 * POSIX.1-2008 spells the "execute permission is enough" open O_SEARCH;
 * Linux spells the same idea O_PATH. Both yield a descriptor that
 * openat()/mkdirat()/fstatat()/unlinkat() accept as their dirfd, which
 * is all we ask of an intermediate. Where neither exists we fall back
 * to O_RDONLY and accept the stricter requirement. */
#if defined(O_SEARCH)
#    define PMIX_O_TRAVERSE O_SEARCH
#elif defined(O_PATH)
#    define PMIX_O_TRAVERSE O_PATH
#else
#    define PMIX_O_TRAVERSE O_RDONLY
#endif

BEGIN_C_DECLS

/**
 * @param path A pointer to a string that contains the path name to be built.
 * @param mode A mode_t bit mask that specifies the access permissions for the
 * directories being constructed.
 * @retval PMIX_SUCCESS If the directory tree has been successfully created with
 * the specified access permissions.
 * @retval PMIX_ERR_EXISTS If the final directory was already there. It is used
 * as found - its mode is not altered, and may lack some of the requested bits.
 * Most callers treat it exactly as they treat PMIX_SUCCESS - but they have to
 * test for it, since it is not PMIX_SUCCESS. The distinction is what tells a caller
 * whether it is the one that must clean the directory up afterwards.
 * @retval PMIX_ERR_BAD_PARAM If path is NULL or empty.
 * @retval PMIX_ERR_OUT_OF_RESOURCE If memory ran out while building the tree.
 * @retval PMIX_ERR_SILENT If the tree could not be created - because something
 * that is not a directory occupies the name, or the OS refused. A message has
 * already been displayed to the user; the caller must not display another.
 */

PMIX_EXPORT int pmix_os_dirpath_create(const char *path, const mode_t mode);

/**
 * Build a directory tree beneath a trusted root, refusing a symlink at
 * every component of the part PMIx is inventing.
 *
 * The split is the whole point. `root` is what somebody handed PMIx -
 * $TMPDIR, PMIX_NSDIR, a user-named output directory - and is trusted by
 * construction: if the caller supplies an untrustworthy starting point,
 * that is theirs to answer for. It is resolved the ordinary way, which
 * it has to be, since /tmp and /var are themselves symlinks on macOS.
 * `tail` is what PMIx composes underneath it out of its own naming
 * scheme, and every component of it is created with mkdirat() and opened
 * with O_NOFOLLOW against the descriptor of its parent, so the directory
 * each one lands in is the one just checked.
 *
 * That covers what a single O_NOFOLLOW cannot: O_NOFOLLOW applies to the
 * last component of a name and nothing else, so a symlink at one of the
 * directories PMIx is building through would otherwise send everything
 * created below it somewhere the caller did not name.
 *
 * A component of `tail` that is already there is used only if it is
 * owned by the effective uid - the names are PMIx's own, so one that is
 * not ours is left over from someone else, and the user is told so.
 * `root` is not examined.
 *
 * @param root A directory that already exists. Trusted; not walked.
 * @param tail The relative path to build inside it. Walked.
 * @param mode Access permissions for the directories created.
 * @retval PMIX_SUCCESS     The tree was created.
 * @retval PMIX_ERR_EXISTS  The final directory was already there, and
 *                          carries at least the requested mode. Callers
 *                          normally treat this exactly as SUCCESS.
 * @retval PMIX_ERR_BAD_PARAM  A NULL root or an empty tail.
 * @retval PMIX_ERR_SILENT  It could not be built, or an existing
 *                          component is not ours - the user has already
 *                          been shown why, and must not be shown again.
 */
PMIX_EXPORT int pmix_os_dirpath_create_under(const char *root, const char *tail,
                                             const mode_t mode);

/**
 * Build a directory tree beneath a trusted root as
 * pmix_os_dirpath_create_under() does, and return a descriptor on its
 * final directory - the one the walk reached, so nothing done through it
 * depends on what the name leads to afterwards.
 *
 * Unlike pmix_os_dirpath_create_under(), the mode of a final directory
 * that was already there is left as it is: `mode` applies only to the
 * directories this call makes.
 *
 * @param root    A directory that already exists. Trusted; not walked.
 * @param tail    The relative path to build inside it. Walked.
 * @param mode    Access permissions for the directories created.
 * @param created Set true if the final directory was made by this call.
 * @retval >=0    A traverse descriptor (PMIX_O_TRAVERSE, close-on-exec)
 *                on the final directory. The caller closes it.
 * @retval -1     errno says why; the user has been shown it.
 */
PMIX_EXPORT int pmix_os_dirpath_open_dir_under(const char *root, const char *tail,
                                               const mode_t mode, bool *created);

/**
 * Give the directories of `tail` beneath a trusted root to group `gid` -
 * each component in turn, and only those this process owns (which is to
 * say, those it created); any other is left as it is.
 *
 * Walked the way pmix_os_dirpath_create_under() walks, declining a symlink
 * at every component. A component whose group cannot be set is left as it
 * is: whoever is to read what lies below is refused by the kernel.
 *
 * @retval 0    Every component was reached.
 * @retval -1   errno says why.
 */
PMIX_EXPORT int pmix_os_dirpath_chgrp_under(const char *root, const char *tail, gid_t gid);

/**
 * Open (or create) a file beneath a trusted root, declining a symlink at
 * every component of the part PMIx composes - the file included.
 *
 * The companion to pmix_os_dirpath_create_under(); see it for what the
 * root/tail split means and why it exists, and for the rule a directory
 * component of `tail` has to pass. One that fails it is reported to the
 * user and answers -1 with errno EPERM.
 *
 * @param root  A directory that already exists. Trusted; not walked.
 * @param tail  The relative path of the file inside it. Walked.
 * @param flags open(2) flags. O_NOFOLLOW and O_CLOEXEC are added.
 * @param mode  open(2) mode, used only when creating.
 * @retval >=0  A descriptor on the file. The caller closes it.
 * @retval -1   errno says why.
 */
PMIX_EXPORT int pmix_os_dirpath_open_file_under(const char *root, const char *tail,
                                                int flags, mode_t mode);

/**
 * Open (or create) a file, declining a symlink at the file itself.
 *
 * Adding O_NOFOLLOW to a plain open() is only half of what is wanted, and
 * this supplies exactly that half. The leaf is a name PMIx composes, so a
 * symlink there is not something this library put in place and following
 * it would land the operation on an unrelated file. The directory above
 * it comes from the system or the admin - and on macOS /tmp, /var and
 * /etc are all root-owned symlinks into /private - so it is resolved the
 * ordinary way. Where PMIx composes directory components of its own, use
 * pmix_os_dirpath_open_file_under() instead.
 *
 * @param path  The file to open.
 * @param flags open(2) flags. O_NOFOLLOW and O_CLOEXEC are added. Pass
 *              O_EXCL alongside O_CREAT where the name is one this process
 *              creates fresh: together they refuse anything already at
 *              the name rather than only a symlink.
 * @param mode  open(2) mode, used only when creating.
 * @retval >=0  A descriptor on the file. The caller closes it.
 * @retval -1   errno says why.
 */
PMIX_EXPORT int pmix_os_dirpath_open_file(const char *path, int flags, mode_t mode);

/**
 * Decide whether a file already sitting at a name this process meant to
 * create may be removed, and remove it.
 *
 * Called by pmix_os_dirpath_create_file() when the name is taken.
 *
 * @param path   The name that was found occupied.
 * @param cbdata The caller's pointer, passed through untouched.
 * @retval true  The name is free now - the callback unlinked it (or found
 *               it already gone) - so the create is worth one more try.
 * @retval false Leave it be. The create fails with errno EEXIST; anything
 *               the caller needs to tell those cases apart travels back
 *               through cbdata.
 */
typedef bool (*pmix_os_dirpath_reclaim_fn_t)(const char *path, void *cbdata);

/**
 * Create a file fresh at a name PMIx composes, reclaiming a leftover once.
 *
 * The names that go through here - a rendezvous file, say - are built
 * from PMIx's own naming scheme, usually with a pid in them, so anything
 * already at the name is either left over from
 * an earlier run whose pid has come round again or something this code
 * did not put there. The create is therefore O_CREAT | O_EXCL through
 * pmix_os_dirpath_open_file(), which declines both, a symlink included.
 *
 * A leftover is then offered to `reclaim`, and if it is removed the create
 * is tried exactly once more. Once more and no further: a name that is
 * occupied again after being cleared belongs to some other process that
 * is creating it right now, and removing that one too would pull the file
 * out from under it.
 *
 * @param path    The file to create. Its directory is resolved normally;
 *                see pmix_os_dirpath_open_file().
 * @param flags   Further open(2) flags - the access mode, typically.
 *                O_CREAT, O_EXCL and O_NOFOLLOW are added, and the
 *                descriptor is close-on-exec: every caller holds it for
 *                itself, and none means a child to inherit it.
 * @param mode    The new file's mode.
 * @param reclaim Decides about a file already at the name. NULL removes
 *                it unconditionally with unlink(), which acts on the name
 *                itself and never follows it onward.
 * @param cbdata  Passed through to reclaim.
 * @retval >=0  A descriptor on the new file. The caller closes it.
 * @retval -1   errno says why: EEXIST if the name was still occupied.
 */
PMIX_EXPORT int pmix_os_dirpath_create_file(const char *path, int flags, mode_t mode,
                                            pmix_os_dirpath_reclaim_fn_t reclaim,
                                            void *cbdata);

/**
 * The same, relative to a directory the caller already holds.
 *
 * pmix_os_dirpath_create_file() resolves the directory by name each
 * time, so a file created by name and later removed or re-opened by name
 * need not be found in the same directory twice. Holding a descriptor
 * from pmix_os_dirpath_open_dir() and working through it keeps every
 * operation on the one directory the name first led to.
 *
 * @param dirfd   A descriptor on the directory. Not closed.
 * @param name    The file's name within it - a single component.
 * @param reclaim As for pmix_os_dirpath_create_file(), but handed `name`
 *                rather than a path, so it must act relative to dirfd
 *                too. NULL removes the leftover with unlinkat().
 * @retval >=0  A descriptor on the new file. The caller closes it.
 * @retval -1   errno says why: EEXIST if the name was still occupied,
 *              EINVAL if name is empty or has a separator in it.
 */
PMIX_EXPORT int pmix_os_dirpath_create_file_at(int dirfd, const char *name, int flags,
                                               mode_t mode,
                                               pmix_os_dirpath_reclaim_fn_t reclaim,
                                               void *cbdata);

/**
 * Open a descriptor on a directory, to create and remove files relative
 * to it.
 *
 * The name is resolved the ordinary way, symlinks included. What the
 * descriptor buys is that every later operation through it acts on the
 * directory the name led to *now*, whatever the name comes to lead to
 * afterwards - so a file created through it and later removed through
 * it is removed from the directory it was created in.
 *
 * Only the execute bit is needed where the platform can open a directory
 * for traversal alone (O_SEARCH/O_PATH); elsewhere, read as well.
 *
 * @retval >=0 A close-on-exec descriptor. The caller closes it.
 * @retval -1  errno says why.
 */
PMIX_EXPORT int pmix_os_dirpath_open_dir(const char *path);

/**
 * Check to see if a directory is empty
 *
 * A directory that cannot be opened as a directory - it does not exist, it is
 * a plain file, it is a symlink, or it is unreadable - answers false, on the
 * grounds that the answer is normally used to decide whether to remove the
 * thing, and none of those may be removed on the strength of this call. A NULL
 * path answers true, there being nothing in it. Trailing separators are
 * ignored, so "link/" is still a symlink rather than the directory it names.
 *
 * @param path A pointer to a string that contains the path name to be checked.
 *
 * @retval true If the directory is empty, or path is NULL
 * @retval false If the directory is not empty, or could not be read
 */
PMIX_EXPORT bool pmix_os_dirpath_is_empty(const char *path);

/**
 * Stale function left for PRRTE backward compatibility. It is a no-op that
 * always answers PMIX_SUCCESS, and it must stay one: asking whether a
 * directory is writable and then acting on the answer is a time-of-check /
 * time-of-use race that no spelling of access()/faccessat() can close.
 * Whether files can be placed in a directory is settled by placing one.
 */
PMIX_EXPORT int pmix_os_dirpath_access(const char *path, const mode_t mode);

/**
 * Callback for pmix_os_dirpath_destroy(). Call for every file/directory before
 * taking action to remove/unlink it.
 *
 * @param root A pointer to a string that contains the base path name (e.g., /tmp/foo from
 * /tmp/foo/bar)
 * @param path A pointer to a string that contains the file or directory (e.g., bar from
 * /tmp/foo/bar)
 *
 * @retval true  Allow the program to remove the file/directory
 * @retval false Do not allow the program to remove the file/directory
 */
typedef bool (*pmix_os_dirpath_destroy_callback_fn_t)(const char *root, const char *path);

/**
 * Destroy a directory
 *
 * The directory is opened relative to its parent and never through a symlink -
 * at the final component or anywhere inside the tree, and trailing separators
 * are ignored so that "link/" cannot make the kernel follow one. It is removed
 * at the end only if its parent still holds the directory that was emptied: one
 * renamed away and replaced during the walk leaves the replacement alone.
 * The walk stays on the directory's file system: a subdirectory something is
 * mounted on is left, and so is everything above it.
 *
 * @param path A pointer to a string that contains the path name to be destroyed
 * @param recursive Recursively descend the directory removing all files and directories.
 *                  if set to 'false' then the directory must be empty to succeed.
 * @param cbfunc A function that will be called before removing a file or directory.
 *               If NULL, then assume all remove.
 *
 * @retval PMIX_SUCCESS If the directory was successfully removed or removed to the
 *                      specification of the user (i.e., obeyed the callback function).
 *                      A directory left non-empty counts as obeying the callback only
 *                      when there is one.
 * @retval PMIX_ERR_NOT_FOUND If directory does not exist.
 * @retval PMIX_ERR_BAD_PARAM If path has no final component to remove - it is empty
 *                    or the root - or its final component is "." or "..".
 * @retval PMIX_ERR_OUT_OF_RESOURCE If memory ran out.
 * @retval PMIX_ERROR If the directory cannot be removed, accessed properly, or contains
 *                    anything that could not be classified or removed - including an
 *                    emptied subdirectory or the directory itself - or was replaced
 *                    while it was being emptied.
 */
PMIX_EXPORT int pmix_os_dirpath_destroy(const char *path, bool recursive,
                                        pmix_os_dirpath_destroy_callback_fn_t cbfunc);

/**
 * Callback for pmix_os_dirpath_destroy_at(). The same question as
 * pmix_os_dirpath_destroy_callback_fn_t, asked of the entry `name` in the
 * directory that dirfd refers to - so a callback that looks at the entry
 * looks at it there, with fstatat() and the like, not through a path.
 * @retval true  Allow the program to remove the file/directory
 * @retval false Do not allow the program to remove the file/directory
 */
typedef bool (*pmix_os_dirpath_destroy_at_callback_fn_t)(int dirfd, const char *name);

/**
 * Destroy a directory named relative to a directory the caller holds.
 * The same as pmix_os_dirpath_destroy(), except that nothing is resolved
 * by path: a process that made a directory and kept a descriptor on its
 * parent removes it from wherever that parent has come to be, and only if
 * the name there still leads to the directory it made.
 * @param parentfd  A descriptor on the directory holding it. Not closed.
 * @param name      Its name there - a single component.
 * @param expect    If not NULL, the directory as fstat() described it when
 *                  the caller made it: anything else at the name is left
 *                  alone, and the directory is looked for under whatever
 *                  name it has in parentfd now. Hold a descriptor on it
 *                  until this returns, so that what expect describes
 *                  cannot be removed and another directory given its
 *                  identity.
 * @param recursive As for pmix_os_dirpath_destroy().
 * @param cbfunc    As for pmix_os_dirpath_destroy(), but asked relative to
 *                  a descriptor. If NULL, then assume all remove.
 * @param display   The directory's path, for messages and nothing else.
 *                  NULL means name.
 * @retval PMIX_ERR_NOT_FOUND If nothing is at the name, or something other
 *                    than expect is.
 * @retval PMIX_ERR_BAD_PARAM If parentfd is negative, or name is not a
 *                    single component, or is "." or "..".
 * @retval Otherwise as for pmix_os_dirpath_destroy().
 */
PMIX_EXPORT int pmix_os_dirpath_destroy_at(int parentfd, const char *name,
                                           const struct stat *expect, bool recursive,
                                           pmix_os_dirpath_destroy_at_callback_fn_t cbfunc,
                                           const char *display);

END_C_DECLS

#endif
