/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for the PTL's address and version parsers.
 *
 * Everything tested here consumes a string that PMIx did not
 * necessarily write. A server URI reaches us from a rendezvous file
 * dropped by some other process, from a PMIX_SERVER_URI environment
 * variable, or from an info key handed in by the caller; a version
 * string is read straight off the wire during the connection handshake.
 * None of those sources is trustworthy, and each of these functions used
 * to index past the end of a string that was shorter than it assumed.
 *
 * The parsers are also a wire-format contract in their own right: the
 * "<nspace>.<rank>;tcp4://<addr>:<port>" shape has to keep round-tripping
 * against what pmix_ptl_base_setup_listener publishes, and against the
 * files older releases wrote, or a tool cannot find its server.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/mca/ptl/tcp/ptl_tcp.h"

#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>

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

/* ---- pmix_ptl_base_parse_uri ------------------------------------- */

static void test_parse_uri(void)
{
    pmix_status_t rc;
    char *nspace = NULL, *suri = NULL;
    pmix_rank_t rank = PMIX_RANK_UNDEF;

    /* the ordinary case a listener publishes */
    rc = pmix_ptl_base_parse_uri("myns.3;tcp4://127.0.0.1:41234", &nspace, &rank, &suri);
    report("parse_uri: well-formed URI accepted", PMIX_SUCCESS == rc, PMIx_Error_string(rc));
    if (PMIX_SUCCESS == rc) {
        report("parse_uri: nspace extracted", NULL != nspace && 0 == strcmp(nspace, "myns"),
               (NULL == nspace) ? "NULL" : nspace);
        report("parse_uri: rank extracted", 3 == rank, "wrong rank");
        report("parse_uri: address extracted",
               NULL != suri && 0 == strcmp(suri, "tcp4://127.0.0.1:41234"),
               (NULL == suri) ? "NULL" : suri);
        free(nspace);
        free(suri);
        nspace = NULL;
        suri = NULL;
    }

    /* an nspace may itself contain dots - the rank separator is the LAST
     * one, which is why the parser searches from the back. A launcher
     * naming its namespace after a hostname produces exactly this */
    rc = pmix_ptl_base_parse_uri("prterun.node1.example.com.0;tcp4://10.0.0.5:1", &nspace, &rank,
                                 &suri);
    report("parse_uri: dotted nspace accepted", PMIX_SUCCESS == rc, PMIx_Error_string(rc));
    if (PMIX_SUCCESS == rc) {
        report("parse_uri: dotted nspace kept whole",
               NULL != nspace && 0 == strcmp(nspace, "prterun.node1.example.com"),
               (NULL == nspace) ? "NULL" : nspace);
        report("parse_uri: rank after dotted nspace", 0 == rank, "wrong rank");
        free(nspace);
        free(suri);
        nspace = NULL;
        suri = NULL;
    }

    /* the caller may not want the address back at all */
    rc = pmix_ptl_base_parse_uri("myns.1;tcp4://127.0.0.1:2", &nspace, &rank, NULL);
    report("parse_uri: optional address argument", PMIX_SUCCESS == rc, PMIx_Error_string(rc));
    if (PMIX_SUCCESS == rc) {
        free(nspace);
        nspace = NULL;
    }

    /* malformed inputs must be rejected, not parsed into garbage */
    rc = pmix_ptl_base_parse_uri("myns.3", &nspace, &rank, &suri);
    report("parse_uri: missing ';' rejected", PMIX_SUCCESS != rc, "accepted");

    rc = pmix_ptl_base_parse_uri("myns;tcp4://127.0.0.1:1", &nspace, &rank, &suri);
    report("parse_uri: missing rank separator rejected", PMIX_SUCCESS != rc, "accepted");

    rc = pmix_ptl_base_parse_uri("a.1;b;c", &nspace, &rank, &suri);
    report("parse_uri: extra ';' rejected", PMIX_SUCCESS != rc, "accepted");

    rc = pmix_ptl_base_parse_uri("", &nspace, &rank, &suri);
    report("parse_uri: empty string rejected", PMIX_SUCCESS != rc, "accepted");
}

#if PMIX_ENABLE_LEGACY_SUPPORT
/* ---- pmix_ptl_base_setup_connection ------------------------------ */

static void test_setup_connection(void)
{
    pmix_status_t rc;
    struct sockaddr_storage ss;
    struct sockaddr_in *in;
    size_t len = 0;

    rc = pmix_ptl_base_setup_connection("tcp4://127.0.0.1:41234", &ss, &len);
    report("setup_connection: IPv4 URI accepted", PMIX_SUCCESS == rc, PMIx_Error_string(rc));
    if (PMIX_SUCCESS == rc) {
        in = (struct sockaddr_in *) &ss;
        report("setup_connection: family is AF_INET", AF_INET == in->sin_family, "wrong family");
        report("setup_connection: port converted to network order", 41234 == ntohs(in->sin_port),
               "wrong port");
        report("setup_connection: address length reported",
               sizeof(struct sockaddr_in) == len, "wrong length");
    }

    /* An address that inet_addr cannot convert has to be refused: it
     * returns INADDR_NONE, which is also the encoding of 255.255.255.255,
     * so a caller that ignored the status would connect to the broadcast
     * address */
    rc = pmix_ptl_base_setup_connection("tcp4://not-an-address:1234", &ss, &len);
    report("setup_connection: unconvertible address rejected", PMIX_SUCCESS != rc, "accepted");

    rc = pmix_ptl_base_setup_connection("tcp4://127.0.0.1", &ss, &len);
    report("setup_connection: missing port rejected", PMIX_SUCCESS != rc, "accepted");

    /* Everything below is a string shorter than, or not carrying, the
     * seven-character scheme prefix the parser indexes past. Each of
     * these used to be read from beyond its own end */
    rc = pmix_ptl_base_setup_connection("", &ss, &len);
    report("setup_connection: empty URI rejected", PMIX_SUCCESS != rc, "accepted");

    rc = pmix_ptl_base_setup_connection("tcp4", &ss, &len);
    report("setup_connection: bare scheme rejected", PMIX_SUCCESS != rc, "accepted");

    rc = pmix_ptl_base_setup_connection("tcp4://", &ss, &len);
    report("setup_connection: scheme with no address rejected", PMIX_SUCCESS != rc, "accepted");

    /* Check the specific status here, not merely "not success". A URI
     * carrying some other scheme used to fall into the IPv6 branch,
     * which is a catch-all, and be rejected further down for the
     * unrelated reason that it had no ':' left in it. Requiring
     * NOT_SUPPORTED pins that we recognized the scheme as wrong rather
     * than tripping over the address we tried to read out of it */
    rc = pmix_ptl_base_setup_connection("ipc://tmp/pmix.sock", &ss, &len);
    report("setup_connection: unknown scheme rejected as unsupported",
           PMIX_ERR_NOT_SUPPORTED == rc, PMIx_Error_string(rc));
    /* usock takes an absolute path that fits in a socket address */
    rc = pmix_ptl_base_setup_connection("usock:///tmp/pmix-x/pmix-1", &ss, &len);
    report("setup_connection: a usock URI names an AF_UNIX address",
           PMIX_SUCCESS == rc && AF_UNIX == ss.ss_family &&
               0 == strcmp(((struct sockaddr_un *) &ss)->sun_path, "/tmp/pmix-x/pmix-1"),
           PMIx_Error_string(rc));
    rc = pmix_ptl_base_setup_connection("usock://tmp/pmix.sock", &ss, &len);
    report("setup_connection: a usock URI with a relative path is refused",
           PMIX_ERR_BAD_PARAM == rc, PMIx_Error_string(rc));
    {
        char longuri[300];
        memset(longuri, 'x', sizeof(longuri));
        memcpy(longuri, "usock:///", 9);
        longuri[sizeof(longuri) - 1] = '\0';
        rc = pmix_ptl_base_setup_connection(longuri, &ss, &len);
        report("setup_connection: a usock path too long for a socket is refused",
               PMIX_ERR_BAD_PARAM == rc, PMIx_Error_string(rc));
    }
    /* a transport takes only its own scheme - "tcp4" and "tcp4:/" are not
     * tcp's, and are left to the next transport rather than refused by
     * this one; "tcp4://" is tcp's, with no address */
    rc = pmix_ptl_base_setup_connection("tcp4", &ss, &len);
    report("setup_connection: a bare tcp4 is no transport's",
           PMIX_ERR_NOT_SUPPORTED == rc, PMIx_Error_string(rc));
    rc = pmix_ptl_base_setup_connection("tcp4:/127.0.0.1:41234", &ss, &len);
    report("setup_connection: a scheme without its // is no transport's",
           PMIX_ERR_NOT_SUPPORTED == rc, PMIx_Error_string(rc));
    rc = pmix_ptl_base_setup_connection("fd://3", &ss, &len);
    report("setup_connection: a short URI of another scheme is no transport's",
           PMIX_ERR_NOT_SUPPORTED == rc, PMIx_Error_string(rc));
    rc = pmix_ptl_base_setup_connection("tcp4://", &ss, &len);
    report("setup_connection: tcp's scheme with no address is refused by tcp",
           PMIX_ERR_BAD_PARAM == rc, PMIx_Error_string(rc));

    rc = pmix_ptl_base_setup_connection(NULL, &ss, &len);
    report("setup_connection: NULL URI rejected", PMIX_SUCCESS != rc, "accepted");

    /* The port has to be the whole field and a port that can be
     * connected to. It was read with atoi(), so an empty or non-numeric
     * field became port 0 and an out-of-range one wrapped - 70000 is
     * 4464 - and the caller connected somewhere it had not asked for */
    rc = pmix_ptl_base_setup_connection("tcp4://127.0.0.1:", &ss, &len);
    report("setup_connection: empty port rejected", PMIX_SUCCESS != rc, "accepted");
    rc = pmix_ptl_base_setup_connection("tcp4://127.0.0.1:http", &ss, &len);
    report("setup_connection: non-numeric port rejected", PMIX_SUCCESS != rc, "accepted");
    rc = pmix_ptl_base_setup_connection("tcp4://127.0.0.1:4242x", &ss, &len);
    report("setup_connection: port with trailing junk rejected", PMIX_SUCCESS != rc,
           "accepted");
    rc = pmix_ptl_base_setup_connection("tcp4://127.0.0.1:70000", &ss, &len);
    report("setup_connection: out-of-range port rejected", PMIX_SUCCESS != rc, "accepted");
    rc = pmix_ptl_base_setup_connection("tcp4://127.0.0.1:0", &ss, &len);
    report("setup_connection: port 0 rejected", PMIX_SUCCESS != rc, "accepted");
}

/* ---- pmix_ptl_base_setup_connection, IPv6 ------------------------ */

static void test_setup_connection_ipv6(void)
{
    pmix_status_t rc;
    struct sockaddr_storage ss;
    struct sockaddr_in6 *in6;
    size_t len = 0;

    /* the form a listener publishes. The IPv6 branch never stepped past
     * the ':' it split the port off at, so it converted an empty string
     * and every IPv6 URI came out as port 0 */
    rc = pmix_ptl_base_setup_connection("tcp6://[::1]:41234", &ss, &len);
    report("setup_connection: IPv6 URI accepted", PMIX_SUCCESS == rc, PMIx_Error_string(rc));
    if (PMIX_SUCCESS == rc) {
        in6 = (struct sockaddr_in6 *) &ss;
        report("setup_connection: family is AF_INET6", AF_INET6 == in6->sin6_family,
               "wrong family");
        report("setup_connection: IPv6 port converted to network order",
               41234 == ntohs(in6->sin6_port), "wrong port");
        report("setup_connection: IPv6 address length reported",
               sizeof(struct sockaddr_in6) == len, "wrong length");
    }

    /* ...and the form the listener actually writes, which does not
     * bracket the address - the port is whatever follows the last ':' */
    rc = pmix_ptl_base_setup_connection("tcp6://::1:41235", &ss, &len);
    report("setup_connection: unbracketed IPv6 URI accepted", PMIX_SUCCESS == rc,
           PMIx_Error_string(rc));
    if (PMIX_SUCCESS == rc) {
        in6 = (struct sockaddr_in6 *) &ss;
        report("setup_connection: unbracketed IPv6 port converted",
               41235 == ntohs(in6->sin6_port), "wrong port");
    }

    /* nothing before the port separator. The parser looked at the last
     * character of the (empty) address to strip a ']', which is the byte
     * before its own allocation - and wrote a NUL there when it matched.
     * On an unfixed library this passes unless run under a memory
     * checker; it is here so the refusal stays */
    rc = pmix_ptl_base_setup_connection("tcp6://:1", &ss, &len);
    report("setup_connection: IPv6 URI with no address rejected", PMIX_SUCCESS != rc,
           "accepted");
    rc = pmix_ptl_base_setup_connection("tcp6://[::1]:", &ss, &len);
    report("setup_connection: IPv6 empty port rejected", PMIX_SUCCESS != rc, "accepted");
}

/* ---- pmix_ptl_tcp_split_and_resolve ----------------------------- */

static void test_split_and_resolve(void)
{
    char **ifs;
    pmix_status_t rc;

    /* PMIx_Argv_split() answers NULL, not an empty array, for a string
     * with no tokens in it - which the loop then indexed. An if_include
     * of "," took a server down in PMIx_server_init */
    rc = pmix_ptl_tcp_split_and_resolve(",", "include", &ifs);
    report("split_and_resolve: a list of nothing resolves to nothing",
           PMIX_SUCCESS == rc && NULL == ifs, "returned a list or an error");
    PMIx_Argv_free(ifs);
    rc = pmix_ptl_tcp_split_and_resolve("", "include", &ifs);
    report("split_and_resolve: an empty string resolves to nothing",
           PMIX_SUCCESS == rc && NULL == ifs, "returned a list or an error");
    PMIx_Argv_free(ifs);

    rc = pmix_ptl_tcp_split_and_resolve("foo0,,bar1", "include", &ifs);
    report("split_and_resolve: named interfaces kept",
           PMIX_SUCCESS == rc && 2 == PMIx_Argv_count(ifs) && 0 == strcmp(ifs[0], "foo0") &&
               0 == strcmp(ifs[1], "bar1"),
           "wrong list");
    PMIx_Argv_free(ifs);

    /* An entry that is neither a name nor a subnet refuses the list - it
     * used to be dropped, and a list of nothing else read as no list, so
     * the listener opened on a public interface it was told to avoid */
    rc = pmix_ptl_tcp_split_and_resolve("192.168.77.5", "include", &ifs);
    report("split_and_resolve: an address with no prefix refuses the list",
           PMIX_ERR_BAD_PARAM == rc && NULL == ifs, PMIx_Error_string(rc));
    PMIx_Argv_free(ifs);
    rc = pmix_ptl_tcp_split_and_resolve("10.0.0.0/8,300.1.2.3/8", "exclude", &ifs);
    report("split_and_resolve: an unconvertible subnet refuses an exclude list",
           PMIX_ERR_BAD_PARAM == rc && NULL == ifs, PMIx_Error_string(rc));
    PMIx_Argv_free(ifs);

    /* A subnet no interface is on is passed over - but an include list of
     * nothing else names no interface here at all */
    rc = pmix_ptl_tcp_split_and_resolve("203.0.113.0/24", "include", &ifs);
    report("split_and_resolve: an include list matching nothing here is refused",
           PMIX_ERR_NOT_FOUND == rc && NULL == ifs, PMIx_Error_string(rc));
    PMIx_Argv_free(ifs);
    rc = pmix_ptl_tcp_split_and_resolve("203.0.113.0/24", "exclude", &ifs);
    report("split_and_resolve: an exclude list matching nothing here excludes nothing",
           PMIX_SUCCESS == rc && NULL == ifs, PMIx_Error_string(rc));
    PMIx_Argv_free(ifs);
    rc = pmix_ptl_tcp_split_and_resolve("203.0.113.0/24,lo0", "include", &ifs);
    report("split_and_resolve: an include list keeps what it names past a subnet not here",
           PMIX_SUCCESS == rc && 1 == PMIx_Argv_count(ifs) && 0 == strcmp(ifs[0], "lo0"),
           PMIx_Error_string(rc));
    PMIx_Argv_free(ifs);
}

#else
/* ---- no tcp transport -------------------------------------------- */

/* A PMIx built without support for earlier releases has no transport for
 * a TCP URI: none takes it */
static void test_no_tcp(void)
{
    struct sockaddr_storage ss;
    size_t len;
    pmix_status_t rc;

    rc = pmix_ptl_base_setup_connection("tcp4://127.0.0.1:1234", &ss, &len);
    report("setup_connection: no transport takes a TCP URI", PMIX_ERR_NOT_SUPPORTED == rc,
           PMIx_Error_string(rc));
}
#endif

/* ---- pmix_ptl_base_parse_version --------------------------------- */

static void check_version(const char *name, const char *vers, pmix_status_t erc, uint8_t emaj,
                          uint8_t emin, uint8_t erel)
{
    uint8_t maj = 99, min = 99, rel = 99;
    pmix_status_t rc;
    char detail[128];

    rc = pmix_ptl_base_parse_version(vers, &maj, &min, &rel);
    snprintf(detail, sizeof(detail), "%s %u.%u.%u", PMIx_Error_string(rc), (unsigned) maj,
             (unsigned) min, (unsigned) rel);
    report(name, erc == rc && emaj == maj && emin == min && erel == rel, detail);
}

/* the same string, the way a client reads its server's version line */
static void check_peer_version(const char *name, const char *vers, uint8_t emaj, uint8_t emin,
                               uint8_t erel)
{
    pmix_peer_t peer;
    char detail[128];

    memset(&peer, 0, sizeof(peer));
    PMIX_SET_PEER_VERSION(&peer, vers, 2, 0);
    snprintf(detail, sizeof(detail), "%u.%u.%u", (unsigned) peer.proc_type.major,
             (unsigned) peer.proc_type.minor, (unsigned) peer.proc_type.release);
    report(name, emaj == peer.proc_type.major && emin == peer.proc_type.minor &&
                     erel == peer.proc_type.release, detail);
}

static void test_parse_version(void)
{
    /* the shape every current peer sends */
    check_version("parse_version: full triplet", "5.1.2", PMIX_SUCCESS, 5, 1, 2);
    /* what a release-candidate string looks like - the text after the
     * last number is not part of the version */
    check_version("parse_version: triplet with suffix", "7.0.0a1", PMIX_SUCCESS, 7, 0, 0);
    /* Short forms. A peer is under no obligation to send all three
     * components, and the parser used to step over a separator that was
     * not there - reading past the end of the string for each one */
    check_version("parse_version: major and minor only", "4.2", PMIX_SUCCESS, 4, 2, 0);
    check_version("parse_version: major only", "6", PMIX_SUCCESS, 6, 0, 0);
    check_version("parse_version: empty string", "", PMIX_ERR_BAD_PARAM, 0, 0, 0);
    check_version("parse_version: NULL string", NULL, PMIX_ERR_BAD_PARAM, 0, 0, 0);
    /* trailing separator with nothing after it */
    check_version("parse_version: trailing separator", "3.", PMIX_SUCCESS, 3, 0, 0);
    check_version("parse_version: two trailing separators", "3.1.", PMIX_SUCCESS, 3, 1, 0);
    /* not a version at all */
    check_version("parse_version: non-numeric", "unknown", PMIX_ERR_BAD_PARAM, 0, 0, 0);

    /* Each component is a number from 0 to 254. A larger one is refused
     * rather than read modulo 256 - "263" is not 7 - and 255, the
     * wildcard, is not a value a version string sets */
    check_version("parse_version: the largest components", "254.254.254", PMIX_SUCCESS, 254, 254,
                  254);
    check_version("parse_version: a major of 263 is refused, not read as 7", "263.0.0",
                  PMIX_ERR_BAD_PARAM, 0, 0, 0);
    check_version("parse_version: a major of 255 is refused", "255.0.0", PMIX_ERR_BAD_PARAM, 0, 0,
                  0);
    check_version("parse_version: a minor of 255 is refused", "7.255.0", PMIX_ERR_BAD_PARAM, 0, 0,
                  0);
    check_version("parse_version: a release of 256 is refused", "7.0.256", PMIX_ERR_BAD_PARAM, 0,
                  0, 0);
    check_version("parse_version: a major past 32 bits is refused", "4294967303.0.0",
                  PMIX_ERR_BAD_PARAM, 0, 0, 0);
    check_version("parse_version: a long run of digits is refused",
                  "18446744073709551623.0.0", PMIX_ERR_BAD_PARAM, 0, 0, 0);
    check_version("parse_version: leading zeros are only digits", "007.000.001", PMIX_SUCCESS, 7,
                  0, 1);
    check_version("parse_version: a sign is not a number", "-1.0.0", PMIX_ERR_BAD_PARAM, 0, 0, 0);
    check_version("parse_version: nor is a leading space", " 7.0.0", PMIX_ERR_BAD_PARAM, 0, 0, 0);
    check_version("parse_version: a minor that is not a number is refused", "7.x.0",
                  PMIX_ERR_BAD_PARAM, 0, 0, 0);

    /* a client reads its server's version line the same way, after a
     * leading 'v': one that is not a version is no release at all */
    check_peer_version("peer version: a version line is read", "v7.0.0a1", 7, 0, 0);
    check_peer_version("peer version: a major of 263 is no release, not 7", "v263.0.0", 0, 0, 0);
    check_peer_version("peer version: 255 is no release, not the wildcard", "v255.255.255", 0, 0,
                       0);
    check_peer_version("peer version: no line at all is the default", NULL, 2, 0, 0);
}

/* ---- pmix_ptl_base_peer_is_earlier ------------------------------- */

static void check_earlier(const char *name, uint8_t pmaj, uint8_t pmin, uint8_t prel, uint8_t maj,
                          uint8_t min, uint8_t rel, bool expected)
{
    pmix_peer_t peer;
    bool answer;

    memset(&peer, 0, sizeof(peer));
    peer.proc_type.major = pmaj;
    peer.proc_type.minor = pmin;
    peer.proc_type.release = prel;

    answer = pmix_ptl_base_peer_is_earlier(&peer, maj, min, rel);
    report(name, expected == answer, expected ? "said not earlier" : "said earlier");
}

/* A PMIX_SERVER_LOCAL_URI value: the URI, the server's uid and gid, and
 * - where the server has one - the user namespace it is in */
static void test_parse_local_uri(void)
{
    const char *base = "srv.0;usock:///tmp/pmix-1/pmix-local";
    const char *bad[] = {":1", ":1.", ":.2", ":x.2", ":1.x", ":1.2.3", ":1.2x", ":-1.2", "x",
                         ":1.2x:3", NULL};
    char value[256], *uri = NULL;
    uid_t uid;
    gid_t gid;
    bool ns = true;
    uint64_t dev = 0, ino = 0;
    pmix_status_t rc;
    int n;

    snprintf(value, sizeof(value), "%s;42:43", base);
    rc = pmix_ptl_base_parse_local_uri(value, &uri, &uid, &gid, &ns, &dev, &ino);
    report("parse_local_uri: a value naming no user namespace is taken",
           PMIX_SUCCESS == rc && NULL != uri && 0 == strcmp(uri, base) && 42 == uid &&
               43 == gid && !ns,
           PMIx_Error_string(rc));
    free(uri);
    uri = NULL;
    snprintf(value, sizeof(value), "%s;42:43:4026531837.18446744073709551615", base);
    rc = pmix_ptl_base_parse_local_uri(value, &uri, &uid, &gid, &ns, &dev, &ino);
    report("parse_local_uri: a value naming the server's user namespace is taken",
           PMIX_SUCCESS == rc && NULL != uri && 0 == strcmp(uri, base) && 42 == uid &&
               43 == gid && ns && 4026531837ULL == dev && UINT64_MAX == ino,
           PMIx_Error_string(rc));
    free(uri);
    uri = NULL;
    /* A later release may add fields after another ':' - after an empty
     * user-namespace field where it has none - and a reader of this one
     * takes the value, reading what it knows */
    {
        static const struct {
            const char *tail;
            bool ns;
        } later[] = {{":4026531837.5:more", true}, {":4026531837.5:", true},
                     {"::more:fields", false}, {":", false}, {"::", false}};

        for (n = 0; n < (int) (sizeof(later) / sizeof(later[0])); n++) {
            snprintf(value, sizeof(value), "%s;42:43%s", base, later[n].tail);
            ns = !later[n].ns;
            rc = pmix_ptl_base_parse_local_uri(value, &uri, &uid, &gid, &ns, &dev, &ino);
            if (PMIX_SUCCESS != rc || NULL == uri || 0 != strcmp(uri, base) || 42 != uid ||
                43 != gid || later[n].ns != ns || (ns && (4026531837ULL != dev || 5 != ino))) {
                report("parse_local_uri: the fields a later release adds are passed over", 0,
                       value);
                free(uri);
                return;
            }
            free(uri);
            uri = NULL;
        }
        report("parse_local_uri: the fields a later release adds are passed over", 1, NULL);
    }
    for (n = 0; NULL != bad[n]; n++) {
        snprintf(value, sizeof(value), "%s;42:43%s", base, bad[n]);
        rc = pmix_ptl_base_parse_local_uri(value, &uri, &uid, &gid, &ns, &dev, &ino);
        if (PMIX_ERR_BAD_PARAM != rc) {
            report("parse_local_uri: a malformed user namespace is refused", 0, value);
            free(uri);
            return;
        }
    }
    report("parse_local_uri: a malformed user namespace is refused", 1, NULL);
    snprintf(value, sizeof(value), "%s;42:43:1.99999999999999999999999", base);
    rc = pmix_ptl_base_parse_local_uri(value, &uri, &uid, &gid, &ns, &dev, &ino);
    report("parse_local_uri: a user namespace past 64 bits is refused",
           PMIX_ERR_BAD_PARAM == rc, PMIx_Error_string(rc));
    {
        const char *badid[] = {"-1:43", "+42:43", " 42:43", "-4294967295:43", ":43", NULL};

        for (n = 0; NULL != badid[n]; n++) {
            snprintf(value, sizeof(value), "%s;%s", base, badid[n]);
            rc = pmix_ptl_base_parse_local_uri(value, &uri, &uid, &gid, &ns, &dev, &ino);
            if (PMIX_ERR_BAD_PARAM != rc) {
                report("parse_local_uri: a uid that is not digits alone is refused", 0, value);
                free(uri);
                return;
            }
        }
        report("parse_local_uri: a uid that is not digits alone is refused", 1, NULL);
    }
}

static void test_peer_is_earlier(void)
{
    /* This is what gates every backward-compatibility branch in the
     * library, so each side of each comparison matters */
    check_earlier("is_earlier: older major", 4, 2, 0, 5, 0, 0, true);
    check_earlier("is_earlier: newer major", 6, 0, 0, 5, 0, 0, false);
    check_earlier("is_earlier: older minor", 5, 0, 0, 5, 1, 0, true);
    check_earlier("is_earlier: newer minor", 5, 2, 0, 5, 1, 0, false);
    check_earlier("is_earlier: older release", 5, 1, 1, 5, 1, 2, true);
    check_earlier("is_earlier: newer release", 5, 1, 3, 5, 1, 2, false);
    check_earlier("is_earlier: identical", 5, 1, 2, 5, 1, 2, false);

    /* A major version of zero means the peer never told us what it is -
     * typically a process that never called PMIx_Init. We must not treat
     * that as "ancient" and start speaking a legacy protocol at it */
    check_earlier("is_earlier: unknown peer is not earlier", 0, 0, 0, 5, 1, 2, false);

    /* A wildcard on our side means "don't check this component" */
    check_earlier("is_earlier: wildcard major ignored", 4, 9, 0, PMIX_MAJOR_WILDCARD, 5, 0, false);
    check_earlier("is_earlier: wildcard release ignored", 5, 1, 9, 5, 1, PMIX_RELEASE_WILDCARD,
                  false);
    /* A wildcard on the peer's side means we do not know its version,
     * so we must assume the conservative answer */
    check_earlier("is_earlier: wildcard peer minor assumed earlier", 5, PMIX_MINOR_WILDCARD, 0, 5, 1,
                  0, true);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    static pmix_server_module_t mymodule = {0};
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    /* A port range the parser cannot read expands to nothing, and the
     * ptl frame indexed element 0 of the result to see whether the user
     * had asked for the wildcard - so "-" (and now any non-numeric
     * value) in this parameter dereferenced a NULL and took the process
     * down inside PMIx_server_init. Setting it here costs nothing: the
     * fallback is the ephemeral port, which is what an unset value asks
     * for anyway. Against an unfixed library this binary dies on a
     * signal before printing a line, rather than failing a case. */
    setenv("PMIX_MCA_ptl_base_ipv4_ports", "-", 1);

    /* the parsers emit verbose output through the ptl framework, so the
     * frameworks have to be open - server_init is the cheapest way to
     * get a fully initialized library */
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    fprintf(stdout, "\n=== ptl address and version parser unit tests ===\n\n");

    test_parse_uri();
#if PMIX_ENABLE_LEGACY_SUPPORT
    /* the tcp transport's parsers - built only to carry peers of earlier
     * releases */
    test_setup_connection();
    test_setup_connection_ipv6();
    test_split_and_resolve();
#else
    test_no_tcp();
#endif
    test_parse_version();
    test_peer_is_earlier();
    test_parse_local_uri();

    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);

    PMIx_server_finalize();

    return (0 == nfail) ? 0 : 1;
}
