/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Comparing, copying, printing and converting values:
 *
 *   compare -> every field counts: an envar's separator, a process's
 *              state, the number of dimensions of a coordinate - and
 *              numbers are ordered by value, whatever their bytes
 *   copy    -> a double, a data type, a query with several qualifiers and
 *              a kval are copied whole
 *   print   -> a device type prints its value, and a time too far off to
 *              have a date prints its number
 *   convert -> a float or double larger than the integer it is read as
 *              is an error, up to and including the first one too large
 */

#include "src/include/pmix_config.h"

#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/base/base.h"

static int npass = 0;
static int nfail = 0;

static void report(const char *name, bool ok)
{
    fprintf(stdout, "  %s: %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) {
        ++npass;
    } else {
        ++nfail;
    }
}

/* a is the smaller, whichever comes first */
static bool ordered(pmix_value_t *a, pmix_value_t *b)
{
    return PMIX_VALUE2_GREATER == PMIx_Value_compare(a, b) &&
           PMIX_VALUE1_GREATER == PMIx_Value_compare(b, a) &&
           PMIX_EQUAL == PMIx_Value_compare(a, a);
}

static void test_compare(void)
{
    pmix_value_t a, b;
    pmix_proc_info_t p1, p2;
    pmix_coord_t c1, c2;
    uint32_t two[2] = {1, 2}, three[3] = {1, 2, 3};

    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));

    a.type = b.type = PMIX_ENVAR;
    a.data.envar.envar = b.data.envar.envar = "PATH";
    a.data.envar.value = b.data.envar.value = "/bin";
    a.data.envar.separator = ',';
    b.data.envar.separator = ':';
    report("envars differ by separator", ordered(&a, &b));

    memset(&p1, 0, sizeof(p1));
    PMIX_LOAD_PROCID(&p1.proc, "job", 1);
    p2 = p1;
    p1.state = PMIX_PROC_STATE_RUNNING;
    p2.state = PMIX_PROC_STATE_TERMINATED;
    a.type = b.type = PMIX_PROC_INFO;
    a.data.pinfo = &p1;
    b.data.pinfo = &p2;
    report("processes differ by state", ordered(&a, &b));

    memset(&c1, 0, sizeof(c1));
    c1.view = PMIX_COORD_LOGICAL_VIEW;
    c2 = c1;
    a.type = b.type = PMIX_COORD;
    a.data.coord = &c1;
    b.data.coord = &c2;
    report("coordinates of no dimensions are equal", PMIX_EQUAL == PMIx_Value_compare(&a, &b));
    c1.coord = two;
    c1.dims = 2;
    c2.coord = three;
    c2.dims = 3;
    report("coordinates differ by dimensions", ordered(&a, &b));
}

/* Numbers are ordered by value. Each pair is one that comparing bytes
 * gets wrong on a little-endian machine: the smaller has the larger
 * first byte, or is negative */
#define ORDER(t, field, lo, hi)                                       \
do {                                                                  \
    pmix_value_t _a, _b;                                              \
    memset(&_a, 0, sizeof(_a));                                       \
    memset(&_b, 0, sizeof(_b));                                       \
    _a.type = _b.type = t;                                            \
    _a.data.field = lo;                                               \
    _b.data.field = hi;                                               \
    report("numbers in order: " #t " " #lo " < " #hi, ordered(&_a, &_b)); \
} while (0)

#define ORDER_ARRAY(t, ctype, lo, hi)                                 \
do {                                                                  \
    pmix_value_t _a, _b;                                              \
    ctype _x[2];                                                      \
    ctype _y[2];                                                      \
    pmix_data_array_t _dx, _dy;                                       \
    memset(&_a, 0, sizeof(_a));                                       \
    memset(&_b, 0, sizeof(_b));                                       \
    _x[0] = _y[0] = hi;                                               \
    _x[1] = lo;                                                       \
    _y[1] = hi;                                                       \
    _dx.type = _dy.type = t;                                          \
    _dx.size = _dy.size = 2;                                          \
    _dx.array = _x;                                                   \
    _dy.array = _y;                                                   \
    _a.type = _b.type = PMIX_DATA_ARRAY;                              \
    _a.data.darray = &_dx;                                            \
    _b.data.darray = &_dy;                                            \
    report("arrays in order: " #t " " #lo " < " #hi, ordered(&_a, &_b)); \
} while (0)

static void test_compare_numbers(void)
{
    pmix_value_t a, b;
    pmix_coord_t c1, c2;
    uint32_t low[2] = {1, 255}, high[2] = {1, 256};

    ORDER(PMIX_SIZE, size, 255, 256);
    ORDER(PMIX_PID, pid, 255, 256);
    ORDER(PMIX_INT, integer, 255, 256);
    ORDER(PMIX_INT, integer, -1, 1);
    ORDER(PMIX_INT8, int8, -1, 1);
    ORDER(PMIX_INT16, int16, 255, 256);
    ORDER(PMIX_INT16, int16, -1, 1);
    ORDER(PMIX_INT32, int32, 255, 256);
    ORDER(PMIX_INT32, int32, -1, 1);
    ORDER(PMIX_INT64, int64, 255, 256);
    ORDER(PMIX_INT64, int64, -1, 1);
    /* the same bits are a large number when unsigned */
    ORDER(PMIX_UINT, uint, 1, UINT_MAX);
    ORDER(PMIX_UINT8, uint8, 1, UINT8_MAX);
    ORDER(PMIX_UINT16, uint16, 255, 256);
    ORDER(PMIX_UINT16, uint16, 1, UINT16_MAX);
    ORDER(PMIX_UINT32, uint32, 255, 256);
    ORDER(PMIX_UINT32, uint32, 1, UINT32_MAX);
    ORDER(PMIX_UINT64, uint64, 255, 256);
    ORDER(PMIX_UINT64, uint64, 1, UINT64_MAX);
    ORDER(PMIX_TIME, time, 255, 256);
    ORDER(PMIX_STATUS, status, PMIX_ERR_BAD_PARAM, PMIX_SUCCESS);
    ORDER(PMIX_PROC_RANK, rank, 255, 256);
    ORDER(PMIX_INFO_DIRECTIVES, infodirs, 255, 256);
    ORDER(PMIX_DATA_TYPE, dtype, 255, 256);
    ORDER(PMIX_IOF_CHANNEL, channel, 255, 256);
    ORDER(PMIX_LOCTYPE, locality, 255, 256);
    ORDER(PMIX_DEVTYPE, devtype, 255, 256);
    ORDER(PMIX_BOOL, flag, false, true);

    ORDER(PMIX_FLOAT, fval, 1.1f, 2.0f);
    ORDER(PMIX_FLOAT, fval, -2.0f, -1.1f);
    ORDER(PMIX_DOUBLE, dval, 1.1, 2.0);
    ORDER(PMIX_DOUBLE, dval, -1.0, 1.0);
    ORDER(PMIX_DOUBLE, dval, -0.0, 0.0);
    ORDER(PMIX_DOUBLE, dval, INFINITY, NAN);
    ORDER(PMIX_FLOAT, fval, -INFINITY, NAN);

    ORDER_ARRAY(PMIX_SIZE, size_t, 255, 256);
    ORDER_ARRAY(PMIX_INT, int, -1, 1);
    ORDER_ARRAY(PMIX_UINT, unsigned int, 1, UINT_MAX);
    ORDER_ARRAY(PMIX_INT8, int8_t, -1, 1);
    ORDER_ARRAY(PMIX_UINT16, uint16_t, 255, 256);
    ORDER_ARRAY(PMIX_INT64, int64_t, -1, 1);
    ORDER_ARRAY(PMIX_PROC_RANK, pmix_rank_t, 255, 256);
    ORDER_ARRAY(PMIX_STATUS, pmix_status_t, PMIX_ERR_BAD_PARAM, PMIX_SUCCESS);
    ORDER_ARRAY(PMIX_FLOAT, float, 1.1f, 2.0f);
    ORDER_ARRAY(PMIX_DOUBLE, double, INFINITY, NAN);
    ORDER_ARRAY(PMIX_POINTER, void *, (void *) 255, (void *) 256);

    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&c1, 0, sizeof(c1));
    c1.view = PMIX_COORD_LOGICAL_VIEW;
    c1.dims = 2;
    c2 = c1;
    c1.coord = low;
    c2.coord = high;
    a.type = b.type = PMIX_COORD;
    a.data.coord = &c1;
    b.data.coord = &c2;
    report("coordinates in order", ordered(&a, &b));
}

static void test_copy(void)
{
    double dbl = 2.5, *dcopy = NULL;
    pmix_data_type_t type = PMIX_ENVAR, *tcopy = NULL;
    pmix_query_t query, *qcopy = NULL;
    pmix_kval_t *kv, *kcopy = NULL;
    pmix_byte_object_t bo = {NULL, 0}, *bcopy = NULL;
    pmix_status_t rc;

    rc = PMIx_Data_copy((void **) &dcopy, &dbl, PMIX_DOUBLE);
    report("a double is copied", PMIX_SUCCESS == rc && NULL != dcopy && 2.5 == *dcopy);
    free(dcopy);

    rc = PMIx_Data_copy((void **) &tcopy, &type, PMIX_DATA_TYPE);
    report("a data type is copied", PMIX_SUCCESS == rc && NULL != tcopy && PMIX_ENVAR == *tcopy);
    free(tcopy);

    rc = PMIx_Data_copy((void **) &bcopy, &bo, PMIX_BYTE_OBJECT);
    report("an empty byte object is copied",
           PMIX_SUCCESS == rc && NULL != bcopy && 0 == bcopy->size);
    if (NULL != bcopy) {
        PMIX_BYTE_OBJECT_FREE(bcopy, 1);
    }

    PMIX_QUERY_CONSTRUCT(&query);
    PMIx_Argv_append_nosize(&query.keys, "one");
    PMIx_Argv_append_nosize(&query.keys, "two");
    PMIX_QUERY_QUALIFIERS_CREATE(&query, 3);
    PMIX_INFO_LOAD(&query.qualifiers[0], "q0", "zero", PMIX_STRING);
    PMIX_INFO_LOAD(&query.qualifiers[1], "q1", "one", PMIX_STRING);
    PMIX_INFO_LOAD(&query.qualifiers[2], "q2", "two", PMIX_STRING);
    rc = PMIx_Data_copy((void **) &qcopy, &query, PMIX_QUERY);
    report("a query is copied with all its qualifiers",
           PMIX_SUCCESS == rc && NULL != qcopy && 2 == PMIx_Argv_count(qcopy->keys) &&
               3 == qcopy->nqual && PMIX_CHECK_KEY(&qcopy->qualifiers[2], "q2") &&
               PMIX_STRING == qcopy->qualifiers[2].value.type &&
               0 == strcmp("two", qcopy->qualifiers[2].value.data.string));
    if (NULL != qcopy) {
        PMIX_QUERY_FREE(qcopy, 1);
    }
    PMIX_QUERY_DESTRUCT(&query);

    PMIX_KVAL_NEW(kv, "key");
    PMIx_Value_load(kv->value, "value", PMIX_STRING);
    rc = pmix_bfrops_base_copy_kval(&kcopy, kv, PMIX_KVAL);
    report("a kval is copied with its key",
           PMIX_SUCCESS == rc && NULL != kcopy && NULL != kcopy->key &&
               0 == strcmp("key", kcopy->key) && NULL != kcopy->value &&
               PMIX_STRING == kcopy->value->type &&
               0 == strcmp("value", kcopy->value->data.string));
    if (NULL != kcopy) {
        PMIX_RELEASE(kcopy);
    }
    PMIX_RELEASE(kv);
}

static bool prints(void *src, pmix_data_type_t type, const char *expected)
{
    char *out = NULL;
    bool ok = (PMIX_SUCCESS == PMIx_Data_print(&out, NULL, src, type) && NULL != out &&
               NULL != strstr(out, expected));

    if (!ok) {
        fprintf(stdout, "    printed: %s\n", (NULL == out) ? "nothing" : out);
    }
    free(out);
    return ok;
}

static void test_print(void)
{
    pmix_device_type_t dev = PMIX_DEVTYPE_GPU;
    time_t far = (time_t) INT64_MAX;
    pmix_pdata_t pdata;
    char expected[64];

    snprintf(expected, sizeof(expected), "Value: 0x%" PRIx64, (uint64_t) PMIX_DEVTYPE_GPU);
    report("a device type prints its value", prints(&dev, PMIX_DEVTYPE, expected));

    snprintf(expected, sizeof(expected), "Value: %lld", (long long) far);
    report("a time with no date prints its number", prints(&far, PMIX_TIME, expected));

    PMIX_PDATA_CONSTRUCT(&pdata);
    PMIX_LOAD_PROCID(&pdata.proc, "job", 3);
    PMIX_LOAD_KEY(pdata.key, "published");
    PMIx_Value_load(&pdata.value, "value", PMIX_STRING);
    report("published data prints its key", prints(&pdata, PMIX_PDATA, "published"));
    PMIX_PDATA_DESTRUCT(&pdata);
}

static bool refused(double from, pmix_data_type_t type)
{
    pmix_value_t val;
    uint64_t dest = 0;
    bool ok;

    PMIx_Value_load(&val, &from, PMIX_DOUBLE);
    ok = (PMIX_ERR_LOST_PRECISION == PMIx_Value_get_number(&val, &dest, type));
    /* each of those tried is a power of two, so it is the same as a float */
    val.type = PMIX_FLOAT;
    val.data.fval = (float) from;
    return ok && PMIX_ERR_LOST_PRECISION == PMIx_Value_get_number(&val, &dest, type);
}

static void test_convert(void)
{
    pmix_value_t val;
    unsigned int u = 0;
    int64_t i64 = 0;
    double dbl = 4294967295.0;

    report("2^32 is no unsigned int", refused(4294967296.0, PMIX_UINT));
    report("nor is 2^33", refused(8589934592.0, PMIX_UINT));
    report("2^63 is no int64", refused(9223372036854775808.0, PMIX_INT64));
    report("2^64 is no uint64", refused(18446744073709551616.0, PMIX_UINT64));
    report("nor a size", refused(18446744073709551616.0, PMIX_SIZE));

    PMIx_Value_load(&val, &dbl, PMIX_DOUBLE);
    report("the largest unsigned int is one",
           PMIX_SUCCESS == PMIx_Value_get_number(&val, &u, PMIX_UINT) && UINT32_MAX == u);
    dbl = 4611686018427387904.0;
    PMIx_Value_load(&val, &dbl, PMIX_DOUBLE);
    report("2^62 is an int64",
           PMIX_SUCCESS == PMIx_Value_get_number(&val, &i64, PMIX_INT64) &&
               INT64_C(4611686018427387904) == i64);
}

int main(int argc, char **argv)
{
    static pmix_server_module_t module = {0};
    pmix_status_t rc;

    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    rc = PMIx_server_init(&module, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    test_compare();
    test_compare_numbers();
    test_copy();
    test_print();
    test_convert();
    PMIx_server_finalize();

    fprintf(stdout, "bfrops_values: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
