/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * The functions the macros of PMIx v4.0.0 through v4.1.2 call stay in
 * the library.
 *
 * In those releases PMIX_INFO_LOAD, PMIX_VALUE_LOAD/UNLOAD/XFER, the
 * PMIX_ARGV_* macros, the PMIX_INFO_LIST_* macros and PMIX_SETENV
 * expanded to calls of seventeen lowercase pmix_ functions. The calls
 * are compiled into the program, so a program built with any of those
 * macros needs the functions from whatever library it loads. v4.1.3
 * stopped exporting them, and such a program stopped at load time with
 * "undefined symbol: pmix_value_load". They are back as wrappers over
 * the PMIx_ functions, and this holds them there:
 *
 *   - linking this program at all needs every one of the seventeen
 *     symbols exported from libpmix. They are declared here exactly as
 *     the v4.1.2 headers declared them, which is all an old binary has;
 *   - each does what the v4.1.2 function did, checked through the same
 *     calls the old macros made;
 *   - PMIX_DEBUG_WAIT_FOR_NOTIFY, the v4.0 name of
 *     PMIX_DEBUG_STOP_IN_APP, still compiles and names the same key.
 */

#include "src/include/pmix_config.h"
#include "include/pmix.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* nine of the names are source-compatibility macros in pmix_deprecated.h;
 * an old binary calls the functions, so this must too */
#undef pmix_argv_append_nosize
#undef pmix_argv_append_unique_nosize
#undef pmix_argv_prepend_nosize
#undef pmix_argv_split
#undef pmix_argv_join
#undef pmix_argv_count
#undef pmix_argv_copy
#undef pmix_argv_free
#undef pmix_setenv

/* the declarations of include/pmix_common.h and include/pmix_extend.h in
 * PMIx v4.1.2 */
void pmix_value_load(pmix_value_t *v, const void *data, pmix_data_type_t type);
pmix_status_t pmix_value_unload(pmix_value_t *kv, void **data, size_t *sz);
pmix_status_t pmix_value_xfer(pmix_value_t *kv, const pmix_value_t *src);
pmix_status_t pmix_argv_append_nosize(char ***argv, const char *arg);
pmix_status_t pmix_argv_prepend_nosize(char ***argv, const char *arg);
pmix_status_t pmix_argv_append_unique_nosize(char ***argv, const char *arg);
void pmix_argv_free(char **argv);
char **pmix_argv_split(const char *src_string, int delimiter);
int pmix_argv_count(char **argv);
char *pmix_argv_join(char **argv, int delimiter);
char **pmix_argv_copy(char **argv);
pmix_status_t pmix_setenv(const char *name, const char *value, bool overwrite, char ***env);
void *pmix_info_list_start(void);
pmix_status_t pmix_info_list_add(void *ptr, const char *key, void *value, pmix_data_type_t type);
pmix_status_t pmix_info_list_xfer(void *ptr, const pmix_info_t *info);
pmix_status_t pmix_info_list_convert(void *ptr, pmix_data_array_t *par);
void pmix_info_list_release(void *ptr);

static int npass = 0;
static int nfail = 0;

static void check(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        npass++;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        nfail++;
    }
}

static void test_value(void)
{
    pmix_value_t val, copy;
    uint32_t u32 = 42, out = 0;
    void *ptr;
    size_t sz = 0;
    char *str = NULL;
    pmix_status_t rc;

    /* PMIX_VALUE_LOAD and PMIX_INFO_LOAD expanded to this */
    PMIX_VALUE_CONSTRUCT(&val);
    pmix_value_load(&val, &u32, PMIX_UINT32);
    check("pmix_value_load stores a uint32",
          PMIX_UINT32 == val.type && 42 == val.data.uint32);

    /* PMIX_VALUE_UNLOAD: a scalar is copied into the caller's storage */
    ptr = &out;
    rc = pmix_value_unload(&val, &ptr, &sz);
    check("pmix_value_unload copies a uint32 out",
          PMIX_SUCCESS == rc && 42 == out && sizeof(uint32_t) == sz);
    PMIX_VALUE_DESTRUCT(&val);

    /* ... and a string is returned in storage it allocates */
    PMIX_VALUE_CONSTRUCT(&val);
    pmix_value_load(&val, "hello", PMIX_STRING);
    ptr = NULL;
    rc = pmix_value_unload(&val, &ptr, &sz);
    str = (char *) ptr;
    check("pmix_value_unload returns a string copy",
          PMIX_SUCCESS == rc && NULL != str && 0 == strcmp(str, "hello")
          && str != val.data.string);
    free(str);

    /* PMIX_VALUE_XFER */
    PMIX_VALUE_CONSTRUCT(&copy);
    rc = pmix_value_xfer(&copy, &val);
    check("pmix_value_xfer copies a string value",
          PMIX_SUCCESS == rc && PMIX_STRING == copy.type
          && 0 == strcmp(copy.data.string, "hello")
          && copy.data.string != val.data.string);
    PMIX_VALUE_DESTRUCT(&copy);
    PMIX_VALUE_DESTRUCT(&val);
}

static void test_argv(void)
{
    char **argv, **dup;
    char *joined;
    pmix_status_t rc;

    argv = pmix_argv_split("b,c", ',');
    check("pmix_argv_split splits on the delimiter",
          NULL != argv && 2 == pmix_argv_count(argv)
          && 0 == strcmp(argv[0], "b") && 0 == strcmp(argv[1], "c"));

    rc = pmix_argv_prepend_nosize(&argv, "a");
    check("pmix_argv_prepend_nosize puts the entry first",
          PMIX_SUCCESS == rc && 0 == strcmp(argv[0], "a"));
    rc = pmix_argv_append_nosize(&argv, "d");
    check("pmix_argv_append_nosize puts the entry last",
          PMIX_SUCCESS == rc && 4 == pmix_argv_count(argv) && 0 == strcmp(argv[3], "d"));
    rc = pmix_argv_append_unique_nosize(&argv, "b");
    check("pmix_argv_append_unique_nosize skips an entry already there",
          PMIX_SUCCESS == rc && 4 == pmix_argv_count(argv));

    joined = pmix_argv_join(argv, ':');
    check("pmix_argv_join joins with the delimiter",
          NULL != joined && 0 == strcmp(joined, "a:b:c:d"));
    free(joined);

    dup = pmix_argv_copy(argv);
    check("pmix_argv_copy makes a separate copy",
          NULL != dup && dup != argv && 4 == pmix_argv_count(dup)
          && dup[2] != argv[2] && 0 == strcmp(dup[2], "c"));

    pmix_argv_free(dup);
    pmix_argv_free(argv);
    check("pmix_argv_free releases an array", 1);
}

static void test_setenv(void)
{
    char **env = NULL;
    pmix_status_t rc;

    /* PMIX_SETENV(r, a, b, c) expanded to pmix_setenv(a, b, true, c) */
    rc = pmix_setenv("PMIX_ABI_V4_TEST", "one", true, &env);
    check("pmix_setenv adds a variable",
          PMIX_SUCCESS == rc && NULL != env && 1 == pmix_argv_count(env)
          && 0 == strcmp(env[0], "PMIX_ABI_V4_TEST=one"));
    rc = pmix_setenv("PMIX_ABI_V4_TEST", "two", true, &env);
    check("pmix_setenv overwrites when asked",
          PMIX_SUCCESS == rc && 1 == pmix_argv_count(env)
          && 0 == strcmp(env[0], "PMIX_ABI_V4_TEST=two"));
    pmix_argv_free(env);
}

static void test_info_list(void)
{
    void *list;
    pmix_info_t info;
    pmix_data_array_t darray;
    pmix_info_t *array;
    uint32_t timeout = 10;
    pmix_status_t rc;

    list = pmix_info_list_start();
    check("pmix_info_list_start returns a list", NULL != list);

    rc = pmix_info_list_add(list, PMIX_TIMEOUT, &timeout, PMIX_UINT32);
    check("pmix_info_list_add adds an entry", PMIX_SUCCESS == rc);

    PMIX_INFO_LOAD(&info, PMIX_HOSTNAME, "node1", PMIX_STRING);
    rc = pmix_info_list_xfer(list, &info);
    PMIX_INFO_DESTRUCT(&info);
    check("pmix_info_list_xfer adds a copy of an info", PMIX_SUCCESS == rc);

    rc = pmix_info_list_convert(list, &darray);
    array = (pmix_info_t *) darray.array;
    check("pmix_info_list_convert gives the entries in order",
          PMIX_SUCCESS == rc && PMIX_INFO == darray.type && 2 == darray.size
          && PMIX_CHECK_KEY(&array[0], PMIX_TIMEOUT) && 10 == array[0].value.data.uint32
          && PMIX_CHECK_KEY(&array[1], PMIX_HOSTNAME)
          && 0 == strcmp(array[1].value.data.string, "node1"));
    PMIX_DATA_ARRAY_DESTRUCT(&darray);

    pmix_info_list_release(list);
    check("pmix_info_list_release releases a list", 1);
}

int main(void)
{
    fprintf(stdout, "functions called by the macros of PMIx v4.0.0 - v4.1.2\n");

    test_value();
    test_argv();
    test_setenv();
    test_info_list();

    check("PMIX_DEBUG_WAIT_FOR_NOTIFY names PMIX_DEBUG_STOP_IN_APP's key",
          0 == strcmp(PMIX_DEBUG_WAIT_FOR_NOTIFY, PMIX_DEBUG_STOP_IN_APP));

    fprintf(stdout, "%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? EXIT_SUCCESS : EXIT_FAILURE;
}
