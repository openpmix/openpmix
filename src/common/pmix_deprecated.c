/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* Symbols kept for programs built against earlier releases.
 *
 * A deprecated API keeps its symbol for as long as binaries built
 * against it may still run, even when the library has nothing left
 * behind it. Two kinds live here:
 *
 * - APIs with no remaining implementation, reduced to the least that
 *   keeps the symbol: a function that returns a status says
 *   PMIX_ERR_NOT_SUPPORTED, one that returns an object returns NULL,
 *   and one that returns nothing does nothing. See
 *   include/pmix_deprecated.h for what each replaced.
 *
 * - functions that the macros of an earlier release's headers call, so
 *   that a program built with those macros finds them when it loads. */

#include "src/include/pmix_config.h"

#include <string.h>

#include "pmix.h"

/* v5 resource usage statistics - replaced by the arrays of pmix_info_t
 * that PMIx_Process_monitor returns. Nothing creates one of these
 * structures any more, so there is nothing to release - but a program
 * that constructs one gets what PMIX_PROC_STATS_STATIC_INIT gives it. */

void PMIx_Proc_stats_construct(pmix_proc_stats_t *p)
{
    memset(p, 0, sizeof(*p));
    p->proc.rank = PMIX_RANK_UNDEF;
}

void PMIx_Proc_stats_destruct(pmix_proc_stats_t *p __pmix_attribute_unused__)
{
}

pmix_proc_stats_t *PMIx_Proc_stats_create(size_t n __pmix_attribute_unused__)
{
    return NULL;
}

void PMIx_Proc_stats_free(pmix_proc_stats_t *p __pmix_attribute_unused__,
                          size_t n __pmix_attribute_unused__)
{
}

void PMIx_Disk_stats_construct(pmix_disk_stats_t *p __pmix_attribute_unused__)
{
}

void PMIx_Disk_stats_destruct(pmix_disk_stats_t *p __pmix_attribute_unused__)
{
}

pmix_disk_stats_t *PMIx_Disk_stats_create(size_t n __pmix_attribute_unused__)
{
    return NULL;
}

void PMIx_Disk_stats_free(pmix_disk_stats_t *p __pmix_attribute_unused__,
                          size_t n __pmix_attribute_unused__)
{
}

void PMIx_Net_stats_construct(pmix_net_stats_t *p __pmix_attribute_unused__)
{
}

void PMIx_Net_stats_destruct(pmix_net_stats_t *p __pmix_attribute_unused__)
{
}

pmix_net_stats_t *PMIx_Net_stats_create(size_t n __pmix_attribute_unused__)
{
    return NULL;
}

void PMIx_Net_stats_free(pmix_net_stats_t *p __pmix_attribute_unused__,
                         size_t n __pmix_attribute_unused__)
{
}

void PMIx_Node_stats_construct(pmix_node_stats_t *p __pmix_attribute_unused__)
{
}

void PMIx_Node_stats_destruct(pmix_node_stats_t *p __pmix_attribute_unused__)
{
}

pmix_node_stats_t *PMIx_Node_stats_create(size_t n __pmix_attribute_unused__)
{
    return NULL;
}

void PMIx_Node_stats_free(pmix_node_stats_t *p __pmix_attribute_unused__,
                          size_t n __pmix_attribute_unused__)
{
}

/* The functions the PMIX_VALUE_*, PMIX_INFO_LOAD, PMIX_ARGV_*,
 * PMIX_INFO_LIST_* and PMIX_SETENV macros of PMIx v4.0.0 through v4.1.2
 * call. Those macros are compiled into the program, so a program built
 * with them needs these exact names, with these signatures, from the
 * library it loads. v4.1.3 stopped exporting them and its macros call
 * the PMIx_ functions instead, so without these a program built against
 * an earlier v4 release does not start with any later library: the
 * loader stops it with "undefined symbol: pmix_value_load".
 *
 * Each does what its PMIx_ equivalent does. They are not API, so they
 * are declared here rather than in a public header. Nine of the names
 * are macros in pmix_deprecated.h, mapping source that still calls them
 * onto the PMIx_ functions; those are undefined here so that the
 * functions can be defined. Test: test/unit/abi_v4_symbols.c. */

#undef pmix_argv_append_nosize
#undef pmix_argv_append_unique_nosize
#undef pmix_argv_prepend_nosize
#undef pmix_argv_split
#undef pmix_argv_join
#undef pmix_argv_count
#undef pmix_argv_copy
#undef pmix_argv_free
#undef pmix_setenv

PMIX_EXPORT void pmix_value_load(pmix_value_t *v, const void *data, pmix_data_type_t type);
PMIX_EXPORT pmix_status_t pmix_value_unload(pmix_value_t *kv, void **data, size_t *sz);
PMIX_EXPORT pmix_status_t pmix_value_xfer(pmix_value_t *dest, const pmix_value_t *src);
PMIX_EXPORT pmix_status_t pmix_argv_append_nosize(char ***argv, const char *arg);
PMIX_EXPORT pmix_status_t pmix_argv_append_unique_nosize(char ***argv, const char *arg);
PMIX_EXPORT pmix_status_t pmix_argv_prepend_nosize(char ***argv, const char *arg);
PMIX_EXPORT char **pmix_argv_split(const char *src_string, int delimiter);
PMIX_EXPORT char *pmix_argv_join(char **argv, int delimiter);
PMIX_EXPORT int pmix_argv_count(char **argv);
PMIX_EXPORT char **pmix_argv_copy(char **argv);
PMIX_EXPORT void pmix_argv_free(char **argv);
PMIX_EXPORT pmix_status_t pmix_setenv(const char *name, const char *value,
                                      bool overwrite, char ***env);
PMIX_EXPORT void *pmix_info_list_start(void);
PMIX_EXPORT pmix_status_t pmix_info_list_add(void *ptr, const char *key, void *value,
                                             pmix_data_type_t type);
PMIX_EXPORT pmix_status_t pmix_info_list_xfer(void *ptr, const pmix_info_t *info);
PMIX_EXPORT pmix_status_t pmix_info_list_convert(void *ptr, pmix_data_array_t *par);
PMIX_EXPORT void pmix_info_list_release(void *ptr);

/* v4.1.2's version returned nothing, so the status has nowhere to go */
void pmix_value_load(pmix_value_t *v, const void *data, pmix_data_type_t type)
{
    (void) PMIx_Value_load(v, data, type);
}

pmix_status_t pmix_value_unload(pmix_value_t *kv, void **data, size_t *sz)
{
    return PMIx_Value_unload(kv, data, sz);
}

pmix_status_t pmix_value_xfer(pmix_value_t *dest, const pmix_value_t *src)
{
    return PMIx_Value_xfer(dest, src);
}

pmix_status_t pmix_argv_append_nosize(char ***argv, const char *arg)
{
    return PMIx_Argv_append_nosize(argv, arg);
}

pmix_status_t pmix_argv_append_unique_nosize(char ***argv, const char *arg)
{
    return PMIx_Argv_append_unique_nosize(argv, arg);
}

pmix_status_t pmix_argv_prepend_nosize(char ***argv, const char *arg)
{
    return PMIx_Argv_prepend_nosize(argv, arg);
}

char **pmix_argv_split(const char *src_string, int delimiter)
{
    return PMIx_Argv_split(src_string, delimiter);
}

char *pmix_argv_join(char **argv, int delimiter)
{
    return PMIx_Argv_join(argv, delimiter);
}

int pmix_argv_count(char **argv)
{
    return PMIx_Argv_count(argv);
}

char **pmix_argv_copy(char **argv)
{
    return PMIx_Argv_copy(argv);
}

void pmix_argv_free(char **argv)
{
    PMIx_Argv_free(argv);
}

pmix_status_t pmix_setenv(const char *name, const char *value,
                          bool overwrite, char ***env)
{
    return PMIx_Setenv(name, value, overwrite, env);
}

void *pmix_info_list_start(void)
{
    return PMIx_Info_list_start();
}

pmix_status_t pmix_info_list_add(void *ptr, const char *key, void *value,
                                 pmix_data_type_t type)
{
    return PMIx_Info_list_add(ptr, key, value, type);
}

pmix_status_t pmix_info_list_xfer(void *ptr, const pmix_info_t *info)
{
    return PMIx_Info_list_xfer(ptr, info);
}

pmix_status_t pmix_info_list_convert(void *ptr, pmix_data_array_t *par)
{
    return PMIx_Info_list_convert(ptr, par);
}

void pmix_info_list_release(void *ptr)
{
    PMIx_Info_list_release(ptr);
}
