/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * The mode of a shared-memory segment's memfd.
 *
 * A segment is a memfd. Its descriptors are not the only way to it:
 * /proc/<pid>/fd/N of any process holding one opens it again, for whoever
 * may read that process's descriptor table, with the access the memfd's
 * mode grants. pmix_shmem_segment_create() therefore makes the memfd
 * readable by its owner only, before anything else is done with it.
 *
 * Test cases:
 *
 *   a new segment's memfd           -> mode 0400, through either of its
 *                                      descriptors. It used to be 0666
 *                                      or 0777
 *   ... and its creator             -> still maps it writable, writes
 *                                      it, and seals it
 *
 * and as root:
 *
 *   a child that has become another
 *   user, holds both descriptors
 *   and is dumpable                 -> that user cannot open either for
 *                                      writing, or for reading, through
 *                                      /proc/<child>/fd. It used to open
 *                                      the writable one and write the
 *                                      segment before it was sealed
 *
 * Where there is no memfd there are no segments, and the test says so.
 *
 * Exit 0 if all tests pass, 1 otherwise.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_common.h"
#include "src/util/pmix_shmem.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#    include <sys/prctl.h>
#endif

/* ids no real account should have */
#define OTHER_UID 4242
#define OTHER_GID 4343

static int npass = 0;
static int nfail = 0;

/* unused where there are no segments to test */
static __pmix_attribute_unused__ void report(const char *name, bool passed)
{
    fprintf(stdout, "  %s: %s\n", passed ? "PASS" : "FAIL", name);
    if (passed) {
        ++npass;
    } else {
        ++nfail;
    }
}

#if PMIX_HAVE_MEMFD && defined(__linux__)
/* Can the other user open /proc/<pid>/fd/<fd> with flags? 1 if it can,
 * 0 if refused with EACCES, -1 for anything else */
static int other_user_opens(pid_t pid, int fd, int flags)
{
    char path[64];
    pid_t c;
    int status;

    (void) snprintf(path, sizeof(path), "/proc/%ld/fd/%d", (long) pid, fd);
    c = fork();
    if (0 > c) {
        return -1;
    }
    if (0 == c) {
        int nfd;

        if (0 != setgroups(0, NULL) || 0 != setgid(OTHER_GID) || 0 != setuid(OTHER_UID)) {
            _exit(3);
        }
        nfd = open(path, flags);
        if (0 <= nfd) {
            _exit(1);
        }
        _exit((EACCES == errno) ? 0 : 2);
    }
    while (0 > waitpid(c, &status, 0) && EINTR == errno) {
    }
    if (!WIFEXITED(status)) {
        return -1;
    }
    switch (WEXITSTATUS(status)) {
    case 0:
        return 0;
    case 1:
        return 1;
    default:
        return -1;
    }
}

/* A dumpable child of ours that has become the other user, holding the
 * segment's descriptors as a forked child does: can that user open
 * them? */
static void test_other_user(pmix_shmem_t *shmem)
{
    int ready[2];
    pid_t holder;
    char byte;

    if (0 != pipe(ready)) {
        report("a pipe opens", false);
        return;
    }
    holder = fork();
    if (0 > holder) {
        report("a child forks", false);
        return;
    }
    if (0 == holder) {
        close(ready[0]);
        if (0 != setgroups(0, NULL) || 0 != setgid(OTHER_GID) || 0 != setuid(OTHER_UID) ||
            0 != prctl(PR_SET_DUMPABLE, 1, 0, 0, 0)) {
            _exit(1);
        }
        byte = 'r';
        if (1 != write(ready[1], &byte, 1)) {
            _exit(1);
        }
        for (;;) {
            pause();
        }
    }
    close(ready[1]);
    if (1 != read(ready[0], &byte, 1)) {
        report("the child becomes the other user", false);
        (void) kill(holder, SIGKILL);
        (void) waitpid(holder, NULL, 0);
        close(ready[0]);
        return;
    }
    close(ready[0]);

    report("the other user cannot open the writable descriptor for writing",
           0 == other_user_opens(holder, shmem->wfd, O_RDWR));
    report("...nor the read-only one",
           0 == other_user_opens(holder, shmem->fd, O_RDWR));
    report("...nor either for reading",
           0 == other_user_opens(holder, shmem->wfd, O_RDONLY) &&
           0 == other_user_opens(holder, shmem->fd, O_RDONLY));

    (void) kill(holder, SIGKILL);
    (void) waitpid(holder, NULL, 0);
}
#endif

int main(void)
{
    fprintf(stdout, "=== the mode of a segment's memfd ===\n");
#if !(PMIX_HAVE_MEMFD && defined(__linux__))
    fprintf(stdout, "  SKIP: no memfd here, so no segments\n");
    return 77;
#else
    pmix_shmem_t *shmem;
    struct stat wst, rst;
    pmix_status_t rc;

    if (PMIX_SUCCESS != pmix_shmem_probe()) {
        fprintf(stdout, "  SKIP: segments cannot be made here\n");
        return 77;
    }
    shmem = PMIX_NEW(pmix_shmem_t);
    if (NULL == shmem) {
        report("a handle allocates", false);
        return 1;
    }
    rc = pmix_shmem_segment_create(shmem, 4096, "shmem-create-mode", 0x5eed);
    report("a segment is created", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(shmem);
        return 1;
    }
    report("its memfd is mode 0400 through the writable descriptor",
           0 == fstat(shmem->wfd, &wst) && 0400 == (wst.st_mode & 07777));
    if (0400 != (wst.st_mode & 07777)) {
        fprintf(stdout, "        (mode %04o)\n", (unsigned) (wst.st_mode & 07777));
    }
    report("...and through the read-only one",
           0 == fstat(shmem->fd, &rst) && 0400 == (rst.st_mode & 07777));

    if (0 == geteuid()) {
        test_other_user(shmem);
    } else {
        fprintf(stdout, "  SKIP: not root, so no child can become another user\n");
    }

    rc = pmix_shmem_segment_attach(shmem, 0, 0, 0x5eed);
    report("its creator maps it", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS == rc) {
        memset(shmem->data_address, 0xa5, 4096);
        report("...writes it", 0xa5 == ((unsigned char *) shmem->data_address)[4095]);
        report("...and seals it", PMIX_SUCCESS == pmix_shmem_segment_seal(shmem));
        (void) pmix_shmem_segment_detach(shmem);
    }
    PMIX_RELEASE(shmem);

    fprintf(stdout, "=== %d passed, %d failed ===\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
#endif
}
