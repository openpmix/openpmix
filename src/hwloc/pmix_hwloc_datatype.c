/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2023      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include <limits.h>

#include <hwloc.h>
#include <hwloc/shmem.h>

#include "pmix_common.h"
#include "src/mca/bfrops/base/base.h"
#include "src/util/pmix_printf.h"
#include "pmix_hwloc.h"

pmix_status_t pmix_hwloc_pack_cpuset(pmix_buffer_t *buf, pmix_cpuset_t *src,
                                     pmix_pointer_array_t *regtypes)
{
    char *tmp;
    pmix_status_t rc;

    if (NULL == src) {
        /* pack a NULL string */
        tmp = NULL;
        PMIX_BFROPS_PACK_TYPE(rc, buf, &tmp, 1, PMIX_STRING, regtypes);
        /* rc, not PMIX_SUCCESS: reporting success for a pack that failed
         * leaves the buffer one field short, and the peer that unpacks it
         * then reads the next field as this one - the same desync the
         * topology arm below is careful to report */
        return rc;
    }

    if (!pmix_hwloc_source_ok(src->source)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    if (NULL == src->bitmap) {
        /* the process isn't bound */
        tmp = NULL;
    } else {
        /* express the cpuset as a string. hwloc_bitmap_list_asprintf
         * returns the number of characters written (>= 0), and -1 only on
         * error - despite the header comment claiming "0 on success". Test
         * for the negative error value, not non-zero, or every bound cpuset
         * (any non-empty bitmap) is mistaken for a failure. */
        if (0 > hwloc_bitmap_list_asprintf(&tmp, src->bitmap)) {
            return PMIX_ERROR;
        }
    }

    /* pack the string */
    PMIX_BFROPS_PACK_TYPE(rc, buf, &tmp, 1, PMIX_STRING, regtypes);
    free(tmp);

    return rc;
}

pmix_status_t pmix_hwloc_unpack_cpuset(pmix_buffer_t *buf, pmix_cpuset_t *dest,
                                       pmix_pointer_array_t *regtypes)
{
    pmix_status_t rc;
    int cnt;
    char *tmp;
    size_t size;

    /* unpack the cpustring */
    cnt = 1;
    PMIX_BFROPS_UNPACK_TYPE(rc, buf, &tmp, &cnt, PMIX_STRING, regtypes);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    if (NULL == tmp) {
        dest->bitmap = NULL;
    } else {
        /* convert to a bitmap. The string came off the wire, so it is not
         * guaranteed to be the list form pack_cpuset writes; ignoring the
         * parse status handed the caller a half-filled bitmap that looks
         * like a real binding. pmix_hwloc_parse_cpuset_string screens the
         * same call for the same reason, and leaves nothing half-built
         * behind - a caller given an error has no reason to destruct. */
        size = pmix_hwloc_cpulist_size(tmp);
        if (0 == size) {
            dest->bitmap = NULL;
            free(tmp);
            return PMIX_ERR_BAD_PARAM;
        }
        /* the bitmap is as large as the highest index makes it, however
         * short the list - so it is charged as a compressed string is, to
         * what this unpack may expand and not to a multiple of its bytes */
        if (!pmix_bfrop_decompress_charge(size)) {
            dest->bitmap = NULL;
            free(tmp);
            return PMIX_ERR_UNPACK_FAILURE;
        }
        dest->bitmap = hwloc_bitmap_alloc();
        if (NULL == dest->bitmap) {
            free(tmp);
            return PMIX_ERR_NOMEM;
        }
        if (0 != hwloc_bitmap_list_sscanf(dest->bitmap, tmp)) {
            hwloc_bitmap_free(dest->bitmap);
            dest->bitmap = NULL;
            free(tmp);
            return PMIX_ERR_BAD_PARAM;
        }
        free(tmp);
    }
    dest->source = strdup("hwloc");

    return PMIX_SUCCESS;
}

static bool is_flat(const char *source)
{
    return (NULL != source && 0 == strcmp(source, PMIX_HWLOC_FLAT_SOURCE));
}

pmix_status_t pmix_hwloc_copy_cpuset(pmix_cpuset_t *dest, pmix_cpuset_t *src)
{
    return pmix_hwloc_tma_copy_cpuset(dest, src, NULL);
}

/* See the note on PMIX_HWLOC_FLAT_SOURCE in pmix_hwloc.h */
pmix_status_t pmix_hwloc_tma_copy_cpuset(pmix_cpuset_t *dest, const pmix_cpuset_t *src,
                                         pmix_tma_t *tma)
{
    hwloc_bitmap_t bitmap;
    char *list;

    if (NULL == dest || NULL == src) {
        return PMIX_ERR_BAD_PARAM;
    }
    dest->source = NULL;
    dest->bitmap = NULL;

    if (is_flat(src->source)) {
        if (NULL != tma) {
            /* flat to flat */
            dest->source = pmix_tma_strdup(tma, PMIX_HWLOC_FLAT_SOURCE);
            if (NULL != dest->source && NULL != src->bitmap) {
                dest->bitmap = pmix_tma_strdup(tma, (const char *) src->bitmap);
            }
            if (NULL == dest->source || (NULL != src->bitmap && NULL == dest->bitmap)) {
                pmix_hwloc_tma_destruct_cpuset(dest, tma);
                return PMIX_ERR_NOMEM;
            }
            return PMIX_SUCCESS;
        }
        /* rebuild a live one, as unpack_cpuset does */
        if (NULL == src->bitmap) {
            /* not bound */
            dest->source = strdup("hwloc");
            return (NULL == dest->source) ? PMIX_ERR_NOMEM : PMIX_SUCCESS;
        }
        if (!pmix_hwloc_cpulist_ok((const char *) src->bitmap)) {
            return PMIX_ERR_BAD_PARAM;
        }
        bitmap = hwloc_bitmap_alloc();
        if (NULL == bitmap) {
            return PMIX_ERR_NOMEM;
        }
        if (0 != hwloc_bitmap_list_sscanf(bitmap, (const char *) src->bitmap)) {
            hwloc_bitmap_free(bitmap);
            return PMIX_ERR_BAD_PARAM;
        }
        dest->source = strdup("hwloc");
        if (NULL == dest->source) {
            hwloc_bitmap_free(bitmap);
            return PMIX_ERR_NOMEM;
        }
        dest->bitmap = bitmap;
        return PMIX_SUCCESS;
    }

    if (NULL != tma) {
        /* flatten what pack would send: a NULL source is hwloc's, and a
         * NULL bitmap is a process that is not bound */
        if (!pmix_hwloc_source_ok(src->source)) {
            return PMIX_ERR_NOT_SUPPORTED;
        }
        dest->source = pmix_tma_strdup(tma, PMIX_HWLOC_FLAT_SOURCE);
        if (NULL == dest->source) {
            return PMIX_ERR_NOMEM;
        }
        if (NULL == src->bitmap) {
            return PMIX_SUCCESS;
        }
        /* the list format is what pack_cpuset sends, and
         * hwloc_bitmap_list_sscanf reads every bitmap it writes, an
         * infinite one ("8-") and an empty one ("") included. The return
         * is the character count, with -1 on error. */
        if (0 > hwloc_bitmap_list_asprintf(&list, src->bitmap)) {
            pmix_hwloc_tma_destruct_cpuset(dest, tma);
            return PMIX_ERR_NOMEM;
        }
        dest->bitmap = pmix_tma_strdup(tma, list);
        free(list);
        if (NULL == dest->bitmap) {
            pmix_hwloc_tma_destruct_cpuset(dest, tma);
            return PMIX_ERR_NOMEM;
        }
        return PMIX_SUCCESS;
    }

    if (!pmix_hwloc_source_ok(src->source)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    if (NULL == src->bitmap) {
        /* not bound: the same cpuset unpack_cpuset produces */
        dest->source = strdup("hwloc");
        return (NULL == dest->source) ? PMIX_ERR_NOMEM : PMIX_SUCCESS;
    }

    /* copy the src bitmap */
    dest->bitmap = hwloc_bitmap_dup(src->bitmap);
    dest->source = strdup("hwloc");
    if (NULL == dest->bitmap || NULL == dest->source) {
        if (NULL != dest->bitmap) {
            hwloc_bitmap_free(dest->bitmap);
            dest->bitmap = NULL;
        }
        free(dest->source);
        dest->source = NULL;
        return PMIX_ERR_NOMEM;
    }
    return PMIX_SUCCESS;
}

void pmix_hwloc_tma_destruct_cpuset(pmix_cpuset_t *cpuset, pmix_tma_t *tma)
{
    if (NULL == cpuset) {
        return;
    }
    if (NULL == tma) {
        pmix_hwloc_destruct_cpuset(cpuset);
        return;
    }
    /* through an allocator, the only form is the flat one; its two
     * strings - either possibly missing after a failed copy - came from
     * that allocator */
    if (NULL != cpuset->bitmap) {
        pmix_tma_free(tma, cpuset->bitmap);
        cpuset->bitmap = NULL;
    }
    if (NULL != cpuset->source) {
        pmix_tma_free(tma, cpuset->source);
        cpuset->source = NULL;
    }
}

char *pmix_hwloc_print_cpuset(pmix_cpuset_t *src)
{
    char *tmp;

    if (NULL == src) {
        return NULL;
    }
    if (!pmix_hwloc_source_ok(src->source)) {
        return NULL;
    }
    if (NULL == src->bitmap) {
        return NULL;
    }

    /* express the cpuset as a string. As above, the return is the character
     * count (>= 0), with -1 signalling error - not "0 on success". */
    if (0 > hwloc_bitmap_list_asprintf(&tmp, src->bitmap)) {
        return NULL;
    }

    return tmp;
}

void pmix_hwloc_destruct_cpuset(pmix_cpuset_t *src)
{
    if (NULL == src || !pmix_hwloc_source_ok(src->source)) {
        return;
    }

    if (NULL != src->bitmap) {
        hwloc_bitmap_free(src->bitmap);
        src->bitmap = NULL;
    }
    free(src->source);
    src->source = NULL;
}

// avoid ABI break
void pmix_ploc_base_destruct_cpuset(pmix_cpuset_t *cpuset)
{
    pmix_hwloc_destruct_cpuset(cpuset);
    return;
}

void pmix_hwloc_release_cpuset(pmix_cpuset_t *ptr, size_t sz)
{
    size_t n;

    if (NULL == ptr) {
        return;
    }

    for (n = 0; n < sz; n++) {
        pmix_hwloc_destruct_cpuset(&ptr[n]);
    }
    free(ptr);
}

// avoid ABI break
void pmix_ploc_base_release_cpuset(pmix_cpuset_t *cpuset, size_t n)
{
    pmix_hwloc_release_cpuset(cpuset, n);
    return;
}

pmix_status_t pmix_hwloc_get_cpuset_size(pmix_cpuset_t *ptr, size_t *sz)
{
    char *tmp;
    int len;

    /* This reports the storage a cpuset carries BEYOND sizeof(pmix_cpuset_t) -
     * the caller (PMIx_Value_get_size / the data_array size walker in
     * bfrop_base_fns.c) has already counted the struct itself. What the cpuset
     * actually costs to carry is its serialized form, which is what
     * pmix_hwloc_pack_cpuset writes: the list-format string.
     *
     * This used to measure hwloc_bitmap_weight() of a FILLED bitmap, which
     * ignored ptr entirely and - because a filled bitmap is infinitely set -
     * made hwloc_bitmap_weight return -1. Cast to size_t that handed every
     * caller SIZE_MAX, and the array walker then overflowed its running total.
     */
    *sz = 0;
    if (NULL == ptr) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* only report a size for a cpuset we own */
    if (!pmix_hwloc_source_ok(ptr->source)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    if (NULL == ptr->bitmap) {
        /* unbound - packs as a NULL string */
        return PMIX_SUCCESS;
    }
    /* as elsewhere, the return is the character count, with -1 on error */
    len = hwloc_bitmap_list_asprintf(&tmp, ptr->bitmap);
    if (0 > len) {
        return PMIX_ERROR;
    }
    *sz = (size_t) len + 1; // include the terminating NUL
    free(tmp);
    return PMIX_SUCCESS;
}

pmix_status_t pmix_hwloc_pack_topology(pmix_buffer_t *buf, pmix_topology_t *src,
                                       pmix_pointer_array_t *regtypes)
{
    /* NOTE: hwloc defines topology_t as a pointer to a struct! */
    pmix_status_t rc;
    char *xmlbuffer = NULL;
    int len;

    /* An empty topology object is the wire form of "no topology" - it is how
     * a caller says "use your own". Callers cannot express that by passing a
     * NULL pointer, because the generic pack entry point rejects a NULL
     * source before we are reached, so accept both forms here. */
    if (NULL == src || NULL == src->topology) {
        /* pack a NULL string */
        PMIX_BFROPS_PACK_TYPE(rc, buf, &xmlbuffer, 1, PMIX_STRING, regtypes);
        return rc;
    }

    if (!pmix_hwloc_source_ok(src->source)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    /* Extract an xml-buffer representation of the tree. We deliberately do
     * NOT hand-serialize the hwloc topology_support structs anymore. Those
     * structs are arrays of boolean bytes that grow across hwloc releases,
     * so packing sizeof(struct ...) raw bytes made the wire format depend on
     * the builder's hwloc ABI: two peers linked against different hwloc
     * versions disagreed on the byte count and desynced the buffer. Instead
     * we rely on hwloc itself - since hwloc 2.3 the support flags are embedded
     * in the exported XML, and the unpacker recovers them via
     * HWLOC_TOPOLOGY_FLAG_IMPORT_SUPPORT (see pmix_hwloc_unpack_topology). */
    if (0 != hwloc_topology_export_xmlbuffer(src->topology, &xmlbuffer, &len, 0)) {
        return PMIX_ERROR;
    }

    /* add to buffer */
    PMIX_BFROPS_PACK_TYPE(rc, buf, &xmlbuffer, 1, PMIX_STRING, regtypes);
    /* hwloc_free_xmlbuffer, not free: hwloc dispatches the export to
     * whichever XML backend it was built with, and the libxml one allocates
     * the buffer through libxml2 (xmlDocDumpFormatMemoryEnc) and releases it
     * with xmlFree. Handing that block to the C library's free() is a
     * cross-allocator release - undefined, and heap corruption wherever
     * libxml2's allocator is not the C library's. The exporters in
     * pmix_hwloc.c already do this correctly. */
    hwloc_free_xmlbuffer(src->topology, xmlbuffer);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    return PMIX_SUCCESS;
}

/* Load a topology some other process exported - unpack_topology and the
 * rebuild of a flat one both come here, so a topology read from a
 * segment is the one its reader would have unpacked. len counts the
 * terminating NUL.
 *
 * This is a topology imported from another process, not the machine we
 * are running on, so we do NOT assert IS_THISSYSTEM here - that flag is
 * reserved for the topology we actually bind against, which is
 * established in pmix_hwloc.c. On hwloc 2.3+, IMPORT_SUPPORT pulls the
 * origin machine's topology_support flags in from the XML, replacing the
 * old, non-portable hand-serialization of those structs (see the pack
 * routine). If the XML came from a pre-2.3 exporter it simply carries no
 * support info and imported_support is left unset. */
static pmix_status_t load_imported_xml(const char *xml, size_t len, hwloc_topology_t *out)
{
    hwloc_topology_t t;
    unsigned long flags;

    if (!pmix_hwloc_xml_ok(xml, len)) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (0 != hwloc_topology_init(&t)) {
        return PMIX_ERROR;
    }
    if (0 != hwloc_topology_set_xmlbuffer(t, xml, (int) len)) {
        hwloc_topology_destroy(t);
        return PMIX_ERROR;
    }
    flags = HWLOC_TOPOLOGY_FLAG_INCLUDE_DISALLOWED;
#if HWLOC_API_VERSION >= 0x00020300
    flags |= HWLOC_TOPOLOGY_FLAG_IMPORT_SUPPORT;
#endif
    if (0 != hwloc_topology_set_io_types_filter(t, HWLOC_TYPE_FILTER_KEEP_IMPORTANT)) {
        hwloc_topology_destroy(t);
        return PMIX_ERROR;
    }
    if (0 != hwloc_topology_set_flags(t, flags)) {
        hwloc_topology_destroy(t);
        return PMIX_ERROR;
    }
    /* now load the topology */
    if (0 != hwloc_topology_load(t)) {
        hwloc_topology_destroy(t);
        return PMIX_ERROR;
    }
    *out = t;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_hwloc_unpack_topology(pmix_buffer_t *buf, pmix_topology_t *dest,
                                         pmix_pointer_array_t *regtypes)
{
    /* NOTE: hwloc defines topology_t as a pointer to a struct! */
    pmix_status_t rc;
    char *xmlbuffer = NULL;
    int cnt;
    hwloc_topology_t t;

    /* unpack the xml string */
    cnt = 1;
    PMIX_BFROPS_UNPACK_TYPE(rc, buf, &xmlbuffer, &cnt, PMIX_STRING, regtypes);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* if it is NULL, then return a NULL topology */
    if (NULL == xmlbuffer) {
        dest->source = strdup("hwloc");
        dest->topology = NULL;
        return PMIX_SUCCESS;
    }

    /* convert the xml */
    rc = load_imported_xml(xmlbuffer, strlen(xmlbuffer) + 1, &t);
    free(xmlbuffer);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    dest->source = strdup("hwloc");
    dest->topology = (void *) t;

    return PMIX_SUCCESS;
}

pmix_status_t pmix_hwloc_copy_topology(pmix_topology_t *dest, pmix_topology_t *src)
{
    return pmix_hwloc_tma_copy_topology(dest, src, NULL);
}

/* Build a live topology from a flat one, as unpack_topology builds one
 * from the same XML off the wire. */
static pmix_status_t rebuild_topology(pmix_topology_t *dest,
                                      const pmix_hwloc_flat_topology_t *flat)
{
    hwloc_topology_t t;
    pmix_status_t rc;

    if (0 == flat->len || '\0' != flat->xml[flat->len - 1]) {
        return PMIX_ERR_BAD_PARAM;
    }
    rc = load_imported_xml(flat->xml, flat->len, &t);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    dest->source = strdup("hwloc");
    if (NULL == dest->source) {
        hwloc_topology_destroy(t);
        return PMIX_ERR_NOMEM;
    }
    dest->topology = (void *) t;
    return PMIX_SUCCESS;
}

/* See the note on PMIX_HWLOC_FLAT_SOURCE in pmix_hwloc.h */
pmix_status_t pmix_hwloc_tma_copy_topology(pmix_topology_t *dest,
                                           const pmix_topology_t *src,
                                           pmix_tma_t *tma)
{
    pmix_hwloc_flat_topology_t *flat;
    const pmix_hwloc_flat_topology_t *sflat;
    char *xml;
    int len;

    if (NULL == dest || NULL == src) {
        return PMIX_ERR_BAD_PARAM;
    }
    dest->source = NULL;
    dest->topology = NULL;

    if (is_flat(src->source)) {
        sflat = (const pmix_hwloc_flat_topology_t *) src->topology;
        if (NULL == tma) {
            if (NULL == sflat) {
                /* the empty topology */
                dest->source = strdup("hwloc");
                return (NULL == dest->source) ? PMIX_ERR_NOMEM : PMIX_SUCCESS;
            }
            return rebuild_topology(dest, sflat);
        }
        /* flat to flat */
        dest->source = pmix_tma_strdup(tma, PMIX_HWLOC_FLAT_SOURCE);
        if (NULL == dest->source) {
            return PMIX_ERR_NOMEM;
        }
        if (NULL != sflat) {
            flat = (pmix_hwloc_flat_topology_t *)
                pmix_tma_malloc(tma, sizeof(*flat) + sflat->len);
            if (NULL == flat) {
                pmix_hwloc_tma_destruct_topology(dest, tma);
                return PMIX_ERR_NOMEM;
            }
            memcpy(flat, sflat, sizeof(*flat) + sflat->len);
            dest->topology = flat;
        }
        return PMIX_SUCCESS;
    }

    if (NULL != tma) {
        /* flatten what pack would send: a NULL source is hwloc's */
        if (!pmix_hwloc_source_ok(src->source)) {
            return PMIX_ERR_NOT_SUPPORTED;
        }
        dest->source = pmix_tma_strdup(tma, PMIX_HWLOC_FLAT_SOURCE);
        if (NULL == dest->source) {
            return PMIX_ERR_NOMEM;
        }
        if (NULL == src->topology) {
            /* the empty topology stays empty */
            return PMIX_SUCCESS;
        }
        if (0 != hwloc_topology_export_xmlbuffer(src->topology, &xml, &len, 0)) {
            pmix_hwloc_tma_destruct_topology(dest, tma);
            return PMIX_ERROR;
        }
        /* len counts the terminating NUL */
        flat = (pmix_hwloc_flat_topology_t *)
            pmix_tma_malloc(tma, sizeof(*flat) + (size_t) len);
        if (NULL == flat) {
            hwloc_free_xmlbuffer(src->topology, xml);
            pmix_hwloc_tma_destruct_topology(dest, tma);
            return PMIX_ERR_NOMEM;
        }
        flat->len = (size_t) len;
        memcpy(flat->xml, xml, (size_t) len);
        /* hwloc_free_xmlbuffer, not free - see pmix_hwloc_pack_topology */
        hwloc_free_xmlbuffer(src->topology, xml);
        dest->topology = flat;
        return PMIX_SUCCESS;
    }
    if (!pmix_hwloc_source_ok(src->source)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    /* An empty topology object is a legal value, not a broken one: it is how
     * a caller says "no topology, use yours", which is why pack_topology
     * accepts it. hwloc_topology_dup() reads its source's root object before
     * it checks anything, so handing it a NULL is a segfault rather than an
     * error return. Copy the emptiness. */
    if (NULL == src->topology) {
        dest->topology = NULL;
        dest->source = strdup("hwloc");
        return PMIX_SUCCESS;
    }

    /* use the hwloc dup function */
    if (0 != hwloc_topology_dup((hwloc_topology_t *) &dest->topology, src->topology)) {
        return PMIX_ERROR;
    }
    dest->source = strdup("hwloc");

    return PMIX_SUCCESS;
}

#define PMIX_HWLOC_MAX_STRING 2048

static void print_hwloc_obj(char **output, char *prefix, hwloc_topology_t topo, hwloc_obj_t obj)
{
    hwloc_obj_t obj2;
    /* PMIX_HWLOC_MAX_STRING, not a smaller literal: the cpuset render below
     * was handed PMIX_HWLOC_MAX_STRING as its length while this buffer was
     * only half that, so a machine with enough PUs to need more than the
     * buffer's real size overran the stack. Every snprintf-style call here
     * now takes sizeof(string) so the two can never disagree again. */
    char string[PMIX_HWLOC_MAX_STRING], *tmp, *tmp2, *pfx;
    unsigned i;
    struct hwloc_topology_support *support;

    /* print the object type */
    hwloc_obj_type_snprintf(string, sizeof(string), obj, 1);
    pmix_asprintf(&pfx, "\n%s\t", (NULL == prefix) ? "" : prefix);
    pmix_asprintf(&tmp, "%sType: %s Number of child objects: %u%sName=%s",
                  (NULL == prefix) ? "" : prefix, string, obj->arity, pfx,
                  (NULL == obj->name) ? "NULL" : obj->name);
    if (0 < hwloc_obj_attr_snprintf(string, sizeof(string), obj, pfx, 1)) {
        /* print the attributes */
        pmix_asprintf(&tmp2, "%s%s%s", tmp, pfx, string);
        free(tmp);
        tmp = tmp2;
    }
    /* print the cpusets - apparently, some new HWLOC types don't
     * have cpusets, so protect ourselves here
     */
    if (NULL != obj->cpuset) {
        hwloc_bitmap_snprintf(string, sizeof(string), obj->cpuset);
        pmix_asprintf(&tmp2, "%s%sCpuset:  %s", tmp, pfx, string);
        free(tmp);
        tmp = tmp2;
    }
    if (HWLOC_OBJ_MACHINE == obj->type) {
        /* root level object - add support values. The support bits are only
         * trustworthy when they describe a real machine: either this is our
         * own (this-system) topology, or hwloc imported them from the XML of
         * a 2.3+ exporter. A topology exported by an older hwloc carries no
         * support info, so we report it as unavailable rather than print
         * misleading values. */
        bool have_support = (0 != hwloc_topology_is_thissystem(topo));
        support = (struct hwloc_topology_support *) hwloc_topology_get_support(topo);
#if HWLOC_API_VERSION >= 0x00020300
        if (!have_support && NULL != support->misc && support->misc->imported_support) {
            have_support = true;
        }
#endif
        if (have_support) {
            pmix_asprintf(&tmp2, "%s%sBind CPU proc:   %s%sBind CPU thread: %s", tmp, pfx,
                          (support->cpubind->set_thisproc_cpubind) ? "TRUE" : "FALSE", pfx,
                          (support->cpubind->set_thisthread_cpubind) ? "TRUE" : "FALSE");
            free(tmp);
            tmp = tmp2;
            pmix_asprintf(&tmp2, "%s%sBind MEM proc:   %s%sBind MEM thread: %s", tmp, pfx,
                          (support->membind->set_thisproc_membind) ? "TRUE" : "FALSE", pfx,
                          (support->membind->set_thisthread_membind) ? "TRUE" : "FALSE");
            free(tmp);
            tmp = tmp2;
        } else {
            pmix_asprintf(&tmp2, "%s%sBind support:    not available", tmp, pfx);
            free(tmp);
            tmp = tmp2;
        }
    }
    pmix_asprintf(&tmp2, "%s%s\n", (NULL == *output) ? "" : *output, tmp);
    free(tmp);
    free(pfx);
    pmix_asprintf(&pfx, "%s\t", (NULL == prefix) ? "" : prefix);
    for (i = 0; i < obj->arity; i++) {
        obj2 = obj->children[i];
        /* print the object */
        print_hwloc_obj(&tmp2, pfx, topo, obj2);
    }
    free(pfx);
    if (NULL != *output) {
        free(*output);
    }
    *output = tmp2;
}

char *pmix_hwloc_print_topology(pmix_topology_t *src)
{
    hwloc_obj_t obj;
    char *tmp = NULL;

    if (NULL == src || !pmix_hwloc_source_ok(src->source)) {
        return NULL;
    }
    /* the same empty-topology value copy_topology accepts above; there is
     * no tree to render, and hwloc_get_root_obj() dereferences its argument
     * without checking it. pmix_hwloc_get_topology_size screens this. */
    if (NULL == src->topology) {
        return NULL;
    }

    /* get root object */
    obj = hwloc_get_root_obj(src->topology);
    /* print it */
    print_hwloc_obj(&tmp, NULL, src->topology, obj);
    return tmp;
}

void pmix_hwloc_destruct_topology(pmix_topology_t *src)
{
    if (NULL == src || !pmix_hwloc_source_ok(src->source)) {
        return;
    }

    /* A handle filled in by PMIx_Load_topology holds the library's own
     * topology, which is not the caller's to destroy - see
     * pmix_hwloc_topology_is_lent. Clear the handle and leave the topology
     * alone. The library's own handle is the exception: that one does own
     * what it holds, unless the host lent it to us. */
    if (NULL != src->topology) {
        if (src == &pmix_globals.topology) {
            if (!pmix_globals.external_topology) {
                hwloc_topology_destroy(src->topology);
            }
        } else if (!pmix_hwloc_topology_is_lent(src->topology)) {
            hwloc_topology_destroy(src->topology);
        }
        src->topology = NULL;
    }

    /* the source PMIx_Load_topology reports when the caller named none is
     * static storage */
    if (src->source != pmix_hwloc_load_source) {
        free(src->source);
    }
    src->source = NULL;
}

// avoid ABI break
void pmix_ploc_base_destruct_topology(pmix_topology_t *topo)
{
    pmix_hwloc_destruct_topology(topo);
    return;
}

void pmix_hwloc_tma_destruct_topology(pmix_topology_t *topo, pmix_tma_t *tma)
{
    if (NULL == topo) {
        return;
    }
    if (NULL == tma) {
        pmix_hwloc_destruct_topology(topo);
        return;
    }
    /* through an allocator, the only form is the flat one */
    if (NULL != topo->topology) {
        pmix_tma_free(tma, topo->topology);
        topo->topology = NULL;
    }
    if (NULL != topo->source) {
        pmix_tma_free(tma, topo->source);
        topo->source = NULL;
    }
}

void pmix_hwloc_release_topology(pmix_topology_t *src, size_t sz)
{
    size_t n;

    if (NULL == src) {
        return;
    }

    for (n = 0; n < sz; n++) {
        pmix_hwloc_destruct_topology(&src[n]);
    }
    free(src);
}

// avoid ABI break
void pmix_ploc_base_release_topology(pmix_topology_t *topo, size_t n)
{
    pmix_hwloc_release_topology(topo, n);
    return;
}

pmix_status_t pmix_hwloc_get_topology_size(pmix_topology_t *ptr, size_t *sz)
{
    int err;

    *sz = 0;
    if (NULL == ptr || NULL == ptr->topology) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* only report a size for a topology we own */
    if (!pmix_hwloc_source_ok(ptr->source)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    err = hwloc_shmem_topology_get_length(ptr->topology, sz, 0);
    if (0 != err) {
        *sz = 0;
        return PMIX_ERROR;
    }
    return PMIX_SUCCESS;
}
