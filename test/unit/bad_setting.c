/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * An init function fails if one of PMIx's own parameters is given a value
 * it cannot have, whichever framework the parameter belongs to and although
 * few registrations look at what they are returned. A parameter of another
 * project is not PMIx's to judge.
 *
 * Each case is a process of its own, as what it looks at is read once.
 */

#include "src/include/pmix_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/include/pmix_globals.h"

static int npass = 0;
static int nfail = 0;

static pmix_status_t init_server(void)
{
    static pmix_server_module_t module = {0};
    pmix_status_t rc = PMIx_server_init(&module, NULL, 0);

    if (PMIX_SUCCESS == rc) {
        PMIx_server_finalize();
    }
    return rc;
}

static pmix_status_t init_tool(void)
{
    pmix_info_t info;
    pmix_proc_t me;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    rc = PMIx_tool_init(&me, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS == rc) {
        PMIx_tool_finalize();
    }
    return rc;
}

static void check(const char *role, pmix_status_t (*init)(void), const char *name,
                  const char *value, bool good)
{
    int status = -1;
    bool ok;
    pid_t pid;

    fflush(NULL);
    pid = fork();
    if (0 == pid) {
        setenv(name, value, 1);
        _exit((PMIX_SUCCESS == init()) ? 0 : 7);
    }
    ok = (0 < pid && pid == waitpid(pid, &status, 0) && WIFEXITED(status) &&
          (good ? 0 : 7) == WEXITSTATUS(status));
    fprintf(stdout, "  %s: %s with %s=\"%s\" %s\n", ok ? "PASS" : "FAIL", role, name, value,
            good ? "starts" : "does not start");
    if (ok) {
        ++npass;
    } else {
        ++nfail;
    }
}

int main(int argc, char **argv)
{
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    check("a server", init_server, "PMIX_MCA_ptl_base_max_msg_size", "16", true);
    check("a server", init_server, "PMIX_MCA_ptl_base_max_msg_size", "16x", false);
    check("a server", init_server, "PMIX_MCA_ptl_base_max_msg_size", "", false);
    check("a server", init_server, "PMIX_MCA_pmix_ptl_base_max_msg_size", "words", false);
    /* one that only a server has */
    check("a server", init_server, "PMIX_MCA_pstat_base_max_monitors_per_peer", "many", false);
    check("a server", init_server, "PMIX_MCA_no_such_parameter", "words", true);
    check("a server", init_server, "OTHER_MCA_ptl_base_max_msg_size", "words", true);

    check("a tool", init_tool, "PMIX_MCA_ptl_base_max_msg_size", "16", true);
    check("a tool", init_tool, "PMIX_MCA_ptl_base_max_msg_size", "16x", false);

    fprintf(stdout, "bad_setting: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
