/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * bfrops_base_max_unpack_size is read in bytes, and the parameter it
 * replaces, ptl_base_max_msg_size, was in MBytes - so "100" meant to cap
 * messages at 100 MB caps them at 100 bytes, and the first startup message
 * is refused with a report that names something else. A setting from 1 to
 * 1M - 1 is therefore refused when the parameter is read: the process says
 * so and initialization fails. 0 (no limit) and anything from 1M up are
 * accepted, with or without a suffix.
 *
 * Each case initializes in a child of its own, since a process cannot
 * initialize twice, and reads what the child printed.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_tool.h"
#include "src/include/pmix_globals.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed, const char *detail)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        ++npass;
    } else {
        fprintf(stdout, "  FAIL: %s (%s)\n", name, detail);
        ++nfail;
    }
}

/* initialize as a tool that connects to nothing, with the parameter set to
 * value; answer whether init succeeded, and copy what the child wrote to
 * stderr into out */
static int try_init(const char *value, char *out, size_t outlen)
{
    int fds[2], status;
    pid_t pid;
    ssize_t n;
    size_t got = 0;

    if (0 != pipe(fds)) {
        perror("pipe");
        exit(1);
    }
    pid = fork();
    if (0 > pid) {
        perror("fork");
        exit(1);
    }
    if (0 == pid) {
        pmix_proc_t me;
        pmix_info_t info;
        pmix_status_t rc;

        close(fds[0]);
        dup2(fds[1], 2);
        setenv("PMIX_MCA_bfrops_base_max_unpack_size", value, 1);
        PMIX_INFO_LOAD(&info, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
        rc = PMIx_tool_init(&me, &info, 1);
        if (PMIX_SUCCESS == rc) {
            PMIx_tool_finalize();
        }
        _exit(PMIX_SUCCESS == rc ? 0 : 1);
    }
    close(fds[1]);
    memset(out, 0, outlen);
    while (got < outlen - 1 && 0 < (n = read(fds[0], out + got, outlen - 1 - got))) {
        got += (size_t) n;
    }
    close(fds[0]);
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && 0 == WEXITSTATUS(status);
}

static void expect(const char *value, int accepted)
{
    char out[8192], name[128], detail[256];
    int ok, said;

    ok = try_init(value, out, sizeof(out));
    said = (NULL != strstr(out, "smallest setting accepted is 1M"));
    snprintf(name, sizeof(name), "bfrops_base_max_unpack_size=%s is %s", value,
             accepted ? "accepted" : "refused, and says why");
    snprintf(detail, sizeof(detail), "init %s, %s", ok ? "succeeded" : "failed",
             said ? "reported as too small" : "not reported as too small");
    report(name, accepted ? (ok && !said) : (!ok && said), detail);
}

int main(int argc, char **argv)
{
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fprintf(stdout, "\n=== bfrops_base_max_unpack_size floor ===\n\n");

    /* a size meant in MBytes, given bare */
    expect("100", 0);
    expect("1", 0);
    /* one byte short of the floor */
    expect("1048575", 0);
    expect("1023K", 0);

    expect("0", 1);
    expect("1M", 1);
    expect("1048576", 1);
    expect("512M", 1);
#if SIZEOF_SIZE_T > 4
    expect("32G", 1);
#endif

    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
