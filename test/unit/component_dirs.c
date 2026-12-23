/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Which directories a process looks for components in.
 *
 * A process running as root holds two of them to the rule its parameter
 * files are held to: the one under its home directory is left out if
 * others can write it, and one the mca_base_component_path parameter names
 * is an error. A process that is not root checks neither. Each case runs
 * in a child, with a scratch directory in the two roles.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "src/mca/base/pmix_base.h"
#include "src/runtime/pmix_rte.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define OTHER_UID 65534

static int nfail = 0;

/* how a child reports */
#define OPENED   0 /* and the directory is searched */
#define LEFT_OUT 1 /* opened, without the directory */
#define REFUSED  2 /* not opened */

static int open_in_child(const char *home, const char *named, const char *look)
{
    pid_t pid = fork();
    int status = 0;

    if (0 > pid) {
        return -1;
    }
    if (0 == pid) {
        alarm(30);
        setenv("HOME", home, 1);
        if (NULL == named) {
            unsetenv("PMIX_MCA_mca_base_component_path");
        } else {
            setenv("PMIX_MCA_mca_base_component_path", named, 1);
        }
        if (PMIX_SUCCESS != pmix_init_util(NULL, 0, NULL)) {
            /* it is refused each time, not only the first */
            _exit((PMIX_SUCCESS != pmix_init_util(NULL, 0, NULL)) ? REFUSED : -1);
        }
        _exit((NULL != strstr(pmix_mca_base_component_path, look)) ? OPENED : LEFT_OUT);
    }
    if (pid != waitpid(pid, &status, 0) || !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

static void check(const char *name, int got, int want)
{
    fprintf(stdout, "  %s: %s\n", (got == want) ? "PASS" : "FAIL", name);
    if (got != want) {
        fprintf(stdout, "        (got %d, wanted %d)\n", got, want);
        ++nfail;
    }
    fflush(stdout);
}

int main(int argc, char **argv)
{
    char home[] = "/tmp/pmix-component-dirs-XXXXXX";
    char dot[256], dir[300], link[300], *list, *list2;
    /* what an unsound directory comes to */
#if PMIX_WANT_HOME_CONFIG_FILES
    int as_home = (0 == geteuid()) ? LEFT_OUT : OPENED;
#endif
    int as_named = (0 == geteuid()) ? REFUSED : OPENED;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

#if !PMIX_HAVE_PDL_SUPPORT
    fprintf(stdout, "this PMIx loads no components at run time\n");
    return 77;
#endif
    fprintf(stdout, "\n=== component directories, %s ===\n\n",
            (0 == geteuid()) ? "as root" : "not as root");
    fflush(stdout);
    if (NULL == mkdtemp(home)) {
        return 1;
    }
    snprintf(dot, sizeof(dot), "%s/.pmix", home);
    snprintf(dir, sizeof(dir), "%s/components", dot);
    if (0 != mkdir(dot, 0755) || 0 != mkdir(dir, 0755) ||
        0 > asprintf(&list, "/nonexistent%c%s", PMIX_ENV_SEP, dir) ||
        0 > asprintf(&list2, "/nonexistent;pmix@%s", dir)) {
        return 1;
    }
    snprintf(link, sizeof(link), "%s/link", home);
    if (0 != symlink(dir, link)) {
        return 1;
    }

    (void) chmod(dir, 0755);
#if PMIX_WANT_HOME_CONFIG_FILES
    check("a sound home directory is searched", open_in_child(home, NULL, dir), OPENED);
#endif
    check("a sound named directory is searched", open_in_child("/nonexistent", dir, dir), OPENED);

    (void) chmod(dir, 0777);
#if PMIX_WANT_HOME_CONFIG_FILES
    check("a home directory anyone can write", open_in_child(home, NULL, dir), as_home);
#endif
    check("a named directory anyone can write", open_in_child("/nonexistent", dir, dir),
          as_named);
    check("...and after another in the list", open_in_child("/nonexistent", list, dir), as_named);
    check("...and named for a project", open_in_child("/nonexistent", list2, dir), as_named);
    check("...and through a link", open_in_child("/nonexistent", link, link), as_named);

    (void) chmod(dir, 01777);
    check("a named directory anyone can write, with the sticky bit",
          open_in_child("/nonexistent", dir, dir), as_named);

    (void) chmod(dir, 0775);
    check("a named directory its group can write", open_in_child("/nonexistent", dir, dir),
          as_named);

    (void) chmod(dir, 0755);
    check("a sound directory named for a project", open_in_child("/nonexistent", list2, dir),
          OPENED);
    check("a sound directory named through a link", open_in_child("/nonexistent", link, link),
          OPENED);
    (void) chmod(dot, 0777);
    check("a named directory in one anyone can write", open_in_child("/nonexistent", dir, dir),
          as_named);
    check("...and through a link that is not", open_in_child("/nonexistent", link, link),
          as_named);
    (void) chmod(dot, 0755);

    if (0 == geteuid()) {
        if (0 == chown(dir, OTHER_UID, (gid_t) -1)) {
            check("a named directory another user owns", open_in_child("/nonexistent", dir, dir),
                  REFUSED);
        }
    }

    free(list);
    free(list2);
    unlink(link);
    rmdir(dir);
    rmdir(dot);
    rmdir(home);
    fprintf(stdout, "\n%d failed\n", nfail);
    return (0 == nfail) ? 0 : 1;
}
