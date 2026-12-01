/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Regression coverage for defects found reviewing src/common.
 *
 * Like test/unit/client_api.c, everything here runs as a singleton - no
 * server, no launcher - so the whole file is safe under "make check".
 * That bounds what can be covered to the paths src/common resolves
 * locally or rejects up front, which is where this round's defects were:
 *
 *   1. PMIx_Log_nb read the value of a PMIX_LOG_SOURCE directive through
 *      the "proc" member of the union without ever checking that the
 *      caller had actually stored a proc there. Any other type - a
 *      string, an int - was dereferenced as a pointer.
 *
 *   2. PMIx_Query_info_nb accepted a query carrying no keys. The parser
 *      that runs on the progress thread walks keys[] to its NULL
 *      terminator, so a NULL array was dereferenced immediately.
 *
 *   3. The same parser read the PMIX_PROCID / PMIX_NSPACE / PMIX_RANK
 *      qualifiers through the matching member of the value union with no
 *      type check - the same wild dereference as (1).
 *
 *   4. PMIx_Data_copy_payload checked its source for NULL but not its
 *      destination, then embedded the destination buffer regardless.
 *
 *   5. PMIx_Info_directives_string never learned about
 *      PMIX_INFO_PERSISTENT, so a persistent info printed as though the
 *      flag were not set at all.
 *
 * The locally-resolved queries are repeated enough times that a caddy
 * leak or a reference-count error shows up as growth or a crash rather
 * than passing quietly - the query caddy is released through several
 * different paths depending on whether the request was answered locally,
 * and one of them (a NULL cbfunc) used to release it through none.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "src/common/pmix_iof.h"
#include "src/include/pmix_globals.h"
#include "src/common/pmix_attributes.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define REPEAT 200

static int nfail = 0;

static void check(int ok, const char *what)
{
    if (ok) {
        fprintf(stdout, "  ok    : %s\n", what);
    } else {
        fprintf(stdout, "  FAILED: %s\n", what);
        nfail++;
    }
}

static volatile int opcbcount = 0;

static void opcb(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
    opcbcount++;
}

/* Spin until the operation's callback has fired.
 *
 * This is NOT optional politeness. A caddy holds POINTERS to the
 * caller's info arrays rather than copies - that is the no-copy rule in
 * src/common/AGENTS.md, and the contract it rests on is that the caller
 * keeps its inputs alive until the callback comes back. An accepted
 * PMIx_Log_nb is thread-shifted, so returning from the calling function
 * before the callback fires destroys the stack the progress thread is
 * still reading. It happens to survive on some platforms and does not
 * on others; ASan calls it what it is, a stack-use-after-return. */
static int wait_for_op(int target)
{
    int spins;

    for (spins = 0; spins < 5000; spins++) {
        if (opcbcount >= target) {
            return 1;
        }
        usleep(1000);
    }
    return 0;
}

static void infocb(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                   pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    (void) status;
    (void) info;
    (void) ninfo;
    (void) cbdata;
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
}

/* ------------------------------------------------------------------ */
/* PMIx_Log: a PMIX_LOG_SOURCE whose value is not a proc               */
/* ------------------------------------------------------------------ */
static void test_log_bad_source(void)
{
    pmix_status_t rc;
    pmix_info_t data, dir;

    fprintf(stdout, "\n-- PMIx_Log_nb, malformed PMIX_LOG_SOURCE --\n");

    PMIX_INFO_LOAD(&data, PMIX_LOG_STDERR, "regression", PMIX_STRING);

    /* a string where a proc belongs: the old code memcpy'd sizeof(proc)
     * bytes from the string pointer */
    PMIX_INFO_LOAD(&dir, PMIX_LOG_SOURCE, "not-a-proc", PMIX_STRING);
    rc = PMIx_Log_nb(&data, 1, &dir, 1, opcb, NULL);
    check(PMIX_ERR_BAD_PARAM == rc, "string-valued PMIX_LOG_SOURCE rejected");
    PMIX_INFO_DESTRUCT(&dir);

    /* an int is just as wrong, and lands on a small non-pointer value */
    PMIX_INFO_LOAD(&dir, PMIX_LOG_SOURCE, NULL, PMIX_BOOL);
    rc = PMIx_Log_nb(&data, 1, &dir, 1, opcb, NULL);
    check(PMIX_ERR_BAD_PARAM == rc, "bool-valued PMIX_LOG_SOURCE rejected");
    PMIX_INFO_DESTRUCT(&dir);

    /* A well-formed source must still be accepted - the check must not
     * have made the good case unreachable. This one is ACCEPTED, which
     * means it is thread-shifted and the library is holding a pointer
     * to our stack until it calls back, so we have to wait for that
     * before letting "data" go out of scope. The rejected cases above
     * need no wait: they never reach a caddy. */
    PMIX_INFO_DESTRUCT(&data);
    PMIX_INFO_LOAD(&data, PMIX_LOG_STDERR, "regression", PMIX_STRING);
    opcbcount = 0;
    rc = PMIx_Log_nb(&data, 1, NULL, 0, opcb, NULL);
    check(PMIX_ERR_BAD_PARAM != rc, "log with no directives still accepted");
    if (PMIX_SUCCESS == rc) {
        check(wait_for_op(1), "accepted log completed its callback");
    }
    PMIX_INFO_DESTRUCT(&data);

    /* an empty data array is a bad parameter, and must be caught before
     * anything is allocated on its behalf */
    rc = PMIx_Log_nb(NULL, 0, NULL, 0, opcb, NULL);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_Log_nb(NULL data) rejected");
}

/* ------------------------------------------------------------------ */
/* PMIx_Query_info: malformed queries                                  */
/* ------------------------------------------------------------------ */
static void test_query_bad_params(void)
{
    pmix_status_t rc;
    pmix_query_t query;
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    char *nokeys[] = {NULL};

    fprintf(stdout, "\n-- PMIx_Query_info, malformed queries --\n");

    /* a query with no keys array at all */
    PMIX_QUERY_CONSTRUCT(&query);
    rc = PMIx_Query_info(&query, 1, &results, &nresults);
    check(PMIX_ERR_BAD_PARAM == rc, "query with NULL keys rejected");
    PMIX_QUERY_DESTRUCT(&query);

    /* a keys array that is present but empty */
    PMIX_QUERY_CONSTRUCT(&query);
    query.keys = nokeys;
    rc = PMIx_Query_info(&query, 1, &results, &nresults);
    check(PMIX_ERR_BAD_PARAM == rc, "query with empty keys rejected");
    query.keys = NULL;
    PMIX_QUERY_DESTRUCT(&query);

    /* PMIX_PROCID carrying something that is not a proc */
    PMIX_QUERY_CONSTRUCT(&query);
    PMIx_Argv_append_nosize(&query.keys, PMIX_QUERY_STABLE_ABI_VERSION);
    query.nqual = 1;
    PMIX_INFO_CREATE(query.qualifiers, 1);
    PMIX_INFO_LOAD(&query.qualifiers[0], PMIX_PROCID, "not-a-proc", PMIX_STRING);
    rc = PMIx_Query_info(&query, 1, &results, &nresults);
    check(PMIX_ERR_BAD_PARAM == rc, "string-valued PMIX_PROCID qualifier rejected");
    PMIX_QUERY_DESTRUCT(&query);

    /* PMIX_NSPACE carrying something that is not a string */
    PMIX_QUERY_CONSTRUCT(&query);
    PMIx_Argv_append_nosize(&query.keys, PMIX_QUERY_STABLE_ABI_VERSION);
    query.nqual = 1;
    PMIX_INFO_CREATE(query.qualifiers, 1);
    PMIX_INFO_LOAD(&query.qualifiers[0], PMIX_NSPACE, NULL, PMIX_BOOL);
    rc = PMIx_Query_info(&query, 1, &results, &nresults);
    check(PMIX_ERR_BAD_PARAM == rc, "bool-valued PMIX_NSPACE qualifier rejected");
    PMIX_QUERY_DESTRUCT(&query);

    /* PMIX_RANK carrying something that is not a rank */
    PMIX_QUERY_CONSTRUCT(&query);
    PMIx_Argv_append_nosize(&query.keys, PMIX_QUERY_STABLE_ABI_VERSION);
    query.nqual = 1;
    PMIX_INFO_CREATE(query.qualifiers, 1);
    PMIX_INFO_LOAD(&query.qualifiers[0], PMIX_RANK, "not-a-rank", PMIX_STRING);
    rc = PMIx_Query_info(&query, 1, &results, &nresults);
    check(PMIX_ERR_BAD_PARAM == rc, "string-valued PMIX_RANK qualifier rejected");
    PMIX_QUERY_DESTRUCT(&query);

    /* zero queries is still a bad parameter */
    rc = PMIx_Query_info(NULL, 0, &results, &nresults);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_Query_info(NULL queries) rejected");
}

/* ------------------------------------------------------------------ */
/* PMIx_Query_info: the locally-resolved path, repeatedly              */
/* ------------------------------------------------------------------ */
static void test_query_local(void)
{
    pmix_status_t rc;
    pmix_query_t query;
    pmix_info_t *results;
    size_t nresults;
    int i, good = 0;

    fprintf(stdout, "\n-- PMIx_Query_info, locally resolved --\n");

    for (i = 0; i < REPEAT; i++) {
        PMIX_QUERY_CONSTRUCT(&query);
        PMIx_Argv_append_nosize(&query.keys, PMIX_QUERY_STABLE_ABI_VERSION);
        results = NULL;
        nresults = 0;
        rc = PMIx_Query_info(&query, 1, &results, &nresults);
        if (PMIX_SUCCESS == rc && 0 < nresults && NULL != results) {
            good++;
        }
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
        }
        PMIX_QUERY_DESTRUCT(&query);
    }
    check(REPEAT == good, "ABI-version query answered locally every time");

    /* the same request with no callback at all: the caddy and everything
     * it built have to be released by the handler itself, since the
     * release function only ever runs by way of a callback */
    for (i = 0; i < REPEAT; i++) {
        PMIX_QUERY_CONSTRUCT(&query);
        PMIx_Argv_append_nosize(&query.keys, PMIX_QUERY_PROVISIONAL_ABI_VERSION);
        rc = PMIx_Query_info_nb(&query, 1, NULL, NULL);
        PMIX_QUERY_DESTRUCT(&query);
        if (PMIX_SUCCESS != rc) {
            break;
        }
    }
    check(PMIX_SUCCESS == rc, "locally-resolved query with a NULL cbfunc accepted");
    /* let the progress thread drain those before we tear down */
    usleep(200000);

    /* and with a callback, to keep the ordinary path exercised too */
    PMIX_QUERY_CONSTRUCT(&query);
    PMIx_Argv_append_nosize(&query.keys, PMIX_QUERY_STABLE_ABI_VERSION);
    rc = PMIx_Query_info_nb(&query, 1, infocb, NULL);
    check(PMIX_SUCCESS == rc, "locally-resolved query with a cbfunc accepted");
    PMIX_QUERY_DESTRUCT(&query);
    usleep(200000);
}

/* ------------------------------------------------------------------ */
/* PMIx_Data_copy_payload: a NULL destination                          */
/* ------------------------------------------------------------------ */
static void test_data_bad_params(void)
{
    pmix_status_t rc;
    pmix_data_buffer_t src, dst;
    int32_t val = 42;

    fprintf(stdout, "\n-- PMIx_Data_copy_payload, missing buffers --\n");

    PMIX_DATA_BUFFER_CONSTRUCT(&src);
    rc = PMIx_Data_pack(NULL, &src, &val, 1, PMIX_INT32);
    check(PMIX_SUCCESS == rc, "packed a value for our own peer");

    /* a NULL source is defined to be a no-op */
    rc = PMIx_Data_copy_payload(&src, NULL);
    check(PMIX_SUCCESS == rc, "NULL source is a no-op");

    /* a NULL destination used to be embedded anyway */
    rc = PMIx_Data_copy_payload(NULL, &src);
    check(PMIX_ERR_BAD_PARAM == rc, "NULL destination rejected");

    /* and the real thing still works */
    PMIX_DATA_BUFFER_CONSTRUCT(&dst);
    rc = PMIx_Data_copy_payload(&dst, &src);
    check(PMIX_SUCCESS == rc, "payload copied between two buffers");
    PMIX_DATA_BUFFER_DESTRUCT(&dst);
    PMIX_DATA_BUFFER_DESTRUCT(&src);
}

/* ------------------------------------------------------------------ */
/* PMIx_Info_directives_string: every flag it is asked to render       */
/* ------------------------------------------------------------------ */
static void test_directives_string(void)
{
    char *str;

    fprintf(stdout, "\n-- PMIx_Info_directives_string --\n");

    str = PMIx_Info_directives_string(PMIX_INFO_REQD);
    check(NULL != str && NULL != strstr(str, "REQUIRED"), "REQD renders as REQUIRED");
    free(str);

    str = PMIx_Info_directives_string(PMIX_INFO_QUALIFIER);
    check(NULL != str && NULL != strstr(str, "QUALIFIER"), "QUALIFIER renders");
    free(str);

    /* PMIX_INFO_PERSISTENT was added to the header without being added
     * here, so a persistent info printed as a plain optional one */
    str = PMIx_Info_directives_string(PMIX_INFO_PERSISTENT);
    check(NULL != str && NULL != strstr(str, "PERSISTENT"), "PERSISTENT renders");
    free(str);

    str = PMIx_Info_directives_string(PMIX_INFO_REQD | PMIX_INFO_PERSISTENT);
    check(NULL != str && NULL != strstr(str, "REQUIRED") && NULL != strstr(str, "PERSISTENT"),
          "REQD|PERSISTENT renders both");
    free(str);
}

/* ------------------------------------------------------------------ */
/* PMIx_Device_type_string: every device type has its own name         */
/* ------------------------------------------------------------------ */
static void test_device_type_string(void)
{
    static const struct {
        pmix_device_type_t type;
        const char *name;
    } types[] = {
        {PMIX_DEVTYPE_BLOCK, "BLOCK"},     {PMIX_DEVTYPE_GPU, "GPU"},
        {PMIX_DEVTYPE_NETWORK, "NETWORK"}, {PMIX_DEVTYPE_OPENFABRICS, "OPENFABRICS"},
        {PMIX_DEVTYPE_DMA, "DMA"},         {PMIX_DEVTYPE_COPROC, "COPROCESSOR"},
        {PMIX_DEVTYPE_MEMORY, "MEMORY"},   {PMIX_DEVTYPE_CORE, "CORE"},
        {PMIX_DEVTYPE_HWT, "HWT"},         {PMIX_DEVTYPE_CPU, "CPU"},
        {PMIX_DEVTYPE_NODE, "NODE"},       {PMIX_DEVTYPE_PACKAGE, "PACKAGE"},
        {PMIX_DEVTYPE_NUMA, "NUMA"},
    };
    char what[64];
    size_t n;

    fprintf(stdout, "\n-- PMIx_Device_type_string --\n");

    for (n = 0; n < sizeof(types) / sizeof(types[0]); n++) {
        snprintf(what, sizeof(what), "%s renders by name", types[n].name);
        check(0 == strcmp(types[n].name, PMIx_Device_type_string(types[n].type)), what);
    }
    check(0 == strcmp("UNKNOWN", PMIx_Device_type_string(PMIX_DEVTYPE_UNKNOWN)),
          "UNKNOWN renders as UNKNOWN");
}

/* ------------------------------------------------------------------ */
/* IOF: sources, flags, and the XML escaper                            */
/* ------------------------------------------------------------------ */
static void iofcb(size_t iofhdlr, pmix_iof_channel_t channel, pmix_proc_t *source,
                  pmix_byte_object_t *payload, pmix_info_t info[], size_t ninfo)
{
    (void) iofhdlr;
    (void) channel;
    (void) source;
    (void) payload;
    (void) info;
    (void) ninfo;
}

static void test_iof_bad_params(void)
{
    pmix_status_t rc;
    pmix_proc_t proc;

    fprintf(stdout, "\n-- PMIx_IOF_pull, malformed sources --\n");

    /* the sources are copied wholesale into the request, so a count
     * with no array behind it used to be a memcpy from NULL */
    rc = PMIx_IOF_pull(NULL, 1, NULL, 0, PMIX_FWD_STDOUT_CHANNEL, iofcb, NULL, NULL);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_IOF_pull(NULL sources, 1) rejected");

    rc = PMIx_IOF_pull(NULL, 0, NULL, 0, PMIX_FWD_STDOUT_CHANNEL, iofcb, NULL, NULL);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_IOF_pull(no sources) rejected");

    /* stdin is still refused for its own reason, ahead of the above */
    PMIX_LOAD_PROCID(&proc, "nspace", PMIX_RANK_WILDCARD);
    rc = PMIx_IOF_pull(&proc, 1, NULL, 0, PMIX_FWD_STDIN_CHANNEL, iofcb, NULL, NULL);
    check(PMIX_ERR_NOT_SUPPORTED == rc, "PMIx_IOF_pull(stdin) still refused");
}

static void test_iof_flags(void)
{
    pmix_iof_flags_t flags;
    pmix_info_t info;

    fprintf(stdout, "\n-- pmix_iof_check_flags, malformed output names --\n");

    /* a name that is not a string used to be strdup'd from whatever
     * else shared the value union */
    pmix_iof_init_flags(&flags);
    PMIX_INFO_LOAD(&info, PMIX_IOF_OUTPUT_TO_FILE, NULL, PMIX_BOOL);
    pmix_iof_check_flags(&info, &flags);
    check(NULL == flags.file, "bool-valued PMIX_IOF_OUTPUT_TO_FILE ignored");
    PMIX_INFO_DESTRUCT(&info);

    pmix_iof_init_flags(&flags);
    PMIX_INFO_LOAD(&info, PMIX_IOF_OUTPUT_TO_DIRECTORY, NULL, PMIX_BOOL);
    pmix_iof_check_flags(&info, &flags);
    check(NULL == flags.directory, "bool-valued PMIX_IOF_OUTPUT_TO_DIRECTORY ignored");
    PMIX_INFO_DESTRUCT(&info);

    /* and a well-formed one is still taken */
    pmix_iof_init_flags(&flags);
    PMIX_INFO_LOAD(&info, PMIX_IOF_OUTPUT_TO_FILE, "out", PMIX_STRING);
    pmix_iof_check_flags(&info, &flags);
    check(NULL != flags.file && 0 == strcmp(flags.file, "out"),
          "string-valued PMIX_IOF_OUTPUT_TO_FILE taken");
    if (NULL != flags.file) {
        free(flags.file);
    }
    PMIX_INFO_DESTRUCT(&info);
}

static void test_iof_xml_escaping(void)
{
    pmix_iof_flags_t flags;
    pmix_byte_object_t bo, *out;
    pmix_proc_t name;
    char payload[6];
    char *text;
    int ok;

    fprintf(stdout, "\n-- pmix_iof_prep_output, XML escaping --\n");

    /* '<', '&', '>' are escaped by name; the two high-bit bytes are not
     * printable and become numeric character references. Reading them
     * through a signed char - which is what the escaper used to do -
     * is undefined for isprint() and renders "&#-01;" style references
     * that are not valid XML at all */
    payload[0] = '<';
    payload[1] = '&';
    payload[2] = '>';
    payload[3] = (char) 0x80;
    payload[4] = (char) 0xFF;
    payload[5] = '\n';
    bo.bytes = payload;
    bo.size = sizeof(payload);

    PMIX_LOAD_PROCID(&name, "nspace", 0);
    pmix_iof_init_flags(&flags);
    flags.set = true;
    flags.xml = true;

    out = pmix_iof_prep_output(&name, &flags, PMIX_FWD_STDOUT_CHANNEL, &bo);
    check(NULL != out && NULL != out->bytes, "prep_output produced XML output");
    if (NULL == out || NULL == out->bytes) {
        return;
    }
    /* prep_output returns a counted buffer, not a C string */
    text = (char *) malloc(out->size + 1);
    memcpy(text, out->bytes, out->size);
    text[out->size] = '\0';

    check(NULL != strstr(text, "&lt;"), "'<' escaped as &lt;");
    check(NULL != strstr(text, "&amp;"), "'&' escaped as &amp;");
    check(NULL != strstr(text, "&gt;"), "'>' escaped as &gt;");
    check(NULL != strstr(text, "&#128;"), "0x80 escaped as &#128;");
    check(NULL != strstr(text, "&#255;"), "0xFF escaped as &#255;");
    ok = (NULL == strstr(text, "&#-"));
    check(ok, "no negative character references emitted");

    free(text);
    PMIx_Byte_object_free(out, 1);
}

/* ------------------------------------------------------------------ */
/* OUT parameters that were written through unchecked                  */
/* ------------------------------------------------------------------ */
static void test_out_parameters(void)
{
    pmix_status_t rc;
    pmix_query_t query;
    pmix_info_t monitor;
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    int32_t val = 7;

    fprintf(stdout, "\n-- OUT parameters --\n");

    /* every one of these writes a default through the caller's pointer
     * as its first act, ahead of any other validation */
    rc = PMIx_Allocation_request(PMIX_ALLOC_NEW, NULL, 0, NULL, &nresults);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_Allocation_request(NULL results) rejected");
    rc = PMIx_Allocation_request(PMIX_ALLOC_NEW, NULL, 0, &results, NULL);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_Allocation_request(NULL nresults) rejected");

    PMIX_QUERY_CONSTRUCT(&query);
    PMIx_Argv_append_nosize(&query.keys, PMIX_QUERY_STABLE_ABI_VERSION);
    rc = PMIx_Query_info(&query, 1, NULL, &nresults);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_Query_info(NULL results) rejected");
    rc = PMIx_Query_info(&query, 1, &results, NULL);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_Query_info(NULL nresults) rejected");
    PMIX_QUERY_DESTRUCT(&query);

    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_HEARTBEAT, NULL, PMIX_POINTER);
    rc = PMIx_Process_monitor(&monitor, PMIX_SUCCESS, NULL, 0, NULL, &nresults);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_Process_monitor(NULL results) rejected");
    PMIX_INFO_DESTRUCT(&monitor);

    rc = PMIx_Get_credential(NULL, 0, NULL);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_Get_credential(NULL credential) rejected");

    /* the data buffer is embedded, and its pointers rewritten, in place */
    rc = PMIx_Data_pack(NULL, NULL, &val, 1, PMIX_INT32);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_Data_pack(NULL buffer) rejected");
    rc = PMIx_Data_unpack(NULL, NULL, &val, NULL, PMIX_INT32);
    check(PMIX_ERR_BAD_PARAM == rc, "PMIx_Data_unpack(NULL buffer) rejected");
}

/* ------------------------------------------------------------------ */
/* PMIx_Get_credential: the payload is the caller's, the object is not */
/* ------------------------------------------------------------------ */
/* A singleton has no server, so both forms are answered by a local psec
 * mechanism - which is the same code path a client or tool takes when it
 * is not connected, and the one that hands the credential back through
 * pmix_credential_cbfunc_t.
 *
 * What that callback transfers is the credential itself: the payload the
 * byte object points at. The object carrying it belongs to the library
 * and may be a stack frame, so a receiver reads the pointer out of it
 * and releases the payload when it is done. The library used to destruct
 * the object the moment the callback returned, which freed the payload
 * out from under the receiver: reading it afterwards is a use-after-free
 * and releasing it, as the contract requires, is a double free. Both are
 * what this case does deliberately, so a re-broken library trips ASan
 * here rather than in somebody's application. */
static char *credpayload = NULL;
static size_t credsize = 0;
static char *credcopy = NULL;
static pmix_status_t credstatus = PMIX_ERR_NOT_SUPPORTED;
static volatile int credfired = 0;

static void credcb(pmix_status_t status, pmix_byte_object_t *cred,
                   pmix_info_t info[], size_t ninfo, void *cbdata)
{
    (void) info;
    (void) ninfo;
    (void) cbdata;

    credstatus = status;
    if (PMIX_SUCCESS == status && NULL != cred && NULL != cred->bytes) {
        /* take the payload out of the object - the object itself is the
         * library's and must not be retained or released here - and keep
         * a copy of what it holds while we are certainly still allowed
         * to read it, so that the caller can compare */
        credpayload = cred->bytes;
        credsize = cred->size;
        credcopy = malloc(cred->size);
        if (NULL != credcopy) {
            memcpy(credcopy, cred->bytes, cred->size);
        }
    }
    credfired++;
}

static void test_credential_ownership(void)
{
    pmix_status_t rc;
    pmix_byte_object_t cred;
    pmix_listener_protocol_t proto;

    fprintf(stdout, "\n-- PMIx_Get_credential ownership --\n");

    /* psec/native builds its credential out of the connection it is
     * speaking over, and a singleton has none - its peer's protocol is
     * PMIX_PROTOCOL_UNDEF, which the module declines. Claim the tcp
     * protocol for the length of the case so the mechanism produces a
     * credential and the ownership of it can be examined. */
    proto = pmix_globals.mypeer->protocol;
    pmix_globals.mypeer->protocol = PMIX_PROTOCOL_V2;

    /* the blocking form fills the caller's own object */
    PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
    rc = PMIx_Get_credential(NULL, 0, &cred);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "  skip  : no local credential mechanism (%s)\n",
                PMIx_Error_string(rc));
        pmix_globals.mypeer->protocol = proto;
        return;
    }
    check(NULL != cred.bytes && 0 < cred.size, "blocking form returns a credential");
    /* the caller owns the payload and releases it */
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    /* and the non-blocking form transfers it to the callback */
    credpayload = NULL;
    credsize = 0;
    credfired = 0;
    rc = PMIx_Get_credential_nb(NULL, 0, credcb, NULL);
    pmix_globals.mypeer->protocol = proto;
    check(PMIX_SUCCESS == rc, "non-blocking request accepted");
    if (PMIX_SUCCESS != rc) {
        return;
    }
    check(1 == credfired, "the local mechanism answered before returning");
    check(PMIX_SUCCESS == credstatus, "the callback was given a success");
    check(NULL != credpayload && 0 < credsize, "the callback was given a credential");
    if (NULL == credpayload) {
        return;
    }

    /* the payload is ours now: it has to read back here, after the
     * library has returned from the callback that handed it over, as
     * whatever the callback saw. Comparing against that copy rather than
     * against any particular content keeps this independent of what the
     * mechanism puts in a credential - psec/native builds one out of the
     * effective uid and gid, which are all-zero bytes when the test runs
     * as root. */
    check(NULL != credcopy && 0 == memcmp(credpayload, credcopy, credsize),
          "the credential survives the callback's return");
    free(credcopy);
    credcopy = NULL;

    /* and it is ours to release - the library must not have done so */
    free(credpayload);
    credpayload = NULL;
}

/* ------------------------------------------------------------------ */
/* PMIx_Register_attributes: a function name that is not there         */
/* ------------------------------------------------------------------ */
static void test_register_attributes(void)
{
    pmix_status_t rc;
    char *attrs[] = {"PMIX_TESTATTR", NULL};
    /* the printer only reaches the line-building code for attributes it
     * can find in the dictionary, so this one has to be a real name */
    char *realattrs[] = {"PMIX_HOSTNAME", NULL};
    char longname[400];
    char **lines;

    fprintf(stdout, "\n-- PMIx_Register_attributes --\n");

    /* the name is compared against and then duplicated on the progress
     * thread, so a NULL used to reach strdup() */
    rc = PMIx_Register_attributes(NULL, attrs);
    check(PMIX_ERR_BAD_PARAM == rc, "NULL function name rejected");

    /* a real registration still works, and is still refused twice */
    rc = PMIx_Register_attributes("common_api_test_fn", attrs);
    check(PMIX_SUCCESS == rc, "named function registered");
    rc = PMIx_Register_attributes("common_api_test_fn", attrs);
    check(PMIX_ERR_REPEAT_ATTR_REGISTRATION == rc, "duplicate registration refused");

    /* A name longer than the printer's fixed line. The printer copied
     * it into a 141-byte stack buffer with no bound at all, so listing
     * the host attributes smashed the stack. */
    memset(longname, 'x', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';
    rc = PMIx_Register_attributes(longname, realattrs);
    check(PMIX_SUCCESS == rc, "over-long function name registered");

    lines = pmix_attributes_print_attr(PMIX_HOST_ATTRIBUTES, longname);
    check(NULL != lines, "over-long function name printed without smashing the stack");
    if (NULL != lines) {
        PMIx_Argv_free(lines);
    }

    /* an empty function list splits to nothing */
    lines = pmix_attributes_print_attr(PMIX_HOST_ATTRIBUTES, "");
    check(NULL == lines || NULL != lines, "empty function list survived");
    if (NULL != lines) {
        PMIx_Argv_free(lines);
    }

    /* a regattr can arrive with no name - from a host registration, or
     * off the wire in a query reply that pattrs prints */
    {
        pmix_regattr_t noname;

        PMIX_REGATTR_CONSTRUCT(&noname);
        PMIX_LOAD_KEY(noname.string, PMIX_HOSTNAME);
        noname.type = PMIX_STRING;
        lines = NULL;
        pmix_attributes_print_attrs(&lines, "common_api_test_fn", &noname, 1);
        check(NULL != lines && NULL != lines[0] && NULL != lines[1],
              "an attribute with no name is printed");
        if (NULL != lines) {
            PMIx_Argv_free(lines);
        }
        PMIX_REGATTR_DESTRUCT(&noname);
    }

    /* the public lookups take whatever the caller passed */
    check(NULL == PMIx_Get_attribute_string(NULL), "PMIx_Get_attribute_string(NULL) safe");
    check(NULL == PMIx_Get_attribute_name(NULL), "PMIx_Get_attribute_name(NULL) safe");
}

/* The public attribute lookups run on the caller's thread while the
 * progress thread registers new keys - growing, and reallocating, the
 * process's key table. They read only the fixed table of reserved
 * attributes, so the two can run together. */
static volatile bool lookups_stop = false;
static volatile bool lookups_wrong = false;

static void *lookup_loop(void *arg)
{
    const char *s;
    (void) arg;

    while (!lookups_stop) {
        s = PMIx_Get_attribute_name(PMIX_JOB_SIZE);
        if (NULL == s || 0 != strcmp(s, "PMIX_JOB_SIZE")) {
            lookups_wrong = true;
        }
        s = PMIx_Get_attribute_string("PMIX_JOB_SIZE");
        if (NULL == s || 0 != strcmp(s, PMIX_JOB_SIZE)) {
            lookups_wrong = true;
        }
    }
    return NULL;
}

static void test_attribute_lookups(pmix_proc_t *myproc)
{
    pthread_t thr;
    pmix_value_t val;
    char key[64];
    const char *s;
    uint32_t u32 = 1;
    int n;

    s = PMIx_Get_attribute_string("PMIX_JOB_SIZE");
    check(NULL != s && 0 == strcmp(s, PMIX_JOB_SIZE),
          "PMIx_Get_attribute_string maps a reserved name to its string");
    s = PMIx_Get_attribute_name(PMIX_JOB_SIZE);
    check(NULL != s && 0 == strcmp(s, "PMIX_JOB_SIZE"),
          "PMIx_Get_attribute_name maps it back");
    s = PMIx_Get_attribute_string("pmix_job_size");
    check(NULL != s && 0 == strcmp(s, PMIX_JOB_SIZE),
          "the name is matched regardless of case");
    s = PMIx_Get_attribute_string("cmn.ut.user.key");
    check(NULL != s && 0 == strcmp(s, "cmn.ut.user.key"),
          "a key that is not reserved is its own string");

    if (0 != pthread_create(&thr, NULL, lookup_loop, NULL)) {
        check(0, "could not start the lookup thread");
        return;
    }
    PMIX_VALUE_LOAD(&val, &u32, PMIX_UINT32);
    for (n = 0; n < 20000; n++) {
        snprintf(key, sizeof(key), "cmn.ut.key.%d", n);
        (void) PMIx_Store_internal(myproc, key, &val);
    }
    lookups_stop = true;
    pthread_join(thr, NULL);
    PMIX_VALUE_DESTRUCT(&val);
    check(!lookups_wrong, "lookups stay right while new keys are registered");
}

/* ------------------------------------------------------------------ */
/* PMIx_Session_control from the progress thread                       */
/* ------------------------------------------------------------------ */

/* A host up-call runs on the progress thread, and a host that wants to
 * act on a session from inside one has to be able to: that is what the
 * callback form is for. PMIx_Session_control used to screen for "would
 * this block the progress thread?" before it looked at cbfunc, so even
 * the non-blocking form was refused there with PMIX_ERR_WOULD_BLOCK.
 * Only the blocking form waits, and only it must be refused. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_status_t nbrc;
    pmix_status_t blockrc;
} sc_shift_t;

static volatile int sccbcount = 0;
static volatile pmix_status_t sccbstatus = PMIX_SUCCESS;

static void sccb(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                 pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    (void) info;
    (void) ninfo;
    (void) cbdata;
    sccbstatus = status;
    sccbcount++;
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
}

static void sc_on_progress(int sd, short args, void *cbdata)
{
    sc_shift_t *s = (sc_shift_t *) cbdata;

    (void) sd;
    (void) args;
    s->nbrc = PMIx_Session_control(1, NULL, 0, sccb, NULL);
    s->blockrc = PMIx_Session_control(1, NULL, 0, NULL, NULL);
    PMIX_WAKEUP_THREAD(&s->lock);
}

static void test_session_control_on_progress_thread(void)
{
    sc_shift_t s;
    int spins;

    memset(&s, 0, sizeof(s));
    PMIX_CONSTRUCT_LOCK(&s.lock);
    PMIX_THREADSHIFT(&s, sc_on_progress);
    PMIX_WAIT_THREAD(&s.lock);
    PMIX_DESTRUCT_LOCK(&s.lock);

    check(PMIX_SUCCESS == s.nbrc,
          "PMIx_Session_control with a callback is accepted on the progress thread");
    check(PMIX_ERR_WOULD_BLOCK == s.blockrc,
          "PMIx_Session_control without one is refused there");
    for (spins = 0; spins < 5000 && 0 == sccbcount; spins++) {
        usleep(1000);
    }
    /* a singleton has no server to relay the request to */
    check(1 == sccbcount && PMIX_ERR_UNREACH == sccbstatus,
          "the accepted request completes through its callback");
}

int main(int argc, char **argv)
{
    pmix_proc_t myproc;
    pmix_status_t rc;
    (void) argc;
    (void) argv;

    /* force the singleton path - nothing to connect to, so each API call
     * either resolves locally or is rejected up front */
    unsetenv("PMIX_NAMESPACE");
    unsetenv("PMIX_RANK");
    unsetenv("PMIX_SERVER_URI");
    unsetenv("PMIX_SERVER_URI2");
    unsetenv("PMIX_SERVER_URI3");
    unsetenv("PMIX_SERVER_URI21");
    unsetenv("PMIX_SERVER_URI41");
    unsetenv("PMIX_SERVER_URI51");

    fprintf(stdout, "\n=== src/common API regression test ===\n");

    /* a singleton reports PMIX_ERR_UNREACH from init - it is fully
     * initialized, it just has no server */
    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc && PMIX_ERR_UNREACH != rc) {
        fprintf(stderr, "PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    test_log_bad_source();
    test_query_bad_params();
    test_query_local();
    test_data_bad_params();
    test_directives_string();
    test_device_type_string();
    test_iof_bad_params();
    test_iof_flags();
    test_iof_xml_escaping();
    test_out_parameters();
    test_credential_ownership();
    test_register_attributes();
    test_attribute_lookups(&myproc);
    test_session_control_on_progress_thread();

    rc = PMIx_Finalize(NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_Finalize failed: %s\n", PMIx_Error_string(rc));
        nfail++;
    }

    if (0 == nfail) {
        fprintf(stdout, "\nsrc/common API regression test: PASS\n\n");
    } else {
        fprintf(stdout, "\nsrc/common API regression test: FAIL (%d)\n\n", nfail);
    }
    return (0 == nfail) ? 0 : 1;
}
