/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2019      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022      IBM Corporation.  All rights reserved.
 * Copyright (c) 2022      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif

#include "pmix.h"

#include "src/include/pmix_globals.h"
#include "src/mca/pcompress/pcompress.h"
#include "src/mca/pcompress/base/base.h"
#include "src/mca/preg/preg.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_show_help.h"
#include "src/hwloc/pmix_hwloc.h"

#include "src/mca/bfrops/base/base.h"
#include "src/mca/bfrops/base/bfrop_base_tma.h"

char* pmix_bfrops_base_get_components(void)
{
    pmix_bfrops_base_active_module_t *mod;
    char *ptr, **list=NULL, *tmp;

    // cycle across the available components
    PMIX_LIST_FOREACH(mod, &pmix_bfrops_globals.actives, pmix_bfrops_base_active_module_t) {
        ptr = strrchr(mod->component->base.pmix_mca_component_name, 'v');
        if (NULL == ptr) {
            /* every component is named "vNN", but do not turn a naming
             * slip in a new component into a NULL dereference here */
            continue;
        }
        ++ptr;
        pmix_asprintf(&tmp, "PMIX_SERVER_URI%s", ptr);
        PMIx_Argv_append_nosize(&list, tmp);
        free(tmp);
    }
    tmp = PMIx_Argv_join(list, ':');
    PMIx_Argv_free(list);
    return tmp;
}

bool pmix_bfrops_base_value_is_null_object(const pmix_value_t *v)
{
    if (NULL == v) {
        return true;
    }
    switch (v->type) {
    case PMIX_PROC:
    case PMIX_PROC_NSPACE:
        return (NULL == v->data.proc);
    case PMIX_PROC_INFO:
        return (NULL == v->data.pinfo);
    case PMIX_DATA_ARRAY:
        return (NULL == v->data.darray);
    case PMIX_COORD:
        return (NULL == v->data.coord);
    case PMIX_TOPO:
        return (NULL == v->data.topo);
    case PMIX_PROC_CPUSET:
        return (NULL == v->data.cpuset);
    case PMIX_GEOMETRY:
        return (NULL == v->data.geometry);
    case PMIX_DEVICE:
        return (NULL == v->data.device);
    case PMIX_DEVICE_DIST:
        return (NULL == v->data.devdist);
    case PMIX_ENDPOINT:
        return (NULL == v->data.endpoint);
    case PMIX_RESOURCE_UNIT:
        return (NULL == v->data.resunit);
    case PMIX_NODE_PID:
        return (NULL == v->data.nodepid);
    case PMIX_REGEX2:
        return (NULL == v->data.regex2);
    case PMIX_REGATTR:
    case PMIX_DATA_BUFFER:
        return (NULL == v->data.ptr);
    default:
        /* the scalar types keep their payload in the union itself, and
         * the string and byte-object types already handle a NULL
         * everywhere they are read */
        return false;
    }
}

/* Returns the status of the load rather than swallowing it.  It used to
 * return void, so a value that failed to copy - a data array or a regex
 * that could not be allocated, a type this switch does not know - left
 * the pmix_value_t holding whatever the construct put there and told
 * nobody.  Every caller above it reported success, which is how a key can
 * go missing from a namespace registration with nothing logged. */
pmix_status_t pmix_bfrops_base_value_load(pmix_value_t *v,
                                          const void *data,
                                          pmix_data_type_t type)
{
    pmix_byte_object_t *bo;
    pmix_proc_info_t *pi;
    pmix_envar_t *envar;
    pmix_data_array_t *darray;
    pmix_status_t rc;
    pmix_coord_t *coord;
    pmix_regattr_t *regattr;
    pmix_topology_t *topo;
    pmix_cpuset_t *cpuset;
    pmix_geometry_t *geometry;
    pmix_endpoint_t *endpoint;
    pmix_device_t *device;
    pmix_resource_unit_t *resunit;
    pmix_device_distance_t *devdist;
    pmix_data_buffer_t *dbuf;
    pmix_nspace_t *nspace;
    pmix_node_pid_t *ndpidptr;

    rc = PMIX_SUCCESS;
    v->type = type;
    if (NULL == data) {
        /* just set the fields to zero */
        memset(&v->data, 0, sizeof(v->data));
        if (PMIX_BOOL == type) {
            v->data.flag = true; // existence of the attribute indicates true unless specified different
        }
    } else {
        switch (type) {
        case PMIX_UNDEF:
            break;
        case PMIX_BOOL:
            memcpy(&(v->data.flag), data, 1);
            break;
        case PMIX_BYTE:
            memcpy(&(v->data.byte), data, 1);
            break;
        case PMIX_STRING:
            v->data.string = strdup(data);
            break;
        case PMIX_SIZE:
            memcpy(&(v->data.size), data, sizeof(size_t));
            break;
        case PMIX_PID:
            memcpy(&(v->data.pid), data, sizeof(pid_t));
            break;
        case PMIX_INT:
            memcpy(&(v->data.integer), data, sizeof(int));
            break;
        case PMIX_INT8:
            memcpy(&(v->data.int8), data, 1);
            break;
        case PMIX_INT16:
            memcpy(&(v->data.int16), data, 2);
            break;
        case PMIX_INT32:
            memcpy(&(v->data.int32), data, 4);
            break;
        case PMIX_INT64:
            memcpy(&(v->data.int64), data, 8);
            break;
        case PMIX_UINT:
            memcpy(&(v->data.uint), data, sizeof(int));
            break;
        case PMIX_UINT8:
            memcpy(&(v->data.uint8), data, 1);
            break;
        case PMIX_UINT16:
        case PMIX_STOR_ACCESS_TYPE:
            memcpy(&(v->data.uint16), data, 2);
            break;
        case PMIX_UINT32:
            memcpy(&(v->data.uint32), data, 4);
            break;
        case PMIX_UINT64:
        case PMIX_STOR_MEDIUM:
        case PMIX_STOR_ACCESS:
        case PMIX_STOR_PERSIST:
            memcpy(&(v->data.uint64), data, 8);
            break;
        case PMIX_FLOAT:
            memcpy(&(v->data.fval), data, sizeof(float));
            break;
        case PMIX_DOUBLE:
            memcpy(&(v->data.dval), data, sizeof(double));
            break;
        case PMIX_TIMEVAL:
            memcpy(&(v->data.tv), data, sizeof(struct timeval));
            break;
        case PMIX_TIME:
            memcpy(&(v->data.time), data, sizeof(time_t));
            break;
        case PMIX_STATUS:
            memcpy(&(v->data.status), data, sizeof(pmix_status_t));
            break;
        case PMIX_PROC_RANK:
            memcpy(&(v->data.rank), data, sizeof(pmix_rank_t));
            break;
        case PMIX_PROC_NSPACE:
            nspace = (pmix_nspace_t *) data;
            v->data.nspace = (pmix_nspace_t *) pmix_calloc(1, sizeof(pmix_nspace_t));
            if (NULL == v->data.nspace) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                return PMIX_ERR_NOMEM;
            }
            PMIX_LOAD_NSPACE(*(v->data.nspace), *nspace);
            break;
        case PMIX_PROC:
            PMIX_PROC_CREATE(v->data.proc, 1);
            if (NULL == v->data.proc) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                return PMIX_ERR_NOMEM;
            }
            memcpy(v->data.proc, data, sizeof(pmix_proc_t));
            break;
        case PMIX_BYTE_OBJECT:
        case PMIX_COMPRESSED_STRING:
        case PMIX_COMPRESSED_BYTE_OBJECT:
            bo = (pmix_byte_object_t *) data;
            v->data.bo.bytes = (char *) pmix_calloc(bo->size, sizeof(char));
            if (NULL == v->data.bo.bytes) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                return PMIX_ERR_NOMEM;
            }
            if (0 < bo->size) {
                memcpy(v->data.bo.bytes, bo->bytes, bo->size);
            }
            memcpy(&(v->data.bo.size), &bo->size, sizeof(size_t));
            break;
        case PMIX_PERSIST:
            memcpy(&(v->data.persist), data, sizeof(pmix_persistence_t));
            break;
        case PMIX_SCOPE:
            memcpy(&(v->data.scope), data, sizeof(pmix_scope_t));
            break;
        case PMIX_DATA_RANGE:
            memcpy(&(v->data.range), data, sizeof(pmix_data_range_t));
            break;
        case PMIX_PROC_STATE:
            memcpy(&(v->data.state), data, sizeof(pmix_proc_state_t));
            break;
        case PMIX_PROC_INFO:
            PMIX_PROC_INFO_CREATE(v->data.pinfo, 1);
            if (NULL == v->data.pinfo) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                return PMIX_ERR_NOMEM;
            }
            pi = (pmix_proc_info_t *) data;
            memcpy(&(v->data.pinfo->proc), &pi->proc, sizeof(pmix_proc_t));
            if (NULL != pi->hostname) {
                v->data.pinfo->hostname = strdup(pi->hostname);
            }
            if (NULL != pi->executable_name) {
                v->data.pinfo->executable_name = strdup(pi->executable_name);
            }
            memcpy(&(v->data.pinfo->pid), &pi->pid, sizeof(pid_t));
            memcpy(&(v->data.pinfo->exit_code), &pi->exit_code, sizeof(int));
            break;
        case PMIX_DATA_ARRAY:
            darray = (pmix_data_array_t *) data;
            rc = pmix_bfrops_base_copy_darray(&v->data.darray, darray, PMIX_DATA_ARRAY);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_POINTER:
            v->data.ptr = (void *) data;
            break;
        case PMIX_ALLOC_DIRECTIVE:
            memcpy(&(v->data.adir), data, sizeof(pmix_alloc_directive_t));
            break;
        case PMIX_RESBLOCK_DIRECTIVE:
            memcpy(&(v->data.rbdir), data, sizeof(pmix_resource_block_directive_t));
            break;
        case PMIX_ALLOC_INHERIT:
            memcpy(&(v->data.inheritance), data, sizeof(pmix_alloc_inheritance_t));
            break;
        case PMIX_ENVAR:
            envar = (pmix_envar_t *) data;
            if (NULL != envar->envar) {
                v->data.envar.envar = strdup(envar->envar);
            }
            if (NULL != envar->value) {
                v->data.envar.value = strdup(envar->value);
            }
            v->data.envar.separator = envar->separator;
            break;
        case PMIX_COORD:
            coord = (pmix_coord_t *) data;
            rc = pmix_bfrops_base_copy_coord(&v->data.coord, coord, PMIX_COORD);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_LINK_STATE:
            memcpy(&(v->data.linkstate), data, sizeof(pmix_link_state_t));
            break;
        case PMIX_JOB_STATE:
            memcpy(&(v->data.jstate), data, sizeof(pmix_job_state_t));
            break;
        case PMIX_INFO_DIRECTIVES:
            memcpy(&(v->data.infodirs), data, sizeof(pmix_info_directives_t));
            break;
        case PMIX_DATA_TYPE:
            memcpy(&(v->data.dtype), data, sizeof(pmix_data_type_t));
            break;
        case PMIX_IOF_CHANNEL:
            memcpy(&(v->data.channel), data, sizeof(pmix_iof_channel_t));
            break;
        case PMIX_TOPO:
            topo = (pmix_topology_t *) data;
            /* a copy, never the caller's own struct: the value releases
             * what it holds */
            v->data.topo = NULL;
            rc = pmix_bfrops_base_copy_topology(&v->data.topo, topo, PMIX_TOPO);
            break;
        case PMIX_PROC_CPUSET:
            cpuset = (pmix_cpuset_t *) data;
            /* a copy, never the caller's own struct: the value releases
             * what it holds */
            v->data.cpuset = NULL;
            rc = pmix_bfrops_base_copy_cpuset(&v->data.cpuset, cpuset, PMIX_PROC_CPUSET);
            break;
        case PMIX_LOCTYPE:
            memcpy(&(v->data.locality), data, sizeof(pmix_locality_t));
            break;
        case PMIX_GEOMETRY:
            geometry = (pmix_geometry_t *) data;
            rc = pmix_bfrops_base_copy_geometry(&v->data.geometry, geometry, PMIX_GEOMETRY);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_DEVTYPE:
            memcpy(&(v->data.devtype), data, sizeof(pmix_device_type_t));
            break;
        case PMIX_DEVICE:
            device = (pmix_device_t *) data;
            rc = pmix_bfrops_base_copy_device(&v->data.device, device, PMIX_DEVICE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_RESOURCE_UNIT:
            resunit = (pmix_resource_unit_t *) data;
            rc = pmix_bfrops_base_copy_resunit(&v->data.resunit, resunit, PMIX_RESOURCE_UNIT);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_DEVICE_DIST:
            devdist = (pmix_device_distance_t *) data;
            rc = pmix_bfrops_base_copy_devdist(&v->data.devdist, devdist, PMIX_DEVICE_DIST);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_ENDPOINT:
            endpoint = (pmix_endpoint_t *) data;
            rc = pmix_bfrops_base_copy_endpoint(&v->data.endpoint, endpoint, PMIX_ENDPOINT);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_REGATTR:
            regattr = (pmix_regattr_t *) data;
            rc = pmix_bfrops_base_copy_regattr((pmix_regattr_t **) &v->data.ptr, regattr,
                                               PMIX_REGATTR);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_REGEX:
            /* load it into the byte object */
            rc = pmix_preg.copy(&v->data.bo.bytes, &v->data.bo.size, (char *) data);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_DATA_BUFFER:
            dbuf = (pmix_data_buffer_t *) data;
            PMIX_DATA_BUFFER_CREATE(v->data.dbuf);
            rc = PMIx_Data_copy_payload(v->data.dbuf, dbuf);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_NODE_PID:
            ndpidptr = (pmix_node_pid_t*)data;
            rc = pmix_bfrops_base_copy_nodepid(&v->data.nodepid, ndpidptr, PMIX_NODE_PID);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        case PMIX_REGEX2: {
            pmix_regex2_t *rx2ptr = (pmix_regex2_t *) data;
            rc = pmix_bfrops_base_copy_regex2(&v->data.regex2, rx2ptr, PMIX_REGEX2);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            break;
        }

        default:
            /* A type this switch does not store is a value the caller
             * asked for and did not get.  Saying so is the point of the
             * status: silence here is indistinguishable from success, and
             * the entry still goes onto the list carrying nothing. */
            memset(&v->data, 0, sizeof(v->data));
            rc = PMIX_ERR_NOT_SUPPORTED;
            break;
        }
    }
    return rc;
}

pmix_status_t pmix_bfrops_base_value_unload(pmix_value_t *kv, void **data, size_t *sz)
{
    pmix_status_t rc;
    pmix_envar_t *envar;
    pmix_data_array_t **darray;
    pmix_regattr_t *regattr, *r;
    pmix_node_pid_t *ndpidptr, *ndpd;
    int n;
    pmix_data_type_t simple[] = {
        PMIX_BOOL,
        PMIX_BYTE,
        PMIX_SIZE,
        PMIX_PID,
        PMIX_INT,
        PMIX_INT8,
        PMIX_INT16,
        PMIX_INT32,
        PMIX_INT64,
        PMIX_UINT,
        PMIX_UINT8,
        PMIX_UINT16,
        PMIX_UINT32,
        PMIX_UINT64,
        PMIX_FLOAT,
        PMIX_DOUBLE,
        PMIX_STATUS,
        PMIX_PROC_NSPACE,
        PMIX_PROC_RANK,
        PMIX_STOR_ACCESS_TYPE,
        PMIX_STOR_MEDIUM,
        PMIX_STOR_ACCESS,
        PMIX_STOR_PERSIST,
        PMIX_TIMEVAL,
        PMIX_TIME,
        PMIX_PROC,
        PMIX_PERSIST,
        PMIX_SCOPE,
        PMIX_DATA_RANGE,
        PMIX_PROC_STATE,
        PMIX_POINTER,
        PMIX_ALLOC_DIRECTIVE,
        PMIX_RESBLOCK_DIRECTIVE,
        PMIX_ALLOC_INHERIT,
        PMIX_LINK_STATE,
        PMIX_JOB_STATE,
        PMIX_LOCTYPE,
        PMIX_DEVTYPE,
        PMIX_INFO_DIRECTIVES,
        PMIX_DATA_TYPE,
        PMIX_IOF_CHANNEL,

        PMIX_UNDEF
    };

    rc = PMIX_SUCCESS;
    if (NULL == kv || NULL == data || NULL == sz) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (NULL == *data) {
        // if the value contains a simple data type, then this is an error
        for (n=0; PMIX_UNDEF != simple[n]; n++) {
            if (kv->type == simple[n]) {
                return PMIX_ERR_BAD_PARAM;
            }
        }
    }
    /* an object that is not there unloads as no bytes; see
     * pmix_bfrops_base_value_is_null_object() */
    if (pmix_bfrops_base_value_is_null_object(kv)) {
        *data = NULL;
        *sz = 0;
        return PMIX_SUCCESS;
    }

    switch (kv->type) {
        case PMIX_UNDEF:
            rc = PMIX_ERR_UNKNOWN_DATA_TYPE;
            break;
        case PMIX_BOOL:
            memcpy(*data, &(kv->data.flag), sizeof(bool));
            *sz = sizeof(bool);
            break;
        case PMIX_BYTE:
            memcpy(*data, &(kv->data.byte), sizeof(uint8_t));
            *sz = sizeof(uint8_t);
            break;
        case PMIX_STRING:
            if (NULL != kv->data.string) {
                *data = strdup(kv->data.string);
                *sz = strlen(kv->data.string);
            }
            break;
        case PMIX_SIZE:
            memcpy(*data, &(kv->data.size), sizeof(size_t));
            *sz = sizeof(size_t);
            break;
        case PMIX_PID:
            memcpy(*data, &(kv->data.pid), sizeof(pid_t));
            *sz = sizeof(pid_t);
            break;
        case PMIX_UINT:
        case PMIX_INT:
            memcpy(*data, &(kv->data.integer), sizeof(int));
            *sz = sizeof(int);
            break;
        case PMIX_UINT8:
        case PMIX_INT8:
            memcpy(*data, &(kv->data.int8), sizeof(int8_t));
            *sz = sizeof(int8_t);
            break;
        case PMIX_UINT16:
        case PMIX_INT16:
        case PMIX_STOR_ACCESS_TYPE:
            memcpy(*data, &(kv->data.int16), sizeof(int16_t));
            *sz = sizeof(int16_t);
            break;
        case PMIX_UINT32:
        case PMIX_INT32:
            memcpy(*data, &(kv->data.int32), sizeof(int32_t));
            *sz = sizeof(int32_t);
            break;
        case PMIX_UINT64:
        case PMIX_INT64:
        case PMIX_STOR_MEDIUM:
        case PMIX_STOR_ACCESS:
        case PMIX_STOR_PERSIST:
            memcpy(*data, &(kv->data.int64), sizeof(int64_t));
            *sz = sizeof(int64_t);
            break;
        case PMIX_FLOAT:
            memcpy(*data, &(kv->data.fval), sizeof(float));
            *sz = sizeof(float);
            break;
        case PMIX_DOUBLE:
            memcpy(*data, &(kv->data.dval), sizeof(double));
            *sz = sizeof(double);
            break;
        case PMIX_TIMEVAL:
            memcpy(*data, &(kv->data.tv), sizeof(struct timeval));
            *sz = sizeof(struct timeval);
            break;
        case PMIX_TIME:
            memcpy(*data, &(kv->data.time), sizeof(time_t));
            *sz = sizeof(time_t);
            break;
        case PMIX_STATUS:
            memcpy(*data, &(kv->data.status), sizeof(pmix_status_t));
            *sz = sizeof(pmix_status_t);
            break;
        case PMIX_PROC_RANK:
            memcpy(*data, &(kv->data.rank), sizeof(pmix_rank_t));
            *sz = sizeof(pmix_rank_t);
            break;
        case PMIX_PROC_NSPACE:
            PMIX_LOAD_NSPACE(*data, *kv->data.nspace);
            *sz = strlen(*kv->data.nspace);
            break;
        case PMIX_PROC:
            PMIX_XFER_PROCID(*data, kv->data.proc);
            *sz = sizeof(pmix_proc_t);
            break;
        case PMIX_BYTE_OBJECT:
        case PMIX_COMPRESSED_STRING:
        case PMIX_COMPRESSED_BYTE_OBJECT:
        case PMIX_REGEX:
            if (NULL != kv->data.bo.bytes && 0 < kv->data.bo.size) {
                rc = pmix_bfrops_base_copy_bo((pmix_byte_object_t**)data, &kv->data.bo, PMIX_BYTE_OBJECT);
                if (PMIX_SUCCESS == rc) {
                    *sz = sizeof(pmix_byte_object_t);
                } else {
                    *data = NULL;
                    *sz = 0;
                }
            } else {
                *data = NULL;
                *sz = 0;
            }
            break;
        case PMIX_PERSIST:
            memcpy(*data, &(kv->data.persist), sizeof(pmix_persistence_t));
            *sz = sizeof(pmix_persistence_t);
            break;
        case PMIX_SCOPE:
            memcpy(*data, &(kv->data.scope), sizeof(pmix_scope_t));
            *sz = sizeof(pmix_scope_t);
            break;
        case PMIX_DATA_RANGE:
            memcpy(*data, &(kv->data.range), sizeof(pmix_data_range_t));
            *sz = sizeof(pmix_data_range_t);
            break;
        case PMIX_PROC_STATE:
            memcpy(*data, &(kv->data.state), sizeof(pmix_proc_state_t));
            *sz = sizeof(pmix_proc_state_t);
            break;
        case PMIX_PROC_INFO:
            rc = pmix_bfrops_base_copy_pinfo((pmix_proc_info_t **) data, kv->data.pinfo,
                                             PMIX_PROC_INFO);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_proc_info_t);
            }
            break;
        case PMIX_DATA_ARRAY:
            darray = (pmix_data_array_t **) data;
            rc = pmix_bfrops_base_copy_darray(darray, kv->data.darray, PMIX_DATA_ARRAY);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_data_array_t);
            }
            break;
        case PMIX_POINTER:
            *data = (void *) kv->data.ptr;
            *sz = sizeof(void *);
            break;
        case PMIX_ALLOC_DIRECTIVE:
            memcpy(*data, &(kv->data.adir), sizeof(pmix_alloc_directive_t));
            *sz = sizeof(pmix_alloc_directive_t);
            break;
        case PMIX_RESBLOCK_DIRECTIVE:
            memcpy(*data, &(kv->data.rbdir), sizeof(pmix_resource_block_directive_t));
            *sz = sizeof(pmix_resource_block_directive_t);
            break;
        case PMIX_ALLOC_INHERIT:
            memcpy(*data, &(kv->data.inheritance), sizeof(pmix_alloc_inheritance_t));
            *sz = sizeof(pmix_alloc_inheritance_t);
            break;
        case PMIX_ENVAR:
            PMIX_ENVAR_CREATE(envar, 1);
            if (NULL == envar) {
                return PMIX_ERR_NOMEM;
            }
            if (NULL != kv->data.envar.envar) {
                envar->envar = strdup(kv->data.envar.envar);
            }
            if (NULL != kv->data.envar.value) {
                envar->value = strdup(kv->data.envar.value);
            }
            envar->separator = kv->data.envar.separator;
            *data = envar;
            *sz = sizeof(pmix_envar_t);
            break;
        case PMIX_COORD:
            rc = pmix_bfrops_base_copy_coord((pmix_coord_t **) data, kv->data.coord, PMIX_COORD);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_coord_t);
            }
            break;
        case PMIX_LINK_STATE:
            memcpy(*data, &(kv->data.linkstate), sizeof(pmix_link_state_t));
            *sz = sizeof(pmix_link_state_t);
            break;
        case PMIX_JOB_STATE:
            memcpy(*data, &(kv->data.jstate), sizeof(pmix_job_state_t));
            *sz = sizeof(pmix_job_state_t);
            break;
        case PMIX_INFO_DIRECTIVES:
            memcpy(*data, &(kv->data.infodirs), sizeof(pmix_info_directives_t));
            *sz = sizeof(pmix_info_directives_t);
            break;
        case PMIX_DATA_TYPE:
            memcpy(*data, &(kv->data.dtype), sizeof(pmix_data_type_t));
            *sz = sizeof(pmix_data_type_t);
            break;
        case PMIX_IOF_CHANNEL:
            memcpy(*data, &(kv->data.channel), sizeof(pmix_iof_channel_t));
            *sz = sizeof(pmix_iof_channel_t);
            break;
        case PMIX_TOPO:
            rc = pmix_bfrops_base_copy_topology((pmix_topology_t **) data, kv->data.topo,
                                                PMIX_TOPO);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_topology_t);
            } else if (PMIX_ERR_INIT == rc || PMIX_ERR_NOT_SUPPORTED == rc) {
                *data = pmix_calloc(1, sizeof(pmix_topology_t));
                if (NULL == *data) {
                    rc = PMIX_ERR_NOMEM;
                    break;
                }
                memcpy(*data, kv->data.topo, sizeof(pmix_topology_t));
                *sz = sizeof(pmix_topology_t);
                rc = PMIX_SUCCESS;
            }
            break;
        case PMIX_PROC_CPUSET:
            rc = pmix_bfrops_base_copy_cpuset((pmix_cpuset_t **) data, kv->data.cpuset,
                                              PMIX_PROC_CPUSET);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_cpuset_t);
            } else if (PMIX_ERR_INIT == rc || PMIX_ERR_NOT_SUPPORTED == rc) {
                *data = pmix_calloc(1, sizeof(pmix_cpuset_t));
                if (NULL == *data) {
                    rc = PMIX_ERR_NOMEM;
                    break;
                }
                memcpy(*data, kv->data.cpuset, sizeof(pmix_cpuset_t));
                *sz = sizeof(pmix_cpuset_t);
                rc = PMIX_SUCCESS;
            }
            break;
        case PMIX_LOCTYPE:
            memcpy(*data, &(kv->data.locality), sizeof(pmix_locality_t));
            *sz = sizeof(pmix_locality_t);
            break;
        case PMIX_GEOMETRY:
            rc = pmix_bfrops_base_copy_geometry((pmix_geometry_t **) data, kv->data.geometry,
                                                PMIX_GEOMETRY);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_geometry_t);
            }
            break;
        case PMIX_DEVTYPE:
            memcpy(*data, &(kv->data.devtype), sizeof(pmix_device_type_t));
            *sz = sizeof(pmix_device_type_t);
            break;
        case PMIX_DEVICE:
            rc = pmix_bfrops_base_copy_device((pmix_device_t **) data, kv->data.device,
                                               PMIX_DEVICE);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_device_t);
            }
            break;
        case PMIX_RESOURCE_UNIT:
            rc = pmix_bfrops_base_copy_resunit((pmix_resource_unit_t **) data,
                                                kv->data.resunit, PMIX_RESOURCE_UNIT);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_resource_unit_t);
            }
            break;
        case PMIX_DEVICE_DIST:
            rc = pmix_bfrops_base_copy_devdist((pmix_device_distance_t **) data, kv->data.devdist,
                                               PMIX_DEVICE_DIST);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_device_distance_t);
            }
            break;
        case PMIX_ENDPOINT:
            rc = pmix_bfrops_base_copy_endpoint((pmix_endpoint_t **) data, kv->data.endpoint,
                                                PMIX_ENDPOINT);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_endpoint_t);
            }
            break;
        case PMIX_REGATTR:
            PMIX_REGATTR_CREATE(regattr, 1);
            if (NULL == regattr) {
                return PMIX_ERR_NOMEM;
            }
            r = (pmix_regattr_t *) kv->data.ptr;
            if (NULL != r->name) {
                regattr->name = strdup(r->name);
            }
            PMIX_LOAD_KEY(regattr->string, r->string);
            regattr->type = r->type;
            regattr->description = PMIx_Argv_copy(r->description);
            *data = regattr;
            *sz = sizeof(pmix_regattr_t);
            break;
        case PMIX_DATA_BUFFER:
            rc = pmix_bfrops_base_copy_dbuf((pmix_data_buffer_t **) data, kv->data.dbuf,
                                            PMIX_DATA_BUFFER);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_data_buffer_t);
            }
            break;
        case PMIX_NODE_PID:
            ndpidptr = PMIx_Node_pid_create(1);
            if (NULL == ndpidptr) {
                return PMIX_ERR_NOMEM;
            }
            ndpd = (pmix_node_pid_t*)kv->data.nodepid;
            if (NULL != ndpd->hostname) {
                ndpidptr->hostname = strdup(ndpd->hostname);
            }
            ndpidptr->nodeid = ndpd->nodeid;
            ndpidptr->pid = ndpd->pid;
            *data = ndpidptr;
            *sz = sizeof(pmix_node_pid_t);
            break;
        case PMIX_REGEX2:
            rc = pmix_bfrops_base_copy_regex2((pmix_regex2_t **) data, kv->data.regex2,
                                              PMIX_REGEX2);
            if (PMIX_SUCCESS == rc) {
                *sz = sizeof(pmix_regex2_t);
            }
            break;

        default:
            /* silence warnings */
            rc = PMIX_ERROR;
            break;
    }
    return rc;
}

void pmix_bfrops_base_darray_destruct(pmix_data_array_t *d)
{
    pmix_bfrops_base_tma_data_array_destruct(d, NULL);
}

void pmix_bfrops_base_value_destruct(pmix_value_t *v)
{
    pmix_bfrops_base_tma_value_destruct(v, NULL);
}

/* Xfer FUNCTIONS FOR GENERIC PMIX TYPES */
pmix_status_t pmix_bfrops_base_value_xfer(pmix_value_t *p, const pmix_value_t *src)
{
    return pmix_bfrops_base_tma_value_xfer(p, src, NULL);
}

/**
 * Internal function that resizes (expands) an inuse buffer if
 * necessary.
 */
char *pmix_bfrop_buffer_extend(pmix_buffer_t *buffer, size_t bytes_to_add)
{
    return pmix_bfrops_base_tma_buffer_extend(buffer, bytes_to_add, NULL);
}

/*
 * Internal function that checks to see if the specified number of bytes
 * remain in the buffer for unpacking
 */
bool pmix_bfrop_too_small(pmix_buffer_t *buffer, size_t bytes_reqd)
{
    size_t bytes_remaining_packed;

    if (buffer->pack_ptr < buffer->unpack_ptr) {
        return true;
    }

    bytes_remaining_packed = buffer->pack_ptr - buffer->unpack_ptr;

    if (bytes_remaining_packed < bytes_reqd) {
        /* don't error log this - it could be that someone is trying to
         * simply read until the buffer is empty
         */
        return true;
    }

    return false;
}

/*
 * The fewest bytes one element of the given type occupies in a packed
 * buffer, taken from the most compact wire format (v4 and later, whose
 * integers are variable-length encoded). Every field of a structured
 * type contributes at least one byte, and a string packed from a
 * fixed-length array (a key or an nspace) contributes at least two -
 * its length plus the terminator. Older wire formats pack larger, so
 * these are lower bounds for every peer.
 *
 * Zero means the type has no per-element minimum, and its counts are
 * checked only against the int32_t limit. PMIX_POINTER packs a single
 * sentinel for a whole array (unpack_darray() hands such an array back
 * empty), and an array of data arrays packs nothing after its first
 * untyped element.
 *
 * These also bound the unpack budget: a type's in-memory size divided
 * by its entry here must not exceed PMIX_BFROP_DEFAULT_MAX_UNPACK_EXPANSION,
 * or a well-formed array of it could be refused. A type whose element
 * is large in memory needs an accurate entry rather than the default.
 */
size_t pmix_bfrop_min_packed_size(pmix_data_type_t type)
{
    switch (type) {
    case PMIX_PROC:
        /* nspace + rank */
        return 3;
    case PMIX_PROC_NSPACE:
        /* packed as a string from a fixed-length array */
        return 2;
    case PMIX_INFO:
        /* key + directives + value type */
        return 4;
    case PMIX_KVAL:
        /* key + value type */
        return 2;
    case PMIX_PDATA:
        /* proc + key + value type */
        return 6;
    case PMIX_PROC_INFO:
        /* proc + hostname + executable + pid + state */
        return 7;
    case PMIX_REGATTR:
        /* name + key + type + description count */
        return 5;
    case PMIX_QUERY:
        /* key count + qualifier count */
        return 2;
    case PMIX_APP:
        /* cmd + argc + envc + cwd + maxprocs + ninfo */
        return 6;
    case PMIX_RESOURCE_UNIT:
        /* type + count */
        return 2;
    case PMIX_DEVICE_DIST:
        /* uuid + osname + type + mindist + maxdist */
        return 5;
    case PMIX_BUFFER:
        /* buffer type + bytes used */
        return 2;
    case PMIX_UNDEF:
    case PMIX_POINTER:
    case PMIX_DATA_ARRAY:
        return 0;
    default:
        return 1;
    }
}

/*
 * The bytes one element of an array of the given type occupies in
 * memory: the stride pmix_bfrops_base_tma_data_array_construct()
 * allocates for it, arm for arm. Zero for a type that function cannot
 * allocate. If you add an arm there, add it here, and add the type to
 * all_types[] in test/unit/bfrops_darray.c, which holds the two
 * functions and the ratio to pmix_bfrop_min_packed_size() together.
 */
size_t pmix_bfrop_elem_size(pmix_data_type_t type)
{
    switch (type) {
    case PMIX_INFO:
        return sizeof(pmix_info_t);
    case PMIX_PROC:
        return sizeof(pmix_proc_t);
    case PMIX_PROC_INFO:
        return sizeof(pmix_proc_info_t);
    case PMIX_ENVAR:
        return sizeof(pmix_envar_t);
    case PMIX_VALUE:
        return sizeof(pmix_value_t);
    case PMIX_PDATA:
        return sizeof(pmix_pdata_t);
    case PMIX_QUERY:
        return sizeof(pmix_query_t);
    case PMIX_DATA_ARRAY:
        return sizeof(pmix_data_array_t);
    case PMIX_APP:
        return sizeof(pmix_app_t);
    case PMIX_BYTE_OBJECT:
    case PMIX_COMPRESSED_STRING:
    case PMIX_COMPRESSED_BYTE_OBJECT:
        return sizeof(pmix_byte_object_t);
    case PMIX_ALLOC_DIRECTIVE:
    case PMIX_PROC_STATE:
    case PMIX_PERSIST:
    case PMIX_SCOPE:
    case PMIX_DATA_RANGE:
    case PMIX_BYTE:
    case PMIX_INT8:
    case PMIX_UINT8:
    case PMIX_COMMAND:
    case PMIX_JOB_STATE:
    case PMIX_ALLOC_INHERIT:
    case PMIX_RESBLOCK_DIRECTIVE:
        return sizeof(int8_t);
    case PMIX_POINTER:
        return sizeof(void *);
    case PMIX_STRING:
        return sizeof(char *);
    case PMIX_SIZE:
        return sizeof(size_t);
    case PMIX_PID:
        return sizeof(pid_t);
    case PMIX_INT:
    case PMIX_UINT:
    case PMIX_STATUS:
        return sizeof(int);
    case PMIX_IOF_CHANNEL:
    case PMIX_DATA_TYPE:
    case PMIX_LOCTYPE:
    case PMIX_STOR_ACCESS_TYPE:
    case PMIX_INT16:
    case PMIX_UINT16:
        return sizeof(int16_t);
    case PMIX_PROC_RANK:
    case PMIX_INFO_DIRECTIVES:
    case PMIX_INT32:
    case PMIX_UINT32:
        return sizeof(int32_t);
    case PMIX_INT64:
    case PMIX_UINT64:
    case PMIX_DEVTYPE:
    case PMIX_STOR_MEDIUM:
    case PMIX_STOR_ACCESS:
    case PMIX_STOR_PERSIST:
        return sizeof(int64_t);
    case PMIX_FLOAT:
        return sizeof(float);
    case PMIX_DOUBLE:
        return sizeof(double);
    case PMIX_TIMEVAL:
        return sizeof(struct timeval);
    case PMIX_TIME:
        return sizeof(time_t);
    case PMIX_REGATTR:
        return sizeof(pmix_regattr_t);
    case PMIX_BOOL:
        return sizeof(bool);
    case PMIX_COORD:
        return sizeof(pmix_coord_t);
    case PMIX_LINK_STATE:
        return sizeof(pmix_link_state_t);
    case PMIX_ENDPOINT:
        return sizeof(pmix_endpoint_t);
    case PMIX_PROC_NSPACE:
        return sizeof(pmix_nspace_t);
    case PMIX_DEVICE:
        return sizeof(pmix_device_t);
    case PMIX_RESOURCE_UNIT:
        return sizeof(pmix_resource_unit_t);
    case PMIX_DEVICE_DIST:
        return sizeof(pmix_device_distance_t);
    case PMIX_GEOMETRY:
        return sizeof(pmix_geometry_t);
    case PMIX_PROC_CPUSET:
        return sizeof(pmix_cpuset_t);
    case PMIX_TOPO:
        return sizeof(pmix_topology_t);
    case PMIX_NODE_PID:
        return sizeof(pmix_node_pid_t);
    case PMIX_REGEX2:
        return sizeof(pmix_regex2_t);
    case PMIX_DATA_BUFFER:
        return sizeof(pmix_data_buffer_t);
    case PMIX_KVAL:
        return sizeof(pmix_kval_t);
    case PMIX_BUFFER:
        return sizeof(pmix_buffer_t);
    default:
        return 0;
    }
}

/*
 * The unpack budget. An array's count is checked against the bytes
 * that remain, but its first element can hold an array of its own
 * that is checked against the same bytes - and so on down - while
 * every enclosing array stays allocated. Nothing in the byte checks
 * stops a message from naming the same bytes at every level of
 * nesting, and an array of data arrays has no per-element minimum to
 * check at all. So each top-level unpack gets one budget, a multiple
 * of the bytes it starts from, and every array sized from the wire is
 * charged its in-memory size before it is allocated. Strings and blobs
 * are charged their length too: they cannot amplify, but a budget that
 * left them out would not be a bound on what the unpack holds, and the
 * optional ceiling (bfrops_base_max_unpack_size) is meant to be one.
 *
 * It lives per thread, like the depth counters in the pack and unpack
 * files, because pmix_buffer_t's layout cannot change and an unpack
 * runs to completion on the thread that started it.
 */
static _Thread_local unsigned int budget_depth = 0;
static _Thread_local bool budget_limited = false;
static _Thread_local size_t budget_left = 0;
/* What the same unpack may still decompress. The size limit bounds one
 * compressed blob, but a message can carry many, and each may expand a
 * thousandfold - so the bound is applied to their total. */
static _Thread_local size_t inflate_left = 0;

void pmix_bfrop_unpack_budget_open(pmix_buffer_t *buffer)
{
    size_t unread;
    size_t k = pmix_bfrops_globals.max_unpack_expansion;
    size_t cap = pmix_bfrops_globals.max_unpack_size;

    if (0 < budget_depth++) {
        /* a re-entry is charged against the unpack that started it */
        return;
    }
    inflate_left = pmix_bfrop_size_limit(pmix_compress_base.max_size);
    budget_limited = (0 < k || 0 < cap);
    if (!budget_limited) {
        return;
    }
    budget_left = SIZE_MAX;
    if (0 < k) {
        if (buffer->pack_ptr < buffer->unpack_ptr) {
            unread = 0;
        } else {
            unread = buffer->pack_ptr - buffer->unpack_ptr;
        }
        if (unread <= SIZE_MAX / k) {
            budget_left = unread * k;
        }
    }
    /* the ratio bounds amplification; the ceiling bounds the total */
    if (0 < cap && cap < budget_left) {
        budget_left = cap;
    }
}

void pmix_bfrop_unpack_budget_close(void)
{
    if (0 < budget_depth && 0 == --budget_depth) {
        budget_limited = false;
        budget_left = 0;
        inflate_left = 0;
    }
}

/* Charge count items of esize bytes each, allocated as type, against
 * the open budget. Outside an unpack there is no budget: a caller
 * sizing an array from a count it unpacked itself holds only one such
 * allocation at a time, and the byte check bounds it */
static bool budget_charge(size_t count, size_t esize, pmix_data_type_t type)
{
    size_t cost;

    if (0 == budget_depth || !budget_limited) {
        return true;
    }
    if (0 != esize && count > SIZE_MAX / esize) {
        return false;
    }
    cost = count * esize;
    if (cost > budget_left) {
        pmix_show_help("help-pmix-runtime.txt", "bfrops:unpack_budget", true,
                       (unsigned long) count, PMIx_Data_type_string(type),
                       (unsigned long) cost, (unsigned long) budget_left,
                       pmix_bfrops_globals.max_unpack_expansion,
                       (unsigned long) pmix_bfrops_globals.max_unpack_size);
        return false;
    }
    budget_left -= cost;
    return true;
}

bool pmix_bfrop_count_fits(pmix_buffer_t *buffer, size_t count, pmix_data_type_t type)
{
    size_t bytes_remaining_packed, minsize;

    /* the count is handed to the unpack as an int32_t */
    if ((size_t) INT32_MAX < count) {
        return false;
    }
    if (0 == count) {
        return true;
    }
    minsize = pmix_bfrop_min_packed_size(type);
    if (0 < minsize) {
        if (buffer->pack_ptr < buffer->unpack_ptr) {
            return false;
        }
        bytes_remaining_packed = buffer->pack_ptr - buffer->unpack_ptr;
        if (count > bytes_remaining_packed / minsize) {
            return false;
        }
    }
    return budget_charge(count, pmix_bfrop_elem_size(type), type);
}

bool pmix_bfrop_bytes_fit(pmix_buffer_t *buffer, size_t count, size_t esize,
                          pmix_data_type_t type)
{
    if (pmix_bfrop_too_small(buffer, count)) {
        return false;
    }
    return budget_charge(count, esize, type);
}

bool pmix_bfrop_alloc_fits(size_t size, pmix_data_type_t type)
{
    return budget_charge(1, size, type);
}

int32_t pmix_bfrop_bytes_piece = INT32_MAX;

pmix_status_t pmix_bfrop_pack_bytes(pmix_pointer_array_t *regtypes, pmix_buffer_t *buffer,
                                    const void *src, size_t n)
{
    const char *p = (const char *) src;
    pmix_status_t ret = PMIX_SUCCESS;
    int32_t chunk;

    while (0 < n) {
        chunk = ((size_t) pmix_bfrop_bytes_piece < n) ? pmix_bfrop_bytes_piece : (int32_t) n;
        PMIX_BFROPS_PACK_TYPE(ret, buffer, p, chunk, PMIX_BYTE, regtypes);
        if (PMIX_SUCCESS != ret) {
            return ret;
        }
        p += chunk;
        n -= (size_t) chunk;
    }
    return ret;
}

pmix_status_t pmix_bfrop_unpack_bytes(pmix_pointer_array_t *regtypes, pmix_buffer_t *buffer,
                                      void *dest, size_t n)
{
    char *p = (char *) dest;
    pmix_status_t ret = PMIX_SUCCESS;
    int32_t chunk;

    while (0 < n) {
        chunk = ((size_t) pmix_bfrop_bytes_piece < n) ? pmix_bfrop_bytes_piece : (int32_t) n;
        PMIX_BFROPS_UNPACK_TYPE(ret, buffer, p, &chunk, PMIX_BYTE, regtypes);
        if (PMIX_SUCCESS != ret) {
            return ret;
        }
        p += chunk;
        n -= (size_t) chunk;
    }
    return ret;
}

pmix_status_t pmix_bfrop_store_data_type(pmix_pointer_array_t *regtypes, pmix_buffer_t *buffer,
                                         pmix_data_type_t type)
{
    pmix_status_t ret;

    PMIX_BFROPS_PACK_TYPE(ret, buffer, &type, 1, PMIX_UINT16, regtypes);
    return ret;
}

pmix_status_t pmix_bfrop_get_data_type(pmix_pointer_array_t *regtypes, pmix_buffer_t *buffer,
                                       pmix_data_type_t *type)
{
    pmix_status_t ret;
    int32_t m = 1;

    PMIX_BFROPS_UNPACK_TYPE(ret, buffer, type, &m, PMIX_UINT16, regtypes);
    return ret;
}

const char *pmix_bfrops_base_data_type_string(pmix_pointer_array_t *regtypes, pmix_data_type_t type)
{
    pmix_bfrop_type_info_t *info;

    /* Lookup the object for this type and call it */
    if (NULL == (info = (pmix_bfrop_type_info_t *) pmix_pointer_array_get_item(regtypes, type))) {
        return NULL;
    }

    return info->odti_name;
}

/* Record the first failure any operation on a list hits, and hand the
 * failure back so the caller that does want to test each one still can.
 * The first is kept rather than the last because it is the one with a
 * cause: a NOMEM followed by a NOMEM says nothing more than the first
 * did, and a success after a failure must not look like no failure. */
static pmix_status_t ilist_record(pmix_ilist_t *p, pmix_status_t rc)
{
    if (PMIX_SUCCESS != rc && PMIX_SUCCESS == p->status) {
        p->status = rc;
    }
    return rc;
}

PMIX_EXPORT void *PMIx_Info_list_start(void)
{
    pmix_ilist_t *p;

    p = PMIX_NEW(pmix_ilist_t);
    return p;
}

PMIX_EXPORT pmix_status_t PMIx_Info_list_add(void *ptr,
                                             const char *key,
                                             const void *value,
                                             pmix_data_type_t type)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    pmix_infolist_t *iptr;
    pmix_status_t rc;

    if (NULL == p) {
        return PMIX_ERR_BAD_PARAM;
    }
    iptr = PMIX_NEW(pmix_infolist_t);
    if (NULL == iptr) {
        return ilist_record(p, PMIX_ERR_NOMEM);
    }
    /* the load is what can quietly fail - a NULL key, a value of a type
     * the loader does not store, an allocation for the copy - and it used
     * to be discarded here, so an entry carrying nothing went onto the
     * list under a report of success */
    rc = PMIx_Info_load(&iptr->info, key, value, type);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(iptr);
        return ilist_record(p, rc);
    }
    pmix_list_append(&p->super, &iptr->super);
    return PMIX_SUCCESS;
}

pmix_status_t PMIx_Info_list_add_unique(void *ptr,
                                        const char *key,
                                        const void *value,
                                        pmix_data_type_t type,
                                        bool overwrite)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    pmix_infolist_t *iptr;
    pmix_status_t rc;

    if (NULL == p) {
        return PMIX_ERR_BAD_PARAM;
    }

    // see if this key is already on the list
    PMIX_LIST_FOREACH(iptr, &p->super, pmix_infolist_t) {
        if (PMIX_CHECK_KEY(&iptr->info, key)) {
            if (overwrite) {
                // replace with new value
                PMIx_Value_destruct(&iptr->info.value);
                rc = PMIx_Value_load(&iptr->info.value, value, type);
                if (PMIX_SUCCESS != rc) {
                    return ilist_record(p, rc);
                }
            }
            return PMIX_SUCCESS;
        }
    }

    iptr = PMIX_NEW(pmix_infolist_t);
    if (NULL == iptr) {
        return ilist_record(p, PMIX_ERR_NOMEM);
    }
    rc = PMIx_Info_load(&iptr->info, key, value, type);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(iptr);
        return ilist_record(p, rc);
    }
    pmix_list_append(&p->super, &iptr->super);
    return PMIX_SUCCESS;
}

PMIX_EXPORT pmix_status_t PMIx_Info_list_add_value(void *ptr,
                                                   const char *key,
                                                   const pmix_value_t *value)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    pmix_infolist_t *iptr;
    pmix_status_t rc;

    if (NULL == p) {
        return PMIX_ERR_BAD_PARAM;
    }

    iptr = PMIX_NEW(pmix_infolist_t);
    if (NULL == iptr) {
        return ilist_record(p, PMIX_ERR_NOMEM);
    }
    PMIX_LOAD_KEY(iptr->info.key, key);
    rc = PMIx_Value_xfer(&iptr->info.value, value);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(iptr);
        return ilist_record(p, rc);
    }
    pmix_list_append(&p->super, &iptr->super);
    return PMIX_SUCCESS;
}

PMIX_EXPORT pmix_status_t PMIx_Info_list_add_value_unique(void *ptr,
                                                          const char *key,
                                                          const pmix_value_t *value,
                                                          bool overwrite)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    pmix_infolist_t *iptr;
    pmix_status_t rc;

    if (NULL == p) {
        return PMIX_ERR_BAD_PARAM;
    }

    // see if this key is already on the list
    PMIX_LIST_FOREACH(iptr, &p->super, pmix_infolist_t) {
        if (PMIX_CHECK_KEY(&iptr->info, key)) {
            if (overwrite) {
                // replace with new value
                PMIx_Value_destruct(&iptr->info.value);
                rc = PMIx_Value_xfer(&iptr->info.value, value);
                if (PMIX_SUCCESS != rc) {
                    return ilist_record(p, rc);
                }
            }
            return PMIX_SUCCESS;
        }
    }

    iptr = PMIX_NEW(pmix_infolist_t);
    if (NULL == iptr) {
        return ilist_record(p, PMIX_ERR_NOMEM);
    }
    PMIX_LOAD_KEY(iptr->info.key, key);
    rc = PMIx_Value_xfer(&iptr->info.value, value);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(iptr);
        return ilist_record(p, rc);
    }
    pmix_list_append(&p->super, &iptr->super);
    return PMIX_SUCCESS;
}

pmix_status_t PMIx_Info_list_prepend(void *ptr,
                                     const char *key,
                                     const void *value,
                                     pmix_data_type_t type)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    pmix_infolist_t *iptr;
    pmix_status_t rc;

    if (NULL == p) {
        return PMIX_ERR_BAD_PARAM;
    }
    iptr = PMIX_NEW(pmix_infolist_t);
    if (NULL == iptr) {
        return ilist_record(p, PMIX_ERR_NOMEM);
    }
    rc = PMIx_Info_load(&iptr->info, key, value, type);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(iptr);
        return ilist_record(p, rc);
    }
    pmix_list_prepend(&p->super, &iptr->super);
    return PMIX_SUCCESS;
}

PMIX_EXPORT pmix_status_t PMIx_Info_list_insert(void *ptr,
                                                pmix_info_t *info)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    pmix_infolist_t *iptr;

    if (NULL == p || NULL == info) {
        return PMIX_ERR_BAD_PARAM;
    }
    iptr = PMIX_NEW(pmix_infolist_t);
    if (NULL == iptr) {
        return ilist_record(p, PMIX_ERR_NOMEM);
    }
    /* we want to preserve any pointers in the provided
     * info struct so the result points to the same
     * memory location */
    memcpy(&iptr->info, info, sizeof(pmix_info_t));
    // mark that this value should not be released
    PMIX_INFO_SET_PERSISTENT(&iptr->info);
    pmix_list_append(&p->super, &iptr->super);
    return PMIX_SUCCESS;
}

PMIX_EXPORT pmix_status_t PMIx_Info_list_xfer(void *ptr, const pmix_info_t *info)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    pmix_infolist_t *iptr;
    pmix_status_t rc;

    if (NULL == p || NULL == info) {
        return PMIX_ERR_BAD_PARAM;
    }

    iptr = PMIX_NEW(pmix_infolist_t);
    if (NULL == iptr) {
        return ilist_record(p, PMIX_ERR_NOMEM);
    }
    rc = PMIx_Info_xfer(&iptr->info, info);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(iptr);
        return ilist_record(p, rc);
    }
    pmix_list_append(&p->super, &iptr->super);
    return PMIX_SUCCESS;
}

PMIX_EXPORT pmix_status_t PMIx_Info_list_xfer_unique(void *ptr, const pmix_info_t *info,
                                                     bool overwrite)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    pmix_infolist_t *iptr;
    pmix_status_t rc;

    if (NULL == p || NULL == info) {
        return PMIX_ERR_BAD_PARAM;
    }

    // see if this key is already on the list
    PMIX_LIST_FOREACH(iptr, &p->super, pmix_infolist_t) {
        if (PMIX_CHECK_KEY(&iptr->info, info->key)) {
            if (overwrite) {
                // replace with new value
                PMIx_Value_destruct(&iptr->info.value);
                rc = PMIx_Value_xfer(&iptr->info.value, &info->value);
                if (PMIX_SUCCESS != rc) {
                    return ilist_record(p, rc);
                }
            }
            return PMIX_SUCCESS;
        }
    }

    iptr = PMIX_NEW(pmix_infolist_t);
    if (NULL == iptr) {
        return ilist_record(p, PMIX_ERR_NOMEM);
    }
    rc = PMIx_Info_xfer(&iptr->info, info);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(iptr);
        return ilist_record(p, rc);
    }
    pmix_list_append(&p->super, &iptr->super);
    return PMIX_SUCCESS;
}

PMIX_EXPORT pmix_status_t PMIx_Info_list_convert(void *ptr, pmix_data_array_t *par)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    size_t n;
    pmix_infolist_t *iptr;
    pmix_info_t *array;
    pmix_status_t rc;

    if (NULL == par) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* Initialize the caller's array before anything can fail. Callers
     * hand us an uninitialized stack pmix_data_array_t and destruct it
     * on the way out of an error - which is right for every other
     * failure here, because those all happen after this point. A NULL
     * list, which is what a caller holds when PMIx_Info_list_start()
     * failed, used to return in front of it and leave them destructing
     * stack garbage. */
    PMIX_DATA_ARRAY_INIT(par, PMIX_INFO);
    if (NULL == p) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* Report anything that went wrong on the way here, ahead of anything
     * this conversion itself can say.  This is the one test a caller
     * building a long list has to make: an add that failed left the list
     * short by an entry, and converting the remainder and calling it a
     * success is how a namespace gets registered with a key missing.  It
     * precedes the empty check deliberately - a list left empty because
     * its only add failed is a failure, not an empty list. */
    if (PMIX_SUCCESS != p->status) {
        return p->status;
    }

    n = pmix_list_get_size(&p->super);
    if (0 == n) {
        return PMIX_ERR_EMPTY;
    }
    PMIX_INFO_CREATE(par->array, n);
    if (NULL == par->array) {
        return PMIX_ERR_NOMEM;
    }
    par->type = PMIX_INFO;
    par->size = n;
    array = (pmix_info_t *) par->array;

    /* transfer the elements across */
    n = 0;
    PMIX_LIST_FOREACH (iptr, &p->super, pmix_infolist_t) {
        rc = PMIx_Info_xfer(&array[n], &iptr->info);
        if (PMIX_SUCCESS != rc) {
            /* the array is the caller's to destruct either way - it was
             * initialized above and par->size counts what was created,
             * not what was filled */
            return rc;
        }
        ++n;
    }

    return PMIX_SUCCESS;
}

PMIX_EXPORT void PMIx_Info_list_release(void *ptr)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    pmix_list_item_t *item;

    /* releasing nothing is not an error. Every other release in this
     * file - PMIx_Info_free, PMIx_Data_array_free, PMIx_Argv_free -
     * tolerates a NULL, and a caller that got its list from a failed
     * PMIx_Info_list_start() holds exactly that. */
    if (NULL == p) {
        return;
    }
    /* drain and release by hand: PMIX_LIST_RELEASE NULLs the pointer it
     * is handed, so it cannot take the address of a member */
    while (NULL != (item = pmix_list_remove_first(&p->super))) {
        PMIX_RELEASE(item);
    }
    PMIX_RELEASE(p);
}

pmix_info_t* PMIx_Info_list_get_info(void *ptr, void *prev, void **next)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;
    pmix_list_item_t *prv = (pmix_list_item_t*)prev;
    pmix_infolist_t *active;

    if (NULL == p || NULL == next) {
        return NULL;
    }
    if (0 == pmix_list_get_size(&p->super)) {
        /* an empty list has no first item to hand back, and
         * pmix_list_get_first() on one returns the sentinel */
        *next = NULL;
        return NULL;
    }
    if (NULL == prev) {
        prv = pmix_list_get_first(&p->super);
        active = (pmix_infolist_t*)prv;
    } else {
        active = (pmix_infolist_t*)prv;
    }
    if (prv == pmix_list_get_last(&p->super)) {
        *next = NULL;
    } else {
        *next = (void*)pmix_list_get_next(prv);
    }
    return &active->info;
}

size_t PMIx_Info_list_get_size(void *ptr)
{
    pmix_ilist_t *p = (pmix_ilist_t *) ptr;

    if (NULL == p) {
        return 0;
    }

    return pmix_list_get_size(&p->super);
}

/* Sizing a compressed blob asks the selected pcompress module how big
 * the blob inflates to. Every module in this tree answers, but the
 * module is *copied* out of whichever component the MCA base selected,
 * and a component is a run-time-loadable plugin: one built against a
 * libpmix that predates these two entry points leaves the slots NULL,
 * and the call is then a jump to address zero. That is not a theoretical
 * mismatch - an installed plugin older than the library it is loaded
 * into is exactly what a partial upgrade produces, and it is how this
 * was found.
 *
 * Ask through these instead of calling the slot. A module that cannot
 * answer yields 0, which is what the base default already returns for a
 * blob it cannot read. */
static size_t decompressed_size(const pmix_byte_object_t *bo)
{
    if (NULL == pmix_compress.get_decompressed_size) {
        return 0;
    }
    return pmix_compress.get_decompressed_size(bo);
}

static size_t decompressed_strlen(const pmix_byte_object_t *bo)
{
    if (NULL == pmix_compress.get_decompressed_strlen) {
        return 0;
    }
    return pmix_compress.get_decompressed_strlen(bo);
}

size_t pmix_bfrop_decompressed_strlen(const pmix_byte_object_t *bo)
{
    return decompressed_strlen(bo);
}

bool pmix_bfrop_decompress_charge(size_t bytes)
{
    if (0 == budget_depth) {
        return true;
    }
    if (bytes > inflate_left) {
        pmix_show_help("help-pmix-runtime.txt", "bfrops:decompress_budget", true,
                       (unsigned long) bytes, (unsigned long) inflate_left,
                       (unsigned long) pmix_bfrop_size_limit(pmix_compress_base.max_size));
        return false;
    }
    inflate_left -= bytes;
    return true;
}

static size_t string_size(const char *str)
{
    return (NULL == str) ? 0 : strlen(str) + 1;
}

static size_t argv_size(char **argv)
{
    size_t n, sz = 0;

    for (n = 0; NULL != argv && NULL != argv[n]; n++) {
        sz += sizeof(char *) + string_size(argv[n]);
    }
    return sz;
}

static pmix_status_t infos_size(const pmix_info_t *info, size_t ninfo, size_t *sz)
{
    pmix_status_t rc;
    size_t n, sz2;

    *sz = 0;
    for (n = 0; NULL != info && n < ninfo; n++) {
        rc = PMIx_Info_get_size(&info[n], &sz2);
        if (PMIX_UNDEF == info[n].value.type) {
            /* a key and nothing else */
            sz2 = sizeof(pmix_info_t);
        } else if (PMIX_SUCCESS != rc) {
            return rc;
        }
        *sz += sz2;
    }
    return PMIX_SUCCESS;
}

static pmix_status_t get_darray_size(pmix_data_array_t *array,
                                     size_t *sz)
{
    pmix_status_t rc = PMIX_SUCCESS;
    size_t m, n, sz2;
    char **str;
    pmix_byte_object_t *bo;
    pmix_proc_info_t *pi;
    pmix_envar_t *en;
    pmix_coord_t *coord;
    pmix_topology_t *topo;
    pmix_cpuset_t *cset;
    pmix_geometry_t *geo;
    pmix_device_t *dev;
    pmix_device_distance_t *dd;
    pmix_endpoint_t *endpt;
    pmix_regattr_t *rg;
    pmix_data_buffer_t *db;
    pmix_node_pid_t *ndpd;
    pmix_value_t *val;
    pmix_app_t *app;
    pmix_query_t *qry;
    pmix_kval_t *kv;
    pmix_buffer_t *buf;
    pmix_pdata_t *pd;
    pmix_data_array_t *da;

    *sz = 0;
    if (0 == array->size) {
        return PMIX_SUCCESS;
    }
    switch (array->type) {
        case PMIX_UNDEF:
            rc = PMIX_ERR_UNKNOWN_DATA_TYPE;
            break;
        case PMIX_COMMAND:
            *sz = array->size * sizeof(pmix_cmd_t);
            break;
        case PMIX_PDATA:
            pd = (pmix_pdata_t*)array->array;
            for (n=0; n < array->size; n++) {
                rc = PMIx_Value_get_size(&pd[n].value, &sz2);
                if (PMIX_SUCCESS != rc && PMIX_UNDEF != pd[n].value.type) {
                    return rc;
                }
                *sz += sizeof(pmix_pdata_t) + sz2;
            }
            rc = PMIX_SUCCESS;
            break;
        case PMIX_BOOL:
        case PMIX_BYTE:
        case PMIX_INT8:
        case PMIX_UINT8:
            *sz = array->size;
            break;
        case PMIX_STRING:
            *sz = array->size * sizeof(void*);
            str = (char**)array->array;
            for (n=0; n < array->size; n++) {
                *sz += 1;
                if (NULL != str[n]) {
                    *sz += strlen(str[n]);
                }
            }
            break;
        case PMIX_SIZE:
            *sz = array->size * sizeof(size_t);
            break;
        case PMIX_PID:
            *sz = array->size * sizeof(pid_t);
            break;
        case PMIX_INT:
        case PMIX_UINT:
            *sz = array->size * sizeof(int);
            break;
        case PMIX_INT16:
        case PMIX_UINT16:
        case PMIX_STOR_ACCESS_TYPE:
            *sz = array->size * 2;
            break;
        case PMIX_INT32:
        case PMIX_UINT32:
            *sz = array->size * 4;
            break;
        case PMIX_INT64:
        case PMIX_UINT64:
        case PMIX_STOR_MEDIUM:
        case PMIX_STOR_ACCESS:
        case PMIX_STOR_PERSIST:
            *sz = array->size * 8;
            break;
        case PMIX_FLOAT:
            *sz = array->size * sizeof(float);
            break;
        case PMIX_DOUBLE:
            *sz = array->size * sizeof(double);
            break;
        case PMIX_TIMEVAL:
            *sz = array->size * sizeof(struct timeval);
            break;
        case PMIX_TIME:
            *sz = array->size * sizeof(time_t);
            break;
        case PMIX_STATUS:
            *sz = array->size * sizeof(pmix_status_t);
            break;
        case PMIX_PROC_RANK:
            *sz = array->size * sizeof(pmix_rank_t);
            break;
        case PMIX_PROC_NSPACE:
            *sz = array->size * PMIX_MAX_NSLEN;
            break;
        case PMIX_PROC:
            *sz = array->size * sizeof(pmix_proc_t);
            break;
        case PMIX_INFO:
            return infos_size((pmix_info_t*)array->array, array->size, sz);
        case PMIX_VALUE:
            val = (pmix_value_t*)array->array;
            for (n=0; n < array->size; n++) {
                rc = PMIx_Value_get_size(&val[n], &sz2);
                /* a value of no type has its own size and nothing else */
                if (PMIX_SUCCESS != rc && PMIX_UNDEF != val[n].type) {
                    return rc;
                }
                *sz += sz2;
            }
            rc = PMIX_SUCCESS;
            break;
        case PMIX_APP:
            *sz = array->size * sizeof(pmix_app_t);
            app = (pmix_app_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += string_size(app[n].cmd) + string_size(app[n].cwd);
                *sz += argv_size(app[n].argv) + argv_size(app[n].env);
                rc = infos_size(app[n].info, app[n].ninfo, &sz2);
                if (PMIX_SUCCESS != rc) {
                    return rc;
                }
                *sz += sz2;
            }
            break;
        case PMIX_QUERY:
            *sz = array->size * sizeof(pmix_query_t);
            qry = (pmix_query_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += argv_size(qry[n].keys);
                rc = infos_size(qry[n].qualifiers, qry[n].nqual, &sz2);
                if (PMIX_SUCCESS != rc) {
                    return rc;
                }
                *sz += sz2;
            }
            break;
        case PMIX_KVAL:
            *sz = array->size * sizeof(pmix_kval_t);
            kv = (pmix_kval_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += string_size(kv[n].key);
                if (NULL == kv[n].value) {
                    continue;
                }
                rc = PMIx_Value_get_size(kv[n].value, &sz2);
                if (PMIX_SUCCESS != rc && PMIX_UNDEF != kv[n].value->type) {
                    return rc;
                }
                *sz += sz2;
            }
            rc = PMIX_SUCCESS;
            break;
        case PMIX_BUFFER:
            *sz = array->size * sizeof(pmix_buffer_t);
            buf = (pmix_buffer_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += buf[n].bytes_used;
            }
            break;
        case PMIX_BYTE_OBJECT:
            *sz = array->size * sizeof(pmix_byte_object_t);
            bo = (pmix_byte_object_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += bo[n].size;
            }
            break;
        case PMIX_COMPRESSED_STRING:
            *sz = array->size * sizeof(void*);
            bo = (pmix_byte_object_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += decompressed_strlen(&bo[n]);
            }
            break;
        case PMIX_COMPRESSED_BYTE_OBJECT:
            *sz = array->size * sizeof(void*);
            bo = (pmix_byte_object_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += decompressed_size(&bo[n]);
            }
            break;
        case PMIX_PERSIST:
            *sz = array->size * sizeof(pmix_persistence_t);
            break;
        case PMIX_SCOPE:
            *sz = array->size * sizeof(pmix_scope_t);
            break;
        case PMIX_DATA_RANGE:
            *sz = array->size * sizeof(pmix_data_range_t);
            break;
        case PMIX_PROC_STATE:
            *sz = array->size * sizeof(pmix_proc_state_t);
            break;
        case PMIX_PROC_INFO:
            *sz = array->size * sizeof(pmix_proc_info_t);
            pi = (pmix_proc_info_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += 1;
                if (NULL != pi[n].hostname) {
                    *sz += strlen(pi[n].hostname);
                }
                *sz += 1;
                if (NULL != pi[n].executable_name) {
                    *sz += strlen(pi[n].executable_name);
                }
            }
            break;
        case PMIX_DATA_ARRAY:
            da = (pmix_data_array_t*)array->array;
            for (n=0; n < array->size; n++) {
                rc = get_darray_size(&da[n], &sz2);
                if (PMIX_SUCCESS != rc) {
                    return rc;
                }
                *sz += sizeof(pmix_data_array_t) + sz2;
            }
            break;
        case PMIX_POINTER:
            *sz = array->size * sizeof(void *);
            break;
        case PMIX_ALLOC_DIRECTIVE:
            *sz = array->size * sizeof(pmix_alloc_directive_t);
            break;
        case PMIX_RESBLOCK_DIRECTIVE:
            *sz = array->size * sizeof(pmix_resource_block_directive_t);
            break;
        case PMIX_ALLOC_INHERIT:
            *sz = array->size * sizeof(pmix_alloc_inheritance_t);
            break;
        case PMIX_ENVAR:
            *sz = array->size * sizeof(pmix_envar_t);
            en = (pmix_envar_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += 1;
                if (NULL != en[n].envar) {
                    *sz += strlen(en[n].envar);
                }
                *sz += 1;
                if (NULL != en[n].value) {
                    *sz += strlen(en[n].value);
                }
            }
            break;
        case PMIX_COORD:
            *sz = array->size * sizeof(pmix_coord_t);
            coord = (pmix_coord_t*)array->array;
            for (n=0; n < array->size; n++) {
                if (0 < coord[n].dims) {
                    *sz += coord[n].dims * sizeof(uint32_t);
                }
            }
            break;
        case PMIX_LINK_STATE:
            *sz = array->size * sizeof(pmix_link_state_t);
            break;
        case PMIX_JOB_STATE:
            *sz = array->size * sizeof(pmix_job_state_t);
            break;
        case PMIX_INFO_DIRECTIVES:
            *sz = array->size * sizeof(pmix_info_directives_t);
            break;
        case PMIX_DATA_TYPE:
            *sz = array->size * sizeof(pmix_data_type_t);
            break;
        case PMIX_IOF_CHANNEL:
            *sz = array->size * sizeof(pmix_iof_channel_t);
            break;
        case PMIX_TOPO:
            *sz = array->size * sizeof(pmix_topology_t);
            topo = (pmix_topology_t*)array->array;
            for (n=0; n < array->size; n++) {
                rc = pmix_hwloc_get_topology_size(&topo[n], &sz2);
                if (PMIX_SUCCESS == rc) {
                    *sz += sz2;
                } else {
                    return rc;
                }
            }
            break;
        case PMIX_PROC_CPUSET:
            *sz = array->size * sizeof(pmix_cpuset_t);
            cset = (pmix_cpuset_t*)array->array;
            for (n=0; n < array->size; n++) {
                rc = pmix_hwloc_get_cpuset_size(&cset[n], &sz2);
                if (PMIX_SUCCESS == rc) {
                    *sz += sz2;
                } else {
                    return rc;
                }
            }
            break;
        case PMIX_LOCTYPE:
            *sz = array->size * sizeof(pmix_locality_t);
            break;
        case PMIX_GEOMETRY:
            *sz = array->size * sizeof(pmix_geometry_t);
            geo = (pmix_geometry_t*)array->array;
            for (m=0; m < array->size; m++) {
                *sz += 1;
                if (NULL != geo[m].uuid) {
                    *sz += strlen(geo[m].uuid);
                }
                *sz += 1;
                if (NULL != geo[m].osname) {
                    *sz += strlen(geo[m].osname);
                }
                for (n=0; n < geo[m].ncoords; n++) {
                    *sz += sizeof(pmix_coord_t);
                    if (0 < geo[m].coordinates[n].dims) {
                        *sz += geo[m].coordinates[n].dims * sizeof(uint32_t);
                    }
                }
            }
            break;
        case PMIX_DEVTYPE:
            *sz = array->size * sizeof(pmix_device_type_t);
            break;
        case PMIX_DEVICE:
            *sz = array->size * sizeof(pmix_device_t);
            dev = (pmix_device_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += 1;
                if (NULL != dev[n].uuid) {
                    *sz += strlen(dev[n].uuid);
                }
                *sz += 1;
                if (NULL != dev[n].osname) {
                    *sz += strlen(dev[n].osname);
                }
            }
            break;
        case PMIX_RESOURCE_UNIT:
            *sz = array->size * sizeof(pmix_resource_unit_t);
            break;
        case PMIX_DEVICE_DIST:
            *sz = array->size * sizeof(pmix_device_distance_t);
            dd = (pmix_device_distance_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += 1;
                if (NULL != dd[n].uuid) {
                    *sz += strlen(dd[n].uuid);
                }
                *sz += 1;
                if (NULL != dd[n].osname) {
                    *sz += strlen(dd[n].osname);
                }
            }
            break;
        case PMIX_ENDPOINT:
            *sz = array->size * sizeof(pmix_endpoint_t);
            endpt = (pmix_endpoint_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += 1;
                if (NULL != endpt[n].uuid) {
                    *sz += strlen(endpt[n].uuid);
                }
                *sz += 1;
                if (NULL != endpt[n].osname) {
                    *sz += strlen(endpt[n].osname);
                }
                *sz += endpt[n].endpt.size;
            }
            break;
        case PMIX_REGATTR:
            *sz = array->size * sizeof(pmix_regattr_t);
            rg = (pmix_regattr_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += 1;
                if (NULL != rg[n].name) {
                    *sz += strlen(rg[n].name);
                }
                if (NULL != rg[n].description) {
                    for (m=0; NULL != rg[n].description[m]; m++) {
                        *sz += 1;
                        *sz += strlen(rg[n].description[m]);
                    }
                }
            }
            break;
        case PMIX_REGEX:
            *sz = array->size * sizeof(pmix_byte_object_t);
            bo = (pmix_byte_object_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += bo[n].size;
            }
            break;
        case PMIX_DATA_BUFFER:
            *sz = array->size * sizeof(pmix_data_buffer_t);
            db = (pmix_data_buffer_t*)array->array;
            for (n=0; n < array->size; n++) {
                *sz += db[n].bytes_used;
            }
            break;
        case PMIX_NODE_PID:
            *sz = array->size * sizeof(pmix_node_pid_t);
            ndpd = (pmix_node_pid_t*)array->array;
            for (n=0; n < array->size; n++) {
                if (NULL != ndpd[n].hostname) {
                    *sz += strlen(ndpd[n].hostname) + 1;  // account for NULL
                }
            }
            break;
        case PMIX_REGEX2: {
            pmix_regex2_t *rx2 = (pmix_regex2_t *)array->array;
            *sz = array->size * sizeof(pmix_regex2_t);
            for (n = 0; n < array->size; n++) {
                if (NULL != rx2[n].type) {
                    *sz += strlen(rx2[n].type) + 1;
                }
                *sz += rx2[n].len;
            }
            break;
        }

        default:
            /* silence warnings */
            break;
        }
    return PMIX_SUCCESS;
}

pmix_status_t PMIx_Value_get_size(const pmix_value_t *v,
                                  size_t *sz)
{
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n;
    pmix_regattr_t *regattr;
    pmix_node_pid_t *ndpd;

    if (NULL == sz) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* an object that is not there occupies nothing; see
     * pmix_bfrops_base_value_is_null_object() */
    *sz = 0;
    if (pmix_bfrops_base_value_is_null_object(v)) {
        return PMIX_SUCCESS;
    }

    switch (v->type) {
        case PMIX_UNDEF:
            rc = PMIX_ERR_UNKNOWN_DATA_TYPE;
            break;
        case PMIX_BOOL:
        case PMIX_BYTE:
        case PMIX_INT8:
        case PMIX_UINT8:
            *sz = 1;
            break;
        case PMIX_STRING:
            *sz = 1;
            if (NULL != v->data.string) {
                *sz += strlen(v->data.string);
            }
            break;
        case PMIX_SIZE:
            *sz = sizeof(size_t);
            break;
        case PMIX_PID:
            *sz = sizeof(pid_t);
            break;
        case PMIX_INT:
        case PMIX_UINT:
            *sz = sizeof(int);
            break;
        case PMIX_INT16:
        case PMIX_UINT16:
        case PMIX_STOR_ACCESS_TYPE:
            *sz = 2;
            break;
        case PMIX_INT32:
        case PMIX_UINT32:
            *sz = 4;
            break;
        case PMIX_INT64:
        case PMIX_UINT64:
        case PMIX_STOR_MEDIUM:
        case PMIX_STOR_ACCESS:
        case PMIX_STOR_PERSIST:
            *sz = 8;
            break;
        case PMIX_FLOAT:
            *sz = sizeof(float);
            break;
        case PMIX_DOUBLE:
            *sz = sizeof(double);
            break;
        case PMIX_TIMEVAL:
            *sz = sizeof(struct timeval);
            break;
        case PMIX_TIME:
            *sz = sizeof(time_t);
            break;
        case PMIX_STATUS:
            *sz = sizeof(pmix_status_t);
            break;
        case PMIX_PROC_RANK:
            *sz = sizeof(pmix_rank_t);
            break;
        case PMIX_PROC_NSPACE:
            *sz = PMIX_MAX_NSLEN;
            break;
        case PMIX_PROC:
            *sz = sizeof(pmix_proc_t);
            break;
        case PMIX_BYTE_OBJECT:
            *sz = sizeof(pmix_byte_object_t);
            if (NULL != v->data.bo.bytes) {
                *sz += v->data.bo.size;
            }
            break;
        case PMIX_COMPRESSED_STRING:
            *sz = decompressed_strlen(&v->data.bo);
            break;
        case PMIX_COMPRESSED_BYTE_OBJECT:
            *sz = decompressed_size(&v->data.bo);
            break;
        case PMIX_PERSIST:
            *sz = sizeof(pmix_persistence_t);
            break;
        case PMIX_SCOPE:
            *sz = sizeof(pmix_scope_t);
            break;
        case PMIX_DATA_RANGE:
            *sz = sizeof(pmix_data_range_t);
            break;
        case PMIX_PROC_STATE:
            *sz = sizeof(pmix_proc_state_t);
            break;
        case PMIX_PROC_INFO:
            *sz = sizeof(pmix_proc_info_t);
            *sz += 1;
            if (NULL != v->data.pinfo->hostname) {
                *sz += strlen(v->data.pinfo->hostname);
            }
            *sz += 1;
            if (NULL != v->data.pinfo->executable_name) {
                *sz += strlen(v->data.pinfo->executable_name);
            }
            break;
        case PMIX_DATA_ARRAY:
            rc = get_darray_size(v->data.darray, sz);
            if (PMIX_SUCCESS == rc) {
                *sz += sizeof(pmix_data_array_t);
            }
            break;
        case PMIX_POINTER:
            *sz = sizeof(void *);
            break;
        case PMIX_ALLOC_DIRECTIVE:
            *sz = sizeof(pmix_alloc_directive_t);
            break;
        case PMIX_RESBLOCK_DIRECTIVE:
            *sz = sizeof(pmix_resource_block_directive_t);
            break;
        case PMIX_ALLOC_INHERIT:
            *sz = sizeof(pmix_alloc_inheritance_t);
            break;
        case PMIX_ENVAR:
            *sz = sizeof(pmix_envar_t);
            *sz += 1;
            if (NULL != v->data.envar.envar) {
                *sz += strlen(v->data.envar.envar);
            }
            *sz += 1;
            if (NULL != v->data.envar.value) {
                *sz += strlen(v->data.envar.value);
            }
            break;
        case PMIX_COORD:
            *sz = sizeof(pmix_coord_t);
            if (0 < v->data.coord->dims) {
                *sz += v->data.coord->dims * sizeof(uint32_t);
            }
            break;
        case PMIX_LINK_STATE:
            *sz = sizeof(pmix_link_state_t);
            break;
        case PMIX_JOB_STATE:
            *sz = sizeof(pmix_job_state_t);
            break;
        case PMIX_INFO_DIRECTIVES:
            *sz = sizeof(pmix_info_directives_t);
            break;
        case PMIX_DATA_TYPE:
            *sz = sizeof(pmix_data_type_t);
            break;
        case PMIX_IOF_CHANNEL:
            *sz = sizeof(pmix_iof_channel_t);
            break;
        case PMIX_TOPO:
            rc = pmix_hwloc_get_topology_size(v->data.topo, sz);
            if (PMIX_SUCCESS == rc) {
                *sz += sizeof(pmix_topology_t);
            }
            break;
        case PMIX_PROC_CPUSET:
            rc = pmix_hwloc_get_cpuset_size(v->data.cpuset, sz);
            if (PMIX_SUCCESS == rc) {
                *sz += sizeof(pmix_cpuset_t);
            }
            break;
        case PMIX_LOCTYPE:
            *sz = sizeof(pmix_locality_t);
            break;
        case PMIX_GEOMETRY:
            *sz = sizeof(pmix_geometry_t);
            *sz += 1;
            if (NULL != v->data.geometry->uuid) {
                *sz += strlen(v->data.geometry->uuid);
            }
            *sz += 1;
            if (NULL != v->data.geometry->osname) {
                *sz += strlen(v->data.geometry->osname);
            }
            for (n=0; n < v->data.geometry->ncoords; n++) {
                *sz += sizeof(pmix_coord_t);
                if (0 < v->data.geometry->coordinates[n].dims) {
                    *sz += v->data.geometry->coordinates[n].dims * sizeof(uint32_t);
                }
            }
            break;
        case PMIX_DEVTYPE:
            *sz = sizeof(pmix_device_type_t);
            break;
        case PMIX_DEVICE:
            *sz = sizeof(pmix_device_t);
            *sz += 1;
            if (NULL != v->data.device->uuid) {
                *sz += strlen(v->data.device->uuid);
            }
            *sz += 1;
            if (NULL != v->data.device->osname) {
                *sz += strlen(v->data.device->osname);
            }
            break;
        case PMIX_RESOURCE_UNIT:
            *sz = sizeof(pmix_resource_unit_t);
            break;
        case PMIX_DEVICE_DIST:
            *sz = sizeof(pmix_device_distance_t);
            *sz += 1;
            if (NULL != v->data.devdist->uuid) {
                *sz += strlen(v->data.devdist->uuid);
            }
            *sz += 1;
            if (NULL != v->data.devdist->osname) {
                *sz += strlen(v->data.devdist->osname);
            }
            break;
        case PMIX_ENDPOINT:
            *sz = sizeof(pmix_endpoint_t);
            *sz += 1;
            if (NULL != v->data.endpoint->uuid) {
                *sz += strlen(v->data.endpoint->uuid);
            }
            *sz += 1;
            if (NULL != v->data.endpoint->osname) {
                *sz += strlen(v->data.endpoint->osname);
            }
            *sz += v->data.endpoint->endpt.size;
            break;
        case PMIX_REGATTR:
            *sz = sizeof(pmix_regattr_t);
            regattr = (pmix_regattr_t *)v->data.ptr;
            *sz += 1;
            if (NULL != regattr->name) {
                *sz += strlen(regattr->name);
            }
            if (NULL != regattr->description) {
                for (n=0; NULL != regattr->description[n]; n++) {
                    *sz += 1;
                    *sz += strlen(regattr->description[n]);
                }
            }
            break;
        case PMIX_REGEX:
            *sz = sizeof(pmix_byte_object_t);
            *sz += v->data.bo.size;
            break;
        case PMIX_DATA_BUFFER:
            *sz = sizeof(pmix_data_buffer_t);
            *sz += v->data.dbuf->bytes_used;
            break;
        case PMIX_NODE_PID:
            *sz = sizeof(pmix_node_pid_t);
            ndpd = (pmix_node_pid_t*)v->data.nodepid;
            if (NULL != ndpd->hostname) {
                *sz += strlen(ndpd->hostname) + 1;  // account for NULL
            }
            break;
        case PMIX_REGEX2:
            *sz = sizeof(pmix_regex2_t);
            if (NULL != v->data.regex2->type) {
                *sz += strlen(v->data.regex2->type) + 1;
            }
            *sz += v->data.regex2->len;
            break;

        default:
            /* silence warnings */
            break;
    }

    /* account for the size of the pmix_value_t itself */
    *sz += sizeof(pmix_value_t);

    return rc;
}

pmix_status_t PMIx_Info_get_size(const pmix_info_t *val,
                                 size_t *size)
{
    pmix_status_t rc;
    size_t len;

    rc = PMIx_Value_get_size(&val->value, size);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    len = strnlen(val->key, PMIX_MAX_KEYLEN);
    if (PMIX_MAX_KEYLEN == len) {
        *size += PMIX_MAX_KEYLEN;
    } else {
        *size += len + 1;
    }
    *size += sizeof(pmix_info_t);
    return PMIX_SUCCESS;
}

/* Descriptors that travel with a buffer - see pmix_buffer_t.
 *
 * Each is the buffer's own: add_fd stores a duplicate, so the caller keeps
 * the descriptor it passed, and the buffer closes whatever is still in it
 * when it is destructed. A slot that was taken holds -1, which keeps every
 * other descriptor at the index the payload names it by. */
/* Add fd to buf's list, borrowed from ref if ref is non-NULL - in which
 * case the reference passed in becomes the buffer's - and the buffer's
 * own otherwise. On failure nothing is added and nothing is taken */
static pmix_status_t append_fd(pmix_buffer_t *buf, int fd, pmix_fd_holder_t *ref)
{
    int *tmp = (int *) realloc(buf->fds, (buf->nfds + 1) * sizeof(int));

    if (NULL == tmp) {
        return PMIX_ERR_NOMEM;
    }
    buf->fds = tmp;
    if (NULL != ref || NULL != buf->fdrefs) {
        pmix_fd_holder_t **refs = (pmix_fd_holder_t **)
            realloc(buf->fdrefs, (buf->nfds + 1) * sizeof(pmix_fd_holder_t *));
        if (NULL == refs) {
            return PMIX_ERR_NOMEM;
        }
        if (NULL == buf->fdrefs) {
            // every entry so far is the buffer's own
            memset(refs, 0, buf->nfds * sizeof(pmix_fd_holder_t *));
        }
        buf->fdrefs = refs;
        buf->fdrefs[buf->nfds] = ref;
    }
    buf->fds[buf->nfds] = fd;
    buf->nfds++;
    return PMIX_SUCCESS;
}

static int dup_cloexec(int fd, pmix_status_t *rc)
{
    int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);

    if (0 > dup_fd) {
        *rc = (EMFILE == errno || ENFILE == errno) ? PMIX_ERR_OUT_OF_RESOURCE
                                                    : PMIX_ERR_BAD_PARAM;
    } else {
        *rc = PMIX_SUCCESS;
    }
    return dup_fd;
}

static pmix_fd_holder_t *ref_at(const pmix_buffer_t *buf, size_t n)
{
    return (NULL == buf->fdrefs) ? NULL : buf->fdrefs[n];
}

pmix_status_t pmix_bfrops_base_buffer_add_fd(pmix_buffer_t *buf, int fd, size_t *index)
{
    pmix_status_t rc = PMIX_SUCCESS;
    int dup_fd;

    if (NULL == buf || 0 > fd) {
        return PMIX_ERR_BAD_PARAM;
    }
    dup_fd = dup_cloexec(fd, &rc);
    if (0 > dup_fd) {
        return rc;
    }
    rc = append_fd(buf, dup_fd, NULL);
    if (PMIX_SUCCESS != rc) {
        close(dup_fd);
        return rc;
    }
    if (NULL != index) {
        *index = buf->nfds - 1;
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_bfrops_base_buffer_add_fd_ref(pmix_buffer_t *buf, pmix_fd_holder_t *holder,
                                                 size_t *index)
{
    pmix_status_t rc;

    if (NULL == buf || NULL == holder || 0 > holder->fd) {
        return PMIX_ERR_BAD_PARAM;
    }
    PMIX_RETAIN(holder);
    rc = append_fd(buf, holder->fd, holder);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(holder);
        return rc;
    }
    if (NULL != index) {
        *index = buf->nfds - 1;
    }
    return PMIX_SUCCESS;
}

int pmix_bfrops_base_buffer_take_fd(pmix_buffer_t *buf, size_t index)
{
    pmix_fd_holder_t *ref;
    pmix_status_t rc;
    int fd;

    if (NULL == buf || index >= buf->nfds) {
        return -1;
    }
    fd = buf->fds[index];
    ref = ref_at(buf, index);
    buf->fds[index] = -1;
    if (NULL != ref) {
        // borrowed: the caller gets a descriptor of its own
        buf->fdrefs[index] = NULL;
        fd = dup_cloexec(fd, &rc);
        PMIX_RELEASE(ref);
    }
    return fd;
}

pmix_status_t pmix_bfrops_base_buffer_copy_fds(pmix_buffer_t *dest, const pmix_buffer_t *src)
{
    pmix_fd_holder_t *ref;
    pmix_status_t rc;
    size_t n;

    for (n = 0; n < src->nfds; n++) {
        ref = ref_at(src, n);
        if (0 > src->fds[n]) {
            /* an empty slot - one taken, or never received - cannot be
             * sent: sendmsg refuses the whole message for it */
            return PMIX_ERR_BAD_PARAM;
        } else if (NULL != ref) {
            // a borrowed one is borrowed again, not duplicated
            rc = pmix_bfrops_base_buffer_add_fd_ref(dest, ref, NULL);
        } else {
            rc = pmix_bfrops_base_buffer_add_fd(dest, src->fds[n], NULL);
        }
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_bfrops_base_buffer_own_fds(pmix_buffer_t *buf)
{
    pmix_status_t rc = PMIX_SUCCESS, ret;
    pmix_fd_holder_t *ref;
    size_t n;

    if (NULL == buf->fdrefs) {
        return PMIX_SUCCESS;
    }
    for (n = 0; n < buf->nfds; n++) {
        ref = buf->fdrefs[n];
        if (NULL == ref) {
            continue;
        }
        buf->fds[n] = dup_cloexec(buf->fds[n], &ret);
        if (0 > buf->fds[n]) {
            // the entry is left empty, as one that never arrived
            rc = ret;
        }
        PMIX_RELEASE(ref);
    }
    free(buf->fdrefs);
    buf->fdrefs = NULL;
    return rc;
}

void pmix_bfrops_base_buffer_close_fds(pmix_buffer_t *buf)
{
    pmix_fd_holder_t *ref;
    size_t n;

    for (n = 0; n < buf->nfds; n++) {
        ref = ref_at(buf, n);
        if (NULL != ref) {
            PMIX_RELEASE(ref);
        } else if (0 <= buf->fds[n]) {
            close(buf->fds[n]);
        }
    }
    free(buf->fds);
    free(buf->fdrefs);
    buf->fds = NULL;
    buf->fdrefs = NULL;
    buf->nfds = 0;
}
