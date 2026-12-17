/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for the psec framework's credential contract
 * (src/mca/psec/base/psec_base_fns.c, src/mca/psec/native/psec_native.c,
 * and - wherever libmunge and a live munged are present -
 * src/mca/psec/munge/psec_munge.c).
 *
 * These are checked here:
 *
 * 1. pmix_psec_base_check_directives() - the PMIX_CRED_TYPE screening
 *    every module applies to a caller's directives. This used to be five
 *    hand-copied loops, each of which fed the directive's string straight
 *    to PMIx_Argv_split() and then walked the result without checking it.
 *    PMIx_Argv_split() returns NULL for an empty string, for a string of
 *    nothing but separators, and for NULL - so a caller passing
 *    PMIX_CRED_TYPE="" segfaulted the module. The empty-ish cases below
 *    are the regression test for that; they must *decline* (nobody was
 *    named), not crash and not accept.
 *
 * 2. The *info output array a module fills in on success. The modules
 *    wrote it with PMIX_INFO_LOAD(info[n], ...) where info is the
 *    pmix_info_t** out-parameter. info[0] happens to be the same address
 *    as &(*info)[0], so entry 0 looked fine; info[1] and info[2] are
 *    whatever lies past the caller's pointer variable in its own stack
 *    frame, so validate_cred wrote two pmix_info_t structures through a
 *    garbage pointer and left the array entries it was supposed to fill
 *    zeroed. Checking that the returned array actually carries
 *    PMIX_USERID and PMIX_GRPID is what catches that: a re-broken module
 *    returns three empty entries.
 *
 * 3. The credential round trip itself - create_cred on the connecting
 *    side, validate_cred on the accepting side. This runs twice over
 *    every *active* credential-model module, not over a fixed list, so
 *    that a machine which has MUNGE examines `munge` on the same terms
 *    as `native` without needing a second test. The second pass matters
 *    for a module that caches: MUNGE credentials are single-use, so
 *    munge re-encodes on every call after the first, and that refresh
 *    path is where it used to leave the freed credential pointer
 *    dangling for the next call to free again.
 *
 *    `native` then gets the extra examination its own credential format
 *    calls for: the rejections it owes its caller for a truncated,
 *    empty, or NULL credential, and for a peer whose ptl protocol was
 *    never established (PMIX_PROTOCOL_UNDEF), for which there is
 *    neither a socket to interrogate nor a credential format to trust.
 *
 * 4. That native takes a peer's identity from the kernel, not from the
 *    credential. native looks up the owner of the peer's end of the
 *    connection, so every peer here is given a real loopback TCP
 *    connection. An identity the host registered must match that owner;
 *    one the peer only claimed is replaced by it. A tool's claim of a
 *    group its user does not hold is refused, as is a credential with no
 *    connection behind it.
 *
 * 5. What native does when the kernel cannot name the owner of a TCP
 *    connection from an address of this host - a connection whose far end
 *    has closed: the peer is refused, even by a server that takes legacy
 *    peers.
 *
 * 6. Where the platform has no table of TCP connections
 *    (pmix_util_getid_test_no_tcp_table), a TCP peer is refused - by a
 *    server that takes legacy clients too, even one claiming exactly the
 *    identity recorded for it: a claim names no one.
 *
 * 7. The cache in pmix_psec_base_gid_held(). The test replaces the
 *    lookups and the clock in pmix_psec_base_gid_ops with counting
 *    versions over made-up users and groups, and checks that a uid is
 *    looked up once and every gid claimed for it is then answered from
 *    the cache - held or not - until its PMIX_PSEC_BASE_GID_CACHE_TTL
 *    seconds are up; that another uid is looked up; that a group list
 *    larger than the first buffer is read whole; that with the cache full
 *    the least recently used uid is the one dropped; that a failed lookup
 *    is not kept; and that closing the framework empties it.
 *
 * 8. A process's groups on the local socket, over a real AF_UNIX
 *    connection read with pmix_ptl_base_read_groups(): the kernel's list
 *    is this process's getgroups() and effective gid (on macOS and
 *    FreeBSD, up to 16 of them). A local tool's claim of one of those
 *    groups is used, and a claim of a gid the process does not hold - one
 *    the user database lists for its user where there is one, which that
 *    database would grant - is replaced by the effective gid. A job whose
 *    access list names a supplementary group admits the process with no
 *    groups from the host, and one naming a group it does not hold
 *    refuses it. With no list from the kernel
 *    (pmix_util_getgroups_test_unavailable), the host's groups for the
 *    uid are used, and with none from the host, the effective gid alone.
 *    A TCP connection records no groups: it is judged as before, by its
 *    gid or the host's groups, and its claim by the group database.
 *
 * 9. munge's credential for one server (PMIX_PSEC_SERVER_UID, the
 *    directive ptl gives create_cred when the kernel names the server's
 *    uid): it is restricted to that uid, so a process of that uid accepts
 *    it and one of any other uid answers PMIX_ERR_INVALID_CRED. Without
 *    the directive the credential is unrestricted, as before. Run as
 *    root, forked children of two other uids decode it. SKIPs where
 *    munge is not active.
 *
 * Like the pstat tests, this needs the MCA up but no server:
 * pmix_init_util() establishes the install dirs, the variable system and
 * the component repository, which is all that opening a framework
 * requires. The modules are then driven directly through the
 * pmix_psec_module_t handed back by pmix_psec_base_assign_module(),
 * rather than through the PMIX_PSEC_* macros, which would require a peer
 * carrying a fully-populated namespace compatibility struct.
 */

#include "src/include/pmix_config.h"

#include "pmix_common.h"

#include "src/include/pmix_globals.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/base/pmix_mca_base_var.h"
#include "src/class/pmix_list.h"
#include "src/mca/psec/base/base.h"
#include "src/mca/ptl/base/base.h"
#include "src/mca/ptl/usock/ptl_usock.h"
#include "src/runtime/pmix_init_util.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_getid.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_GRP_H
#    include <grp.h>
#endif
#include <pwd.h>

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        ++npass;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        ++nfail;
    }
}

/* ---------------------------------------------------------------- */
/* PMIX_CRED_TYPE screening                                          */
/* ---------------------------------------------------------------- */

static void check_directives(void)
{
    pmix_info_t dir[2];
    uint32_t u32 = 42;

    /* no directives at all - anyone may serve the request */
    report("no directives accepts",
           pmix_psec_base_check_directives("native", NULL, 0));
    report("zero ndirs accepts",
           pmix_psec_base_check_directives("native", dir, 0));

    /* a directive that is not PMIX_CRED_TYPE is none of our business */
    PMIX_INFO_LOAD(&dir[0], PMIX_USERID, &u32, PMIX_UINT32);
    report("unrelated directive accepts",
           pmix_psec_base_check_directives("native", dir, 1));
    PMIX_INFO_DESTRUCT(&dir[0]);

    /* named outright */
    PMIX_INFO_LOAD(&dir[0], PMIX_CRED_TYPE, "native", PMIX_STRING);
    report("named alone accepts",
           pmix_psec_base_check_directives("native", dir, 1));
    report("named alone declines others",
           !pmix_psec_base_check_directives("munge", dir, 1));
    PMIX_INFO_DESTRUCT(&dir[0]);

    /* named within a list */
    PMIX_INFO_LOAD(&dir[0], PMIX_CRED_TYPE, "munge,native", PMIX_STRING);
    report("named in list accepts",
           pmix_psec_base_check_directives("native", dir, 1));
    report("absent from list declines",
           !pmix_psec_base_check_directives("ssl", dir, 1));
    PMIX_INFO_DESTRUCT(&dir[0]);

    /* a partial name must not match - the comparison is exact */
    PMIX_INFO_LOAD(&dir[0], PMIX_CRED_TYPE, "nativex", PMIX_STRING);
    report("prefix does not match",
           !pmix_psec_base_check_directives("native", dir, 1));
    PMIX_INFO_DESTRUCT(&dir[0]);

    /* every PMIX_CRED_TYPE directive must name us, not just one of them */
    PMIX_INFO_LOAD(&dir[0], PMIX_CRED_TYPE, "native", PMIX_STRING);
    PMIX_INFO_LOAD(&dir[1], PMIX_CRED_TYPE, "munge", PMIX_STRING);
    report("second directive can still decline",
           !pmix_psec_base_check_directives("native", dir, 2));
    PMIX_INFO_DESTRUCT(&dir[0]);
    PMIX_INFO_DESTRUCT(&dir[1]);

    /* the cases that used to dereference NULL: PMIx_Argv_split() hands
     * back NULL for each of these, and the old loops walked it anyway */
    PMIX_INFO_LOAD(&dir[0], PMIX_CRED_TYPE, "", PMIX_STRING);
    report("empty string declines without crashing",
           !pmix_psec_base_check_directives("native", dir, 1));
    PMIX_INFO_DESTRUCT(&dir[0]);

    PMIX_INFO_LOAD(&dir[0], PMIX_CRED_TYPE, ",,,", PMIX_STRING);
    report("separators only decline without crashing",
           !pmix_psec_base_check_directives("native", dir, 1));
    PMIX_INFO_DESTRUCT(&dir[0]);

    /* a PMIX_CRED_TYPE whose value is not a string at all: the union
     * would otherwise be read as a char* and handed to the splitter */
    PMIX_INFO_LOAD(&dir[0], PMIX_CRED_TYPE, &u32, PMIX_UINT32);
    report("non-string value declines without crashing",
           !pmix_psec_base_check_directives("native", dir, 1));
    PMIX_INFO_DESTRUCT(&dir[0]);
}

/* ---------------------------------------------------------------- */
/* credential round trips                                            */
/* ---------------------------------------------------------------- */

/* find the value of a key in a returned info array, or NULL */
static pmix_info_t *find_key(pmix_info_t *info, size_t ninfo, const char *key)
{
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, key)) {
            return &info[n];
        }
    }
    return NULL;
}

/* A connected loopback TCP pair: what a native peer really arrives on.
 * native asks the kernel who owns the far end of peer->sd, so a peer
 * with no connection can no longer be authenticated at all. */
static bool loopback_pair(int *client, int *server)
{
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int lsd;

    *client = *server = -1;
    lsd = socket(AF_INET, SOCK_STREAM, 0);
    if (0 > lsd) {
        return false;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (0 != bind(lsd, (struct sockaddr *) &addr, sizeof(addr)) || 0 != listen(lsd, 1) ||
        0 != getsockname(lsd, (struct sockaddr *) &addr, &alen)) {
        close(lsd);
        return false;
    }
    *client = socket(AF_INET, SOCK_STREAM, 0);
    if (0 > *client || 0 != connect(*client, (struct sockaddr *) &addr, sizeof(addr)) ||
        0 > (*server = accept(lsd, NULL, NULL))) {
        if (0 <= *client) {
            close(*client);
        }
        close(lsd);
        return false;
    }
    close(lsd);
    return true;
}

/* A native credential for the given identity, built by hand the way a
 * native client builds it: the uid and
 * gid, and nothing after them */
static void make_cred(pmix_byte_object_t *cred, uid_t uid, gid_t gid)
{
    cred->size = sizeof(uid_t) + sizeof(gid_t);
    cred->bytes = (char *) malloc(cred->size);
    memcpy(cred->bytes, &uid, sizeof(uid_t));
    memcpy(cred->bytes + sizeof(uid_t), &gid, sizeof(gid_t));
}

/* Whether this platform keeps a table of TCP connections to ask - where
 * it does not, native has no kernel's answer to check a peer against */
static bool have_tcp_table(int sd)
{
    uid_t owner;

    return PMIX_ERR_NOT_SUPPORTED != pmix_util_getid_tcp(sd, &owner);
}

/* Drive one module's create/validate pair twice, whatever module it is.
 *
 * Running this over every *active* module rather than over a fixed list
 * is what gets `munge` covered: it builds only where libmunge is present
 * and de-selects itself where munged is not answering, so on most
 * development machines the actives list is just `native` and this is a
 * second pass over it. In an environment that has MUNGE - the
 * slurmswarm image in the PRRTE tree is one - `munge` is in the list at
 * priority 80 and gets the identical examination for free.
 *
 * Twice, because the second pass is the interesting one for a module
 * that caches: MUNGE credentials are single-use, so munge's create_cred
 * re-encodes on every call after the first, and that refresh path is
 * where it used to leave the cached credential dangling after a failed
 * encode - freed once here, again on the next call, and a third time at
 * finalize.
 */
static void module_round_trip(pmix_psec_module_t *mod, pmix_peer_t *peer, int pass)
{
    pmix_byte_object_t cred;
    pmix_info_t *results = NULL, *ptr;
    size_t nresults = 0;
    pmix_status_t rc;
    char label[256];
    size_t seen_identity = 0;

    snprintf(label, sizeof(label), "%s pass %d: create_cred succeeds", mod->name, pass);
    PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
    rc = mod->create_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report(label, PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        return;
    }

    snprintf(label, sizeof(label), "%s pass %d: create_cred names itself", mod->name, pass);
    ptr = find_key(results, nresults, PMIX_CRED_TYPE);
    report(label,
           NULL != ptr && PMIX_STRING == ptr->value.type && NULL != ptr->value.data.string
               && 0 == strcmp(ptr->value.data.string, mod->name));
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }

    snprintf(label, sizeof(label), "%s pass %d: validate_cred accepts it", mod->name, pass);
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report(label, PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        PMIX_BYTE_OBJECT_DESTRUCT(&cred);
        return;
    }

    snprintf(label, sizeof(label), "%s pass %d: validate_cred names itself", mod->name, pass);
    ptr = find_key(results, nresults, PMIX_CRED_TYPE);
    report(label,
           NULL != ptr && PMIX_STRING == ptr->value.type && NULL != ptr->value.data.string
               && 0 == strcmp(ptr->value.data.string, mod->name));

    /* A module that recovered an identity from the credential has to
     * hand it back. This is the &(*info)[n] regression: written as
     * info[n], entries 1 and 2 go through a garbage pointer and the
     * array the caller sees keeps the zeros PMIX_INFO_CREATE left. */
    seen_identity = nresults;
    if (1 < nresults) {
        snprintf(label, sizeof(label), "%s pass %d: validate_cred returns the uid", mod->name,
                 pass);
        ptr = find_key(results, nresults, PMIX_USERID);
        report(label,
               NULL != ptr && PMIX_UINT32 == ptr->value.type
                   && (uint32_t) geteuid() == ptr->value.data.uint32);
        snprintf(label, sizeof(label), "%s pass %d: validate_cred returns the gid", mod->name,
                 pass);
        ptr = find_key(results, nresults, PMIX_GRPID);
        report(label,
               NULL != ptr && PMIX_UINT32 == ptr->value.type
                   && (uint32_t) getegid() == ptr->value.data.uint32);
    }

    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }

    /* A module that recovered an identity is one that actually reads the
     * credential, so it owes its caller a rejection for one it did not
     * issue - and, more to the point, must not read past the end of it.
     *
     * Two details make this case mean something, and getting either
     * wrong turns it into a green line that asserts nothing:
     *
     * - The buffer is an *exact-sized* heap block of bytes that are not
     *   a credential, with no NUL anywhere. That is how a credential
     *   really arrives: ptl mallocs cred.size bytes and memcpys them
     *   off the wire, so nothing follows them, and a peer chooses the
     *   contents. Truncating a *valid* credential instead does not
     *   reach the same code - MUNGE's parser stops at its own delimiter
     *   well before the end, so such an input never runs off the block
     *   and the case passes against a module with no length handling at
     *   all.
     * - What this case asserts is the rejection, and that is all it
     *   asserts. It is deliberately *not* the reproducer for the
     *   related overread, and should not be described as one: MUNGE
     *   refuses a buffer that does not look like a credential before it
     *   ever measures it, so this input is turned away without running
     *   off the end. The overread needs an input MUNGE keeps parsing -
     *   munge_decode() takes a NUL-terminated string and calls strlen()
     *   on it, which valgrind reports as an invalid read directly
     *   beneath munge_decode for an unterminated one. That is why
     *   psec_munge.c checks for the terminator itself rather than
     *   trusting the counted length, and it is a property of the
     *   library rather than of anything reachable from here. Run this
     *   program under valgrind anyway when changing how a module
     *   inspects a credential.
     */
    if (1 < seen_identity) {
        pmix_byte_object_t junk;

        junk.size = cred.size;
        junk.bytes = (char *) malloc(junk.size);
        memset(junk.bytes, 0xAA, junk.size);

        rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &junk);
        if (0 == strcmp(mod->name, "native")) {
            /* native's credential is only a claim of a uid and gid, which
             * the kernel's answer for the connection decides - so a junk
             * one of the right size is judged by the connection, and
             * leaves the peer the connection's owner */
            snprintf(label, sizeof(label),
                     "%s pass %d: validate_cred judges a junk credential by its connection",
                     mod->name, pass);
            report(label, PMIX_SUCCESS != rc || geteuid() == peer->info->uid);
        } else {
            snprintf(label, sizeof(label), "%s pass %d: validate_cred rejects a junk credential",
                     mod->name, pass);
            report(label, PMIX_SUCCESS != rc);
        }
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
            results = NULL;
            nresults = 0;
        }
        free(junk.bytes);
    }

    PMIX_BYTE_OBJECT_DESTRUCT(&cred);
}

/* A credential handed to PMIx_Validate_credential arrives on no
 * connection - the peer is the validator itself, whose socket is -1 and
 * whose identity is not the credential holder's. A module whose
 * credential carries its own proof checks it alone and reports the
 * identity it carries, whatever the peer's info says - or whether it
 * has any. native vouches only for a connection, so it is not asked. */
static void module_no_connection(pmix_psec_module_t *mod)
{
    pmix_peer_t *peer;
    pmix_byte_object_t cred;
    pmix_info_t *results = NULL, *ptr;
    size_t nresults = 0;
    pmix_status_t rc;
    char label[256];
    int pass;

    if (0 == strcmp(mod->name, "native")) {
        return;
    }
    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    for (pass = 0; pass < 2; pass++) {
        if (0 == pass) {
            /* an identity that is not the credential's */
            peer->info = PMIX_NEW(pmix_rank_info_t);
            peer->info->uid = geteuid() + 1;
            peer->info->gid = getegid() + 1;
        }
        PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
        rc = mod->create_cred((struct pmix_peer_t *) peer, NULL, 0, NULL, NULL, &cred);
        if (PMIX_SUCCESS != rc) {
            snprintf(label, sizeof(label), "%s: create_cred for the no-connection case",
                     mod->name);
            report(label, 0);
            break;
        }
        snprintf(label, sizeof(label), "%s: a credential with no connection is accepted %s",
                 mod->name, (0 == pass) ? "whatever the validator is" : "with no peer info");
        rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
        report(label, PMIX_SUCCESS == rc);
        snprintf(label, sizeof(label), "%s: and reported as the identity it carries (%s)",
                 mod->name, (0 == pass) ? "with peer info" : "with no peer info");
        ptr = find_key(results, nresults, PMIX_USERID);
        report(label, NULL != ptr && PMIX_UINT32 == ptr->value.type
                          && (uint32_t) geteuid() == ptr->value.data.uint32);
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
            results = NULL;
            nresults = 0;
        }
        PMIX_BYTE_OBJECT_DESTRUCT(&cred);
        if (0 == pass) {
            PMIX_RELEASE(peer->info);
            peer->info = NULL;
        }
    }
    if (NULL != peer->info) {
        PMIX_RELEASE(peer->info);
        peer->info = NULL;
    }
    PMIX_RELEASE(peer);
}

static void active_modules_round_trip(void)
{
    pmix_psec_base_active_module_t *active;
    pmix_peer_t *peer;
    int client;

    /* a peer that is a V2 (tcp) connection from ourselves. native reads
     * the protocol, the connection and the recorded uid/gid; munge and
     * none ignore the protocol and the connection */
    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->info->uid = geteuid();
    peer->info->gid = getegid();
    if (!loopback_pair(&client, &peer->sd)) {
        report("active modules: loopback connection", 0);
        PMIX_RELEASE(peer->info);
        peer->info = NULL;
        PMIX_RELEASE(peer);
        return;
    }

    PMIX_LIST_FOREACH (active, &pmix_psec_globals.actives, pmix_psec_base_active_module_t) {
        if (NULL == active->module->create_cred || NULL == active->module->validate_cred) {
            /* a module without both halves of a credential has none to trip */
            continue;
        }
        module_round_trip(active->module, peer, 1);
        module_round_trip(active->module, peer, 2);
        module_no_connection(active->module);
    }

    close(client);
    PMIX_RELEASE(peer->info);
    peer->info = NULL;
    PMIX_RELEASE(peer); /* closes peer->sd */
}

static void native_round_trip(void)
{
    pmix_psec_module_t *mod;
    pmix_peer_t *peer;
    pmix_byte_object_t cred;
    pmix_info_t *results = NULL, *ptr;
    size_t nresults = 0;
    pmix_status_t rc;
    pmix_info_t dir;
    int client;

    mod = pmix_psec_base_assign_module("native");
    if (NULL == mod) {
        report("native module is available", 0);
        return;
    }
    report("native module is available", 1);
    /* native creates and validates a credential */
    report("native creates and validates a credential",
           NULL != mod->create_cred && NULL != mod->validate_cred);

    /* stand up a peer that is a V2 (tcp) connection from ourselves -
     * which is what native is built to authenticate */
    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->info->uid = geteuid();
    peer->info->gid = getegid();
    if (!loopback_pair(&client, &peer->sd)) {
        report("native: loopback connection", 0);
        PMIX_RELEASE(peer->info);
        peer->info = NULL;
        PMIX_RELEASE(peer);
        return;
    }

    /* create */
    PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
    rc = mod->create_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("create_cred succeeds", PMIX_SUCCESS == rc);
    report("create_cred returns the uid and gid, and nothing more",
           NULL != cred.bytes && sizeof(uid_t) + sizeof(gid_t) == cred.size);
    report("create_cred names itself",
           1 == nresults && NULL != find_key(results, nresults, PMIX_CRED_TYPE));
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }

    /* validate what we just created */
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("validate_cred accepts our own credential", PMIX_SUCCESS == rc);

    /* the returned array has to actually carry the identity the
     * credential contained - this is the info[n] indexing regression */
    report("validate_cred returns three results", 3 == nresults && NULL != results);
    if (3 == nresults && NULL != results) {
        ptr = find_key(results, nresults, PMIX_CRED_TYPE);
        report("validate_cred names itself",
               NULL != ptr && PMIX_STRING == ptr->value.type
                   && NULL != ptr->value.data.string
                   && 0 == strcmp(ptr->value.data.string, "native"));
        ptr = find_key(results, nresults, PMIX_USERID);
        report("validate_cred returns the uid",
               NULL != ptr && PMIX_UINT32 == ptr->value.type
                   && (uint32_t) geteuid() == ptr->value.data.uint32);
        ptr = find_key(results, nresults, PMIX_GRPID);
        report("validate_cred returns the gid",
               NULL != ptr && PMIX_UINT32 == ptr->value.type
                   && (uint32_t) getegid() == ptr->value.data.uint32);
    } else {
        report("validate_cred names itself", 0);
        report("validate_cred returns the uid", 0);
        report("validate_cred returns the gid", 0);
    }
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }

    /* a credential too short to hold a uid and a gid must be refused,
     * not read past */
    cred.size = sizeof(uid_t);
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("validate_cred rejects a truncated credential", PMIX_ERR_INVALID_CRED == rc);
    cred.size = 0;
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("validate_cred rejects an empty credential", PMIX_ERR_INVALID_CRED == rc);
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    /* what follows the uid and gid is ignored, as every release has
     * ignored it - a peer's later additions must not refuse it */
    make_cred(&cred, geteuid(), getegid());
    cred.size = sizeof(uid_t) + sizeof(gid_t) + 6;
    cred.bytes = (char *) realloc(cred.bytes, cred.size);
    memcpy(cred.bytes + sizeof(uid_t) + sizeof(gid_t), "PNX1\0x", 6);
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("validate_cred ignores what follows the uid and gid", PMIX_SUCCESS == rc);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }

    /* a NULL credential on a V2 peer is equally inadmissible */
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, NULL);
    report("validate_cred rejects a NULL credential", PMIX_ERR_INVALID_CRED == rc);

    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    /* Asking for somebody else must be declined by both halves - and
     * declined on the grounds of the mechanism, not of the credential,
     * so validate_cred has to screen the directives before it starts
     * interpreting bytes that are not its own. Note that create_cred
     * constructs (and so empties) the credential it is handed before it
     * decides anything, which is why each case below gets a fresh one. */
    PMIX_INFO_LOAD(&dir, PMIX_CRED_TYPE, "munge", PMIX_STRING);
    PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
    rc = mod->create_cred((struct pmix_peer_t *) peer, &dir, 1, &results, &nresults, &cred);
    report("create_cred declines another mechanism", PMIX_ERR_NOT_SUPPORTED == rc);
    rc = mod->create_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    if (PMIX_SUCCESS == rc && NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }
    rc = mod->validate_cred((struct pmix_peer_t *) peer, &dir, 1, &results, &nresults, &cred);
    report("validate_cred declines another mechanism", PMIX_ERR_NOT_SUPPORTED == rc);
    PMIX_INFO_DESTRUCT(&dir);
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    /* an empty PMIX_CRED_TYPE names nobody - it must decline, and in
     * particular must not walk a NULL argv */
    PMIX_INFO_LOAD(&dir, PMIX_CRED_TYPE, "", PMIX_STRING);
    PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
    rc = mod->create_cred((struct pmix_peer_t *) peer, &dir, 1, &results, &nresults, &cred);
    report("create_cred survives an empty PMIX_CRED_TYPE", PMIX_ERR_NOT_SUPPORTED == rc);
    rc = mod->create_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    if (PMIX_SUCCESS == rc && NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }
    rc = mod->validate_cred((struct pmix_peer_t *) peer, &dir, 1, &results, &nresults, &cred);
    report("validate_cred survives an empty PMIX_CRED_TYPE", PMIX_ERR_NOT_SUPPORTED == rc);
    PMIX_INFO_DESTRUCT(&dir);
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    /* a peer whose transport was never established carries neither a
     * socket we can interrogate nor a credential format we trust */
    peer->protocol = PMIX_PROTOCOL_UNDEF;
    PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
    rc = mod->create_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("create_cred refuses an undefined protocol", PMIX_ERR_NOT_SUPPORTED == rc);
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("validate_cred refuses an undefined protocol", PMIX_ERR_INVALID_CRED == rc);
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    close(client);
    PMIX_RELEASE(peer->info);
    peer->info = NULL;
    PMIX_RELEASE(peer); /* closes peer->sd */
}

/* Credentials whose identity does not match the connection. Each is
 * presented over a connection this process owns, so what decides it is
 * the kernel's answer about who owns that connection. */
static void native_identity_checks(void)
{
    pmix_psec_module_t *mod;
    pmix_peer_t *peer;
    pmix_byte_object_t cred;
    pmix_info_t *results = NULL, *ptr;
    size_t nresults = 0;
    pmix_status_t rc;
    uid_t other_uid;
    gid_t other_gid;
    int client;

    mod = pmix_psec_base_assign_module("native");
    if (NULL == mod) {
        report("native module is available for the identity cases", 0);
        return;
    }
    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    if (!loopback_pair(&client, &peer->sd)) {
        report("identity cases: loopback connection", 0);
        PMIX_RELEASE(peer->info);
        peer->info = NULL;
        PMIX_RELEASE(peer);
        return;
    }
    if (!have_tcp_table(peer->sd)) {
        fprintf(stdout, "  SKIP: identity cases - no table of TCP connections\n");
        close(client);
        PMIX_RELEASE(peer->info);
        peer->info = NULL;
        PMIX_RELEASE(peer);
        return;
    }

    /* Someone else's uid - root's, unless that is us. A client the host
     * registered as that user, and whose credential claims to be it, is
     * still not it: only the kernel's answer can turn it away */
    other_uid = (0 == geteuid()) ? (uid_t) 4242 : (uid_t) 0;
    peer->info->host_registered = true;
    peer->info->uid = other_uid;
    peer->info->gid = getegid();
    make_cred(&cred, other_uid, getegid());
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("validate_cred refuses a client registered as another user",
           PMIX_ERR_INVALID_CRED == rc);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    /* A client registered as us whose credential claims someone else is
     * judged by the connection, not by the claim - inside a user
     * namespace the claim is the uid there, which is not ours */
    peer->info->uid = geteuid();
    make_cred(&cred, other_uid, getegid());
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("validate_cred judges a registered client by its connection, not its claim",
           PMIX_SUCCESS == rc && geteuid() == peer->info->uid);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    /* A registered client must hold the group it was registered with */
    if (0 != geteuid()) {
        other_gid = (gid_t) 54321;
#ifdef HAVE_GRP_H
        while (NULL != getgrgid(other_gid) || getegid() == other_gid || getgid() == other_gid) {
            other_gid++;
        }
#endif
        peer->info->gid = other_gid;
        make_cred(&cred, geteuid(), getegid());
        rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
        report("validate_cred refuses a client whose group is not the registered one",
               PMIX_ERR_INVALID_CRED == rc);
        PMIX_BYTE_OBJECT_DESTRUCT(&cred);
        peer->info->gid = getegid();
    }

    /* An identity nobody registered - a tool's - is only a claim, and
     * the owner of the connection replaces it. Claiming to be root
     * gets a tool nothing but its own uid */
    peer->info->host_registered = false;
    peer->info->uid = other_uid;
    peer->info->gid = getegid();
    make_cred(&cred, other_uid, getegid());
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("validate_cred replaces a tool's claimed uid with the connection's owner",
           PMIX_SUCCESS == rc && geteuid() == peer->info->uid);
    ptr = (NULL == results) ? NULL : find_key(results, nresults, PMIX_USERID);
    report("validate_cred reports the uid it settled on",
           NULL != ptr && PMIX_UINT32 == ptr->value.type
               && (uint32_t) geteuid() == ptr->value.data.uint32);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    /* A tool names its own group - nobody registered one for it - and
     * the kernel records none for a TCP socket, so a gid its user does
     * not hold has to be refused. A gid with no group entry at all is
     * held by nobody but root */
    if (0 != geteuid()) {
        other_gid = (gid_t) 54321;
#ifdef HAVE_GRP_H
        while (NULL != getgrgid(other_gid) || getegid() == other_gid || getgid() == other_gid) {
            other_gid++;
        }
#endif
        peer->info->uid = geteuid();
        peer->info->gid = other_gid;
        make_cred(&cred, geteuid(), other_gid);
        rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
        report("validate_cred refuses a tool's claim of a group it does not hold",
               PMIX_ERR_INVALID_CRED == rc);
        PMIX_BYTE_OBJECT_DESTRUCT(&cred);

        /* and the same tool claiming its own group is fine */
        peer->info->gid = getegid();
        make_cred(&cred, geteuid(), getegid());
        rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
        report("validate_cred accepts a tool's claim of its own group", PMIX_SUCCESS == rc);
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
            results = NULL;
            nresults = 0;
        }
        PMIX_BYTE_OBJECT_DESTRUCT(&cred);
    }

    close(client);
    PMIX_RELEASE(peer->info);
    peer->info = NULL;
    PMIX_RELEASE(peer); /* closes peer->sd */
}

/* When the kernel cannot name the owner of a connection from an address of
 * this host - one whose far end has closed has no owner */
static void native_unconfirmed(void)
{
    pmix_psec_module_t *mod;
    pmix_peer_t *peer;
    pmix_byte_object_t cred;
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    pmix_status_t rc;
    int client;

    mod = pmix_psec_base_assign_module("native");
    if (NULL == mod) {
        report("native module is available for the unconfirmed cases", 0);
        return;
    }
    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->info->host_registered = true;
    peer->info->uid = geteuid();
    peer->info->gid = getegid();
    if (!loopback_pair(&client, &peer->sd)) {
        report("unconfirmed cases: loopback connection", 0);
        PMIX_RELEASE(peer->info);
        peer->info = NULL;
        PMIX_RELEASE(peer);
        return;
    }
    if (!have_tcp_table(peer->sd)) {
        fprintf(stdout, "  SKIP: unconfirmed cases - no table of TCP connections\n");
        close(client);
        PMIX_RELEASE(peer->info);
        peer->info = NULL;
        PMIX_RELEASE(peer);
        return;
    }
    close(client);
    usleep(100000);

    /* a peer the kernel cannot vouch for, which has no other way to say who
     * it is */
    make_cred(&cred, geteuid(), getegid());
    pmix_ptl_base.legacy_clients = false;
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("a peer on this host the kernel cannot confirm is refused", PMIX_ERR_INVALID_CRED == rc);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }
    pmix_ptl_base.legacy_clients = true;
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("...even by a server that takes legacy clients",
           PMIX_ERR_INVALID_CRED == rc);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }
    pmix_ptl_base.legacy_clients = false;
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    PMIX_RELEASE(peer->info);
    peer->info = NULL;
    PMIX_RELEASE(peer); /* closes peer->sd */
}

/* Where there is no table of TCP connections to ask */
static void native_no_table(void)
{
    pmix_psec_module_t *mod;
    pmix_peer_t *peer;
    pmix_byte_object_t cred;
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    pmix_status_t rc;
    int client;

    mod = pmix_psec_base_assign_module("native");
    if (NULL == mod) {
        report("native module is available for the no-table cases", 0);
        return;
    }
    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->info->host_registered = true;
    peer->info->uid = geteuid();
    peer->info->gid = getegid();
    if (!loopback_pair(&client, &peer->sd)) {
        report("no-table cases: loopback connection", 0);
        PMIX_RELEASE(peer->info);
        peer->info = NULL;
        PMIX_RELEASE(peer);
        return;
    }
    pmix_util_getid_test_no_tcp_table = true;

    make_cred(&cred, geteuid(), getegid());
    pmix_ptl_base.legacy_clients = false;
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("no table: a server that takes no legacy clients refuses a TCP peer",
           PMIX_ERR_INVALID_CRED == rc);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }
    pmix_ptl_base.legacy_clients = true;
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("no table: a server that takes legacy clients refuses one claiming the identity "
           "recorded for it", PMIX_ERR_INVALID_CRED == rc);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
        nresults = 0;
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    /* a claim that is not the identity recorded for it */
    make_cred(&cred, geteuid() + 1, getegid());
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("no table: ...and a claim of another uid than the one recorded",
           PMIX_ERR_INVALID_CRED == rc);
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);
    make_cred(&cred, geteuid(), getegid() + 1);
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("no table: ...and of another gid", PMIX_ERR_INVALID_CRED == rc);
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    pmix_ptl_base.legacy_clients = false;
    pmix_util_getid_test_no_tcp_table = false;
    close(client);
    PMIX_RELEASE(peer->info);
    peer->info = NULL;
    PMIX_RELEASE(peer); /* closes peer->sd */
}

/* A credential with no connection behind it - which is what
 * PMIx_Validate_credential hands native - is refused. */
static void native_unverified(void)
{
    pmix_psec_module_t *mod;
    pmix_peer_t *peer;
    pmix_byte_object_t cred;
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    pmix_status_t rc;

    mod = pmix_psec_base_assign_module("native");
    if (NULL == mod) {
        report("native module is available for the unverified cases", 0);
        return;
    }
    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->info->uid = geteuid();
    peer->info->gid = getegid();

    make_cred(&cred, geteuid(), getegid());
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    report("a credential on no connection is refused", PMIX_ERR_INVALID_CRED == rc);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    PMIX_RELEASE(peer->info);
    peer->info = NULL;
    PMIX_RELEASE(peer);
}

/* ---------------------------------------------------------------- */
/* munge: a credential restricted to the server's uid               */

/* A munge credential from create_cred, with PMIX_PSEC_SERVER_UID set to
 * `uid` when `restricted` */
static pmix_status_t munge_create(pmix_psec_module_t *mod, bool restricted, uid_t uid,
                                  pmix_byte_object_t *cred)
{
    pmix_peer_t *peer;
    pmix_info_t dir;
    uint32_t u32 = (uint32_t) uid;
    pmix_status_t rc;

    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    PMIX_INFO_LOAD(&dir, PMIX_PSEC_SERVER_UID, &u32, PMIX_UINT32);
    rc = mod->create_cred((struct pmix_peer_t *) peer, restricted ? &dir : NULL,
                          restricted ? 1 : 0, NULL, NULL, cred);
    PMIX_INFO_DESTRUCT(&dir);
    PMIX_RELEASE(peer);
    return rc;
}

/* validate_cred on a credential with no connection behind it (the
 * peer's socket is -1), so the answer is munge's decode alone */
static pmix_status_t munge_decode_here(pmix_psec_module_t *mod, pmix_byte_object_t *cred)
{
    pmix_peer_t *peer;
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    pmix_status_t rc;

    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, cred);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    PMIX_RELEASE(peer);
    return rc;
}

/* Decode `cred` in a child running as `uid`. Exits 0 when the answer is
 * `expect`, 1 when it is not, 77 when the child cannot take that uid */
static int munge_decode_as(pmix_psec_module_t *mod, pmix_byte_object_t *cred, uid_t uid,
                           pmix_status_t expect)
{
    pid_t pid;
    int status;

    fflush(stdout);
    pid = fork();
    if (0 > pid) {
        return 1;
    }
    if (0 == pid) {
        if (0 != setgid((gid_t) uid) || 0 != setuid(uid) || uid != geteuid()) {
            _exit(77);
        }
        _exit((expect == munge_decode_here(mod, cred)) ? 0 : 1);
    }
    if (pid != waitpid(pid, &status, 0) || !WIFEXITED(status)) {
        return 1;
    }
    return WEXITSTATUS(status);
}

static void munge_uid_restriction(void)
{
    pmix_psec_module_t *mod;
    pmix_byte_object_t cred;
    pmix_status_t rc;
    uid_t me = geteuid();
    uid_t other = me + 1;
    uid_t first = 4201, second = 4202;
    char label[256];
    int n, res;

    mod = pmix_psec_base_assign_module("munge");
    if (NULL == mod) {
        fprintf(stdout, "  SKIP: munge uid restriction - munge is not active\n");
        return;
    }

    /* a credential for this process's own uid is accepted by it - twice,
     * so a second encode for the same uid does too */
    for (n = 1; n <= 2; n++) {
        PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
        rc = munge_create(mod, true, me, &cred);
        snprintf(label, sizeof(label), "munge: create_cred for the server's uid (%d)", n);
        report(label, PMIX_SUCCESS == rc && NULL != cred.bytes && 0 < cred.size);
        if (PMIX_SUCCESS == rc) {
            snprintf(label, sizeof(label),
                     "munge: a credential for this uid is accepted by this uid (%d)", n);
            report(label, PMIX_SUCCESS == munge_decode_here(mod, &cred));
        }
        PMIX_BYTE_OBJECT_DESTRUCT(&cred);
    }

    /* one for another uid is refused here, as an invalid credential */
    PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
    rc = munge_create(mod, true, other, &cred);
    report("munge: create_cred for another uid", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS == rc) {
        report("munge: a credential for another uid is refused by this uid",
               PMIX_ERR_INVALID_CRED == munge_decode_here(mod, &cred));
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    /* with no directive the credential is unrestricted - after a
     * restricted one, and on the one encoded after that */
    for (n = 1; n <= 2; n++) {
        PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
        rc = munge_create(mod, false, 0, &cred);
        snprintf(label, sizeof(label),
                 "munge: a credential with no server uid is accepted (%d)", n);
        report(label, PMIX_SUCCESS == rc && PMIX_SUCCESS == munge_decode_here(mod, &cred));
        PMIX_BYTE_OBJECT_DESTRUCT(&cred);
    }

    if (0 != me) {
        fprintf(stdout, "  SKIP: munge uid restriction in a process of another uid - "
                        "needs root\n");
        return;
    }

    /* As root: a credential for `first` is accepted by a process of that
     * uid and refused by one of `second`; the unrestricted one is
     * accepted by both */
    PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
    rc = munge_create(mod, true, first, &cred);
    report("munge: create_cred for uid 4201", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS == rc) {
        res = munge_decode_as(mod, &cred, first, PMIX_SUCCESS);
        if (77 == res) {
            fprintf(stdout, "  SKIP: munge uid restriction in a child - cannot setuid\n");
            PMIX_BYTE_OBJECT_DESTRUCT(&cred);
            return;
        }
        report("munge: a credential for uid 4201 is accepted by uid 4201", 0 == res);
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
    rc = munge_create(mod, true, first, &cred);
    if (PMIX_SUCCESS == rc) {
        report("munge: a credential for uid 4201 is refused by uid 4202",
               0 == munge_decode_as(mod, &cred, second, PMIX_ERR_INVALID_CRED));
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);

    PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
    rc = munge_create(mod, false, 0, &cred);
    if (PMIX_SUCCESS == rc) {
        report("munge: a credential with no server uid is accepted by uid 4202",
               0 == munge_decode_as(mod, &cred, second, PMIX_SUCCESS));
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);
}

/* ---------------------------------------------------------------- */

/* A module that cannot validate a credential is not a security
 * mechanism: a peer asking for one is refused */
static void no_credential_module(void)
{
    pmix_psec_module_t no_validate = {.name = "no_validate"};
    pmix_peer_t *peer;
    pmix_byte_object_t cred;
    pmix_status_t rc;

    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    make_cred(&cred, geteuid(), getegid());
    PMIX_PSEC_VALIDATE_CONNECTION_WITH(rc, &no_validate, peer, NULL, 0, NULL, NULL, &cred);
    report("a module with no validate_cred is refused",
           PMIX_ERR_NOT_SUPPORTED == rc);
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);
    PMIX_RELEASE(peer->info);
    peer->info = NULL;
    PMIX_RELEASE(peer);
}

static void available_modules(void)
{
    char *avail;

    /* the string a server advertises to its clients. native has no
     * configure gate and no runtime probe, so it is always in it */
    avail = pmix_psec_base_get_available_modules();
    report("available modules includes native",
           NULL != avail && NULL != strstr(avail, "native"));
    if (NULL != avail) {
        free(avail);
    }

    /* an unknown mechanism cannot be assigned */
    report("unknown mechanism is not assigned",
           NULL == pmix_psec_base_assign_module("no-such-mechanism"));

    /* nor can one that authenticates nobody - psec/none accepted every
     * peer and psec/dummy_handshake swapped a fixed string, and neither
     * may come back */
    report("there is no 'none' mechanism", NULL == pmix_psec_base_assign_module("none"));
    report("there is no 'dummy_handshake' mechanism",
           NULL == pmix_psec_base_assign_module("dummy_handshake"));

    /* with no preference expressed, the highest-priority module wins */
    report("no preference still yields a module",
           NULL != pmix_psec_base_assign_module(NULL));
}

/* ---------------------------------------------------------------- */
/* A process's groups on the local socket                            */
/* ---------------------------------------------------------------- */

/* A connected AF_UNIX pair, the local socket's kind of connection:
 * *server is the accepted end */
static bool local_pair(int *client, int *server)
{
    struct sockaddr_un sa;
    int lsd;

    *client = *server = -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "/tmp/pmix-psec-groups.%lu",
             (unsigned long) getpid());
    (void) unlink(sa.sun_path);
    lsd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (0 > lsd) {
        return false;
    }
    if (0 != bind(lsd, (struct sockaddr *) &sa, sizeof(sa)) || 0 != listen(lsd, 1)) {
        close(lsd);
        (void) unlink(sa.sun_path);
        return false;
    }
    *client = socket(AF_UNIX, SOCK_STREAM, 0);
    if (0 > *client || 0 != connect(*client, (struct sockaddr *) &sa, sizeof(sa)) ||
        0 > (*server = accept(lsd, NULL, NULL))) {
        if (0 <= *client) {
            close(*client);
        }
        close(lsd);
        (void) unlink(sa.sun_path);
        return false;
    }
    close(lsd);
    (void) unlink(sa.sun_path);
    return true;
}

static bool gid_in(const gid_t *gids, size_t n, gid_t gid)
{
    size_t m;

    for (m = 0; NULL != gids && m < n; m++) {
        if (gids[m] == gid) {
            return true;
        }
    }
    return false;
}

/* This process's groups: getgroups() and the effective gid. *gids is
 * malloc'd */
static size_t own_groups(gid_t **gids)
{
    int n = getgroups(0, NULL);
    gid_t *g;

    if (0 > n) {
        n = 0;
    }
    g = (gid_t *) malloc(((size_t) n + 1) * sizeof(gid_t));
    n = (0 < n) ? getgroups(n, g) : 0;
    if (0 > n) {
        n = 0;
    }
    if (!gid_in(g, (size_t) n, getegid())) {
        g[n++] = getegid();
    }
    *gids = g;
    return (size_t) n;
}

/* A gid with no group entry that this process does not hold */
static gid_t unheld_gid(const gid_t *own, size_t nown)
{
    gid_t gid = (gid_t) 54321;

#ifdef HAVE_GRP_H
    while (NULL != getgrgid(gid) || gid_in(own, nown, gid)) {
        gid++;
    }
#else
    while (gid_in(own, nown, gid)) {
        gid++;
    }
#endif
    return gid;
}

/* A group the user database lists for this process's user that the
 * process does not hold, if there is one */
static bool listed_not_held(const gid_t *own, size_t nown, gid_t *out)
{
    struct passwd *pw = getpwuid(geteuid());
    int n, ng = 1024;
    bool found = false;
#if defined(__APPLE__)
    int *list;
#else
    gid_t *list;
#endif

    if (NULL == pw) {
        return false;
    }
    list = malloc((size_t) ng * sizeof(*list));
    if (NULL == list) {
        return false;
    }
    if (0 <= getgrouplist(pw->pw_name, pw->pw_gid, list, &ng)) {
        for (n = 0; n < ng; n++) {
            if (!gid_in(own, nown, (gid_t) list[n])) {
                *out = (gid_t) list[n];
                found = true;
                break;
            }
        }
    }
    free(list);
    return found;
}

/* a job owned by someone else, whose access list names `gid` */
static pmix_namespace_t *job_naming(uid_t owner, gid_t gid)
{
    pmix_namespace_t *ns = PMIX_NEW(pmix_namespace_t);

    ns->nspace = strdup("psec.groups");
    ns->access.registered = true;
    ns->access.source = PMIX_OWNER_REGISTERED;
    ns->access.uid = owner;
    ns->access.gids = (uint32_t *) malloc(sizeof(uint32_t));
    ns->access.gids[0] = (uint32_t) gid;
    ns->access.ngids = 1;
    return ns;
}

static bool permitted_naming(pmix_peer_t *peer, uid_t owner, gid_t gid)
{
    pmix_namespace_t *ns = job_naming(owner, gid);
    bool ok = pmix_server_peer_permitted(peer, ns);

    PMIX_RELEASE(ns);
    return ok;
}

/* a tool on peer claims `gid`; the gid its identity was settled with */
static gid_t tool_claims(pmix_psec_module_t *mod, pmix_peer_t *peer, gid_t gid)
{
    pmix_byte_object_t cred;
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    pmix_status_t rc;

    peer->info->host_registered = false;
    peer->info->uid = geteuid();
    peer->info->gid = gid;
    make_cred(&cred, geteuid(), gid);
    rc = mod->validate_cred((struct pmix_peer_t *) peer, NULL, 0, &results, &nresults, &cred);
    PMIX_BYTE_OBJECT_DESTRUCT(&cred);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    return (PMIX_SUCCESS == rc) ? peer->info->gid : (gid_t) -1;
}

static void local_groups(void)
{
    pmix_psec_module_t *mod;
    pmix_peer_t *peer, *tpeer;
    gid_t *own = NULL, supp = (gid_t) -1, notheld, listed = (gid_t) -1, hostgid;
    size_t nown, n;
    uid_t other, owner;
    bool have_supp = false, have_listed, equal;
    int client = -1, tclient = -1;
    pmix_status_t rc;

    mod = pmix_psec_base_assign_module("native");
    if (NULL == mod) {
        report("native module is available for the group cases", 0);
        return;
    }
    nown = own_groups(&own);
    /* root may have no group beside its effective one: give it one */
    if (0 == geteuid() && 1 == nown) {
        gid_t two[2];

        two[0] = getegid();
        two[1] = unheld_gid(own, nown);
        if (0 == setgroups(2, two)) {
            free(own);
            nown = own_groups(&own);
        }
    }
    for (n = 0; n < nown; n++) {
        if (own[n] != getegid()) {
            supp = own[n];
            have_supp = true;
            break;
        }
    }
    notheld = unheld_gid(own, nown);
    hostgid = notheld + 1;
    while (gid_in(own, nown, hostgid)) {
        hostgid++;
    }
    /* A claim the group database would grant: root holds every group
     * there, and any user the groups it lists but this process lacks */
    have_listed = (0 != geteuid()) && listed_not_held(own, nown, &listed);
    if (0 != geteuid() && !have_listed) {
        fprintf(stdout, "  NOTE: this process holds every group the user database lists "
                        "for its user - the unheld claim below is one no entry names\n");
    }
    other = (uid_t) 54000;
    while (0 == other || geteuid() == other) {
        other++;
    }
    owner = other + 1;

    peer = PMIX_NEW(pmix_peer_t);
    peer->protocol = PMIX_PROTOCOL_V2;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->transport = &pmix_ptl_usock_module;
    if (!local_pair(&client, &peer->sd)) {
        report("group cases: local connection", 0);
        PMIX_RELEASE(peer);
        free(own);
        return;
    }

    /* (a) the kernel's list for the process at the far end */
    rc = pmix_ptl_base_read_groups(peer);
    report("groups: the kernel's effective gid for a local process is recorded",
           PMIX_SUCCESS == rc && peer->kgroups.read && getegid() == peer->kgroups.gid);
#if defined(SO_PEERGROUPS) || defined(__APPLE__) || defined(__FreeBSD__)
    equal = (NULL != peer->kgroups.gids);
    for (n = 0; equal && n < peer->kgroups.ngids; n++) {
        equal = gid_in(own, nown, peer->kgroups.gids[n]);
    }
#    if defined(SO_PEERGROUPS)
    for (n = 0; equal && n < nown; n++) {
        equal = gid_in(peer->kgroups.gids, peer->kgroups.ngids, own[n]);
    }
#    else
    /* the kernel reports at most 16 */
    for (n = 0; equal && n < nown; n++) {
        equal = gid_in(peer->kgroups.gids, peer->kgroups.ngids, own[n]) ||
                16 == peer->kgroups.ngids;
    }
#    endif
    report("groups: the kernel's list for a local process is its getgroups() and "
           "effective gid", equal);
    if (!equal) {
        fprintf(stdout, "    recorded %lu groups:", (unsigned long) peer->kgroups.ngids);
        for (n = 0; NULL != peer->kgroups.gids && n < peer->kgroups.ngids; n++) {
            fprintf(stdout, " %lu", (unsigned long) peer->kgroups.gids[n]);
        }
        fprintf(stdout, "\n    the process holds %lu:", (unsigned long) nown);
        for (n = 0; n < nown; n++) {
            fprintf(stdout, " %lu", (unsigned long) own[n]);
        }
        fprintf(stdout, "\n");
    }
#else
    fprintf(stdout, "  SKIP: groups - this platform reports no list for a local process\n");
#endif

    /* (b) the gid a local tool acts under */
    if (have_supp) {
        report("groups: a local tool's claim of one of its process's groups is used",
               supp == tool_claims(mod, peer, supp));
    } else {
        fprintf(stdout, "  SKIP: groups - this process has no group beside its effective "
                        "one\n");
    }
    report("groups: a local tool's claim of a gid its process does not hold is replaced "
           "by its effective gid",
           getegid() == tool_claims(mod, peer, have_listed ? listed : notheld));

    /* (c) the access rule's group check, with no groups from the host. The
     * uid is one that is neither root nor ours, nor the job's owner, so
     * only the group check can admit it */
    peer->info->uid = other;
    peer->info->gid = getegid();
    if (have_supp) {
        report("groups: a job whose access list names a supplementary group of a local "
               "process admits it, with no groups from the host",
               permitted_naming(peer, owner, supp));
    }
    report("groups: a job whose access list names a group a local process does not hold "
           "refuses it",
           !permitted_naming(peer, owner, have_listed ? listed : notheld));
    /* the kernel's list is used in place of the host's */
    pmix_server_user_register(other, &hostgid, 1);
    report("groups: with the kernel's list, a group the host gives but the process does "
           "not hold does not admit it",
           !permitted_naming(peer, owner, hostgid));
    pmix_server_user_remove(other);

    /* (d) the kernel gives no list */
    pmix_util_getgroups_test_unavailable = true;
    rc = pmix_ptl_base_read_groups(peer);
    pmix_util_getgroups_test_unavailable = false;
    report("groups: with no list from the kernel, only the effective gid is recorded",
           PMIX_SUCCESS == rc && peer->kgroups.read && NULL == peer->kgroups.gids &&
               getegid() == peer->kgroups.gid);
    if (have_supp) {
        report("groups: with no list from the kernel or the host, a local tool's claim of a "
               "supplementary group is replaced by its effective gid",
               getegid() == tool_claims(mod, peer, supp));
    }
    peer->info->uid = other;
    peer->info->gid = getegid();
    if (have_supp) {
        report("groups: with no list from the kernel or the host, a job naming a "
               "supplementary group refuses a local process",
               !permitted_naming(peer, owner, supp));
    }
    report("groups: with no list from the kernel or the host, a job naming its effective "
           "gid admits a local process",
           permitted_naming(peer, owner, getegid()));
    pmix_server_user_register(other, &hostgid, 1);
    report("groups: with no list from the kernel, a job naming a group the host gives "
           "admits a local process",
           permitted_naming(peer, owner, hostgid));
    report("groups: with no list from the kernel, the host's groups replace the effective "
           "gid",
           !permitted_naming(peer, owner, getegid()));
    report("groups: with no list from the kernel, a claimed gid the host gives is one of "
           "the process's groups",
           pmix_server_process_in_group(&peer->kgroups, other, getegid(), hostgid) &&
               !pmix_server_process_in_group(&peer->kgroups, other, getegid(), notheld));
    pmix_server_user_remove(other);

    close(client);
    PMIX_RELEASE(peer); /* closes peer->sd, frees what was recorded */

    /* (e) TCP: the kernel reports no groups, and nothing changes */
    tpeer = PMIX_NEW(pmix_peer_t);
    tpeer->protocol = PMIX_PROTOCOL_V2;
    tpeer->info = PMIX_NEW(pmix_rank_info_t);
    if (!loopback_pair(&tclient, &tpeer->sd)) {
        report("group cases: loopback connection", 0);
        PMIX_RELEASE(tpeer);
        free(own);
        return;
    }
    rc = pmix_ptl_base_read_groups(tpeer);
    report("groups: a TCP connection records no groups",
           PMIX_SUCCESS == rc && !tpeer->kgroups.read && NULL == tpeer->kgroups.gids);
    tpeer->info->uid = other;
    tpeer->info->gid = getegid();
    if (have_supp) {
        report("groups: over TCP, with no groups from the host, a job naming a "
               "supplementary group refuses the peer",
               !permitted_naming(tpeer, owner, supp));
    }
    report("groups: over TCP, a job naming the peer's gid admits it",
           permitted_naming(tpeer, owner, getegid()));
    pmix_server_user_register(other, &hostgid, 1);
    report("groups: over TCP, a job naming a group the host gives admits the peer",
           permitted_naming(tpeer, owner, hostgid));
    pmix_server_user_remove(other);
    if (have_tcp_table(tpeer->sd) && 0 != geteuid()) {
        /* the claim is checked with the group database */
        if (have_listed) {
            report("groups: over TCP, a tool's claim of a group the user database lists "
                   "for its user is used",
                   listed == tool_claims(mod, tpeer, listed));
        }
        report("groups: over TCP, a tool's claim of a gid no entry names is refused",
               (gid_t) -1 == tool_claims(mod, tpeer, notheld));
    }
    close(tclient);
    PMIX_RELEASE(tpeer);
    free(own);
}

/* ---------------------------------------------------------------- */

#ifdef HAVE_GRP_H
/* The made-up databases for the cache cases: every uid from CACHE_UID to
 * CACHE_UID + CACHE_NUSERS - 1 is user "pmixcacheuser", whose primary
 * group is CACHE_PRIMARY, and who is listed in every even gid from
 * CACHE_GID_BASE up, CACHE_NGROUPS of them - or CACHE_BIGGROUPS, more
 * than the first buffer takes, while big_list is set. CACHE_NOUSER has no
 * passwd entry */
#    define CACHE_UID       ((uid_t) 50000)
#    define CACHE_NUSERS    (PMIX_PSEC_BASE_GID_CACHE_SIZE + 8)
#    define CACHE_NOUSER    ((uid_t) 49999)
#    define CACHE_PRIMARY   ((gid_t) 40000)
#    define CACHE_GID_BASE  ((gid_t) 41000)
#    define CACHE_NGROUPS   20
#    define CACHE_BIGGROUPS 300

static int npw = 0;
static int ngr = 0;
static bool big_list = false;
static time_t fake_time = 100000;
static char cache_user[] = "pmixcacheuser";

static int count_pwuid(uid_t uid, struct passwd *pwd, char *buf, size_t len,
                       struct passwd **result)
{
    (void) buf;
    (void) len;

    ++npw;
    *result = NULL;
    if (uid < CACHE_UID || CACHE_UID + CACHE_NUSERS <= uid) {
        return 0;
    }
    memset(pwd, 0, sizeof(*pwd));
    pwd->pw_name = cache_user;
    pwd->pw_uid = uid;
    pwd->pw_gid = CACHE_PRIMARY;
    *result = pwd;
    return 0;
}

/* as getgrouplist: the base group and the listed ones, or -1 and the
 * number needed when they do not fit */
static int count_grouplist(const char *name, gid_t base, gid_t *groups, int *ngroups)
{
    int want = 1 + (big_list ? CACHE_BIGGROUPS : CACHE_NGROUPS), n;

    (void) name;
    ++ngr;
    if (*ngroups < want) {
        *ngroups = want;
        return -1;
    }
    groups[0] = base;
    for (n = 1; n < want; n++) {
        groups[n] = CACHE_GID_BASE + (gid_t) (2 * (n - 1));
    }
    *ngroups = want;
    return want;
}

/* a database that fails to answer */
static int fail_pwuid(uid_t uid, struct passwd *pwd, char *buf, size_t len,
                      struct passwd **result)
{
    (void) uid;
    (void) pwd;
    (void) buf;
    (void) len;

    ++npw;
    *result = NULL;
    return EIO;
}

static int fail_grouplist(const char *name, gid_t base, gid_t *groups, int *ngroups)
{
    (void) name;
    (void) base;
    (void) groups;
    (void) ngroups;

    ++ngr;
    return -1;
}

static time_t fake_now(void)
{
    return fake_time;
}

/* Ask n times about (uid, gid); true if every answer was `expect` */
static bool ask(uid_t uid, gid_t gid, int n, bool expect)
{
    bool ok = true;
    int i;

    for (i = 0; i < n; i++) {
        if (expect != pmix_psec_base_gid_held(uid, gid)) {
            ok = false;
        }
    }
    return ok;
}

static void gid_cache(void)
{
    pmix_psec_base_gid_ops_t saved = pmix_psec_base_gid_ops;
    pmix_status_t rc;
    bool ok;
    uid_t u;
    gid_t g;

    pmix_psec_base_gid_ops.pwuid = count_pwuid;
    pmix_psec_base_gid_ops.grouplist = count_grouplist;
    pmix_psec_base_gid_ops.now = fake_now;
    pmix_psec_base_gid_cache_flush();

    /* a group the user is listed in: one lookup of each database, then
     * the cache answers */
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE, 5, true);
    report("gid cache: a held group is looked up once for repeated calls",
           ok && 1 == npw && 1 == ngr);

    /* any other gid for the same uid - held or not - is answered from
     * the same lookup: a peer claiming a new gid each time costs nothing
     * more */
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE + 1, 5, false);
    for (g = 0; g < 2 * CACHE_NGROUPS + 50; g++) {
        ok = ask(CACHE_UID, CACHE_GID_BASE + g, 1, 0 == g % 2 && g < 2 * CACHE_NGROUPS) &&
             ok;
    }
    ok = ask(CACHE_UID, CACHE_PRIMARY, 2, true) && ok;
    report("gid cache: every other gid claimed for a cached uid is answered without a lookup",
           ok && 0 == npw && 0 == ngr);

    /* a uid with no passwd entry holds nothing, and that is cached */
    npw = ngr = 0;
    ok = ask(CACHE_NOUSER, CACHE_GID_BASE, 3, false);
    ok = ask(CACHE_NOUSER, CACHE_PRIMARY, 2, false) && ok;
    report("gid cache: a uid with no passwd entry is looked up once for repeated calls",
           ok && 1 == npw && 0 == ngr);

    /* root holds every group without a lookup */
    npw = ngr = 0;
    ok = ask((uid_t) 0, CACHE_GID_BASE + 1, 3, true);
    report("gid cache: root needs no lookup", ok && 0 == npw && 0 == ngr);

    /* another uid is a lookup of its own */
    npw = ngr = 0;
    ok = ask(CACHE_UID + 1, CACHE_GID_BASE + 2, 2, true);
    report("gid cache: another uid is looked up", ok && 1 == npw && 1 == ngr);

    /* a list larger than the first buffer is read whole */
    pmix_psec_base_gid_cache_flush();
    big_list = true;
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE + 2 * (CACHE_BIGGROUPS - 1), 2, true);
    ok = ask(CACHE_UID, CACHE_GID_BASE + 2 * CACHE_BIGGROUPS, 1, false) && ok;
    report("gid cache: a group list larger than the first buffer is read whole",
           ok && 1 == npw && 1 < ngr);
    big_list = false;

    /* an answer lasts PMIX_PSEC_BASE_GID_CACHE_TTL seconds from when it
     * was looked up */
    pmix_psec_base_gid_cache_flush();
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE, 1, true);
    fake_time += PMIX_PSEC_BASE_GID_CACHE_TTL - 1;
    ok = ask(CACHE_UID, CACHE_GID_BASE, 3, true) && ok;
    ok = ask(CACHE_UID, CACHE_GID_BASE + 1, 3, false) && ok;
    report("gid cache: answers are kept until the TTL is up", ok && 1 == npw && 1 == ngr);
    fake_time += 1;
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE + 1, 3, false);
    ok = ask(CACHE_UID, CACHE_GID_BASE, 3, true) && ok;
    report("gid cache: a uid is looked up again once the TTL is up",
           ok && 1 == npw && 1 == ngr);

    /* fill the cache, use the first uid again, and add one more: the
     * least recently used uid - the second - is the one dropped */
    pmix_psec_base_gid_cache_flush();
    npw = ngr = 0;
    ok = true;
    for (u = 0; u < PMIX_PSEC_BASE_GID_CACHE_SIZE; u++) {
        ok = ask(CACHE_UID + u, CACHE_GID_BASE, 1, true) && ok;
    }
    report("gid cache: filling it looks up every uid once",
           ok && PMIX_PSEC_BASE_GID_CACHE_SIZE == npw && PMIX_PSEC_BASE_GID_CACHE_SIZE == ngr);
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE + 1, 1, false);
    report("gid cache: a uid in the full cache is answered without a lookup",
           ok && 0 == npw && 0 == ngr);
    ok = ask(CACHE_UID + PMIX_PSEC_BASE_GID_CACHE_SIZE, CACHE_GID_BASE, 1, true);
    report("gid cache: a uid beyond a full cache is looked up",
           ok && 1 == npw && 1 == ngr);
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE, 1, true);
    for (u = 2; u <= PMIX_PSEC_BASE_GID_CACHE_SIZE; u++) {
        ok = ask(CACHE_UID + u, CACHE_GID_BASE, 1, true) && ok;
    }
    report("gid cache: every uid but the least recently used is still cached",
           ok && 0 == npw && 0 == ngr);
    ok = ask(CACHE_UID + 1, CACHE_GID_BASE, 1, true);
    report("gid cache: the least recently used uid was dropped", ok && 1 == npw && 1 == ngr);

    /* a lookup that fails is answered "not held" and not kept: the next
     * call looks up again */
    pmix_psec_base_gid_cache_flush();
    pmix_psec_base_gid_ops.pwuid = fail_pwuid;
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE, 3, false);
    report("gid cache: a passwd lookup that fails is not kept", ok && 3 == npw && 0 == ngr);
    pmix_psec_base_gid_ops.pwuid = count_pwuid;
    pmix_psec_base_gid_ops.grouplist = fail_grouplist;
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE, 3, false);
    ok = ask(CACHE_UID, CACHE_PRIMARY, 2, true) && ok;
    report("gid cache: a group list that cannot be read is not kept, and the primary group "
           "is still held", ok && 5 == npw && 5 < ngr);
    pmix_psec_base_gid_ops.grouplist = count_grouplist;
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE, 2, true);
    report("gid cache: ...and the uid is answered once the database does",
           ok && 1 == npw && 1 == ngr);

    /* closing the framework empties the cache */
    pmix_psec_base_gid_cache_flush();
    (void) ask(CACHE_UID, CACHE_GID_BASE, 1, true);
    (void) pmix_mca_base_framework_close(&pmix_psec_base_framework);
    npw = ngr = 0;
    ok = ask(CACHE_UID, CACHE_GID_BASE, 1, true);
    report("gid cache: closing the framework empties it", ok && 1 == npw && 1 == ngr);
    rc = pmix_mca_base_framework_open(&pmix_psec_base_framework, 0);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_psec_base_select();
    }
    report("gid cache: the framework opens again", PMIX_SUCCESS == rc);

    /* the rest of the run uses the system's databases and clock, with
     * none of the made-up answers left behind */
    pmix_psec_base_gid_ops = saved;
    pmix_psec_base_gid_cache_flush();
}
#else
static void gid_cache(void)
{
    fprintf(stdout, "  SKIP: gid cache - no group database\n");
}
#endif

int main(int argc, char **argv)
{
    pmix_status_t rc;

    (void) argc;
    (void) argv;

    /* keep the caller's own MCA parameter files out of the results, as
     * the mca/ suite does */
    setenv("PMIX_MCA_mca_base_param_files", "none", 1);

    rc = pmix_init_util(NULL, 0, NULL);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "pmix_init_util failed: %d\n", rc);
        return 1;
    }

    rc = pmix_mca_base_framework_open(&pmix_psec_base_framework, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "psec framework open failed: %d\n", rc);
        return 1;
    }
    rc = pmix_psec_base_select();
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "psec select failed: %d\n", rc);
        return 1;
    }

    check_directives();
    available_modules();
    active_modules_round_trip();
    native_round_trip();
    native_identity_checks();
    native_unconfirmed();
    native_no_table();
    native_unverified();
    no_credential_module();
    local_groups();
    munge_uid_restriction();
    gid_cache();

    (void) pmix_mca_base_framework_close(&pmix_psec_base_framework);

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);

    return (nfail > 0) ? 1 : 0;
}
