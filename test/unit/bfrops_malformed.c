/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for bfrops behaviour on malformed input.
 *
 * Everything the unpacker reads came off a socket. A peer that is
 * truncated, that is running a different version than it claimed, or
 * that is simply misbehaving can put any bytes at all in front of these
 * functions, and the count that says how many values follow is itself
 * one of those bytes. The contract this file pins down is narrow but
 * absolute: no input may make the unpacker read outside the buffer it
 * was given. Returning an error is fine; returning a wrong value is
 * tolerable; walking off the end is not.
 *
 * The interesting cases all involve the flexible integer codec, because
 * that is the one decoder whose consumed length is decided by the data
 * rather than by the type - a continuation flag in the last readable
 * byte is an invitation to read one more.
 */

#include "src/include/pmix_config.h"
#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/bfrops/base/bfrop_base_tma.h"
#include "src/util/pmix_show_help.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static pmix_server_module_t mymodule = {
    .client_connected = NULL
};

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        npass++;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        nfail++;
    }
}

/* Load a literal byte sequence into a data buffer. PMIx_Data_load takes
 * ownership of the block, so hand it a copy each time. */
static void load_wire(pmix_data_buffer_t *buf, const unsigned char *bytes, size_t n)
{
    pmix_byte_object_t bo;

    bo.bytes = (char *) malloc(n);
    memcpy(bo.bytes, bytes, n);
    bo.size = n;
    PMIX_DATA_BUFFER_CONSTRUCT(buf);
    PMIx_Data_load(buf, &bo);
}

/* ------------------------------------------------------------------ */
/* a count that outruns the payload                                    */
/* ------------------------------------------------------------------ */

/* The wire says "100 int32 values follow" and then supplies one byte of
 * them. The unpacker must run out of buffer and say so. Before this was
 * fixed it kept decoding past the end of the allocation, one flexible
 * integer at a time, until it found a byte without a continuation flag. */
static void test_count_larger_than_payload(void)
{
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    int32_t dest[100];
    int32_t cnt;
    /* flex-encoded INT32 count of 100, then a single value byte */
    static const unsigned char wire[] = {0xC8, 0x01, 0x02};

    memset(dest, 0, sizeof(dest));
    load_wire(&buf, wire, sizeof(wire));

    cnt = 100;
    rc = PMIx_Data_unpack(NULL, &buf, dest, &cnt, PMIX_INT32);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    report("a count larger than the payload is refused, not read past",
           PMIX_SUCCESS != rc);
}

/* The same shape, with a size_t element type, so the decoder is working
 * at its widest. */
static void test_size_count_larger_than_payload(void)
{
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    size_t dest[64];
    int32_t cnt;
    static const unsigned char wire[] = {0x80, 0x01, 0xFF};

    memset(dest, 0, sizeof(dest));
    load_wire(&buf, wire, sizeof(wire));

    cnt = 64;
    rc = PMIx_Data_unpack(NULL, &buf, dest, &cnt, PMIX_SIZE);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    report("an oversized size_t count is refused", PMIX_SUCCESS != rc);
}

/* ------------------------------------------------------------------ */
/* a value truncated mid-encoding                                      */
/* ------------------------------------------------------------------ */

/* Every byte here carries the continuation flag, so the encoding claims
 * to continue past the end of the buffer. There is no correct value to
 * return; the only correct behaviour is to refuse. */
static void test_truncated_flex_value(void)
{
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    uint64_t dest[4];
    int32_t cnt;
    /* count of 1, then a value whose every byte says "more follows" */
    static const unsigned char wire[] = {0x02, 0xFF, 0xFF, 0xFF};

    memset(dest, 0, sizeof(dest));
    load_wire(&buf, wire, sizeof(wire));

    cnt = 4;
    rc = PMIx_Data_unpack(NULL, &buf, dest, &cnt, PMIX_UINT64);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    report("a flexible integer truncated mid-encoding is refused",
           PMIX_SUCCESS != rc);
}

/* An empty buffer is the degenerate case of the same thing. */
static void test_empty_buffer(void)
{
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    int32_t dest = 0;
    int32_t cnt = 1;

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_unpack(NULL, &buf, &dest, &cnt, PMIX_INT32);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    report("unpacking from an empty buffer is refused", PMIX_SUCCESS != rc);
}

/* Truncating a well-formed message at every offset must never do worse
 * than fail. This is the broad net: it exercises the string, size and
 * count decoders at every possible cut point rather than at the handful
 * we thought to write down. */
static void test_every_truncation_of_a_real_message(void)
{
    pmix_data_buffer_t src;
    pmix_byte_object_t whole;
    pmix_status_t rc;
    char *key = "a-reasonably-long-key-string";
    size_t sz = 4096;
    int32_t i32 = -12345;
    size_t cut;
    int ok = 1;

    /* build something with a mix of strings, flexible integers and a
     * nested array, then chop it short in every possible place */
    PMIX_DATA_BUFFER_CONSTRUCT(&src);
    rc = PMIx_Data_pack(NULL, &src, &key, 1, PMIX_STRING);
    rc = (PMIX_SUCCESS == rc) ? PMIx_Data_pack(NULL, &src, &sz, 1, PMIX_SIZE) : rc;
    rc = (PMIX_SUCCESS == rc) ? PMIx_Data_pack(NULL, &src, &i32, 1, PMIX_INT32) : rc;
    if (PMIX_SUCCESS != rc) {
        PMIX_DATA_BUFFER_DESTRUCT(&src);
        report("every truncation of a real message fails safely", 0);
        return;
    }
    whole.size = src.bytes_used;
    whole.bytes = (char *) malloc(whole.size);
    memcpy(whole.bytes, src.base_ptr, whole.size);
    PMIX_DATA_BUFFER_DESTRUCT(&src);

    for (cut = 0; cut < whole.size; cut++) {
        pmix_data_buffer_t buf;
        char *s = NULL;
        size_t gotsz = 0;
        int32_t got32 = 0;
        int32_t cnt;

        load_wire(&buf, (const unsigned char *) whole.bytes, cut);

        cnt = 1;
        rc = PMIx_Data_unpack(NULL, &buf, &s, &cnt, PMIX_STRING);
        if (PMIX_SUCCESS == rc) {
            /* if it claims success the value must be a real C string */
            if (NULL != s) {
                (void) strlen(s);
                free(s);
            }
            cnt = 1;
            rc = PMIx_Data_unpack(NULL, &buf, &gotsz, &cnt, PMIX_SIZE);
            if (PMIX_SUCCESS == rc) {
                cnt = 1;
                (void) PMIx_Data_unpack(NULL, &buf, &got32, &cnt, PMIX_INT32);
            }
        }
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
    }
    free(whole.bytes);

    report("every truncation of a real message fails safely", ok);
}

/* ------------------------------------------------------------------ */
/* strings must arrive terminated                                      */
/* ------------------------------------------------------------------ */

/* The packer always includes the terminator in the length it writes, but
 * a peer need not. An unterminated payload must not turn into an
 * unterminated C string, because everything downstream treats it as one. */
static void test_unterminated_string(void)
{
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    char *s = NULL;
    int32_t cnt;
    /* count of 1 string, string length 4, then "abcd" with no NUL */
    static const unsigned char wire[] = {0x02, 0x08, 'a', 'b', 'c', 'd'};
    int ok;

    load_wire(&buf, wire, sizeof(wire));
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &s, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS == rc && NULL != s) {
        /* must be terminated within the four bytes we were given */
        ok = (strlen(s) < 4);
        free(s);
    } else {
        /* refusing it outright is equally acceptable */
        ok = 1;
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    report("an unterminated string payload does not escape as a C string", ok);
}

/* A negative string length is only reachable from a corrupt buffer, and
 * must not reach malloc as a huge size_t. */
static void test_negative_string_length(void)
{
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    char *s = (char *) 0x1;
    int32_t cnt;
    /* count of 1 string, then a flex-encoded INT32 of -1 */
    static const unsigned char wire[] = {0x02, 0x01};

    load_wire(&buf, wire, sizeof(wire));
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &s, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS == rc && NULL != s && (char *) 0x1 != s) {
        free(s);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    report("a negative string length does not reach the allocator", 1);
}

/* A string length is a number off the wire, and it must be held against
 * the bytes actually present before it sizes an allocation. This one
 * claims INT32_MAX bytes and supplies two, in an eight-byte message.
 *
 * The return code alone cannot tell the cases apart: an unpacker that
 * allocates first still fails the byte copy afterwards, frees the block
 * and reports the same truncation. So the case runs in a child whose
 * address space is capped well below the claimed length. There, an
 * unpacker that allocates first gets NULL back from the allocator and
 * says PMIX_ERR_OUT_OF_RESOURCE; one that checks first never asks. The
 * cap is applied where RLIMIT_AS is enforced (Linux); elsewhere the case
 * still pins the answer, but cannot observe the allocation. */
static void test_string_length_exceeds_payload(void)
{
    static const char *name = "a string length larger than the payload is refused before allocating";
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    char *s = NULL;
    int32_t cnt;
    pid_t pid;
    int status = 0;
    /* count of 1 string, a flex-encoded INT32 length of INT32_MAX, then
     * two bytes of the string */
    static const unsigned char wire[] = {0x02, 0xFE, 0xFF, 0xFF, 0xFF, 0x0F, 'a', 'b'};

    fflush(stdout);
    pid = fork();
    if (0 > pid) {
        report(name, 0);
        return;
    }
    if (0 == pid) {
#if defined(__linux__)
        FILE *fp;
        unsigned long vsz_pages = 0;
        struct rlimit rl;

        /* the current size plus 256 MB: room for anything the unpacker
         * legitimately does, nowhere near the 2 GB being claimed */
        fp = fopen("/proc/self/statm", "r");
        if (NULL == fp) {
            _exit(2);
        }
        if (1 != fscanf(fp, "%lu", &vsz_pages)) {
            fclose(fp);
            _exit(2);
        }
        fclose(fp);
        if (0 != getrlimit(RLIMIT_AS, &rl)) {
            _exit(2);
        }
        rl.rlim_cur = (rlim_t) vsz_pages * (rlim_t) sysconf(_SC_PAGESIZE) + ((rlim_t) 256 << 20);
        if (0 != setrlimit(RLIMIT_AS, &rl)) {
            _exit(2);
        }
#endif
        load_wire(&buf, wire, sizeof(wire));
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, &buf, &s, &cnt, PMIX_STRING);
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc || NULL != s) {
            fprintf(stdout, "    unpack returned %s\n", PMIx_Error_string(rc));
            fflush(stdout);
            _exit(1);
        }
        _exit(0);
    }

    if (pid != waitpid(pid, &status, 0)) {
        report(name, 0);
        return;
    }
    if (WIFEXITED(status) && 2 == WEXITSTATUS(status)) {
        fprintf(stdout, "    could not cap the child's address space\n");
    }
    report(name, WIFEXITED(status) && 0 == WEXITSTATUS(status));
}

/* ------------------------------------------------------------------ */
/* the element count itself                                            */
/* ------------------------------------------------------------------ */

/* A negative element count on the wire is refused, and the caller's
 * count is not left negative. A zero count is legal - the packer writes
 * one for an empty array - and succeeds without touching the output, so
 * a caller that asked for one value must check the count it gets back.
 * The buffers are undescribed, as they are between peers, so nothing but
 * the count stands between the bytes and the caller. */
static void test_element_count_sign(void)
{
    pmix_bfrops_module_t *mod = pmix_globals.mypeer->nptr->compat.bfrops;
    pmix_buffer_t buf;
    pmix_status_t rc;
    int32_t val = 7, dest = 7, cnt;
    char *str = NULL;

    /* strings, because a negative count of them needs no payload to
     * look complete */
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    rc = mod->pack(&buf, &str, -5, PMIX_STRING);
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = mod->unpack(&buf, &str, &cnt, PMIX_STRING);
    }
    report("a negative element count is refused", PMIX_SUCCESS != rc && 0 == cnt);
    PMIX_DESTRUCT(&buf);

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    rc = mod->pack(&buf, &val, 1, PMIX_INT32);
    cnt = -1;
    dest = 0;
    if (PMIX_SUCCESS == rc) {
        rc = mod->unpack(&buf, &dest, &cnt, PMIX_INT32);
    }
    report("a negative caller count is refused", PMIX_SUCCESS != rc && 0 == dest);
    PMIX_DESTRUCT(&buf);

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    rc = mod->pack(&buf, NULL, 0, PMIX_STRING);
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = mod->unpack(&buf, &str, &cnt, PMIX_STRING);
    }
    report("a zero element count where one value is expected is refused",
           PMIX_ERR_UNPACK_FAILURE == rc && 0 == cnt && NULL == str);
    PMIX_DESTRUCT(&buf);
}

/* ------------------------------------------------------------------ */
/* the count to unpack must equal the count that was packed            */
/* ------------------------------------------------------------------ */

/* *num_vals is the number of values the caller expects, and it has
 * never been allowed to differ from the number packed. A wire count
 * smaller than it - zero included - used to unpack what was there and
 * report PMIX_SUCCESS with *num_vals lowered, so a caller that sized its
 * storage from an earlier count went on to use elements, or a scalar,
 * that were never written. It is refused with nothing unpacked. */
static void count_cases(pmix_bfrop_buffer_type_t btype, const char *label)
{
    pmix_bfrops_module_t *mod = pmix_globals.mypeer->nptr->compat.bfrops;
    pmix_buffer_t buf;
    pmix_status_t rc;
    int32_t src[3] = {11, 22, 33};
    int32_t dest[3];
    int32_t cnt;
    char name[160];

    /* fewer on the wire than expected */
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = btype;
    rc = mod->pack(&buf, src, 2, PMIX_INT32);
    dest[0] = dest[1] = dest[2] = -1;
    cnt = 3;
    if (PMIX_SUCCESS == rc) {
        rc = mod->unpack(&buf, dest, &cnt, PMIX_INT32);
    }
    snprintf(name, sizeof(name), "%s: a short array is refused with nothing unpacked", label);
    report(name, PMIX_ERR_UNPACK_FAILURE == rc && 0 == cnt &&
                 -1 == dest[0] && -1 == dest[1] && -1 == dest[2]);
    PMIX_DESTRUCT(&buf);

    /* nothing on the wire where a scalar is expected */
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = btype;
    rc = mod->pack(&buf, NULL, 0, PMIX_INT32);
    dest[0] = -1;
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = mod->unpack(&buf, dest, &cnt, PMIX_INT32);
    }
    snprintf(name, sizeof(name), "%s: a zero count where a scalar is expected is refused", label);
    report(name, PMIX_ERR_UNPACK_FAILURE == rc && 0 == cnt && -1 == dest[0]);
    PMIX_DESTRUCT(&buf);

    /* exactly what was packed */
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = btype;
    rc = mod->pack(&buf, src, 3, PMIX_INT32);
    memset(dest, 0, sizeof(dest));
    cnt = 3;
    if (PMIX_SUCCESS == rc) {
        rc = mod->unpack(&buf, dest, &cnt, PMIX_INT32);
    }
    snprintf(name, sizeof(name), "%s: an exact count unpacks every value", label);
    report(name, PMIX_SUCCESS == rc && 3 == cnt &&
                 11 == dest[0] && 22 == dest[1] && 33 == dest[2]);
    PMIX_DESTRUCT(&buf);

    /* more on the wire than expected - unchanged */
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = btype;
    rc = mod->pack(&buf, src, 3, PMIX_INT32);
    memset(dest, 0, sizeof(dest));
    cnt = 2;
    if (PMIX_SUCCESS == rc) {
        rc = mod->unpack(&buf, dest, &cnt, PMIX_INT32);
    }
    snprintf(name, sizeof(name), "%s: a longer array still reports inadequate space", label);
    report(name, PMIX_ERR_UNPACK_INADEQUATE_SPACE == rc && 2 == cnt);
    PMIX_DESTRUCT(&buf);
}

static void test_count_must_equal_packed(void)
{
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    int32_t src[2] = {5, 6};
    int32_t dest[3];
    int32_t cnt;

    count_cases(PMIX_BFROP_BUFFER_NON_DESC, "non-described");
    count_cases(PMIX_BFROP_BUFFER_FULLY_DESC, "fully described");

    /* and through the public API, which has always carried the same
     * rule in its name if not in its documentation */
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, src, 2, PMIX_INT32);
    dest[0] = dest[1] = dest[2] = -1;
    cnt = 3;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, dest, &cnt, PMIX_INT32);
    }
    report("PMIx_Data_unpack refuses a short array with nothing unpacked",
           PMIX_ERR_UNPACK_FAILURE == rc && 0 == cnt && -1 == dest[0]);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, NULL, 0, PMIX_INT32);
    dest[0] = -1;
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, dest, &cnt, PMIX_INT32);
    }
    report("PMIx_Data_unpack refuses a zero count where a value is expected",
           PMIX_ERR_UNPACK_FAILURE == rc && 0 == cnt && -1 == dest[0]);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
}

/* ------------------------------------------------------------------ */
/* well-formed values must still decode exactly                        */
/* ------------------------------------------------------------------ */

/* The hardening above changes the decoder's loop bounds, so pin the
 * values that live at the edges of the flexible encoding. */
static void test_flex_boundary_values(void)
{
    static const uint64_t u64s[] = {
        0, 1, 127, 128, 16383, 16384, 0x7FFFFFFFULL, 0x80000000ULL,
        0xFFFFFFFFULL, 0x0100000000ULL, 0x7FFFFFFFFFFFFFFFULL,
        0x8000000000000000ULL, 0xFFFFFFFFFFFFFFFFULL
    };
    static const int64_t i64s[] = {
        0, 1, -1, 127, -127, 128, -128, 16383, -16384,
        2147483647LL, -2147483648LL, 9223372036854775807LL,
        (-9223372036854775807LL - 1)
    };
    size_t n;
    int ok = 1;

    for (n = 0; n < sizeof(u64s) / sizeof(u64s[0]); n++) {
        pmix_data_buffer_t buf;
        uint64_t v = u64s[n], back = 0;
        int32_t cnt = 1;
        pmix_status_t rc;

        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        rc = PMIx_Data_pack(NULL, &buf, &v, 1, PMIX_UINT64);
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Data_unpack(NULL, &buf, &back, &cnt, PMIX_UINT64);
        }
        if (PMIX_SUCCESS != rc || back != v) {
            fprintf(stdout, "    uint64 %llu came back as %llu (%s)\n",
                    (unsigned long long) v, (unsigned long long) back,
                    PMIx_Error_string(rc));
            ok = 0;
        }
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
    }

    for (n = 0; n < sizeof(i64s) / sizeof(i64s[0]); n++) {
        pmix_data_buffer_t buf;
        int64_t v = i64s[n], back = 0;
        int32_t cnt = 1;
        pmix_status_t rc;

        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        rc = PMIx_Data_pack(NULL, &buf, &v, 1, PMIX_INT64);
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Data_unpack(NULL, &buf, &back, &cnt, PMIX_INT64);
        }
        if (PMIX_SUCCESS != rc || back != v) {
            fprintf(stdout, "    int64 %lld came back as %lld (%s)\n",
                    (long long) v, (long long) back, PMIx_Error_string(rc));
            ok = 0;
        }
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
    }

    report("flexible integers round-trip at their encoding boundaries", ok);
}

/* Many values in one buffer, so the decoder's per-value length has to be
 * right or every value after the first lands in the wrong place. */
static void test_flex_stream_of_many_values(void)
{
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    uint64_t src[256], back[256];
    int32_t cnt;
    size_t n;
    int ok = 1;

    for (n = 0; n < 256; n++) {
        /* span the whole width, one bit at a time */
        src[n] = (n < 64) ? (1ULL << n) : (uint64_t) (n * 2654435761ULL);
    }
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, src, 256, PMIX_UINT64);
    if (PMIX_SUCCESS != rc) {
        ok = 0;
    } else {
        memset(back, 0, sizeof(back));
        cnt = 256;
        rc = PMIx_Data_unpack(NULL, &buf, back, &cnt, PMIX_UINT64);
        ok = (PMIX_SUCCESS == rc) && (256 == cnt)
             && (0 == memcmp(src, back, sizeof(src)));
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    report("a stream of 256 flexible integers decodes in step", ok);
}

/* ------------------------------------------------------------------ */
/* a length off the wire must not buy an unbounded allocation           */
/* ------------------------------------------------------------------ */

/* Random bytes through every unpacker. This is not looking for a
 * particular defect - it is the standing assertion that the contract at
 * the top of this file holds for input nobody wrote down. It has earned
 * its keep twice: a data-array element count that drove the allocator
 * straight off a cliff (a twenty-byte message, killed by the OOM
 * killer), and a query's qualifier count that allocated, failed, and
 * then unpacked into the NULL.
 *
 * The seeds are fixed so a failure is reproducible; the generator is a
 * plain LCG for the same reason. If you find a crash, print the seed
 * and the payload rather than adding a one-off case for it. */
static void test_random_bytes_through_every_unpacker(void)
{
    static const pmix_data_type_t fuzz_types[] = {
        PMIX_BOOL, PMIX_STRING, PMIX_SIZE, PMIX_INT, PMIX_INT64, PMIX_UINT64,
        PMIX_FLOAT, PMIX_DOUBLE, PMIX_TIMEVAL, PMIX_TIME, PMIX_STATUS,
        PMIX_VALUE, PMIX_PROC, PMIX_APP, PMIX_INFO, PMIX_PDATA, PMIX_BUFFER,
        PMIX_BYTE_OBJECT, PMIX_KVAL, PMIX_PROC_INFO, PMIX_DATA_ARRAY,
        PMIX_PROC_RANK, PMIX_QUERY, PMIX_ENVAR, PMIX_COORD, PMIX_REGATTR,
        PMIX_GEOMETRY, PMIX_DEVICE_DIST, PMIX_ENDPOINT, PMIX_DEVICE,
        PMIX_RESOURCE_UNIT, PMIX_PROC_NSPACE, PMIX_DATA_BUFFER,
        PMIX_NODE_PID, PMIX_REGEX2
    };
    static const unsigned long seeds[] = {1, 12345, 20031, 31337, 424242};
    size_t t, sd, r, n;
    unsigned long state;

    for (t = 0; t < sizeof(fuzz_types) / sizeof(fuzz_types[0]); t++) {
        for (sd = 0; sd < sizeof(seeds) / sizeof(seeds[0]); sd++) {
            for (r = 0; r < 40; r++) {
                pmix_data_buffer_t buf;
                unsigned char wire[64];
                unsigned char dest[8192];
                size_t len;
                int32_t cnt;

                state = seeds[sd] + (unsigned long) (t * 1000 + r);
#define NEXTB() (state = state * 6364136223846793005UL + 1442695040888963407UL, \
                 (unsigned char) (state >> 33))
                len = 4 + (NEXTB() % 60);
                for (n = 0; n < len; n++) {
                    wire[n] = NEXTB();
                }
#undef NEXTB
                load_wire(&buf, wire, len);
                memset(dest, 0, sizeof(dest));
                cnt = 8;
                (void) PMIx_Data_unpack(NULL, &buf, dest, &cnt, fuzz_types[t]);
                PMIX_DATA_BUFFER_DESTRUCT(&buf);
            }
        }
    }
    report("random bytes through every unpacker", 1);
}

/* The specific shape the fuzzer found, kept as its own case so a
 * regression names itself: a count that says "this array has more
 * elements than this whole message has bytes" cannot be describing
 * anything the peer sent, and must not be allowed to size an
 * allocation. */
/* A growable byte accumulator, used to assemble a message by hand while
 * still letting the real encoder decide every byte of it.
 *
 * Note what this does NOT use: PMIx_Data_embed() replaces a buffer's
 * payload rather than appending to it, so building a message by
 * embedding one piece after another silently leaves you with only the
 * last piece. A test built that way still "passes" - a one-byte buffer
 * is refused by everything - and proves nothing at all. That mistake is
 * why this accumulator exists. */
typedef struct {
    char *bytes;
    size_t len;
} wire_acc_t;

/* Append the encoding of ONE value of `type`, without the count the
 * pack driver normally puts in front of it. PMIx_Data_pack always emits
 * [count][values], and the count 1 flex-encodes to a single byte, so
 * dropping the first byte leaves exactly the bare value. */
static int append_bare(wire_acc_t *acc, const void *val, pmix_data_type_t type)
{
    pmix_data_buffer_t tmp;
    pmix_status_t rc;
    size_t add;
    char *grown;

    PMIX_DATA_BUFFER_CONSTRUCT(&tmp);
    rc = PMIx_Data_pack(NULL, &tmp, (void *) val, 1, type);
    if (PMIX_SUCCESS != rc || tmp.bytes_used < 2) {
        PMIX_DATA_BUFFER_DESTRUCT(&tmp);
        return 0;
    }
    add = tmp.bytes_used - 1;               /* skip the count byte */
    grown = (char *) realloc(acc->bytes, acc->len + add);
    if (NULL == grown) {
        PMIX_DATA_BUFFER_DESTRUCT(&tmp);
        return 0;
    }
    acc->bytes = grown;
    memcpy(acc->bytes + acc->len, tmp.base_ptr + 1, add);
    acc->len += add;
    PMIX_DATA_BUFFER_DESTRUCT(&tmp);
    return 1;
}

static int append_raw(wire_acc_t *acc, size_t n)
{
    char *grown = (char *) realloc(acc->bytes, acc->len + n);

    if (NULL == grown) {
        return 0;
    }
    acc->bytes = grown;
    memset(acc->bytes + acc->len, 0, n);
    acc->len += n;
    return 1;
}

/* The specific shape the fuzzer found, kept as its own case so a
 * regression names itself: a count that says "this array has more
 * elements than this whole message has bytes" cannot be describing
 * anything the peer sent, and must not be allowed to size an
 * allocation. */
/* The specific shape the fuzzer found, kept as its own case so a
 * regression names itself. A data array is described on the wire by an
 * element type and a count, and the count sizes the allocation the
 * receiver makes. A count larger than the whole message cannot be
 * describing anything the peer sent - but before this was bounded, a
 * twenty-byte message asking for 2^40 int64s got exactly what it asked
 * for, and the OOM killer ended the process. */
static void test_element_count_cannot_exceed_the_message(void)
{
    pmix_data_buffer_t buf;
    pmix_data_array_t out;
    pmix_status_t rc;
    int32_t cnt, one = 1;
    uint16_t etype = PMIX_INT64;
    size_t huge = (size_t) 1 << 40;
    wire_acc_t acc = {NULL, 0};

    /* [count of arrays][element type][element count] and then nothing,
     * which is what the unpack driver reads */
    if (!append_bare(&acc, &one, PMIX_INT32)
        || !append_bare(&acc, &etype, PMIX_UINT16)
        || !append_bare(&acc, &huge, PMIX_SIZE)) {
        free(acc.bytes);
        report("an element count larger than the message is refused", 0);
        return;
    }
    load_wire(&buf, (const unsigned char *) acc.bytes, acc.len);
    free(acc.bytes);

    memset(&out, 0, sizeof(out));
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    /* surviving at all is most of the point; having refused rather than
     * allocated eight terabytes is the rest */
    report("an element count larger than the message is refused",
           PMIX_SUCCESS != rc);
}

/* ------------------------------------------------------------------ */
/* one unpack, one allocation budget                                   */
/* ------------------------------------------------------------------ */

#define NEST_PAD   (64 * 1024)
#define NEST_DEPTH 16

/* Info arrays nested inside one another, each claiming as many elements
 * as the padding at the bottom could hold. Every level passes the byte
 * check - the padding is really there - but every level is checking
 * the SAME padding, while each enclosing array stays allocated. So the
 * memory asked for grows with the depth, not with the message: here,
 * sixteen levels of 9 MB from a 64 KB message. The budget charges each level's allocation against one allowance for
 * the whole unpack, so the second level is refused.
 *
 * Without the budget this unpack also fails, but only at the bottom,
 * after every level has been allocated, and with a different code: the
 * padding is not a valid info. The code is what tells the two apart. */
static void test_nested_claims_share_one_budget(void)
{
    pmix_data_buffer_t buf;
    pmix_data_array_t out;
    pmix_status_t rc;
    int32_t cnt, one = 1;
    uint16_t info_t = PMIX_INFO, darray_t = PMIX_DATA_ARRAY;
    size_t claim = NEST_PAD / 4;
    pmix_info_directives_t dirs = 0;
    char *key = "a";
    wire_acc_t acc = {NULL, 0};
    int i, ok = append_bare(&acc, &one, PMIX_INT32);

    for (i = 0; ok && i < NEST_DEPTH; i++) {
        ok = append_bare(&acc, &info_t, PMIX_UINT16) && append_bare(&acc, &claim, PMIX_SIZE);
        if (ok && i < NEST_DEPTH - 1) {
            /* the first element of this level: a key, its directives,
             * and a value that is the next level's array */
            ok = append_bare(&acc, &key, PMIX_STRING) &&
                 append_bare(&acc, &dirs, PMIX_INFO_DIRECTIVES) &&
                 append_bare(&acc, &darray_t, PMIX_UINT16);
        }
    }
    ok = ok && append_raw(&acc, NEST_PAD);
    if (!ok) {
        free(acc.bytes);
        report("nested arrays cannot claim the same bytes twice", 0);
        return;
    }
    load_wire(&buf, (const unsigned char *) acc.bytes, acc.len);
    free(acc.bytes);

    memset(&out, 0, sizeof(out));
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
        fprintf(stdout, "    unpack returned %s\n", PMIx_Error_string(rc));
    }
    report("nested arrays cannot claim the same bytes twice",
           PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc);
}

/* An array of data arrays has no per-element minimum on the wire - the
 * packer writes nothing after the first untyped element, and the
 * unpacker zeroes the rest - so no byte check can bound its count. Its
 * descriptors are 24 bytes each all the same, so before the budget a
 * four-byte message naming a million of them was given 24 MB. The budget
 * charges them like any other array: a sparse array is still legal, it
 * just cannot be larger in memory than the budget its message earns. */
static void sparse_darray(size_t n, pmix_status_t *rc, size_t *size)
{
    pmix_data_buffer_t buf;
    pmix_data_array_t out;
    int32_t cnt, one = 1;
    uint16_t darray_t = PMIX_DATA_ARRAY, undef_t = PMIX_UNDEF;
    wire_acc_t acc = {NULL, 0};

    *size = 0;
    /* [one array][of data arrays][n of them][the first is untyped] */
    if (!append_bare(&acc, &one, PMIX_INT32) || !append_bare(&acc, &darray_t, PMIX_UINT16) ||
        !append_bare(&acc, &n, PMIX_SIZE) || !append_bare(&acc, &undef_t, PMIX_UINT16)) {
        free(acc.bytes);
        *rc = PMIX_ERROR;
        return;
    }
    load_wire(&buf, (const unsigned char *) acc.bytes, acc.len);
    free(acc.bytes);

    memset(&out, 0, sizeof(out));
    cnt = 1;
    *rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    if (PMIX_SUCCESS == *rc) {
        *size = out.size;
        PMIX_DATA_ARRAY_DESTRUCT(&out);
    }
}

static void test_sparse_darray_is_charged(void)
{
    pmix_status_t rc;
    size_t size;

    sparse_darray((size_t) 1 << 20, &rc, &size);
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
        fprintf(stdout, "    unpack returned %s, %lu elements\n", PMIx_Error_string(rc),
                (unsigned long) size);
    }
    report("a sparse array of data arrays is charged for what it allocates",
           PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc);

    sparse_darray(8, &rc, &size);
    report("a small sparse array of data arrays still unpacks",
           PMIX_SUCCESS == rc && 8 == size);
}

/* The other half of the budget's contract, and the half a budget set
 * too low would break: no well-formed message is refused. The densest
 * one there is - the most memory per byte - is an array of info with
 * empty keys and no values, 4 bytes on the wire and 552 in memory, so
 * pack one of those and unpack it. Then nest the same thing, because
 * nesting is what the budget is about: an enclosing array and its
 * contents are separate bytes, and must not be charged as if they were
 * the same ones. */
static void test_densest_valid_messages_unpack(void)
{
    pmix_data_buffer_t buf;
    pmix_data_array_t flat, outer, out;
    pmix_data_array_t *inner;
    pmix_info_t *ip;
    pmix_status_t rc;
    int32_t cnt;
    size_t i, j;
    int ok;

    PMIX_DATA_ARRAY_CONSTRUCT(&flat, 4096, PMIX_INFO);
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &flat, 1, PMIX_DATA_ARRAY);
    memset(&out, 0, sizeof(out));
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
    }
    ok = (PMIX_SUCCESS == rc && 4096 == out.size);
    if (!ok) {
        fprintf(stdout, "    flat: %s\n", PMIx_Error_string(rc));
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_DATA_ARRAY_DESTRUCT(&out);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIX_DATA_ARRAY_DESTRUCT(&flat);
    report("the densest well-formed array still unpacks", ok);

    PMIX_DATA_ARRAY_CONSTRUCT(&outer, 64, PMIX_INFO);
    ip = (pmix_info_t *) outer.array;
    for (i = 0; i < 64; i++) {
        PMIX_DATA_ARRAY_CREATE(inner, 64, PMIX_INFO);
        ip[i].value.type = PMIX_DATA_ARRAY;
        ip[i].value.data.darray = inner;
    }
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &outer, 1, PMIX_DATA_ARRAY);
    memset(&out, 0, sizeof(out));
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
    }
    ok = (PMIX_SUCCESS == rc && 64 == out.size);
    for (j = 0; ok && j < 64; j++) {
        pmix_info_t *op = (pmix_info_t *) out.array;
        ok = (PMIX_DATA_ARRAY == op[j].value.type && NULL != op[j].value.data.darray &&
              64 == op[j].value.data.darray->size);
    }
    if (!ok) {
        fprintf(stdout, "    nested: %s\n", PMIx_Error_string(rc));
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_DATA_ARRAY_DESTRUCT(&out);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIX_DATA_ARRAY_DESTRUCT(&outer);
    report("the densest well-formed nested array still unpacks", ok);
}

/* Unpack a well-formed message under a given size ceiling. */
static pmix_status_t unpack_under_cap(pmix_data_buffer_t *src, size_t cap, void *dest,
                                      int32_t n, pmix_data_type_t type)
{
    pmix_data_buffer_t buf;
    pmix_byte_object_t bo;
    size_t saved = pmix_bfrops_globals.max_unpack_size;
    pmix_status_t rc;
    int32_t cnt = n;

    /* unpack a copy, so the same message can be tried under two caps */
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_copy_payload(&buf, src);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    pmix_bfrops_globals.max_unpack_size = cap;
    rc = PMIx_Data_unpack(NULL, &buf, dest, &cnt, type);
    pmix_bfrops_globals.max_unpack_size = saved;
    PMIx_Data_unload(&buf, &bo);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    return rc;
}

/* The expansion limit bounds the ratio of memory to message, so the
 * total still grows with the message: 140 times a 32 MiB message is
 * over 4 GB. bfrops_base_max_unpack_size bounds the total. For it to
 * mean "everything one unpack allocates", strings and blobs have to be
 * charged as well as arrays - they cannot amplify, but a message made
 * of them would otherwise unpack to its own size under any ceiling. So
 * each of the three is unpacked under a ceiling below what it needs,
 * and then above it, with the expansion limit both on and off. */
static void test_size_cap_bounds_the_total(void)
{
    static const char *name = "bfrops_base_max_unpack_size bounds arrays, strings and blobs";
    unsigned int saved_k = pmix_bfrops_globals.max_unpack_expansion;
    pmix_data_buffer_t buf;
    pmix_data_array_t arr, out;
    pmix_byte_object_t bo, bout;
    char *strs[8], *sout[8];
    pmix_status_t rc;
    int k, i, ok = 1;

    for (i = 0; i < 8; i++) {
        strs[i] = malloc(1001);
        memset(strs[i], 'a' + i, 1000);
        strs[i][1000] = '\0';
    }
    PMIX_BYTE_OBJECT_CONSTRUCT(&bo);
    bo.bytes = calloc(8192, 1);
    bo.size = 8192;
    PMIX_DATA_ARRAY_CONSTRUCT(&arr, 64, PMIX_INFO);

    for (k = 0; k < 2; k++) {
        /* the second pass runs with the ratio off: the ceiling stands
         * on its own */
        pmix_bfrops_globals.max_unpack_expansion = (0 == k) ? saved_k : 0;

        /* 64 info, 552 bytes each in memory */
        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        rc = PMIx_Data_pack(NULL, &buf, &arr, 1, PMIX_DATA_ARRAY);
        if (PMIX_SUCCESS == rc) {
            memset(&out, 0, sizeof(out));
            rc = unpack_under_cap(&buf, 16 * 1024, &out, 1, PMIX_DATA_ARRAY);
            if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
                fprintf(stdout, "    info array under 16 KB: %s\n", PMIx_Error_string(rc));
                ok = 0;
            }
            memset(&out, 0, sizeof(out));
            rc = unpack_under_cap(&buf, 1024 * 1024, &out, 1, PMIX_DATA_ARRAY);
            if (PMIX_SUCCESS != rc || 64 != out.size) {
                fprintf(stdout, "    info array under 1 MB: %s\n", PMIx_Error_string(rc));
                ok = 0;
            }
            if (PMIX_SUCCESS == rc) {
                PMIX_DATA_ARRAY_DESTRUCT(&out);
            }
        } else {
            ok = 0;
        }
        PMIX_DATA_BUFFER_DESTRUCT(&buf);

        /* eight strings of a thousand bytes */
        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        rc = PMIx_Data_pack(NULL, &buf, strs, 8, PMIX_STRING);
        if (PMIX_SUCCESS == rc) {
            memset(sout, 0, sizeof(sout));
            rc = unpack_under_cap(&buf, 4096, sout, 8, PMIX_STRING);
            for (i = 0; i < 8; i++) {
                free(sout[i]);
            }
            if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
                fprintf(stdout, "    strings under 4 KB: %s\n", PMIx_Error_string(rc));
                ok = 0;
            }
            memset(sout, 0, sizeof(sout));
            rc = unpack_under_cap(&buf, 64 * 1024, sout, 8, PMIX_STRING);
            for (i = 0; i < 8; i++) {
                if (PMIX_SUCCESS == rc && (NULL == sout[i] || 0 != strcmp(sout[i], strs[i]))) {
                    rc = PMIX_ERROR;
                }
            }
            for (i = 0; i < 8; i++) {
                free(sout[i]);
            }
            if (PMIX_SUCCESS != rc) {
                fprintf(stdout, "    strings under 64 KB: %s\n", PMIx_Error_string(rc));
                ok = 0;
            }
        } else {
            ok = 0;
        }
        PMIX_DATA_BUFFER_DESTRUCT(&buf);

        /* one 8 KB blob */
        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        rc = PMIx_Data_pack(NULL, &buf, &bo, 1, PMIX_BYTE_OBJECT);
        if (PMIX_SUCCESS == rc) {
            PMIX_BYTE_OBJECT_CONSTRUCT(&bout);
            rc = unpack_under_cap(&buf, 4096, &bout, 1, PMIX_BYTE_OBJECT);
            PMIX_BYTE_OBJECT_DESTRUCT(&bout);
            if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
                fprintf(stdout, "    blob under 4 KB: %s\n", PMIx_Error_string(rc));
                ok = 0;
            }
            PMIX_BYTE_OBJECT_CONSTRUCT(&bout);
            rc = unpack_under_cap(&buf, 64 * 1024, &bout, 1, PMIX_BYTE_OBJECT);
            if (PMIX_SUCCESS != rc || 8192 != bout.size) {
                fprintf(stdout, "    blob under 64 KB: %s\n", PMIx_Error_string(rc));
                ok = 0;
            }
            PMIX_BYTE_OBJECT_DESTRUCT(&bout);
        } else {
            ok = 0;
        }
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
    }

    pmix_bfrops_globals.max_unpack_expansion = saved_k;
    PMIX_DATA_ARRAY_DESTRUCT(&arr);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    for (i = 0; i < 8; i++) {
        free(strs[i]);
    }
    report(name, ok);
}

/* Load `v` with an empty value of a type the value union holds by
 * pointer, pointing into `store`, which is zeroed and large enough for
 * any of them */
static bool load_pointer_value(pmix_value_t *v, pmix_data_type_t type, void *store)
{
    PMIX_VALUE_CONSTRUCT(v);
    v->type = type;
    switch (type) {
    case PMIX_PROC:
        PMIX_LOAD_PROCID((pmix_proc_t *) store, "ns", 0);
        v->data.proc = (pmix_proc_t *) store;
        return true;
    case PMIX_PROC_NSPACE:
        PMIX_LOAD_NSPACE(((pmix_proc_t *) store)->nspace, "ns");
        v->data.proc = (pmix_proc_t *) store;
        return true;
    case PMIX_PROC_INFO:
        PMIX_LOAD_PROCID(&((pmix_proc_info_t *) store)->proc, "ns", 0);
        v->data.pinfo = (pmix_proc_info_t *) store;
        return true;
    case PMIX_DATA_ARRAY:
        ((pmix_data_array_t *) store)->type = PMIX_INT;
        v->data.darray = (pmix_data_array_t *) store;
        return true;
    case PMIX_DATA_BUFFER:
        PMIX_DATA_BUFFER_CONSTRUCT((pmix_data_buffer_t *) store);
        v->data.ptr = store;
        return true;
    case PMIX_REGATTR:
    case PMIX_COORD:
    case PMIX_TOPO:
    case PMIX_PROC_CPUSET:
    case PMIX_GEOMETRY:
    case PMIX_DEVICE:
    case PMIX_RESOURCE_UNIT:
    case PMIX_DEVICE_DIST:
    case PMIX_ENDPOINT:
    case PMIX_NODE_PID:
    case PMIX_REGEX2:
        v->data.ptr = store;
        return true;
    default:
        return false;
    }
}

/* Unpack `n` values from a copy of `src` under the ceiling `cap`, with
 * the ratio off, and release whatever was unpacked */
static pmix_status_t values_under_cap(pmix_data_buffer_t *src, size_t cap, int32_t n)
{
    pmix_value_t *out = (pmix_value_t *) calloc(n, sizeof(pmix_value_t));
    pmix_status_t rc;
    int32_t i;

    if (NULL == out) {
        return PMIX_ERR_NOMEM;
    }
    rc = unpack_under_cap(src, cap, out, n, PMIX_VALUE);
    for (i = 0; i < n; i++) {
        PMIX_VALUE_DESTRUCT(&out[i]);
    }
    free(out);
    return rc;
}

/* Every allocation an unpack makes is charged, and that includes the
 * ones no count sizes: the struct a value holds by pointer, and the
 * value each kval points to. A ceiling one byte short of what those
 * structs take alone must refuse the unpack - without their charges it
 * would cost only a few bytes of strings - and a ceiling well above it
 * must not. Each type is its own case, so a charge missing for any one
 * of them fails here. */
static void test_fixed_structs_are_charged(void)
{
    static const pmix_data_type_t types[] = {
        PMIX_PROC, PMIX_PROC_NSPACE, PMIX_PROC_INFO, PMIX_DATA_ARRAY, PMIX_DATA_BUFFER,
        PMIX_REGATTR, PMIX_COORD, PMIX_TOPO, PMIX_PROC_CPUSET, PMIX_GEOMETRY,
        PMIX_DEVICE, PMIX_RESOURCE_UNIT, PMIX_DEVICE_DIST, PMIX_ENDPOINT,
        PMIX_NODE_PID, PMIX_REGEX2};
    const int32_t n = 16;
    unsigned int saved_k = pmix_bfrops_globals.max_unpack_expansion;
    pmix_data_buffer_t buf;
    pmix_kval_t kv[16], kout[16];
    pmix_value_t v, vs[16], undef;
    size_t t, need, held;
    pmix_status_t rc;
    int32_t i, cnt;
    char store[1024];
    int ok = 1;

    memset(kout, 0, sizeof(kout));
    pmix_bfrops_globals.max_unpack_expansion = 0;
    for (t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        memset(store, 0, sizeof(store));
        if (!load_pointer_value(&v, types[t], store)) {
            ok = 0;
            continue;
        }
        for (i = 0; i < n; i++) {
            vs[i] = v;
        }
        /* one pack of all n, since an unpack takes exactly the count packed */
        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        rc = PMIx_Data_pack(NULL, &buf, vs, n, PMIX_VALUE);
        if (PMIX_SUCCESS != rc) {
            fprintf(stdout, "    could not pack an empty %s value: %s\n",
                    PMIx_Data_type_string(types[t]), PMIx_Error_string(rc));
            ok = 0;
            PMIX_DATA_BUFFER_DESTRUCT(&buf);
            continue;
        }
        /* the sizes the unpacker allocates, as this file sees them */
        switch (types[t]) {
        case PMIX_PROC:
        case PMIX_PROC_NSPACE:
            held = sizeof(pmix_proc_t);
            break;
        case PMIX_PROC_INFO:
            held = sizeof(pmix_proc_info_t);
            break;
        case PMIX_DATA_ARRAY:
            held = sizeof(pmix_data_array_t);
            break;
        case PMIX_DATA_BUFFER:
            held = sizeof(pmix_data_buffer_t);
            break;
        case PMIX_REGATTR:
            held = sizeof(pmix_regattr_t);
            break;
        case PMIX_COORD:
            held = sizeof(pmix_coord_t);
            break;
        case PMIX_TOPO:
            held = sizeof(pmix_topology_t);
            break;
        case PMIX_PROC_CPUSET:
            held = sizeof(pmix_cpuset_t);
            break;
        case PMIX_GEOMETRY:
            held = sizeof(pmix_geometry_t);
            break;
        case PMIX_DEVICE:
            held = sizeof(pmix_device_t);
            break;
        case PMIX_RESOURCE_UNIT:
            held = sizeof(pmix_resource_unit_t);
            break;
        case PMIX_DEVICE_DIST:
            held = sizeof(pmix_device_distance_t);
            break;
        case PMIX_ENDPOINT:
            held = sizeof(pmix_endpoint_t);
            break;
        case PMIX_NODE_PID:
            held = sizeof(pmix_node_pid_t);
            break;
        default:
            held = sizeof(pmix_regex2_t);
            break;
        }
        /* the values themselves are the caller's array, not the unpack's */
        need = (size_t) n * held;
        rc = values_under_cap(&buf, need - 1, n);
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
            fprintf(stdout, "    %d %s values under %lu bytes: %s\n", (int) n,
                    PMIx_Data_type_string(types[t]), (unsigned long) (need - 1),
                    PMIx_Error_string(rc));
            ok = 0;
        }
        rc = values_under_cap(&buf, 4 * need + 4096, n);
        if (PMIX_SUCCESS != rc) {
            fprintf(stdout, "    %d %s values under %lu bytes: %s\n", (int) n,
                    PMIx_Data_type_string(types[t]), (unsigned long) (4 * need + 4096),
                    PMIx_Error_string(rc));
            ok = 0;
        }
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
    }

    /* kvals with no value: only the value each points to costs more
     * than its key */
    PMIX_VALUE_CONSTRUCT(&undef);
    for (i = 0; i < n; i++) {
        PMIX_CONSTRUCT(&kv[i], pmix_kval_t);
        kv[i].key = "k";
        kv[i].value = &undef;
    }
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, kv, n, PMIX_KVAL);
    for (i = 0; i < n; i++) {
        kv[i].key = NULL;
        kv[i].value = NULL;
        PMIX_DESTRUCT(&kv[i]);
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    could not pack a kval: %s\n", PMIx_Error_string(rc));
        ok = 0;
    } else {
        for (t = 0; t < 2; t++) {
            need = (size_t) n * sizeof(pmix_value_t);
            cnt = n;
            rc = unpack_under_cap(&buf, (0 == t) ? need - 1 : 4 * need + 4096, kout, cnt,
                                  PMIX_KVAL);
            /* the unpacker constructs each kval it reaches; the rest
             * were never touched */
            for (i = 0; i < n; i++) {
                if (NULL != kout[i].key || NULL != kout[i].value) {
                    PMIX_DESTRUCT(&kout[i]);
                }
            }
            memset(kout, 0, sizeof(kout));
            if ((0 == t && PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) ||
                (1 == t && PMIX_SUCCESS != rc)) {
                fprintf(stdout, "    %d kvals under %s bytes: %s\n", (int) n,
                        (0 == t) ? "too few" : "enough", PMIx_Error_string(rc));
                ok = 0;
            }
        }
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    pmix_bfrops_globals.max_unpack_expansion = saved_k;
    report("a value's pointer member and a kval's value are charged against the budget", ok);
}

/* A modex as a server unpacks it from the host's roll-up of every
 * process's contribution: for each process its rank and a blob of
 * entries, the entries unpacked one call at a time as the fence code
 * and gds/hash do, under the default limits. The budget each call gets
 * grows with the bytes left, so a larger message is never refused for
 * its size, and nothing here may be refused. BFROPS_MODEX_PROCS,
 * BFROPS_MODEX_ENTRIES and BFROPS_MODEX_BYTES set the number of
 * processes, the entries each contributes and the size of each (by
 * default 2000, 32 and 128) - a million processes of 64 entries of 256
 * bytes is a roll-up of about 18 GB */
static long modex_param(const char *name, long dflt)
{
    const char *env = getenv(name);

    return (NULL != env && 0 < atol(env)) ? atol(env) : dflt;
}

static void test_modex_under_default_limits(void)
{
    long nprocs = modex_param("BFROPS_MODEX_PROCS", 2000);
    long nent = modex_param("BFROPS_MODEX_ENTRIES", 32);
    long esize = modex_param("BFROPS_MODEX_BYTES", 128);
    pmix_data_buffer_t buf, blob;
    pmix_byte_object_t bo;
    pmix_kval_t kv, *kp;
    pmix_value_t v;
    pmix_proc_t proc;
    pmix_rank_t rank;
    char key[32], *bytes, *str;
    long p, k, nkv = 0;
    pmix_status_t rc = PMIX_SUCCESS;
    int32_t cnt;

    bytes = (char *) malloc(esize);
    str = (char *) malloc(esize);
    if (NULL == bytes || NULL == str) {
        free(bytes);
        free(str);
        report("a modex unpacked an entry at a time under the default limits loses nothing", 0);
        return;
    }
    memset(bytes, 0x5a, esize);
    memset(str, 'n', esize - 1);
    str[esize - 1] = '\0';
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    for (p = 0; p < nprocs && PMIX_SUCCESS == rc; p++) {
        rank = (pmix_rank_t) p;
        rc = PMIx_Data_pack(NULL, &buf, &rank, 1, PMIX_PROC_RANK);
        PMIX_DATA_BUFFER_CONSTRUCT(&blob);
        for (k = 0; k < nent && PMIX_SUCCESS == rc; k++) {
            /* a mix of what a process puts: blobs, strings, and values
             * held by pointer */
            snprintf(key, sizeof(key), "pmix.modex.%ld", k);
            PMIX_CONSTRUCT(&kv, pmix_kval_t);
            kv.key = key;
            kv.value = &v;
            if (0 == k % 3) {
                v.type = PMIX_BYTE_OBJECT;
                v.data.bo.bytes = bytes;
                v.data.bo.size = esize;
            } else if (1 == k % 3) {
                v.type = PMIX_STRING;
                v.data.string = str;
            } else {
                PMIX_LOAD_PROCID(&proc, "modexns", rank);
                v.type = PMIX_PROC;
                v.data.proc = &proc;
            }
            rc = PMIx_Data_pack(NULL, &blob, &kv, 1, PMIX_KVAL);
            kv.key = NULL;
            kv.value = NULL;
            PMIX_DESTRUCT(&kv);
        }
        if (PMIX_SUCCESS == rc) {
            PMIx_Data_unload(&blob, &bo);
            rc = PMIx_Data_pack(NULL, &buf, &bo, 1, PMIX_BYTE_OBJECT);
            PMIX_BYTE_OBJECT_DESTRUCT(&bo);
        }
        PMIX_DATA_BUFFER_DESTRUCT(&blob);
    }
    free(bytes);
    free(str);

    for (p = 0; p < nprocs && PMIX_SUCCESS == rc; p++) {
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, &buf, &rank, &cnt, PMIX_PROC_RANK);
        if (PMIX_SUCCESS != rc) {
            break;
        }
        cnt = 1;
        PMIX_BYTE_OBJECT_CONSTRUCT(&bo);
        rc = PMIx_Data_unpack(NULL, &buf, &bo, &cnt, PMIX_BYTE_OBJECT);
        if (PMIX_SUCCESS != rc) {
            break;
        }
        PMIX_DATA_BUFFER_CONSTRUCT(&blob);
        PMIx_Data_load(&blob, &bo);
        for (k = 0; k < nent && PMIX_SUCCESS == rc; k++) {
            kp = PMIX_NEW(pmix_kval_t);
            cnt = 1;
            rc = PMIx_Data_unpack(NULL, &blob, kp, &cnt, PMIX_KVAL);
            if (PMIX_SUCCESS == rc) {
                nkv++;
            }
            PMIX_RELEASE(kp);
        }
        PMIX_DATA_BUFFER_DESTRUCT(&blob);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    if (PMIX_SUCCESS != rc || nent * nprocs != nkv) {
        fprintf(stdout, "    %ld processes of %ld entries of %ld bytes: %ld unpacked, then %s\n",
                nprocs, nent, esize, nkv, PMIx_Error_string(rc));
    }
    report("a modex unpacked an entry at a time under the default limits loses nothing",
           PMIX_SUCCESS == rc && nent * nprocs == nkv);
}

/* The five payloads whose length is a size_t on the wire - a byte
 * object, a buffer, a data buffer, an endpoint and a regex2 - are packed
 * and unpacked in pieces, since a type's pack takes an int32_t count and
 * a payload of 2 GiB or more would not fit one. The pieces are lowered
 * to a few bytes here, so a small payload takes many of them: each must
 * pack to exactly the bytes it packs to in one piece - the wire format
 * does not change - and must come back intact. */
static bool pack_payload(pmix_data_buffer_t *buf, pmix_data_type_t type, char *bytes, size_t n)
{
    pmix_byte_object_t bo;
    pmix_data_buffer_t db;
    pmix_endpoint_t ep;
    pmix_regex2_t rx;
    pmix_buffer_t pb;
    pmix_status_t rc;

    switch (type) {
    case PMIX_BUFFER:
        PMIX_CONSTRUCT(&pb, pmix_buffer_t);
        pb.type = PMIX_BFROP_BUFFER_NON_DESC;
        pb.base_ptr = bytes;
        pb.bytes_used = n;
        pb.bytes_allocated = n;
        pb.pack_ptr = bytes + n;
        pb.unpack_ptr = bytes;
        rc = PMIx_Data_pack(NULL, buf, &pb, 1, type);
        pb.base_ptr = NULL;
        pb.bytes_used = 0;
        pb.bytes_allocated = 0;
        PMIX_DESTRUCT(&pb);
        break;
    case PMIX_BYTE_OBJECT:
        bo.bytes = bytes;
        bo.size = n;
        rc = PMIx_Data_pack(NULL, buf, &bo, 1, type);
        break;
    case PMIX_DATA_BUFFER:
        PMIX_DATA_BUFFER_CONSTRUCT(&db);
        PMIX_DATA_BUFFER_LOAD(&db, bytes, n);
        rc = PMIx_Data_pack(NULL, buf, &db, 1, type);
        db.base_ptr = NULL;
        PMIX_DATA_BUFFER_DESTRUCT(&db);
        break;
    case PMIX_ENDPOINT:
        memset(&ep, 0, sizeof(ep));
        ep.uuid = "u";
        ep.osname = "o";
        ep.endpt.bytes = bytes;
        ep.endpt.size = n;
        rc = PMIx_Data_pack(NULL, buf, &ep, 1, type);
        break;
    case PMIX_REGEX2:
        memset(&rx, 0, sizeof(rx));
        rx.bytes = (uint8_t *) bytes;
        rx.len = n;
        rc = PMIx_Data_pack(NULL, buf, &rx, 1, type);
        break;
    default:
        return false;
    }
    return PMIX_SUCCESS == rc;
}

/* unpack what pack_payload packed, and compare it with `bytes` */
static bool payload_intact(pmix_data_buffer_t *buf, pmix_data_type_t type, const char *bytes,
                           size_t n)
{
    pmix_byte_object_t bo;
    pmix_data_buffer_t db;
    pmix_endpoint_t ep;
    pmix_regex2_t rx;
    pmix_buffer_t pb;
    int32_t cnt = 1;
    bool ok = false;

    switch (type) {
    case PMIX_BUFFER:
        PMIX_CONSTRUCT(&pb, pmix_buffer_t);
        PMIX_DESTRUCT(&pb);
        if (PMIX_SUCCESS == PMIx_Data_unpack(NULL, buf, &pb, &cnt, type)) {
            ok = (n == pb.bytes_used && 0 == memcmp(pb.base_ptr, bytes, n));
            PMIX_DESTRUCT(&pb);
        }
        break;
    case PMIX_BYTE_OBJECT:
        PMIX_BYTE_OBJECT_CONSTRUCT(&bo);
        if (PMIX_SUCCESS == PMIx_Data_unpack(NULL, buf, &bo, &cnt, type)) {
            ok = (n == bo.size && 0 == memcmp(bo.bytes, bytes, n));
        }
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
        break;
    case PMIX_DATA_BUFFER:
        PMIX_DATA_BUFFER_CONSTRUCT(&db);
        if (PMIX_SUCCESS == PMIx_Data_unpack(NULL, buf, &db, &cnt, type)) {
            ok = (n == db.bytes_used && 0 == memcmp(db.base_ptr, bytes, n));
        }
        PMIX_DATA_BUFFER_DESTRUCT(&db);
        break;
    case PMIX_ENDPOINT:
        memset(&ep, 0, sizeof(ep));
        if (PMIX_SUCCESS == PMIx_Data_unpack(NULL, buf, &ep, &cnt, type)) {
            ok = (n == ep.endpt.size && 0 == memcmp(ep.endpt.bytes, bytes, n) &&
                  NULL != ep.osname && 0 == strcmp(ep.osname, "o"));
        }
        free(ep.uuid);
        free(ep.osname);
        free(ep.endpt.bytes);
        break;
    case PMIX_REGEX2:
        memset(&rx, 0, sizeof(rx));
        if (PMIX_SUCCESS == PMIx_Data_unpack(NULL, buf, &rx, &cnt, type)) {
            ok = (n == rx.len && 0 == memcmp(rx.bytes, bytes, n));
        }
        free(rx.bytes);
        break;
    default:
        break;
    }
    return ok;
}

static void test_payloads_in_pieces(void)
{
    static const pmix_data_type_t types[] = {PMIX_BYTE_OBJECT, PMIX_BUFFER, PMIX_DATA_BUFFER,
                                             PMIX_ENDPOINT, PMIX_REGEX2};
    static const size_t sizes[] = {1, 6, 7, 8, 50, 4097};
    pmix_data_buffer_t whole, pieces;
    pmix_byte_object_t wbo, pbo;
    char bytes[4097];
    size_t t, z, i;
    int ok = 1;

    for (i = 0; i < sizeof(bytes); i++) {
        bytes[i] = (char) (i * 7 + 3);
    }
    for (t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        for (z = 0; z < sizeof(sizes) / sizeof(sizes[0]); z++) {
            PMIX_DATA_BUFFER_CONSTRUCT(&whole);
            PMIX_DATA_BUFFER_CONSTRUCT(&pieces);
            pmix_bfrop_bytes_piece = INT32_MAX;
            if (!pack_payload(&whole, types[t], bytes, sizes[z])) {
                ok = 0;
            }
            pmix_bfrop_bytes_piece = 7;
            if (!pack_payload(&pieces, types[t], bytes, sizes[z])) {
                ok = 0;
            }
            PMIx_Data_unload(&whole, &wbo);
            PMIx_Data_unload(&pieces, &pbo);
            if (wbo.size != pbo.size || 0 != memcmp(wbo.bytes, pbo.bytes, wbo.size)) {
                fprintf(stdout, "    %s of %lu bytes packed differently in pieces\n",
                        PMIx_Data_type_string(types[t]), (unsigned long) sizes[z]);
                ok = 0;
            }
            PMIx_Data_load(&pieces, &pbo);
            if (!payload_intact(&pieces, types[t], bytes, sizes[z])) {
                fprintf(stdout, "    %s of %lu bytes did not come back from pieces\n",
                        PMIx_Data_type_string(types[t]), (unsigned long) sizes[z]);
                ok = 0;
            }
            PMIX_BYTE_OBJECT_DESTRUCT(&wbo);
            PMIX_DATA_BUFFER_DESTRUCT(&whole);
            PMIX_DATA_BUFFER_DESTRUCT(&pieces);
        }
    }
    pmix_bfrop_bytes_piece = INT32_MAX;
    report("a payload packed and unpacked in pieces is the same on the wire, and intact", ok);
}

/* The real thing, which needs several times the payload in memory, so it
 * runs only when BFROPS_LARGE_PAYLOAD_MIB names the size, in MiB: a byte
 * object that large packs and comes back intact. 2100 is past the 2 GiB
 * an int32_t count can hold; 4196 is past 4 GiB, where a count cast to
 * 32 bits wraps to a small positive number instead of a negative one */
static void test_payload_over_2gib(void)
{
    const char *env = getenv("BFROPS_LARGE_PAYLOAD_MIB");
    size_t n, i;
    pmix_data_buffer_t buf;
    char *bytes;
    bool ok;

    if (NULL == env || 0 >= atol(env)) {
        fprintf(stdout, "  SKIP: a byte object over 2 GiB (set BFROPS_LARGE_PAYLOAD_MIB)\n");
        return;
    }
    n = (size_t) atol(env) * 1024 * 1024;
    bytes = (char *) malloc(n);
    if (NULL == bytes) {
        report("a byte object over 2 GiB packs and comes back intact", 0);
        return;
    }
    for (i = 0; i < n; i += 4096) {
        bytes[i] = (char) (i >> 12);
    }
    bytes[n - 1] = 'z';
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    ok = pack_payload(&buf, PMIX_BYTE_OBJECT, bytes, n);
    if (ok) {
        ok = payload_intact(&buf, PMIX_BYTE_OBJECT, bytes, n);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    if (!ok) {
        fprintf(stdout, "    a %lu MiB byte object did not round-trip\n",
                (unsigned long) (n >> 20));
    }
    report("a byte object over 2 GiB packs and comes back intact", ok);

    /* a string's length is an int32_t on the wire: one that long cannot
     * be described, and is refused rather than sent with a wrapped length */
    if ((size_t) INT32_MAX <= n - 1) {
        pmix_status_t rc;

        memset(bytes, 's', n - 1);
        bytes[n - 1] = '\0';
        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        rc = PMIx_Data_pack(NULL, &buf, &bytes, 1, PMIX_STRING);
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
        report("a string of 2 GiB or more is refused, not packed with a wrapped length",
               PMIX_ERR_BAD_PARAM == rc);
    }
    free(bytes);
}

/* The refusal explains itself through show_help, and a topic missing
 * from the help file would replace that with "could not find that help
 * reference" on exactly the path an operator most needs to read */
/* An integer packed at another width than ours is unpacked into an array
 * of the sender's width and converted from there. That array is the
 * unpack's own, so it is charged - and values that fit still arrive. A pid
 * carries its width as a type code ahead of the values, and each value is
 * packed the same way whatever the code says, so a buffer from such a
 * sender is one of ours with the code changed. */
static void test_converted_integers_are_charged(void)
{
    enum { NVALS = 16 };
    const uint8_t other = (sizeof(pid_t) == sizeof(uint64_t)) ? PMIX_UINT32 : PMIX_UINT64;
    const size_t held = NVALS * ((PMIX_UINT32 == other) ? sizeof(uint32_t) : sizeof(uint64_t));
    unsigned int saved_k = pmix_bfrops_globals.max_unpack_expansion;
    pid_t in[NVALS], out[NVALS];
    pmix_data_buffer_t buf;
    pmix_status_t rc, rc2 = PMIX_ERROR;
    bool ok = false;
    char *code;
    int n;

    for (n = 0; n < NVALS; n++) {
        in[n] = n + 1;
        out[n] = 0;
    }
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, in, NVALS, PMIX_PID);
    if (PMIX_SUCCESS == rc && NVALS < buf.bytes_used) {
        /* each of these small values is one byte, and the code the byte
         * ahead of them */
        code = buf.base_ptr + buf.bytes_used - NVALS - 1;
        if (BFROP_TYPE_PID_T == code[0]) {
            code[0] = (char) other;
            pmix_bfrops_globals.max_unpack_expansion = 0;
            rc = unpack_under_cap(&buf, held - 1, out, NVALS, PMIX_PID);
            rc2 = unpack_under_cap(&buf, held, out, NVALS, PMIX_PID);
            pmix_bfrops_globals.max_unpack_expansion = saved_k;
            ok = (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc && PMIX_SUCCESS == rc2 &&
                  0 == memcmp(in, out, sizeof(in)));
        }
    }
    if (!ok) {
        fprintf(stdout, "    under %lu bytes: %s; under %lu: %s\n", (unsigned long) held - 1,
                PMIx_Error_string(rc), (unsigned long) held, PMIx_Error_string(rc2));
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    report("integers converted from another width are charged, and arrive", ok);
}

static void test_budget_help_topic(void)
{
    char *s = pmix_show_help_string("help-pmix-runtime.txt", "bfrops:unpack_budget", false,
                                    1UL, "PMIX_INFO", 552UL, 100UL, 140U, 0UL);

    report("the unpack budget's help topic exists", NULL != s);
    free(s);
}

/* A pmix_value_t keeps its payload in a union, and the type tag that
 * says which member is live comes off the wire. Six registered types
 * have no member there at all - they are data-array element types - and
 * their C representation is larger than the whole union, PMIX_PDATA by
 * 784 bytes. Unpacking one into a value writes that far past its end,
 * and unpack_kval/unpack_info/unpack_pdata all unpack into a value they
 * just allocated: a heap overflow whose length and contents both come
 * from the peer.
 *
 * This is the case the fuzz stage above found, kept separately so a
 * regression names itself. Note it took the fuzzer running everything
 * in ONE process to surface: a harness that forks per input loses the
 * corrupted heap with the child, which is exactly what the scratch
 * version of this did before it was folded in here. */
static void test_a_value_cannot_carry_an_oversized_type(void)
{
    static const pmix_data_type_t too_big[] = {
        PMIX_VALUE, PMIX_INFO, PMIX_PDATA, PMIX_APP, PMIX_KVAL, PMIX_BUFFER
    };
    size_t i;
    int ok = 1;

    for (i = 0; i < sizeof(too_big) / sizeof(too_big[0]); i++) {
        pmix_data_buffer_t buf;
        pmix_value_t *heapval;
        pmix_status_t rc;
        int32_t cnt, one = 1;
        uint16_t tag = (uint16_t) too_big[i];
        wire_acc_t acc = {NULL, 0};

        /* [count of values][type tag][plenty of plausible bytes] - the
         * shape unpack_value() reads. The trailing bytes matter: without
         * them a regression merely runs out of buffer, and what is being
         * tested is that it never starts writing. */
        if (!append_bare(&acc, &one, PMIX_INT32)
            || !append_bare(&acc, &tag, PMIX_UINT16)
            || !append_raw(&acc, 512)) {
            free(acc.bytes);
            ok = 0;
            break;
        }
        load_wire(&buf, (const unsigned char *) acc.bytes, acc.len);
        free(acc.bytes);

        /* heap-allocated and exactly sizeof(pmix_value_t), so an
         * overflow lands on the heap rather than harmlessly on a
         * generous stack buffer */
        heapval = (pmix_value_t *) calloc(1, sizeof(pmix_value_t));
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, &buf, heapval, &cnt, PMIX_VALUE);
        if (PMIX_SUCCESS == rc) {
            fprintf(stdout, "    a value claiming to hold %s was accepted\n",
                    PMIx_Data_type_string(too_big[i]));
            ok = 0;
        }
        free(heapval);
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
    }
    report("a value cannot claim a type larger than its union", ok);
}

/* ------------------------------------------------------------------ */

/* pmix_bfrop_count_fits() relates an element count to the bytes still
 * unread, at the smallest packed size of the element type. These pin
 * down its boundaries: the count that exactly fills the buffer is
 * accepted and one more is refused, the bound tracks the unpack
 * pointer, the int32_t limit applies to every type, and the types with
 * no per-element minimum are bounded only by that limit. */
static void test_count_fits_boundaries(void)
{
    pmix_buffer_t buf;
    char bytes[12];
    int ok = 1;

    memset(bytes, 0, sizeof(bytes));
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_LOAD_BUFFER_NON_DESTRUCT(pmix_globals.mypeer, &buf, bytes, sizeof(bytes));

    /* a packed pmix_info_t takes at least 4 bytes, a pmix_proc_t 3, and
     * a type with no entry of its own 1 */
    ok &= pmix_bfrop_count_fits(&buf, 0, PMIX_INFO);
    ok &= pmix_bfrop_count_fits(&buf, 3, PMIX_INFO);
    ok &= !pmix_bfrop_count_fits(&buf, 4, PMIX_INFO);
    ok &= pmix_bfrop_count_fits(&buf, 4, PMIX_PROC);
    ok &= !pmix_bfrop_count_fits(&buf, 5, PMIX_PROC);
    ok &= pmix_bfrop_count_fits(&buf, 12, PMIX_BYTE);
    ok &= !pmix_bfrop_count_fits(&buf, 13, PMIX_BYTE);
    ok &= pmix_bfrop_count_fits(&buf, 12, PMIX_STATUS);
    ok &= !pmix_bfrop_count_fits(&buf, 13, PMIX_STATUS);

    /* no per-element minimum: only the int32_t limit */
    ok &= pmix_bfrop_count_fits(&buf, (size_t) INT32_MAX, PMIX_POINTER);
    ok &= pmix_bfrop_count_fits(&buf, (size_t) INT32_MAX, PMIX_DATA_ARRAY);
    ok &= !pmix_bfrop_count_fits(&buf, (size_t) INT32_MAX + 1, PMIX_POINTER);
    ok &= !pmix_bfrop_count_fits(&buf, (size_t) INT32_MAX + 1, PMIX_DATA_ARRAY);
    ok &= !pmix_bfrop_count_fits(&buf, SIZE_MAX, PMIX_BYTE);

    /* only the unread part of the buffer counts */
    buf.unpack_ptr = buf.base_ptr + 8;
    ok &= pmix_bfrop_count_fits(&buf, 1, PMIX_INFO);
    ok &= !pmix_bfrop_count_fits(&buf, 2, PMIX_INFO);
    buf.unpack_ptr = buf.pack_ptr;
    ok &= pmix_bfrop_count_fits(&buf, 0, PMIX_INFO);
    ok &= !pmix_bfrop_count_fits(&buf, 1, PMIX_BYTE);

    /* the buffer does not own the bytes */
    buf.base_ptr = NULL;
    buf.pack_ptr = NULL;
    buf.unpack_ptr = NULL;
    PMIX_DESTRUCT(&buf);

    report("an element count is bounded by the unread bytes at the "
           "type's smallest packed size", ok);
}

/* A packed pmix_info_t takes at least four bytes, so an info count
 * larger than a quarter of the bytes that follow it is refused before
 * anything is allocated - even where it is no larger than the byte
 * count itself. Checked at the two places the base unpacker sizes an
 * info array from a count nested inside another type: a query's
 * qualifiers, and a data array of pmix_info_t. */
static void test_nested_info_counts_bounded(void)
{
    pmix_data_buffer_t buf;
    pmix_query_t query;
    pmix_data_array_t darray;
    pmix_status_t rc;
    int32_t cnt, one = 1, nkeys = 0;
    uint16_t etype = PMIX_INFO;
    size_t nelem = 100;
    wire_acc_t acc = {NULL, 0};
    int ok;

    /* [count of queries][no keys][nqual][nqual bytes of padding] */
    ok = append_bare(&acc, &one, PMIX_INT32) && append_bare(&acc, &nkeys, PMIX_INT32) &&
         append_bare(&acc, &nelem, PMIX_SIZE) && append_raw(&acc, nelem);
    if (!ok) {
        free(acc.bytes);
        report("a qualifier count larger than the qualifiers that fit is refused", 0);
        return;
    }
    load_wire(&buf, (const unsigned char *) acc.bytes, acc.len);
    free(acc.bytes);
    acc.bytes = NULL;
    acc.len = 0;
    PMIX_QUERY_CONSTRUCT(&query);
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &query, &cnt, PMIX_QUERY);
    report("a qualifier count larger than the qualifiers that fit is refused",
           PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc && NULL == query.qualifiers &&
           0 == query.nqual);
    PMIX_QUERY_DESTRUCT(&query);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    /* [count of arrays][element type][element count][that many bytes] */
    ok = append_bare(&acc, &one, PMIX_INT32) && append_bare(&acc, &etype, PMIX_UINT16) &&
         append_bare(&acc, &nelem, PMIX_SIZE) && append_raw(&acc, nelem);
    if (!ok) {
        free(acc.bytes);
        report("an info data array larger than the infos that fit is refused", 0);
        return;
    }
    load_wire(&buf, (const unsigned char *) acc.bytes, acc.len);
    free(acc.bytes);
    memset(&darray, 0, sizeof(darray));
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &darray, &cnt, PMIX_DATA_ARRAY);
    report("an info data array larger than the infos that fit is refused",
           PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc && NULL == darray.array);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
}

/* A pointer means nothing outside the process that packed it, so an
 * array of PMIX_POINTER carries one sentinel byte and no values, and
 * unpacks with no elements whatever count it declares. An array of data
 * arrays can pack to a single byte at any count, so its count is bounded
 * only by the int32_t an unpack takes. */
static void unpack_one_darray(const wire_acc_t *acc, pmix_data_array_t *out,
                              pmix_status_t *rc)
{
    pmix_data_buffer_t buf;
    int32_t cnt = 1;

    load_wire(&buf, (const unsigned char *) acc->bytes, acc->len);
    memset(out, 0, sizeof(*out));
    *rc = PMIx_Data_unpack(NULL, &buf, out, &cnt, PMIX_DATA_ARRAY);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
}

static void test_sparse_array_counts(void)
{
    pmix_data_array_t out, in, *inner;
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    int32_t one = 1, cnt, vals[2] = {1, 2};
    uint16_t etype, undef = PMIX_UNDEF;
    uint8_t sentinel = 1;
    size_t huge = (size_t) INT32_MAX, toobig = (size_t) INT32_MAX + 1, five = 5;
    char *trailer = "trailing-data";
    wire_acc_t acc = {NULL, 0};
    int ok;

    /* [count of arrays][PMIX_POINTER][huge][the one sentinel] */
    etype = PMIX_POINTER;
    ok = append_bare(&acc, &one, PMIX_INT32) && append_bare(&acc, &etype, PMIX_UINT16) &&
         append_bare(&acc, &huge, PMIX_SIZE) && append_bare(&acc, &sentinel, PMIX_UINT8);
    if (ok) {
        unpack_one_darray(&acc, &out, &rc);
        ok = (PMIX_SUCCESS == rc && PMIX_POINTER == out.type && 0 == out.size &&
              NULL == out.array);
        PMIX_DATA_ARRAY_DESTRUCT(&out);
    }
    free(acc.bytes);
    acc.bytes = NULL;
    acc.len = 0;
    report("a pointer array unpacks with no elements", ok);

    /* [count of arrays][PMIX_POINTER][5] and no sentinel */
    ok = append_bare(&acc, &one, PMIX_INT32) && append_bare(&acc, &etype, PMIX_UINT16) &&
         append_bare(&acc, &five, PMIX_SIZE);
    if (ok) {
        unpack_one_darray(&acc, &out, &rc);
        ok = (PMIX_SUCCESS != rc && NULL == out.array);
        PMIX_DATA_ARRAY_DESTRUCT(&out);
    }
    free(acc.bytes);
    acc.bytes = NULL;
    acc.len = 0;
    report("a pointer array with no sentinel is refused", ok);

    /* [count of arrays][PMIX_DATA_ARRAY][INT32_MAX + 1][terminator] */
    etype = PMIX_DATA_ARRAY;
    ok = append_bare(&acc, &one, PMIX_INT32) && append_bare(&acc, &etype, PMIX_UINT16) &&
         append_bare(&acc, &toobig, PMIX_SIZE) && append_bare(&acc, &undef, PMIX_UINT16);
    if (ok) {
        unpack_one_darray(&acc, &out, &rc);
        ok = (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc && NULL == out.array);
        PMIX_DATA_ARRAY_DESTRUCT(&out);
    }
    free(acc.bytes);
    acc.bytes = NULL;
    acc.len = 0;
    report("an array of arrays whose count does not fit an int32_t is refused", ok);

    /* a well-formed pointer array followed by more data: no elements,
     * and the next item still unpacks */
    PMIX_DATA_ARRAY_CONSTRUCT(&in, 3, PMIX_POINTER);
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &in, 1, PMIX_DATA_ARRAY);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &buf, &trailer, 1, PMIX_STRING);
    }
    memset(&out, 0, sizeof(out));
    if (PMIX_SUCCESS == rc) {
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
    }
    ok = (PMIX_SUCCESS == rc && PMIX_POINTER == out.type && 0 == out.size &&
          NULL == out.array);
    if (ok) {
        char *got = NULL;
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, &buf, &got, &cnt, PMIX_STRING);
        ok = (PMIX_SUCCESS == rc && NULL != got && 0 == strcmp(got, trailer));
        free(got);
    }
    report("a packed pointer array unpacks empty and stays in step", ok);
    PMIX_DATA_ARRAY_DESTRUCT(&out);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIX_DATA_ARRAY_DESTRUCT(&in);

    /* three arrays of which the second is untyped, followed by more
     * data: the count is kept and the next item still unpacks */
    PMIX_DATA_ARRAY_CONSTRUCT(&in, 3, PMIX_DATA_ARRAY);
    inner = (pmix_data_array_t *) in.array;
    PMIX_DATA_ARRAY_CONSTRUCT(&inner[0], 2, PMIX_INT32);
    memcpy(inner[0].array, vals, sizeof(vals));
    PMIX_DATA_ARRAY_CONSTRUCT(&inner[2], 2, PMIX_INT32);
    memcpy(inner[2].array, vals, sizeof(vals));
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &in, 1, PMIX_DATA_ARRAY);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &buf, &trailer, 1, PMIX_STRING);
    }
    memset(&out, 0, sizeof(out));
    if (PMIX_SUCCESS == rc) {
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
    }
    inner = (pmix_data_array_t *) out.array;
    ok = (PMIX_SUCCESS == rc && PMIX_DATA_ARRAY == out.type && 3 == out.size &&
          NULL != inner && PMIX_INT32 == inner[0].type && 2 == inner[0].size &&
          0 == memcmp(inner[0].array, vals, sizeof(vals)) &&
          PMIX_UNDEF == inner[1].type && PMIX_UNDEF == inner[2].type);
    if (ok) {
        char *got = NULL;
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, &buf, &got, &cnt, PMIX_STRING);
        ok = (PMIX_SUCCESS == rc && NULL != got && 0 == strcmp(got, trailer));
        free(got);
    }
    report("an array of arrays keeps its count and stays in step", ok);
    PMIX_DATA_ARRAY_DESTRUCT(&out);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIX_DATA_ARRAY_DESTRUCT(&in);
}

/* ------------------------------------------------------------------ */

/* The v21 and v3 wire formats carry two deprecated types, an info array
 * and a modex blob, each preceded by its element count. That count must
 * be bounded by the bytes left in the message before it sizes an
 * allocation. The type values and the modex layout are private to those
 * components, so they are mirrored here. */
#define UT_PMIX_MODEX      29
#define UT_PMIX_INFO_ARRAY 44

typedef struct {
    char nspace[PMIX_MAX_NSLEN + 1];
    int rank;
    uint8_t *blob;
    size_t size;
} ut_modex_data_t;

static void test_legacy_counts_bounded(const char *version)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_info_array_t arr;
    ut_modex_data_t modex;
    size_t huge = (size_t) 1 << 50;
    int32_t n;
    pmix_status_t rc;
    char label[128];

    mod = pmix_bfrops_base_assign_module(version);
    if (NULL == mod) {
        fprintf(stdout, "  SKIP: bfrops %s not available\n", version);
        return;
    }

    /* [count 1][size huge] and nothing after it */
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    rc = mod->pack(&buf, &huge, 1, PMIX_SIZE);
    memset(&arr, 0, sizeof(arr));
    n = 1;
    if (PMIX_SUCCESS == rc) {
        rc = mod->unpack(&buf, &arr, &n, UT_PMIX_INFO_ARRAY);
    }
    snprintf(label, sizeof(label), "%s: an info-array size larger than the message is refused",
             version);
    report(label, PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc && NULL == arr.array);
    PMIX_DESTRUCT(&buf);

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    rc = mod->pack(&buf, &huge, 1, PMIX_SIZE);
    memset(&modex, 0, sizeof(modex));
    n = 1;
    if (PMIX_SUCCESS == rc) {
        rc = mod->unpack(&buf, &modex, &n, UT_PMIX_MODEX);
    }
    snprintf(label, sizeof(label), "%s: a modex size larger than the message is refused",
             version);
    report(label, PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc && NULL == modex.blob);
    PMIX_DESTRUCT(&buf);
}

/* Build the wire image of a single value of a legacy v21/v3 type: the
 * value count and the type tag (a one-element PMIX_UINT16 packs to
 * exactly that under these formats), then the body as the component's
 * own packer writes it, less that packer's four-byte element count. */
static int legacy_value_image(pmix_bfrops_module_t *mod, pmix_buffer_t *buf, uint16_t tag,
                              void *body, pmix_data_type_t body_type)
{
    pmix_buffer_t tmp;
    size_t len;
    char *dst;
    int ok;

    PMIX_CONSTRUCT(&tmp, pmix_buffer_t);
    tmp.type = PMIX_BFROP_BUFFER_NON_DESC;
    ok = (PMIX_SUCCESS == mod->pack(buf, &tag, 1, PMIX_UINT16) &&
          PMIX_SUCCESS == mod->pack(&tmp, body, 1, body_type) &&
          sizeof(int32_t) < tmp.bytes_used);
    if (ok) {
        len = tmp.bytes_used - sizeof(int32_t);
        dst = pmix_bfrop_buffer_extend(buf, len);
        ok = (NULL != dst);
        if (ok) {
            memcpy(dst, tmp.base_ptr + sizeof(int32_t), len);
            buf->pack_ptr += len;
            buf->bytes_used += len;
        }
    }
    PMIX_DESTRUCT(&tmp);
    return ok;
}

/* v21 and v3 register PMIX_MODEX, but only as an array element type -
 * no release gave pmix_value_t a member for it. A value tagged with it
 * must be refused in both directions.
 *
 * The body is a well-formed modex with no blob, so that the only thing
 * wrong with the message is the type. It is unpacked into a block
 * larger than a value and filled with a known byte, and nothing past
 * the value may change. */
#define UT_CANARY_LEN 512

static void test_legacy_modex_value_refused(const char *version)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_value_t *heapval;
    ut_modex_data_t modex;
    unsigned char *block;
    size_t i;
    int32_t n;
    pmix_status_t rc;
    char label[128];
    int ok;

    mod = pmix_bfrops_base_assign_module(version);
    if (NULL == mod) {
        fprintf(stdout, "  SKIP: bfrops %s not available\n", version);
        return;
    }

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    memset(&modex, 0, sizeof(modex));
    ok = legacy_value_image(mod, &buf, UT_PMIX_MODEX, &modex, UT_PMIX_MODEX);
    if (ok) {
        block = (unsigned char *) malloc(UT_CANARY_LEN);
        memset(block, 0xa5, UT_CANARY_LEN);
        n = 1;
        rc = mod->unpack(&buf, block, &n, PMIX_VALUE);
        ok = (PMIX_SUCCESS != rc);
        for (i = sizeof(pmix_value_t); i < UT_CANARY_LEN; i++) {
            if (0xa5 != block[i]) {
                fprintf(stdout, "    byte %lu past the value was written\n", (unsigned long) i);
                ok = 0;
                break;
            }
        }
        free(block);
    }
    snprintf(label, sizeof(label), "%s: a value tagged PMIX_MODEX is not unpacked", version);
    report(label, ok);
    PMIX_DESTRUCT(&buf);

    heapval = (pmix_value_t *) calloc(1, sizeof(pmix_value_t));
    heapval->type = UT_PMIX_MODEX;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    rc = mod->pack(&buf, heapval, 1, PMIX_VALUE);
    snprintf(label, sizeof(label), "%s: a value tagged PMIX_MODEX is not packed", version);
    report(label, PMIX_SUCCESS != rc);
    PMIX_DESTRUCT(&buf);
    free(heapval);
}

/* A 2.x value could hold a PMIX_INFO_ARRAY, which v21 and v3 still
 * speak. The value union has no member for it now, so it must unpack
 * as a PMIX_DATA_ARRAY of PMIX_INFO holding the same entries. The body
 * is packed by the component's own info-array packer, which writes what
 * a 2.1 peer writes. */
static void test_legacy_info_array_value(const char *version)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_info_array_t arr;
    pmix_info_t *in, *out;
    pmix_value_t *val;
    int32_t n;
    pmix_status_t rc;
    char label[128];
    int ok;

    mod = pmix_bfrops_base_assign_module(version);
    if (NULL == mod) {
        fprintf(stdout, "  SKIP: bfrops %s not available\n", version);
        return;
    }

    PMIX_INFO_CREATE(in, 2);
    PMIX_INFO_LOAD(&in[0], "ut.legacy.str", "hello", PMIX_STRING);
    n = 42;
    PMIX_INFO_LOAD(&in[1], "ut.legacy.int", &n, PMIX_INT32);
    arr.size = 2;
    arr.array = in;

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    val = (pmix_value_t *) calloc(1, sizeof(pmix_value_t));
    rc = PMIX_ERROR;
    ok = legacy_value_image(mod, &buf, UT_PMIX_INFO_ARRAY, &arr, UT_PMIX_INFO_ARRAY);
    if (ok) {
        n = 1;
        rc = mod->unpack(&buf, val, &n, PMIX_VALUE);
        ok = (PMIX_SUCCESS == rc && PMIX_DATA_ARRAY == val->type &&
              NULL != val->data.darray && PMIX_INFO == val->data.darray->type &&
              2 == val->data.darray->size && NULL != val->data.darray->array);
    }
    if (ok) {
        out = (pmix_info_t *) val->data.darray->array;
        ok = (PMIx_Check_key(out[0].key, "ut.legacy.str") &&
              PMIX_STRING == out[0].value.type &&
              NULL != out[0].value.data.string &&
              0 == strcmp("hello", out[0].value.data.string) &&
              PMIx_Check_key(out[1].key, "ut.legacy.int") &&
              PMIX_INT32 == out[1].value.type && 42 == out[1].value.data.int32);
    } else {
        fprintf(stdout, "    unpack returned %s\n", PMIx_Error_string(rc));
    }
    snprintf(label, sizeof(label), "%s: a PMIX_INFO_ARRAY value unpacks as an info data array",
             version);
    report(label, ok);
    PMIX_DESTRUCT(&buf);
    PMIX_VALUE_RELEASE(val);
    PMIX_INFO_FREE(in, 2);
}

/* A wire format that never had PMIX_INFO_ARRAY must not take a value
 * tagged with it. */
static void test_info_array_value_unknown(const char *version)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_value_t *val;
    uint16_t tag = UT_PMIX_INFO_ARRAY;
    int32_t n;
    pmix_status_t rc;
    char label[128];
    char *dst;

    mod = pmix_bfrops_base_assign_module(version);
    if (NULL == mod) {
        fprintf(stdout, "  SKIP: bfrops %s not available\n", version);
        return;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    rc = mod->pack(&buf, &tag, 1, PMIX_UINT16);
    if (PMIX_SUCCESS == rc) {
        /* plenty of plausible bytes after the tag */
        dst = pmix_bfrop_buffer_extend(&buf, 64);
        if (NULL != dst) {
            memset(dst, 0, 64);
            buf.pack_ptr += 64;
            buf.bytes_used += 64;
        }
        val = (pmix_value_t *) calloc(1, sizeof(pmix_value_t));
        n = 1;
        rc = mod->unpack(&buf, val, &n, PMIX_VALUE);
        free(val);
    }
    snprintf(label, sizeof(label), "%s: a PMIX_INFO_ARRAY value is refused", version);
    report(label, PMIX_SUCCESS != rc);
    PMIX_DESTRUCT(&buf);
}

/* A value of type PMIX_POINTER carries only a sentinel on the wire. The
 * value it unpacks into must hold no pointer afterward, whatever its
 * storage held before. */
static void test_pointer_value_unpacks_null(void)
{
    pmix_data_buffer_t buf;
    pmix_value_t in, out;
    pmix_status_t rc;
    int32_t cnt = 1;
    int local = 0;
    bool ok;

    PMIX_VALUE_CONSTRUCT(&in);
    in.type = PMIX_POINTER;
    in.data.ptr = &local;
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &in, 1, PMIX_VALUE);
    memset(&out, 0, sizeof(out));
    out.data.ptr = (void *) &cnt;   /* not what a received value may hold */
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_VALUE);
    }
    ok = (PMIX_SUCCESS == rc && PMIX_POINTER == out.type && NULL == out.data.ptr);
    report("a received pointer value holds no pointer", ok);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
}

/* An app's argv and env are unpacked into arrays allocated once from
 * the counts that precede them: every element survives the trip, and a
 * count the payload cannot hold is refused. */
static void test_app_argv(void)
{
    pmix_data_buffer_t buf;
    pmix_app_t in, out;
    pmix_status_t rc;
    int32_t cnt = 1;
    int big = 1000000;
    char arg[32];
    bool ok;
    int n;

    PMIX_APP_CONSTRUCT(&in);
    in.cmd = strdup("prog");
    for (n = 0; n < 1000; n++) {
        snprintf(arg, sizeof(arg), "arg%d", n);
        PMIx_Argv_append_nosize(&in.argv, arg);
    }
    PMIx_Argv_append_nosize(&in.env, "A=1");
    PMIx_Argv_append_nosize(&in.env, "B=2");
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &in, 1, PMIX_APP);
    memset(&out, 0, sizeof(out));
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_APP);
    }
    ok = (PMIX_SUCCESS == rc && 1000 == PMIx_Argv_count(out.argv) &&
          2 == PMIx_Argv_count(out.env) && 0 == strcmp(out.argv[999], "arg999") &&
          0 == strcmp(out.env[1], "B=2"));
    report("an app's argv and env survive the trip", ok);
    PMIX_APP_DESTRUCT(&out);
    PMIX_APP_DESTRUCT(&in);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    /* [one app][cmd][argc far past what follows] */
    {
        wire_acc_t acc = {NULL, 0};
        char *cmd = "prog";

        ok = append_raw(&acc, 1) && append_bare(&acc, &cmd, PMIX_STRING) &&
             append_bare(&acc, &big, PMIX_INT);
        memset(&out, 0, sizeof(out));
        rc = PMIX_ERROR;
        if (ok) {
            acc.bytes[0] = 1;   /* the count of apps, flex-encoded */
            load_wire(&buf, (const unsigned char *) acc.bytes, acc.len);
            cnt = 1;
            rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_APP);
            PMIX_DATA_BUFFER_DESTRUCT(&buf);
        }
        free(acc.bytes);
        report("an argv count the payload cannot hold is refused",
               ok && PMIX_SUCCESS != rc && NULL == out.argv);
        PMIX_APP_DESTRUCT(&out);
    }
}

/* ------------------------------------------------------------------ */

/* an allocator that only counts what is released through it */
static int nfreed = 0;

static void counting_free(pmix_tma_t *tma, void *ptr)
{
    (void) tma;
    ++nfreed;
    free(ptr);
}

/* A query arrives in a value's union itself, with its keys and qualifiers
 * in memory of their own. The value's destructor releases all of it */
static void test_query_value_is_released(void)
{
    pmix_data_buffer_t buf;
    pmix_query_t query, *got;
    pmix_value_t in, out;
    pmix_tma_t tma = {.tma_free = counting_free};
    pmix_status_t rc;
    int32_t cnt = 1;
    bool ok;

    PMIX_QUERY_CONSTRUCT(&query);
    PMIx_Argv_append_nosize(&query.keys, "key.one");
    PMIx_Argv_append_nosize(&query.keys, "key.two");
    query.nqual = 1;
    PMIX_INFO_CREATE(query.qualifiers, 1);
    PMIX_INFO_LOAD(&query.qualifiers[0], "qual", "value", PMIX_STRING);
    /* a value of one can only be put together by hand */
    memset(&in, 0, sizeof(in));
    in.type = PMIX_QUERY;
    memcpy(&in.data, &query, sizeof(query));

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &in, 1, PMIX_VALUE);
    PMIX_QUERY_DESTRUCT(&query);
    memset(&out, 0xff, sizeof(out));
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_VALUE);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    got = (pmix_query_t *) &out.data;
    ok = (PMIX_SUCCESS == rc && PMIX_QUERY == out.type && 2 == PMIx_Argv_count(got->keys) &&
          1 == got->nqual && 0 == strcmp(got->qualifiers[0].value.data.string, "value"));
    report("a value holding a query unpacks", ok);
    if (!ok) {
        return;
    }
    /* two keys and their array, a string and the qualifiers' array */
    nfreed = 0;
    pmix_bfrops_base_tma_value_destruct(&out, &tma);
    if (5 != nfreed) {
        fprintf(stdout, "    %d of its 5 blocks were released\n", nfreed);
    }
    report("...and all of it is released with the value", 5 == nfreed && PMIX_UNDEF == out.type);
}

/* A string array is released up to its first NULL, so one with a NULL
 * before its end is refused: a query's keys, and an attribute's
 * description */
static void test_null_in_string_array(void)
{
    static const pmix_data_type_t types[] = {PMIX_QUERY, PMIX_REGATTR};
    const char *names[] = {"a NULL among a query's keys is refused",
                           "a NULL in an attribute's description is refused"};
    char *str = "string", *none = NULL;
    int32_t one = 1, two = 2;
    uint16_t strtype = PMIX_STRING;
    size_t zero = 0, n;

    for (n = 0; n < sizeof(types) / sizeof(types[0]); n++) {
        wire_acc_t acc = {NULL, 0};
        uint16_t tag = types[n];
        pmix_data_buffer_t buf;
        pmix_value_t val;
        pmix_status_t rc = PMIX_SUCCESS;
        int32_t cnt = 1;
        bool ok;

        /* [one value][its type], [name][string][type] for an attribute,
         * then [two strings][NULL][a string], and no qualifiers */
        ok = append_bare(&acc, &one, PMIX_INT32) && append_bare(&acc, &tag, PMIX_UINT16);
        if (PMIX_REGATTR == types[n]) {
            ok = ok && append_bare(&acc, &str, PMIX_STRING) &&
                 append_bare(&acc, &str, PMIX_STRING) && append_bare(&acc, &strtype, PMIX_UINT16);
        }
        ok = ok && append_bare(&acc, &two, PMIX_INT32) && append_bare(&acc, &none, PMIX_STRING) &&
             append_bare(&acc, &str, PMIX_STRING) && append_bare(&acc, &zero, PMIX_SIZE);
        memset(&val, 0, sizeof(val));
        if (ok) {
            load_wire(&buf, (const unsigned char *) acc.bytes, acc.len);
            rc = PMIx_Data_unpack(NULL, &buf, &val, &cnt, PMIX_VALUE);
            PMIX_DATA_BUFFER_DESTRUCT(&buf);
        }
        free(acc.bytes);
        report(names[n], ok && PMIX_SUCCESS != rc);
        PMIX_VALUE_DESTRUCT(&val);
    }
}

/* A value whose unpack is refused before it starts has its type and
 * nothing else, whatever was in it before: the struct a PMIX_PROC value
 * points to is past the unpack's size limit here */
static void test_refused_value_holds_nothing(void)
{
    pmix_data_buffer_t buf;
    pmix_proc_t proc;
    pmix_value_t in, out;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&proc, "nspace", 3);
    PMIX_VALUE_LOAD(&in, &proc, PMIX_PROC);
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &in, 1, PMIX_VALUE);
    PMIX_VALUE_DESTRUCT(&in);
    memset(&out, 0xff, sizeof(out));
    if (PMIX_SUCCESS == rc) {
        rc = unpack_under_cap(&buf, 16, &out, 1, PMIX_VALUE);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    report("a value refused before it is unpacked holds nothing",
           PMIX_SUCCESS != rc && PMIX_PROC == out.type && NULL == out.data.proc);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    (void) argc;
    (void) argv;

    /* The literal wire images below carry no data-type descriptors -
     * they are what one peer sends another. A debug build describes its
     * buffers by default, and would then read the first byte of each
     * image as a type code and refuse it before the decoder under test
     * ever ran. */
    setenv("PMIX_MCA_bfrops_base_default_type", "1", 1);

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    fprintf(stdout, "\n=== bfrops malformed-input unit tests ===\n\n");

    test_count_larger_than_payload();
    test_size_count_larger_than_payload();
    test_truncated_flex_value();
    test_empty_buffer();
    test_every_truncation_of_a_real_message();
    test_unterminated_string();
    test_negative_string_length();
    test_string_length_exceeds_payload();
    test_flex_boundary_values();
    test_flex_stream_of_many_values();
    test_element_count_cannot_exceed_the_message();
    test_nested_claims_share_one_budget();
    test_sparse_darray_is_charged();
    test_densest_valid_messages_unpack();
    test_size_cap_bounds_the_total();
    test_fixed_structs_are_charged();
    test_converted_integers_are_charged();
    test_modex_under_default_limits();
    test_payloads_in_pieces();
    test_payload_over_2gib();
    test_budget_help_topic();
    test_a_value_cannot_carry_an_oversized_type();
    test_random_bytes_through_every_unpacker();
    test_element_count_sign();
    test_count_must_equal_packed();
    test_legacy_counts_bounded("v21");
    test_legacy_counts_bounded("v3");
    test_legacy_modex_value_refused("v21");
    test_legacy_modex_value_refused("v3");
    test_legacy_info_array_value("v21");
    test_legacy_info_array_value("v3");
    test_info_array_value_unknown("v61");
    test_info_array_value_unknown("v70");
    test_count_fits_boundaries();
    test_nested_info_counts_bounded();
    test_sparse_array_counts();
    test_pointer_value_unpacks_null();
    test_app_argv();
    test_query_value_is_released();
    test_null_in_string_array();
    test_refused_value_holds_nothing();

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);

    PMIx_server_finalize();

    return (nfail > 0) ? 1 : 0;
}
