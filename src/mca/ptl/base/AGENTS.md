<!--
  Copyright (c) 2026      Nanook Consulting  All rights reserved.

  $COPYRIGHT$

  Additional copyrights may follow

  $HEADER$
-->

# AGENTS.md: The PTL base

This document orients AI agents and human contributors working in
`src/mca/ptl/base` — the implementation of the PMIx Transport Layer.
Read the top-level [`AGENTS.md`](../../../../AGENTS.md) and then the
framework's [`AGENTS.md`](../AGENTS.md) first: the golden rules, the
caddy/thread-shift model, how a process's role picks its functions, and
the transport components all come from there and are not repeated. **This
directory is where essentially all of `ptl` lives** — framing, the
handshake, the listener, rendezvous files, teardown. The one transport,
[`../tcp/`](../tcp/AGENTS.md), makes TCP sockets and parses TCP URIs, and
nothing more.

## The files

| File | Owns |
|------|------|
| [`base.h`](base.h) | the internal API and the `pmix_ptl_base` global-state struct |
| [`ptl_base_handshake.h`](ptl_base_handshake.h) | the connector flags and the `PUT_*`/`GET_*` (de)serialization macro pair |
| [`ptl_base_frame.c`](ptl_base_frame.c) | framework open/close, MCA parameters, every `PMIX_CLASS_INSTANCE` in `ptl` |
| [`ptl_base_select.c`](ptl_base_select.c) | the transports in use, and the role table `pmix_ptl` |
| [`ptl_base_client.c`](ptl_base_client.c) | a client's own `connect_to_peer` |
| [`ptl_base_tool.c`](ptl_base_tool.c) | a tool's `setup_listener` wrapper |
| [`ptl_base_listener.c`](ptl_base_listener.c) | having a transport open the listener, URI publication, rendezvous files, the accept handler |
| [`ptl_base_rndz.c`](ptl_base_rndz.c) | where rendezvous files go and are looked for: the `pmix-user.<uid>` directory, `$XDG_RUNTIME_DIR/pmix` in its place, `/run/pmix`, the readers' directory list, and whether the legacy walk runs |
| [`ptl_base_connection_hdlr.c`](ptl_base_connection_hdlr.c) | the **inbound** half: parse a connect-ack, build a peer, tell the host |
| [`ptl_base_connect.c`](ptl_base_connect.c) | the **outbound** half: blocking socket helpers, `connect()`, the tool discovery matrix |
| [`ptl_base_fns.c`](ptl_base_fns.c) | string/URI parsing, connect-ack construction, the client and tool handshakes, server discovery |
| [`ptl_base_token.c`](ptl_base_token.c) | the connection token `register_client` and `setup_fork` give a rank: make, check, forget, and add to a connect-ack |
| [`ptl_base_sendrecv.c`](ptl_base_sendrecv.c) | steady-state send/recv handlers, tag matching, `lost_connection` |
| [`ptl_base_stubs.c`](ptl_base_stubs.c) | version comparison and the notification recv registration |
| [`help-ptl-base.txt`](help-ptl-base.txt) | this framework's `show_help` topics |

The split between `ptl_base_connect.c` and `ptl_base_fns.c` is
historical rather than principled — the outbound connection path runs
through both, and `pmix_ptl_base_make_connection` (in `fns.c`) calls
`pmix_ptl_base_connect` (in `connect.c`). Follow the call graph, not the
file names.

## Two wire formats, and they are not the same

This is the single most common thing to get wrong here.

### The steady-state message header

`pmix_ptl_hdr_t` (in [`../ptl_types.h`](../ptl_types.h)) followed by
`nbytes` of payload. On this path — `pmix_ptl_base_send`,
`pmix_ptl_base_send_recv`, `PMIX_SERVER_QUEUE_REPLY` out;
`pmix_ptl_base_recv_handler` in — **every header integer is converted
with `htonl`/`ntohl`.** This is the one place `ptl` is endian-correct on
the wire.

### The connect-ack

The very first message on a new socket is *not* framed that way. The
same `pmix_ptl_hdr_t` struct is used, but `construct_message` writes
`hdr.nbytes` in **host** byte order and
`pmix_ptl_base_connection_handler` reads it back the same way. Do not
"fix" one side in isolation: the two are consistent with each other and
with every released version, and changing either breaks the
interoperability guarantee. (The fields *inside* the payload are
network-order — `PMIX_PTL_PUT_U32`/`GET_U32` do the conversion.)

**On the local socket the connect-ack is three messages** — only peers
of this release use that socket, so it has its own exchange:

1. **The offer** (`build_offer` in `ptl_base_fns.c`, `answer_offer` in
   `ptl_base_connection_hdlr.c`), after the header: version string,
   connector flag, procid for the kinds that have one, then three lists -
   psec names, bfrops names (preferred first), the buffer-type byte, gds
   names (preferred first). A list is a `uint8_t` count and that many
   NUL-terminated names: at most `PMIX_PTL_OFFER_MAX_NAMES` (16) names
   of at most `PMIX_PTL_OFFER_MAX_NAMELEN` (64) bytes, or it is refused
   `PMIX_ERR_BAD_PARAM`. No uid or gid: `answer_offer` takes them from
   the kernel (`peer_identity`) into `pnd->uid`/`pnd->gid`, and refuses
   with `PMIX_ERR_INVALID_CRED` a peer whose uid or gid is the overflow
   id where `/proc/self/uid_map` (`gid_map`) has no line for it
   (`pmix_util_id_from_outside`). A map that covers the overflow id
   leaves it an id like any other. `test/unit/ptl_userns_peer.c` runs a
   server in a user namespace with peers outside it, both ways.
2. **The choice** (`choose` / `send_choice`; the client's `apply_choice`):
   a `uint32_t` status, then on success a `uint32_t` length (at most
   `PMIX_PTL_CHOICE_MAX`) and `psec\0bfrops\0<buffer type>gds\0`.
   psec is the first of the server's active psec modules, in priority
   order, that the peer offered, else `PMIX_ERR_NOT_SUPPORTED`. bfrops
   and buffer type are the namespace's when it has a peer already and
   `of_namespace` holds - the kernel's uid and gid for the peer
   (`pnd->uid`/`pnd->gid`) are the named rank's, or for a rank not
   listed the namespace's owner's and every rank's (`nspace_is_tools`) -
   refused if not offered; else the peer's first that the server has and
   its buffer type. `ptl_accept.c`'s `case_offer_other_rank` compares a
   rank of another uid with an unregistered rank and namespace. gds is
   the namespace's when it has one - refused if the peer did not offer
   it - else the peer's first that the server has. A tool offers `hash`
   alone; one naming a namespace on another datastore is given `hash`
   here, and refused the name with `PMIX_ERR_EXISTS` after its rank has
   been checked (`datastore_fits`), so that one started from a job script
   falls back to an identity from the host (see "One datastore per
   namespace" in [`../../gds/AGENTS.md`](../../gds/AGENTS.md)). A
   `local_only` datastore (`shmem3`) is chosen only for a peer on the local
   socket (`on_local_socket`); a namespace already on one refuses a peer
   that is not. The client aborts with
   `PMIX_ERR_NOT_SUPPORTED` on a choice it did not offer - each of the
   three names must be exactly the module it is given for it, since a
   name with a comma in it would select one from a list
   (`test/unit/ptl_choice.c`) - and otherwise
   sets `peer->nptr->compat.{psec,bfrops,type,gds}`.
3. **The credential** (`build_credential`; `read_credential`), after a
   header: `uint32_t` length, the credential from the chosen psec (with
   `PMIX_PSEC_SERVER_UID`), and the info blob packed in the chosen bfrops
   and buffer type - the rest of the message.

The server sets `pnd->offered` once it has sent its choice, puts the
connection back on its read event under the same
`ptl_base_connect_ack_timeout`, and reads the credential with the same
`read_connect_ack`. `accept_client`, `accept_tool` and
`ask_about_tool` skip their module assignment for an offered connection.
The replies after that are unchanged. The blocking path is
`local_handshake`; the event-driven one adds the `PMIX_CNCT_OFFERING`,
`PMIX_CNCT_CHOICE_STATUS`, `PMIX_CNCT_CHOICE_LEN` and `PMIX_CNCT_CHOICE`
states.

Over TCP (peers of earlier releases only), the payload layout, built by
`construct_message` in `ptl_base_fns.c` and parsed by
`pmix_ptl_base_connection_handler`:

| # | Field | Macro |
|---|-------|-------|
| 1 | psec module name | `PUT_STRING` / `GET_STRING` |
| 2 | credential length | `PUT_U32` / `GET_U32` |
| 3 | credential bytes | `PUT_BLOB` / `GET_BLOB` |
| 4 | connector flag (`pmix_rnd_flag_t`) | `PUT_U8` / `GET_U8` |
| 5 | flag-dependent identity: uid/gid and/or procid | see the switch in both files |
| 6 | version string | `PUT_STRING` / `GET_STRING` |
| 7 | bfrops module name | `PUT_STRING` / `GET_STRING` |
| 8 | buffer type | `PUT_U8` / `GET_U8` |
| 9 | gds module name | `PUT_STRING` / `GET_STRING` |
| 10 | optional packed `pmix_info_t` blob (the rest of the message) | `PUT_BLOB` / `GET_BLOB` |

**This order is frozen.** Per the top-level interoperability rules it is
append-only — never insert, never reorder — and the `PUT_*`/`GET_*` pairs
are deliberately written to be read side by side so a change to one that
is not mirrored in the other is visible. `test/unit/ptl_handshake.c`
drives the pair directly and will catch the drift.

### Version floors

**A server accepts peers from v2.1 on; a client or tool connects only to
a server from v3.2 on.** Both are enforced here, by version, before
anything is read that depends on it. **Neither end takes a peer on
another host**: a process does not dial a server at an address that is
not its host's (`pmix_ptl_base_server_on_host`), and a server refuses a
TCP peer at one.

- The connection handler refuses a peer whose version string says v1.x
  or v2.0 (`unsupported-client-version`), and sends it `PMIX_ERR_OUTDATED`
  in the status slot every client reads first. The old client cannot name
  the code, but it fails instead of carrying on. A v1.x peer cannot reach us
  anyway - it speaks only `usock` - but a v2.0 peer can, through a
  rendezvous file, and its handshake ends at the version string: no wire
  format, no buffer type, no datastore. The buffer type is the fatal
  one. It cannot be inferred, the server's default depends on whether
  *it* was built with debug, and a mismatch misreads the peer's very
  first message. That, plus a get reply the 2.0 client could not unpack
  even with the types forced to agree, is why 2.0 is refused rather than
  served. A version that parses as major 0, or does not parse - a
  component that is not a number, or one past 254 - is no release at
  all, and is refused as malformed (`PMIX_ERR_BAD_PARAM`). Each
  component is read as a number of any width and only then compared
  with 254, so "263" is refused rather than read as 7, and 255 - the
  `PMIX_*_WILDCARD` value that matches every release - is never one a
  peer can declare.
- **A peer of a release before `PMIX_PTL_LOCAL_MAJOR` (7) is a legacy
  peer.** Legacy support has two directions, each its own configure
  option and macro, and `PMIX_ENABLE_LEGACY_SUPPORT` is set when either
  is - only then are `ptl/tcp` and `bfrops` `v21` through `v61` built
  (their `configure.m4`s test `$pmix_legacy_support`):
  - **Legacy clients** - a server taking clients and tools of earlier
    releases. Taken only when `pmix_ptl_base.legacy_clients`: otherwise
    the handler refuses one with `PMIX_ERR_NOT_SUPPORTED`, on whichever
    transport it came. `legacy_clients` is settled at `setup_listener`
    from the `ptl_base_legacy_clients` parameter (`legacy_clients_param`)
    or `ptl_base_legacy_peers` (`legacy_peers_param`, which sets each
    direction the build has), both default false, and then
    `PMIX_SERVER_LEGACY_PEERS`. Asking for it by the parameter in a
    build without `PMIX_ENABLE_LEGACY_CLIENTS` (`--enable-legacy-clients`,
    off by default) fails the init (`legacy-clients-not-built`): the site
    sets it, and knows how its library was built. The host's attribute
    true asks such a build for nothing - it overrides the parameters,
    and is reported only at `ptl_base_verbose` level 1 - because a host
    cannot know how the library it runs against was built, and was
    otherwise told to leave the attribute out wherever it might meet one
    without the support. `ptl_base_legacy_peers` asks such a build for
    nothing too, so that "all the compatibility there is" is safe to set
    anywhere.
  - **Legacy servers** - a client or tool connecting to a server of an
    earlier release (v3.2 on). Built only with `--enable-legacy-servers`
    (`PMIX_ENABLE_LEGACY_SERVERS`), and then needs no run-time setting:
    a server of an earlier release the process is told of is connected
    to. `ptl_base_legacy_servers` (`legacy_servers_param`, or
    `ptl_base_legacy_peers`) only turns on the legacy walk - see
    `pmix_ptl_base_legacy_walk()`, which a server's own `legacy_clients`
    does not affect. In a build without it, `ptl_base_legacy_servers`
    set true fails a client's or tool's init in `pmix_ptl_base_select()`
    (`legacy-servers-param-not-built`), as `ptl_base_legacy_clients`
    fails a server's; `ptl_base_legacy_peers` asks it for nothing. And
    `refuse_outdated()`
    refuses a server known to be of an earlier release
    (`legacy-servers-not-built`) and any TCP address
    (`legacy-servers-tcp`) - only such a server is reached at one -
    with `PMIX_ERR_NOT_SUPPORTED`, before any socket is opened.
    `pmix_ptl_base_select_compat()` asks first, so a file naming an
    earlier release is refused for that, not for having no wire format
    in common with a build that has only `v70`.
- **A peer of this release is taken only on the local socket.** On TCP
  the handler refuses it with `PMIX_ERR_LOCAL_URI_REQUIRED` (-77), beside
  the gate that keeps earlier releases off the local socket. The TCP
  listener exists for legacy peers alone, which are identified by the
  process holding the connection (see "Legacy peers are identified by
  their process" below); a peer of this release has the local socket,
  where the kernel names it directly. Only a server of this release sends -77, and only
  to a peer of this release, so no earlier release sees it. The peer's
  `server_status()` prints `local-uri-required-file` when the address
  came from a file (`pmix_ptl_base.source_file`, set by `tryfile`), and
  otherwise `local-uri-required-uri` naming the URI given
  (`pmix_ptl_base.source_uri` - set by the client path,
  `ptl_base_client.c`, from a `PMIX_SERVER_URI` directive or the
  environment - else a tool's `pmix_ptl_base.uri`). Both are reset by
  every connect. A unit test that used a
  peer of this release on TCP as a stand-in for an older one now claims
  an earlier release (`ptl_accept.c`'s `eff_version()`/`eff_bfrops()`), or
  expects -77 as the sign the peer got past its own check of the server
  (`ptl_tcp_server.c`, `ptl_unnamed.c`, `ptl_local_connect.c`).
- **A legacy peer names a wire format of its own release or earlier.**
  `wire_format_predates()` refuses, with `PMIX_ERR_NOT_SUPPORTED`, a
  connect-ack declaring a major release below `PMIX_PTL_LOCAL_MAJOR` whose
  `bfrops` component's version digit is greater than that major - `v70`
  from a peer declaring 6.1, say. No earlier release has such a
  component, so the claim and the wire format cannot both be true.
  `accept_client` checks it for a client and the tool path where the
  `bfrops` choice is read; `ptl_legacy_ack.c` covers both.
- **Legacy peers are identified by their process.** Under
  `PMIX_ENABLE_LEGACY_CLIENTS` only, every TCP client (`client_settled`)
  and every TCP tool (`ask_about_tool`, after `read_tool_info`) is looked
  for, **on a thread of its own** (`PMIX_PTL_LEGACY_SEARCH_THREAD`):
  - `legacy_search()` posts a `legacy_search_t` caddy to that thread's
    base; `legacy_search_run()` does nothing but the kernel reads -
    `pmix_util_getpid_tcp()`; for a peer that names a rank,
    `pmix_util_proc_getenv()`, then for a client `pmix_util_proc_start()`,
    then `pmix_util_pid_holds_tcp()` last - and thread-shifts back to
    `legacy_search_done()`. Every decision (`legacy_identity()` below,
    the token check, binding, logging, refusing) is made there, on the
    progress thread, and the connection goes on from the caller's resume
    function: `client_identified` or `tool_searched` -> `tool_identified`.
    The environment is read for every named peer, whether or not its rank
    has a token: that is the progress thread's to say, when the search is
    done.
  - Before that, `identify()` has the same thread look up who owns the
    connection (`cd->owner`, `pmix_util_getid_tcp()`), for every TCP
    client and tool. `legacy_search_done()` puts the answer on the
    scratch peer (`tcp_owner_asked`, `tcp_owner_rc`, `tcp_owner`) and only
    then calls `validate()`, whose psec modules read it with
    `pmix_ptl_base_tcp_owner()`. On Linux the look-up can read all of
    `/proc/net/tcp` and `tcp6`, and on macOS it is a full search, for a
    peer that has not been validated - so it is never made on the progress
    thread. A psec module must not call `pmix_util_getid_tcp()` itself.
  - One thread, one search at a time, in arrival order (libevent runs
    one priority's active events first in, first out). Nothing else runs
    on it. It is started with the TCP listener (`setup_listener`, only
    when `pmix_ptl_base.legacy_clients`), so a server that takes no
    legacy peers has no thread - `case_legacy_refused` checks.
  - Clients waiting for a search are counted (`legacy_client_searches`,
    up in `legacy_search`, down in `legacy_search_done`, zeroed with the
    list), and so are peers waiting for the look-up of their owner
    (`legacy_owner_searches`). The two have one cap between them, the same
    `pending_cap`, because they wait in one line: `identify()` refuses a
    peer that would pass it with `PMIX_ERR_OUT_OF_RESOURCE`, before the
    look-up, as `tool_settled` does a tool. A client keeps its place from
    the one to the other. A tool being searched for is on `tool_asking`
    and so already counts toward the tools' cap. Without it, each queued client
    held a descriptor the progress thread no longer kept in the kernel's
    backlog (`crowded_client` in `ptl_legacy_ack.c`).
  - A search whose peer has closed its connection
    (`pmix_ptl_base_sd_closed`) or whose handshake wait is over (the
    caddy's `deadline`, from `pnd->waiting` + `handshake_wait_time`)
    when its turn comes looks for nothing, and answers
    `PMIX_ERR_UNREACH` / `PMIX_ERR_TIMEOUT`, which `legacy_identity`
    passes on without `report_unidentified`. Otherwise a backlog of
    peers that gave up would each still cost a full search.
  - Only the progress thread touches the `legacy_searches` list. At
    finalize `pmix_ptl_base_stop_legacy_search()` (from
    `stop_listening`, after the progress thread has stopped) sets
    `legacy_search_stopping`, then *pauses* the thread, joining it. A
    pause is `event_base_loopexit`, which runs every callback already
    active before the loop returns - so without the flag every queued
    search would run in full; with it each not yet begun looks for
    nothing. Then it `event_del`s each caddy left (on either base: both
    still exist), tells its peer `PMIX_ERR_UNREACH`, releases it, and
    only then stops (frees) the thread. Stopping first would free the
    base a pending caddy's event still points into. A search stuck in a
    kernel read that never returns (an `environ` read of a process in
    uninterruptible sleep) holds the join, and so finalize: there is no
    safe way to abandon a running thread whose base is to be freed.
  - A tool being looked for sits on `tool_asking`, `asking` set, so
    `name_busy` holds a tool of its name in the queue behind it and it
    stays counted for its uid. `tool_searched` takes it off before going
    on, and kicks the queue only when a queued tool of its name is now
    free - the tool refused - so the queue is still passed over once per
    run (`case_tool_queue_scan`; an unconditional kick made it twice).
    `tool_identified` recomputes `host_timeout`, since the search spent
    some of the tool's wait. If the tool was refused after reaching
    `tool_asking` (`tool_decided` kicks), `tool_searched` sees
    `tool_queue_kicks` move and does not kick again.
  - The search looks at no more than `ptl_base_legacy_search_max_fds`
    descriptors (`pmix_ptl_base.legacy_search_max_fds`, default
    262144, 0 = no limit), and answers `PMIX_ERR_RESOURCE_BUSY` past it.
    The setting reaches `pmix_util_tcp_search_max_fds` only while the
    search thread runs - `start_legacy_search` copies it, `stop` puts
    back 0 - so a client or tool checking its server's owner over TCP
    (`check_peer`) is never limited. `report_unidentified` names the
    parameter, under a once-flag of its own, so an earlier refusal for
    another reason does not use the message up; a `RESOURCE_BUSY` from
    the last `pmix_util_pid_holds_tcp` is reported the same way, not as
    "no longer holds". On macOS psec native's owner lookup is the same
    capped search, and refuses first, with its own `search-limit`
    message - so on macOS the tests' limit cases end there, and on Linux
    in `report_unidentified`. That owner lookup still runs on the
    progress thread, in `validate`, and is a full scan of every process
    the server may describe.
  What `legacy_identity()` does with the result:
  1. `pmix_util_getpid_tcp()` finds the process holding the peer's end of
     the connection - the kernel's TCP table names the owner (and, on
     Linux, the socket's inode), then that owner's processes are searched,
     the pid the peer claimed first. Released clients claim none - only
     tools send `PMIX_PROC_PID` - so each legacy client costs a search of
     all its user's processes. Failure refuses the peer
     `PMIX_ERR_INVALID_CRED`, with `legacy-peer-unidentified` shown once
     per server (`report_unidentified`) - but not for
     `PMIX_ERR_OUT_OF_RESOURCE`, which says nothing about the next
     connection and must not use the one message up. The one exception:
     `PMIX_ERR_NO_PERMISSIONS` for a tool that names no rank
     (`named == false`, i.e. `host_names_tool()`) - a tool of a user this
     non-root server may not look at, let in by
     `PMIX_SERVER_ALLOW_FOREIGN_TOOLS` - is taken with `pnd->pid` 0 and
     `pid_from_kernel` false: it has no token to check, and the pid was
     only for the host. Its uid is still the TCP table's, from psec.
  2. That pid replaces the claimed one in `pnd->pid`, and
     `pnd->pid_from_kernel` is set. It is what the host is given as
     `PMIX_PROC_PID`/`PMIX_REQUESTOR_PID`, what the token is bound to,
     and - copied to `pmix_rank_info_t::pid_from_kernel` - what
     `pmix_server_verified_pid()` treats as verified for later requests.
  3. If the peer names a rank that has a token
     (`pmix_ptl_base_rank_has_token`), `pmix_util_proc_getenv()` reads
     `PMIX_PTL_TOKEN_ENV` from the environment that process was started
     with, `pmix_ptl_base_token_for()` takes the hex only if the value
     names this server, and `check_token_from()` checks it against the
     kernel pid (a client) or alone (a tool). An environment with no
     token is reported too (`report_unidentified` with the pid). After a
     good token, `pmix_util_pid_holds_tcp()` checks the process still
     holds the connection, so a pid reused between the search and the
     read is refused. The value read is wiped before it is freed. A
     client then binds the token at acceptance exactly as on the local
     socket.
  The order is deliberate: identification comes before the cheaper
  `wire_format_fits()`/`rank_connected()` refusals, as the token check
  does for a 7.0 peer, so an unidentified peer is not told whether its
  rank is connected.
  The client up-call also carries `PMIX_VERSION_INFO` for a legacy client.
  Without `PMIX_ENABLE_LEGACY_CLIENTS` none of this is compiled: no TCP
  peer is taken at all. The cost - a scan of the owner's processes and a
  read of one environment per connection - falls only on legacy peers.
- `pmix_ptl_base_make_connection()` refuses a server known to be older
  than v3.2 (`unsupported-server-version`) before opening a socket. Such
  a server accepts the connection and then leaves the client waiting on
  answers it never sends - `PMIx_Get` of a reserved key hangs. The
  refusal returns `PMIX_ERR_OUTDATED`, which a client's `PMIx_Init` treats
  as a failure rather than falling back to a singleton the way it does
  for a server it could not reach; a tool fails with it unless its
  connection was optional. It has to be its own code: the connect path
  already returns `PMIX_ERR_NOT_SUPPORTED` for a malformed URI, an
  unknown address scheme and a server's own rejection, all of which must
  keep falling back. "Known" matters:
  the version comes from `PMIX_VERSION` or the `PMIX_SERVER_URIxx` name
  for a client, and from the version line of a rendezvous file, whose
  absence means v2.0. A server reached through a URI handed over
  directly has no recorded version, and `PMIX_PEER_IS_EARLIER()` would
  call it "earlier", so the check reads the fields itself rather than
  asking that macro.

### Connection tokens (`ptl_base_token.c`)

`PMIx_server_setup_fork`'s body (`setup_fork_body` in
`src/server/pmix_server.c`) calls `pmix_ptl_base_make_token` - not
`pmix_ptl_base_setup_fork`, which pfexec also calls for the processes the
library starts itself, which get no token (pfexec unsets an inherited
one). `make_token` takes `PMIX_PTL_TOKEN_LEN` (16) bytes from
`pmix_util_random_bytes` (arc4random_buf, else getrandom, else
/dev/urandom), keeps them in `pmix_ptl_base.tokens` (a list of
namespaces, each a uint32 hash of rank to bytes) and puts
`<myid.nspace>.<myid.rank>;<hex>` in the child's environment as
`PMIX_PTL_TOKEN_ENV` (`PMIX_CONNECT_TOKEN`). A process with no valid rank
gets none, and an inherited one is unset. Preparing a rank again replaces
its token; `_deregister_client` and `_deregister_nspace` call
`pmix_ptl_base_drop_tokens`.

`_register_client` (`src/server/pmix_server_registration.c`) calls
`pmix_ptl_base_reserve_token`, which keeps random bytes nobody is handed
for a rank that has no token yet - so the two calls may come in either
order, and from registration on the rank is taken only with what
`setup_fork` hands out. It is not called for an entry the host's
registration adopts: the singleton `PMIx_server_init` registered from
`PMIX_SINGLETON`, or a process that connected first. Neither was
prepared, so neither has a token to present.

A client (`ptl_base_client.c`, after the URI is parsed and on the
singleton's system-server path) and a tool (`do_connect`, at `complete:`,
whatever route found the server) call `pmix_ptl_base_add_token` with the
server's nspace and rank: it adds the hex under `PMIX_PTL_TOKEN_KEY` only
if that is the name in the environment's value - never to another server.

The server reads it in `read_client_info`/`read_tool_info` (where it is
dropped, not passed to the host) and checks it with
`pmix_ptl_base_check_token` - a constant-time compare - for any peer of
`PMIX_PTL_LOCAL_MAJOR` or later, on any transport, before anything else
about the rank: in `client_settled`, and in `ask_about_tool` for a tool
that names a rank. A mismatch or absence for a rank that has one is
`PMIX_ERR_INVALID_CRED`; a rank with none is not checked. A peer of an
earlier release presents none, and its token is read from its process's
environment instead (`legacy_identity()`, above).

**A token is bound to the first client process that connects with it.**
Each kept token (`token_t`) carries a pid, 0 until bound, and when that
process started (`start_known` false where it was not read - then the pid
alone is compared). The start is read **only for a legacy client over
TCP**, whose token stays in its environment for its whole life: a 7.0
client scrubs it at `PMIx_Init`, so for it the read would buy little and
cost a `/proc` read per client. The search reads it
(`pmix_util_proc_start()`, before the last `pmix_util_pid_holds_tcp()`),
`legacy_identity()` keeps it in `pnd->pid_start` once the token checks,
and `client_identified` forgets it unless the token is not yet bound -
read when the process was found, not after the host's answer, when it
may have gone - and `bind_token` takes it as a pointer (NULL: not read). `check_token_from`
refuses a bound token from another pid, and from the same pid when the
start time recorded differs from the one read now or cannot be read now:
a process that took the pid after the bound one ended. Being out of
descriptors or memory is `PMIX_ERR_OUT_OF_RESOURCE` instead, passed on as
it is by the tool path too. Exec keeps the start time, so a program a
legacy client execs still matches. `client_settled`
calls `pmix_ptl_base_check_token_from` with the kernel's pid for a
local-socket connection (`kernel_pid`), else 0, and sets
`pnd->token_checked`; a token bound to another pid is
`PMIX_ERR_INVALID_CRED` there, before the host is asked - so ahead of the
`rank_connected` check, which a client from the bound pid can still meet.
A pid of 0 (a platform where `pmix_util_getpid` has no answer) is not
compared and binds nothing; a legacy peer's kernel pid
(`pnd->pid_from_kernel`) is compared and binds like a local-socket one. `client_answered` binds it at acceptance
(`pmix_ptl_base_bind_token`, only if it is unbound and the token the
connection presented is still the rank's). **Tools do not bind:**
`ask_about_tool` checks a tool's token with `pmix_ptl_base_check_token`,
then compares the kernel's pid - for a local-socket connection, or a
legacy peer's from `legacy_identity()` - with the binding, through
`check_token_from` again (the token itself was just checked, so a failure
there is the binding): a tool from another process is
`PMIX_ERR_EXISTS`, before the host is asked - the answer a tool on a live
rank meets, which `take_new_identity` answers. An unbound token, or a pid
of 0, is checked alone, and `tool_answered` binds nothing - so a tool's
earlier connection does not bind the token for a later client. Nothing a connection does unbinds it - not a finalize, not
a lost connection. `make_token` replaces it with an unbound one,
`drop_tokens` forgets it, and `_register_client` unbinds it
(`pmix_ptl_base_unbind_token`) when it updates a rank entry
that already exists. Every copy is zeroed before it is freed
(`pmix_ptl_base_wipe*`): the kept bytes, the pending connection's string,
its connect-ack blob, and the info arrays that carried it. On the
connecting side, `construct_message` packs the info - the token with it -
into a buffer that `release_packed` zeroes on every path out, and the
message itself is zeroed once sent or abandoned, by the blocking connect
(`send_connect_ack`) and the event-driven one (`cnct_send`,
`cnct_restart` and the op's destructor, which zeroes the token in the op's
info array too). Each goes through `pmix_ptl_base_wipe_released`, which
hands the zeroed buffer to `pmix_ptl_base_wiped_hook` when a test has set
it (`test/unit/ptl_local_connect.c`). A buffer the pack grows is
reallocated by `bfrops`, which does not zero the block it gives up.

### Every field of the connect-ack is checked as it is read

The connect-ack is parsed **before** the credential is validated - the
credential is one of its fields - so the parse makes no assumption about
what it is given. Everything past the parse waits for validation,
including the info blob (see "Validate first" in
[`../AGENTS.md`](../AGENTS.md)). It checks:

- The message size is bounded by `PMIX_MAX_CRED_SIZE` before anything
  is allocated for it, and the payload buffer is then grown only as its
  bytes arrive (`grow_payload`, below).
- The buffer type is `PMIX_BFROP_BUFFER_NON_DESC` or
  `PMIX_BFROP_BUFFER_FULLY_DESC`, over TCP as on the local socket, or the
  peer is refused with `PMIX_ERR_BAD_PARAM`: the first peer of a
  namespace sets the namespace's (`case_tcp_buffer_type` in
  `ptl_accept.c`).
- `GET_STRING` refuses a string it cannot copy, as well as one with no
  terminator in the bytes remaining.
- Every `GET_*` macro bounds itself against `cnt`, the bytes remaining.
  `GET_BLOB` in particular must check the caller's length against `cnt`:
  the credential length is a `uint32_t` off the wire, and a length
  larger than the bytes remaining is refused. The same check keeps `cnt`
  from underflowing, which is what keeps every later field inside the
  buffer. If you add a field, bound it the same way, and add the
  truncated case to `test/unit/ptl_handshake.c`.
- The optional trailing `pmix_info_t` blob (field 10) carries its own
  element **count** as the first thing `PMIX_BFROPS_UNPACK` reads out of
  it, and that count is off the wire too. Bound it against the blob's own
  byte length before handing it to `PMIX_INFO_CREATE` — a packed
  `pmix_info_t` is never smaller than a byte, so a count larger than the
  bytes received is malformed and is refused before anything is
  allocated from it. **Both**
  the client path (`read_client_info`) and the tool path
  (`read_tool_info`) parse this blob and both must apply the guard;
  the client path silently lacked it for a time. Check the unpack return
  on each step here as well — a corrupt blob is the normal way these fail.
- **Except one failure, which released versions send on every
  connection.** v4.1.0 through v4.2.2 counted the connector-flag byte
  twice when sizing the connect-ack, so the message ends with one zero
  byte after the gds name. Such a peer that sends no info has that byte
  where the blob would be, and unpacking a count from it reads past the
  end. Both parsers take a trailer under eight bytes as "no blob" without
  unpacking it (`PMIX_PTL_LEGACY_PAD_ONLY`) - the unpack's own error log
  otherwise printed a `PMIX ERROR` line for every such connection - and
  still treat `PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER` on the *count* as
  "no blob" (`PMIX_PTL_LEGACY_PAD` in `ptl_base_connection_hdlr.c`); every
  other failure is still refused. Making the count check strict once
  failed every v4.1 client's `PMIx_Init`. Only the `xversion (v4.1)` CI
  leg noticed; `test/unit/ptl_legacy_ack.c` now sends that exact message.

Similarly, the peer's version string is parsed by
`pmix_ptl_base_parse_version`, which tolerates any number of components
— a peer is under no obligation to send three — and text after the last
number ("7.0.0a1"), but refuses (`PMIX_ERR_BAD_PARAM`) a component that is
not a number or is past 254. `PMIX_SET_PEER_VERSION`, which reads a
server's version from a rendezvous file or `PMIX_VERSION`, uses it too,
after a leading `v`, and takes such a string as no release (0.0.0).

## Inbound: accept to connected peer

Four functions, in this order, all on the progress thread - but for the
search for a legacy peer's process, which step 4 hands to a thread of
its own and resumes from (see *Legacy peers are identified by their
process*):

1. **`connection_event_handler`** (`ptl_base_listener.c`) — `accept()`,
   make the socket non-blocking, wrap the fd in a
   `pmix_pending_connection_t` (`pnd`), put it on
   `pending_connections`, arm the connect-ack timer, and arm a one-shot
   **read** event on the fd. It does the minimum on purpose: a slow
   accept loop makes the OS start refusing connections. See *The inbound
   connect-ack never blocks the server's progress thread*.
2. **`pmix_ptl_base_connection_handler`** (`ptl_base_connection_hdlr.c`)
   — runs each time the socket is readable until the whole connect-ack
   has arrived, then takes the `pnd` off the pending list, flips the
   socket to **blocking** for the few words of reply it will write,
   parses the connect-ack with the `GET_*` macros - on the local socket,
   first answering the offer and waiting for the credential (see *The
   connect-ack*) - and splits: a **simple
   client or singleton** to `accept_client`, anything else (tool,
   launcher, scheduler) to `accept_tool`.
3. **Settle the identity.** `validate` first refuses, with
   `PMIX_ERR_NO_PERMISSIONS`, a TCP peer whose address (`pnd->addr`,
   recorded at accept) is not this host's - not loopback, not one of its
   interfaces' (`pmix_ptl_base_addr_on_host`). It validates the
   credential on a
   *scratch* peer (`scratch_peer`), so a module that settles an identity
   rewrites nothing shared. A client is validated as its rank entry's
   registration - whoever made it - and must be that identity; a tool's
   claim is replaced by what the module establishes. On the local socket
   `accept_client` first compares the kernel's uid and gid for the client
   (`pnd->uid`/`pnd->gid`, from `answer_offer`) with the rank's, and
   refuses a mismatch with `PMIX_ERR_INVALID_CRED` before any module
   runs; `ptl_accept.c`'s munge case covers it, as root with a live
   `munged`. `validate` refuses a tool the foreign-user rule
   (`tool_user_ok`) turns away with `PMIX_ERR_NOT_SUPPORTED` before the
   module runs, by the uid the kernel gives - `pnd->uid` on the local
   socket, `tcp_owner` over TCP - so neither its credential nor its groups
   are looked at (`case_foreign_no_lookup`, `case_foreign_cred_unread`);
   `tool_settled` asks again of the identity settled on. Validation is a single synchronous call, and the next step
   is `client_settled` / `tool_settled`.
4. **Check, then ask the host.** Everything that can refuse runs before
   the up-call: registration, modules, wire format, foreign tools,
   membership of a known namespace. For a client, `accept_client` checks
   the modules it named before it looks up the namespace, and that the
   gds modules it named include the namespace's datastore once it has
   the namespace - and, over TCP, that the namespace's datastore is not
   `local_only`, and that the one it is given is not either
   (`pmix_gds_base_assign_module_for`; `case_tcp_not_shmem3` and
   `case_tcp_refused_by_shmem3`) - and
   `client_settled` compares the namespace's wire format
   (`wire_format_fits`) after validation and the token check;
   `case_tcp_other_rank` covers both over TCP. Then `client_connected2` (or the
   deprecated form) for a client, `tool_connected2`/`tool_connected` for
   a tool. Their callbacks (`client_host_cbfunc`, `cnct_cbfunc`)
   thread-shift to `client_answered` / `tool_answered`.

   **A tool's info carries only the identity its connection
   established.** `read_tool_info` drops what `server_sets` names and
   what `tool_drops` names - every `pmix_server_is_identity_key` key
   (`PMIX_REQUESTOR_PID`, `PMIX_REQUESTED_GRPID`) and
   `PMIX_REQUESTOR` - and `ask_about_tool` adds `PMIX_USERID`,
   `PMIX_GRPID` and, where the kernel reports a pid, `PMIX_REQUESTOR_PID`
   beside `PMIX_PROC_PID`. `client_identified` gives the same for a
   client. Both add `PMIX_IDENTITY_FROM_KERNEL`, always: `local_peer(pnd)`,
   so true on the local socket and false over TCP. It is a `server_sets`
   key. `test/unit/ptl_accept.c` covers both kinds of peer on both
   transports. The role keys are `server_sets` keys too:
   `tool_identified` adds `PMIX_LAUNCHER` / `PMIX_SERVER_SCHEDULER`
   (true, once) from `pnd->proc_type`, which the connect flag set, so the
   host is never told a role the server does not record - a plain tool's
   `PMIx_tool_attach_to_server` info may carry `PMIX_SERVER_SCHEDULER`
   for a server it hosts. `PMIX_SERVER_SYS_CONTROLLER` has no flag and
   passes through. The `PMIX_PROC_PID` a tool sends never goes
   on: over TCP it is only where `pmix_util_getpid_tcp()` looks first, and
   a tool whose process is not found (the `legacy_identity()`
   no-permission case) is given to the host with no pid. `pmix_server_add_requester_id` is not used on
   this path. `test/unit/ptl_exec.c` covers it with a real tool.

   **A value of the wrong type is ignored.** `read_client_info` takes
   `PMIX_PROC_PID`, `PMIX_REALUID` and `PMIX_REALGID` only as a
   `PMIX_PID` and `PMIX_UINT32`s, and `read_tool_info` passes on a real
   uid or gid only as a `PMIX_UINT32` (`case_real_ids`).

   **Tools of one name go to the host one at a time.** `tool_settled`
   checks only the credential and the foreign-user rule (a tool of a uid
   other than `pmix_globals.uid`, root's, and the `PMIX_USERID` the host
   gave `setup_listener` - `pmix_ptl_base.host_uid` - is refused
   `PMIX_ERR_NOT_SUPPORTED` without `allow_foreign_tools`), then appends
   the connection to `pmix_ptl_base.tool_queue`. `next_tool` takes, in
   order, every queued tool for which `name_busy` is false - no tool of
   its name on `pmix_ptl_base.tool_asking` (the tools the host is
   deciding on) or on `tool_late`; a tool that needs an identity is
   never busy, and one with `rank_to_assign` is given its rank by
   `assign_rank` just before the check - the lowest rank with no entry in
   the namespace that `name_held` says no tool ahead holds, so it is never
   busy either - dropping one whose socket has closed
   (`pmix_ptl_base_sd_closed`). It passes over the queue once, going on
   from the tool after each one it asks about, and starts again from the
   head only if asking took another tool off the queue: every removal
   goes through `dequeue_tool`, which counts it
   (`pmix_ptl_base.tool_queue_visits` counts the entries looked at, for
   `test/unit/ptl_accept.c`). `ask_about_tool` runs the rest:
   `place_tool`, the remaining-wait check, the rank check, wire format,
   gds, the info list, the up-call. The connection joins `tool_asking`
   (`pnd->asking`) just before the up-call (or the no-host path) and
   leaves it in `tool_decided`, which
   `tool_answered` calls first and every synchronous up-call failure
   calls; it starts the queue again from a thread-shifted event, never
   inline. `pcdes` takes the connection off `tool_asking` if it is
   released there. Tools asked about together can meet at acceptance:
   the rank re-check refuses the second of one name, and a tool joining
   a namespace that appeared meanwhile (`consolidate_nspace`) must be
   of the user of every rank in it (`nspace_is_users`).
   On an acceptance, `refuse_queued_conflicts` refuses queued tools
   naming the accepted name (`PMIX_ERR_EXISTS`) or its namespace as
   another uid/gid. `pmix_ptl_base_stop_listening` refuses what is still
   queued.

   **The host's answer has a deadline.** Every connection up-call
   carries `PMIX_TIMEOUT` (`pnd->host_tmo`, from `host_timeout()`: the
   server's `handshake_wait_time` less what the peer has waited for its
   current reply - since `pnd->waiting`, stamped at arrival; absent when
   0). A peer
   with none left is refused with `PMIX_ERR_TIMEOUT` before the up-call.
   `await_host` arms
   `pnd->timer` for that plus `PMIX_PTL_HOST_GRACE_SEC` just before the
   up-call; `host_answered` disarms it. `host_expired` (unless the
   answer is already on its way - `answered` set) marks the connection
   `abandoned`, sends `PMIX_ERR_TIMEOUT` and closes the socket, but
   cannot release it before the host answers. A client keeps its rank
   held through `connecting`; a tool that brought its name goes on
   `pmix_ptl_base.tool_late`, which `next_tool` consults
   (`name_held_late`, which compares the name a listed tool is known
   by - `tool_name`) to leave queued tools of that name waiting. The
   late answer reaches `client_answered`/`tool_answered`, which hand an
   abandoned connection to `late_answer`: a yes goes on to
   `release_not_connected`, anything else is released at once
   (`noticed`).

   **The host's `cbdata` is not the connection.** It is a
   `host_request_t` (`pnd->host_req`), made by `add_host_request` just
   before the up-call, which names the connection. An answer may come on
   any thread, and after the server is finalized, so `take_answer` reads
   the connection from the request under `host_requests_lock` and posts
   the event under it too. At finalize, with the progress thread stopped,
   `pmix_ptl_base_abandon_host_requests` tells the peer of every
   connection still undecided `PMIX_ERR_UNREACH` and releases the
   connection; a request not answered yet stays, naming none, and the
   answer frees it. Never hand a host `pnd` itself. Covered by the
   "at finalize" cases in `test/unit/ptl_accept.c`.

   **A yes that does not stand is reported - and the name stays held
   until it has been.** After the host accepts, every refusal goes
   through `refuse_accepted` (status, then `release_not_connected`), and
   every failed reply calls `release_not_connected` directly. That closes
   the socket and raises `PMIX_ERR_LOST_CONNECTION` naming the process
   (`pmix_ptl_base_report_not_connected`, with `noticed` as its
   callback) - unless `name_is_live`, when the event would name a live
   connection. The
   connection is released only in `noticed`, which runs once the host's
   handlers have been given the event (the notify call's callback, on a
   server; the chain's end, on a launcher). Until then it keeps the
   name: a client, and a tool on a rank it was counted on, by
   `connecting`, which is therefore given back only at acceptance (or
   by the destructor); any tool by being on `tool_late` (`late_listed`).
   Releasing first and raising the event on a timer let a connection
   accepted under the name in between be the one the event named. Tools
   with no identity from the host have no name to report.

   **One connection per rank.** A client connecting as a rank that
   already has a live connection (`rank_connected`: in the clients array,
   not finalized, socket open) or one still waiting on the host
   (`info->connecting`, counted from the up-call until the answer, given
   back by `pnd`'s destructor on any refusal) is refused with
   `PMIX_ERR_EXISTS`. The decision is made once, before the host is
   asked, so the host is never asked about a second connection. A
   finalized tombstone and a lost connection are not live, so a process
   that initializes again, or comes back after its connection dropped,
   is accepted. No pid is compared: a second connection from the live
   one's pid is refused like any other.
   `rank_connected` looks at each live socket it finds
   (`pmix_ptl_base_reap_if_closed`): one that has closed, or been reset,
   before its receive handler ran is handled as lost there and then, so
   a rank whose process died is not refused when it connects again
   before the server has read the close. Only end of file, `ECONNRESET`,
   `ENOTCONN` and `EPIPE` count as closed: a socket with unread data on
   it, or any other error, counts as live. A tool is
   held to the same rule: `ask_about_tool` checks
   the rank entry it will join when that is known before the up-call (one
   found for a tool the host launched, which it then counts in
   `connecting`, or the entry its namespace lists for the rank it named),
   and `tool_answered` checks again once the entry is final. On the
   tool's side, `pmix_ptl_base_make_connection` answers
   `PMIX_ERR_EXISTS` for a tool that took its rank from the environment
   (`PMIX_PROC_CLIENT_TOOL`/`CLIENT_LAUNCHER`, and its name equal to
   `PMIX_NAMESPACE`/`PMIX_RANK` - a name its caller gave it is kept) by
   `take_new_identity`: it drops the client bits and its name, so
   `pmix_ptl_base_set_flag` picks `NEEDS_ID`, and connects once more. A
   failure of that second connection is reported as `PMIX_ERR_EXISTS`,
   the reason the tool needed it. Only during `PMIx_tool_init`
   (`pmix_globals.initialized` unset) - an attach after init never
   changes an identity the caller already has, so the event-driven
   connect has no such step. The client bit is set in `do_connect` only
   for a tool that has a name: one with the server's address but no
   `PMIX_NAMESPACE`/`PMIX_RANK` asks for an identity. A scheduler with no
   name asks for one too (`PMIX_SCHEDULER_NEEDS_ID`, the local socket
   only: `legacy_flag` sends a server of an earlier release the empty
   `PMIX_SCHEDULER_WITH_ID` those releases send). `check_named` takes an
   empty name under `PMIX_TOOL_CLIENT`, `PMIX_LAUNCHER_CLIENT` or
   `PMIX_SCHEDULER_WITH_ID` - what earlier releases send - as a request
   for an identity that is not read back (`id_unsent`). A tool, launcher
   or scheduler naming a namespace and an invalid rank keeps the
   namespace and gets `rank_to_assign` (a `*_CLIENT` flag becomes
   `*_GIVEN_ID`: an invalid rank is not a registered one); `place_tool`
   refuses it `PMIX_ERR_EXISTS` in a namespace that is not
   `self_started`, and `tool_answered` sends the rank after the first
   status to a peer of `PMIX_PTL_LOCAL_MAJOR` or later only. On the tool's
   side `pmix_ptl_base_set_flag` sends a namespace with any rank,
   `rank_given_back` (local transport only) says the rank comes back -
   read in `pmix_ptl_base_tool_handshake` and in `cnct_field` alike, or
   the two paths disagree on the reply - and `legacy_flag` turns
   `PMIX_RANK_INVALID` back into `*_NEEDS_ID` for a server of an earlier
   release, which gives no rank. `attach_complete` copies a rank given at
   attach into `mypeer->info`, `myidval` and `myrankval`. Any other
   connect-ack that names itself with an empty namespace, or a client
   with an invalid rank, is refused (`PMIX_ERR_BAD_PARAM`) - an empty
   namespace is a wildcard to `PMIx_Check_nspace`. `ask_about_tool` checks the rank before the
   wire format, so a tool on a client's rank is told the rank is taken.
5. **Accept.** Only now does anything shared change: the tombstone is
   reclaimed, the peer takes its clients-array slot and its namespace
   and rank entry, the namespace's modules and version are set, a
   namespace or rank entry built for a tool joins its list. The final
   replies go out and `activate` arms the steady-state events and
   flushes cached notifications.

**The status word a peer reads next.** A refusal at any step is
`refuse()`: one status word, then the connection is released. Which word
that is depends on how far the peer got - its first reply; or, for a
tool, the last reply after the identity replies. A tool's first reply is
sent only once the host has decided on it.

### The inbound connect-ack never blocks the server's progress thread

`pmix_ptl_base_connection_handler` runs **on the progress thread, before
the credential is checked**. Every client of this server waits while it
runs. It is not "only startup": that is true of the peer connecting, not
of the server, which reaches this code whenever a connection arrives. So
the connect-ack is never waited for:

- **The accepted socket is non-blocking**, set in
  `connection_event_handler` before anything reads it. An accepted
  socket inherits the listener's `O_NONBLOCK` on BSD-derived systems and
  never does on Linux, so do not rely on inheritance; a socket that
  cannot be made non-blocking is closed rather than used.
- **The pending connection is a one-shot read event**, not an
  immediately-active one. A connection that sends nothing — a tool
  suspended with ^Z between its `connect()` and its first send, for
  example — costs the progress thread nothing, and a peer that closes
  without sending still wakes the event,
  so the handler's error path reclaims the socket.
- **The handler reads what has arrived and keeps its place.**
  `read_connect_ack` fills `pnd->hdr` and then `pnd->msg`, counting bytes
  in `hdr_recvd`/`msg_recvd`, and answers `PMIX_ERR_WOULD_BLOCK` when the
  socket has nothing more; the handler re-arms the read event and
  returns. The header is judged against `PMIX_MAX_CRED_SIZE` on every
  pass over a complete header - before any payload is allocated from the
  length it names, and again before each resumed read runs to it. Only once the whole connect-ack is in does the handler take the
  payload, put the socket into blocking mode and parse.
- **The payload buffer grows as the payload arrives.** `grow_payload`
  first allocates `PMIX_PTL_ACK_FIRST_ALLOC` (4 KB) - or the header's
  length if that is smaller - and doubles the buffer each time it fills,
  up to the header's length, so a pending connection holds about what it
  has sent. The buffer is one byte longer than `pnd->msg_size` and zeroed,
  so the strings parsed from it are terminated; the old buffer is wiped
  before it is freed. Every buffer a pending connection holds is counted
  in `pmix_ptl_base.pending_bytes`, bounded by `ptl_base_max_pending_bytes`
  (`max_pending_bytes`, `size_t`, default 16 MiB, 0 for no limit). When
  a connection's next step would take the total past it, pending connections holding payload (never the one growing) are dropped
  with `PMIX_ERR_OUT_OF_RESOURCE` through
  `pmix_ptl_base_drop_pending_connection` until the step fits - those
  `pmix_ptl_base_pending_to_drop` picks, as at the pending-connection
  cap, and for the same reason: refusing the one that asked let whoever
  filled the limit keep everyone out. A connection is dropped itself when
  its buffer would pass the limit on its own, or its user would hold the
  most and has no other connection holding payload. The count is taken back by
  `pmix_ptl_base_uncount_payload` when the handler takes the complete
  payload to parse it, and by `pnd`'s destructor for a buffer still held -
  which covers a refusal, a peer that closed, the timeout, the cap, the
  byte limit and finalize alike. Do not free `pnd->msg` anywhere else.

A blocking read bounded by a receive timeout is **not** a substitute:
that was the intermediate version, and it still held the progress thread
for the length of the timeout whenever a connection sent part of a
connect-ack and stopped.

**`pmix_ptl_base.pending_connections`** holds every `pnd` whose
connect-ack is still arriving — `pmix_pending_connection_t` is a list
item for this. It is how such a connection is found again, and four
things take it off:

1. the handler, the moment the connect-ack is complete or has failed —
   before anything else can release the `pnd`;
2. `connect_ack_expired`, when `ptl_base_connect_ack_timeout` (seconds;
   default 5; 0 disables it) passes before the whole connect-ack has
   arrived. The listener arms that timer at accept. Without it an idle
   connection costs nothing but a descriptor, but it keeps that
   descriptor until finalize;
3. `pmix_ptl_base_stop_listening`, at finalize, which is what closes
   them when the timeout is disabled. Both finalize paths stop the
   progress thread first, so neither event can be running.
4. the accept handler, when the list is full. `pending_cap` is worked
   out by `pmix_ptl_base_start_listening` from
   `ptl_base_max_pending_connections`: a positive value is the cap, 0
   (the default) an eighth of the soft `RLIMIT_NOFILE`, and -1 none.
   At the cap the **oldest connection of the user with the most** is
   dropped to make room for the new one
   (`pmix_ptl_base_pending_to_drop`), so one user's connections never drop
   those of another who has fewer. `pmix_ptl_base.pending_owners` counts
   them, connections and payload bytes, by owner: the uid
   `peer_identity` gives as a local-socket peer is accepted, and one
   entry for every connection whose user is not known yet, which is all
   those over TCP. Put a connection on the list only with
   `pmix_ptl_base_add_pending` and take it off only with
   `pmix_ptl_base_remove_pending`, which keep those counts. (`case_pending_by_user`,
   `case_pending_bytes_by_user` in `ptl_accept.c`.) Tools waiting on the host (`tool_queue` and `tool_asking`,
   `pmix_ptl_base_waiting_tools()`) are not on this list and never
   count toward it, so they cannot crowd out connecting clients. They
   have a cap of their own, the same `pending_cap`: a tool that would
   make that many waiting is refused with `PMIX_ERR_OUT_OF_RESOURCE` as
   it is queued. A process that means to connect sends its connect-ack at
   once, so it is never the oldest. On the local socket that holds only
   because the handler moves a connection to the end of the list when it
   answers the offer: the peer then builds and sends its credential, and
   until then it was still at the place it was accepted in
   (`case_offer_not_oldest` in `ptl_accept.c`). Refusing the newcomer
   instead would let whoever fills the list keep everyone out for
   `connect_ack_timeout`, or for good with the timeout disabled. The TCP listener is loopback by default, so every peer there has
   the same address, and there is nothing to tell its users apart by until
   the owner has been looked up.

   A waiting tool's uid is known, and the waiting tools are counted per
   uid: a uid other than the server's (`pmix_globals.uid`), root's and
   the host's `PMIX_USERID` (`pmix_ptl_base_host_side_uid()`) may have at
   most a quarter of `pending_cap` waiting (`tool_share()`, rounded down,
   at least 1), and a tool of a uid at its share is refused with
   `PMIX_ERR_OUT_OF_RESOURCE` as it is queued, as one beyond the cap is.
   Such uids together may have no more than `foreign_tool_cap()` waiting
   - the cap less a quarter of it, rounded down, at least one kept once
   the cap is two - so that tools of other users, a quarter each, cannot
   between them fill the cap and keep out the host's side's; a tool past
   it is refused the same way. The server's uid, root and the host's
   `PMIX_USERID` are held to the cap alone. The total is
   `pmix_ptl_base.foreign_tools`, counted with the per-uid count below
   (`pnd->foreign_counted`). The per-uid count is
   `pmix_ptl_base.tool_uids` (`pmix_ptl_base_waiting_tools_of()`):
   `pmix_ptl_base_count_tool` sets `pnd->uid_counted` as the tool joins
   `tool_queue`, and `pmix_ptl_base_uncount_tool` takes it back, once -
   in `tool_decided` (answered, a synchronous up-call failure,
   `host_expired`) and in `pnd`'s destructor (any refusal, a tool dropped
   from the queue, finalize). `pmix_ptl_close` releases the tools the
   host still holds before it destructs the table.

Every drop sends the peer a status first - `PMIX_ERR_TIMEOUT`,
`PMIX_ERR_OUT_OF_RESOURCE`, `PMIX_ERR_UNREACH` at finalize - as every
refusal does.

All four go through `pmix_ptl_base_drop_pending_connection` or remove
the item themselves before the `pnd` can be released: releasing a list
item that is still on a list aborts a debug build.

**Nothing after the connect-ack reads from the socket either.** The
replies are a few words written into a socket nothing else has written
to, so they are sent with `pmix_ptl_base_send_blocking` and do not wait.
They have no time limit of their own: the socket is in blocking mode, no
`SO_SNDTIMEO` is set on it, and `connect_ack_timeout`'s timer was
disarmed when the connect-ack completed.
Validation reads nothing from the peer: no psec module runs a live
exchange (see "No handshake" in [`psec/AGENTS.md`](../../psec/AGENTS.md)).

`pmix_ptl_base_recv_blocking` still reports an `SO_RCVTIMEO` expiry as
`PMIX_ERR_TIMEOUT` rather than cycling - on a socket in blocking mode,
`EAGAIN`/`EWOULDBLOCK` is how `recv()` says the timeout expired, not "no
data yet". The *outbound* side depends on that: `handshake_wait_time`
bounds a client's or tool's wait for its server's replies.
`pmix_ptl_base_send_blocking` reads `EAGAIN` on a blocking socket the same
way, as an `SO_SNDTIMEO` expiry: `make_connection` bounds its sends with
one (`bound_sends`) for the length of the handshake, so a server that
stops reading a message larger than the socket can buffer ends the
connect with `PMIX_ERR_TIMEOUT`. The server's replies are sent with no
`SO_SNDTIMEO`, so nothing changes for them. `test/unit/ptl_send_timeout.c`
covers both readings and a tool's connect to a server that stops reading.

`test/unit/ptl_stalled_peer.c` runs every stall case with the timeout
**disabled**, so only the non-blocking read can pass them, and gives the
timeout's own job a separate case. `test/unit/ptl_recv_timeout.c` pins
the two readings of `EAGAIN` directly, over a socketpair.

### Ownership along that path — read this before editing

Most of the historical bugs in this directory were refcount and
list-membership mistakes on the failure paths, scattered over separate
`error:` blocks. The structure that replaced them is the invariant:

- **Until it is accepted, a connection holds everything in its `pnd`,
  and `pnd`'s destructor gives it all back.** The socket (`pnd->sd`), the
  scratch peer (`pnd->peer`, whose `sd` is kept at -1 so releasing it
  never closes the connection's socket), one reference each on the
  namespace and rank entry it will join (`pnd->nptr`, `pnd->rinfo`), the
  info array for the host (`pnd->info`), the trailing info (`pnd->blob`).
  So refusing a
  connection at any step is `refuse()` and nothing else - there is no
  per-step unwinding to get wrong.
- **Nothing a connection builds is listed until it is accepted.** A
  namespace built for a tool (`nspace_created`) is not on
  `pmix_globals.nspaces`, a rank entry built for it (`rinfo_created`) is
  not on its namespace's rank list, and nothing has touched an existing
  namespace's compat modules, version or cached wire format, or a rank's
  pid, `proc_cnt` or `peerid`. A refused peer leaves no trace, and in
  particular cannot fix its job's wire format.
- **Accepting hands each thing on and clears its field.** The peer goes
  to the clients array, the socket to the peer (`activate`), the
  references on the namespace and rank entry to the peer - and, for one
  that was built here, the reference becomes the list's when it is
  appended and the peer takes one of its own.
- **Re-check what the host may have changed.** A rank entry found for a
  tool before the up-call is checked again after it. The host runs code during
  its up-call and may deregister the job or the client, or another client
  of the job may connect and fix its wire format. `client_answered` and
  `tool_answered` check that the namespace is still listed, the rank
  entry still on it and the wire format still compatible before
  committing.
- **The rank's `proc_cnt` and `peerid` are shared bookkeeping**, changed
  only once the connection is accepted. `proc_cnt == 0` is the gate on
  reclaiming a finalized tombstone peer when the rank reconnects.

### One namespace object per name

The server resolves a namespace by scanning `pmix_globals.nspaces`, so
that list must hold exactly one `pmix_namespace_t` per name and every
peer must be using the object that is on it. Get this wrong and the
failure is quiet: half the library reaches a tool through one object and
half through the other, and whichever half loses sees an empty rank
list.

The tool path is the one place this is hard, because a tool that asks to
be given an identity has no name until the host's `tool_connected`
upcall returns — and that upcall is also the window in which the host
may register a namespace of its own under the very name it just handed
us. So the append is deferred to `tool_answered`, and when it happens it
has to reconcile against whatever appeared meanwhile. That is
`consolidate_nspace()`: if another object carries the name, the tool
joins that one and ours is dropped; a rank entry built for the tool is
then matched against that namespace's own, so a rank is never listed
twice. A tool that joins a namespace it named keeps that namespace's
name whatever the host answers - only a tool that asked for an identity
is given the host's.

Run it for **every** tool we created a namespace for. It used to run
only for a tool the server had already registered as a client, so a
self-started tool's object was never appended at all — reachable only
through its peer, with the reference held for the list stranded, while
`gds/hash`'s find-or-create built a second object under the same name
and put *that* on the list. `test/unit/tool_nspace.c` pins the property
by driving a real tool connection; note that the entry count alone does
not catch it, which the test says in a comment.

### Who may join a namespace

A namespace holds one of two kinds of process, never both:

- **Processes the host (or this server) started** - clients and
  tool-clients. Each was registered before it started: by the host's
  `PMIx_server_register_client`, or by `pmix_pfexec` when this server
  fork/execs it, or as the singleton this server was started for. Its
  rank entry has `host_registered` set, and its uid and gid are what a
  process connecting as that rank must be.
- **Self-started tools.** The first one's connection builds the
  namespace and marks it `nptr->self_started`; its rank entries are made
  from the identity each tool was validated as.

The connection handler enforces the split:

- A **client** attaches only to a rank with `host_registered` set, in a
  namespace that is not a self-started tool's (`accept_client`), and only
  once the host has registered the namespace: one whose `nlocalprocs` is
  still `SIZE_MAX` - a placeholder `register_client` made - takes no
  client, since a host registers a job before it starts the job's
  processes. One
  naming any other - no such namespace, no such rank, or a self-started
  tool's - is refused before its credential and token are checked, with
  `PMIX_ERR_INVALID_CRED`: the status a registered rank with a credential
  or token that does not match it gets. A tool-client's refusals below
  come after its credential is checked, and keep their own statuses.
- A **tool-client** (`PMIX_TOOL_CLIENT`/`PMIX_LAUNCHER_CLIENT`) is
  refused if its namespace is unknown or a self-started tool's, or its
  rank was not registered; otherwise it must be the rank's uid and gid
  (`place_tool`). Nothing is built for one. It presents its rank's token
  as a client does.
- A **self-started tool** naming an existing namespace may join it only
  if it is a self-started tool's, as its user (`nspace_is_tools`) - or,
  in a namespace whose processes the host or this server started, as the
  rank registered for it, with that rank's uid and gid. That is a launcher
  this server fork/exec'd connecting back under the identity pfexec gave
  it (PRRTE's debugger `indirect` example); the rank's token proves it is
  that process. No other rank of such a namespace is a tool's to take.
- `consolidate_nspace()` applies the rule when a namespace of the tool's
  name appeared while the host decided. One with no ranks - the host's
  registration of the tool's own job during the `tool_connected` upcall,
  which is what PRRTE does - is joined and marked `self_started`. One
  holding ranks is joined only if it is a self-started tool's; NULL
  refuses.
- A self-started tool whose namespace went while the host decided (the
  host deregistered it, or its last process left) gets a fresh one under
  the same name, as though it had found none. So does one whose
  namespace went at the rank check: `rank_connected` handles as lost a
  connection of the rank that has closed but not been read, and if that
  was the namespace's last process the namespace and the rank entry go
  with it (`pmix_server_tool_departed`). `ask_about_tool` then drops the
  entry it found and gives the tool a namespace of its own
  (`new_tool_nspace`) before the host is asked (`case_tool_back_unread`
  in `ptl_accept.c`).

The identity match is exact: the same uid and gid.

The registration side keeps the split too: `_register_client` refuses a
self-started tool's namespace, and a **full** `_register_nspace` of one
takes the name back - `release_nspace` tears the tool's namespace down,
closing any tool still connected in it, and the host's job is built
fresh. An update (`PMIX_NSPACE_UPDATE`, or the deprecated negative
`nlocalprocs`) leaves it be.

A self-started tool's namespace lasts only while one of its processes is
connected: `lost_connection` hands every departing peer of one to
`pmix_server_tool_departed` (`src/server`), and reports its lost
connection at once rather than after the event window. See
`test/unit/nspace_membership.c`.

**`_check_cached_events()` in this file is one of three replays of the
notification hotel, and it is not the one you are likely to be looking
at.** A newly-connected peer gets whatever it is a target of; so does a
peer every time it registers another handler
(`src/server/pmix_server_events.c`); and the live fan-out
(`_notify_client_event` in `src/event/`) delivers to peers already
registered. One peer can reach all three for the same event, so every
one of them must call `pmix_notify_mark_notified()` and neither send nor
decrement `nleft` when it answers true — otherwise the peer's handler
fires more than once and the event is evicted before its other targets
have seen it. The three must also agree on the wire form of a
`PMIX_NOTIFY_CMD`: command, status, source, info count, info array, and
**the range last** — a tool recipient defaults a missing range to
`PMIX_RANGE_LOCAL`, so omitting it silently downgrades the event. See
the event-registration-store section of
[`src/server/AGENTS.md`](../../../server/AGENTS.md).

## Outbound: connect_to_peer to connected peer

`pmix_ptl_base_connect_to_peer` (`ptl_base_connect.c`) is the tool and
server path; a client has its own, simpler one (`ptl_base_client.c`).

**A process of this release on its server's host uses the local socket.**
- A client, or a tool its server started, finds `PMIX_SERVER_LOCAL_URI`
  in its environment (`pmix_ptl_base_use_local_env`): the server's local
  URI, then `;<uid>:<gid>`, then - where the server has one - `:<dev>.<ino>`
  naming its user namespace (`pmix_util_userns_id`, read once at
  `setup_listener`). The client reads its own once, in `use_local_env`,
  and records `server_expect_userns`: same, other, or unstated - it never
  reads the server's `/proc`. A 7.0 rc client refuses the third field;
  `pmix_ptl_base_parse_local_uri` passes over anything after a further
  `:` (and takes an empty namespace field), so a later release can add
  fields without this one refusing them. It
  connects there instead of to the
  `PMIX_SERVER_URIxx` address - which `pmix_ptl_base_set_peer` still
  reads, for the server's wire format. `setup_fork` sets those to the TCP
  URI only when the server takes legacy clients, and to the local socket's
  URI otherwise. It expects the server to be that
  uid and gid (`pmix_ptl_base.server_expect_*`, for this connect only).
  A socket it cannot reach fails init with `PMIX_ERR_COMM_FAILURE` and the
  `local-unreachable` topic; there is no falling back to TCP.
- `pmix_ptl_base_use_local_env(server, &uri)` takes `PMIX_SERVER_LOCAL_URI`
  only when its `<nspace>.<rank>` is the one the `PMIX_SERVER_URIxx`
  value names: a server of an earlier release, started under one of
  this release, sets the other variables and leaves this one stale.
- A tool that finds a server through a file connects to its `local:`
  line when it has one for this host (`take_address`), else to the first
  line's TCP URI. The line is `local:<host>;<uri>`; a report file read on
  another host is left with the TCP URI, which is not that host's, and
  is not dialled. A singleton reaching a system server uses that file's
  `local:` line too.
- **Only a server on this host is dialled.** After `uri_to_addr`, both
  connect paths (`pmix_ptl_base_make_connection`,
  `pmix_ptl_base_start_connection`) call
  `pmix_ptl_base_server_on_host(addr, transport)`: the local transport
  always passes; a TCP address `local_addr()` does not call this host's
  is refused with `PMIX_ERR_UNREACH` and the `server-not-local` topic,
  before any `connect()`. A client's connect maps that `UNREACH`, as
  every failure to reach a server it was given, to
  `PMIX_ERR_COMM_FAILURE` (`ptl_base_client.c`): `UNREACH` is what makes
  `PMIx_Init` a singleton.
- **`local_addr()` is the tool side's "this host".** An address on the
  interface list (`pmix_ptl_base_addr_on_host`), or one an interface
  holds by the kernel's own list (`getifaddrs`), which names some the
  list made at init leaves out: an address added since, a secondary
  address on Linux, a point-to-point or link-local one on BSD (whose
  scope BSD writes into bytes 2-3 of the listed address; it is ours only
  with the scope id of the interface that holds it). An address the
  kernel holds may still lead elsewhere (a Kubernetes service address);
  the TCP table then has no answer and `check_server` refuses it. The
  server side (`validate()`) uses `pmix_ptl_base_addr_on_host` alone.
- **`pmix_ptl_base.uri` is reset at the start of every `do_connect`.** It
  holds a `PMIX_SERVER_URI`/`PMIX_TCP_URI` directive's value, and a later
  attach given none used to dial the earlier attach's URI
  (`tool_attach_nb`).
- **The server is checked before anything is sent.** Once the socket is
  connected - `make_connection` and `cnct_connected` alike -
  `pmix_ptl_base_check_server(peer, given, uid, gid, vouched, required)`
  asks the
  transport what the kernel says of the far end, and
  `pmix_ptl_base_judge_server()` decides - a function of the answer and
  the map files alone, so `ptl_check_server.c` tests it with fake maps:
  - **The answer is recorded.** `record_server_user()` puts the uid and
    gid the kernel gave in the server's `peer->info`, and `-1` for one it
    did not name: the gid over TCP, and both for a server taken only
    because its source vouches for it - not the 0 a new
    `pmix_rank_info_t` has, which is a user. A launcher, a server as well
    as a tool, reads them for a request from its own server
    (`pmix_server_peer_may_relay`).
  - **Can the answer be used?** Not when there is none - over TCP, no
    table (`PMIX_ERR_NOT_SUPPORTED`, which
    `pmix_util_getid_test_no_tcp_table` makes every answer in a test,
    and which `pmix_getid` also returns for a table that cannot be read)
    - nor when an id it gives has no entry in `/proc/self/uid_map` (or
    `gid_map`): one from outside our user namespace, shown as 65534.
    `pmix_util_id_to_parent`'s `PMIX_ERR_NOT_SUPPORTED` (no map file,
    as off Linux) counts as mapped. Nor is the overflow id itself
    (`pmix_util_overflow_uid()`/`_gid()`, from
    `/proc/sys/kernel/overflowuid`/`overflowgid`) in a user namespace
    whose map is not the identity (`pmix_util_id_map_is_identity`): the
    kernel shows every id from outside the namespace as that one, so it
    is unnamed even where a subordinate-id range gives it an entry, and
    no identity is matched to it. With the identity map it is an id like
    any other.
  - **Unusable:** taken only when `vouched` (`PMIX_PTL_SERVER_OK_VOUCHED`),
    else refused, `PMIX_ERR_INVALID_CRED`, with `server-unnamed` (TCP,
    no answer) or `server-unmapped` (an id from outside). A client (not a
    tool or singleton) is always vouched: its server is the one named for
    it.
  - **Usable:** the expected identity, if given, compared by
    `pmix_ptl_base_expected_id()`: in the server's own user namespace
    (`PMIX_PTL_USERNS_SAME`) the numbers as they are, in another only the
    ids `pmix_util_id_to_parent` translates the kernel's to, and with no
    word on it the numbers as they are only under the identity map. Both
    compares used to be tried, so a process of a child namespace whose
    number equalled the server's parent-namespace id passed. The map is
    one level, and a process cannot learn its namespace's parent
    (`NS_GET_PARENT` on its own is refused), so a client nested two or
    more namespaces below its server - rootless Podman with keep-id - is
    refused: decided 2026-12-17, as not a case met in practice. The two
    file-owner checks against the same identity
    (`pmix_ptl_base_named_file_vouches`, `pmix_ptl_base_search_owner_ok`)
    use the same function;
    otherwise our own uid, or one `ptl_base_server_access` allows
    (`users=a:b,groups=c:d`, resolved at open by
    `pmix_ptl_base_parse_server_access`; a bad value fails open). TCP gives
    no gid, so only the uid is checked there (`server-identity-tcp`).
  - **The uids the caller names replace the rule** (`PMIX_SERVER_UID`, a
    `pmix_ptl_uid_list_t`): one uid as a number, or a string of decimal
    uids separated by commas (`pmix_ptl_base_uid_list_parse`; an empty
    list or entry, a name, or a number that is no uid is
    `PMIX_ERR_BAD_PARAM`). Given, `judge_server` takes a server - where no
    starting server gave an identity - only when the kernel names one of
    them: our own user and `ptl_base_server_access` do not apply, and root
    is taken only if 0 is listed. Ralph, 2026-12-20: "we always do what the
    user tells us to do, not some hidden list" - it used to narrow,
    intersecting the uid with our own, `users=` and root, so a caller
    could not name a service account without also listing it in
    `ptl_base_server_access`. `pmix_ptl_base_judge_required()` still
    applies on top, for the identity a starting server gave: a server
    taken stands only when the kernel named a listed uid (else
    `WRONG_USER`, `server-identity`, its "want" naming the list); one
    taken only because its source vouched becomes `UNNAMED`
    (`server-uid-unnamed` - naming its file would not help, so the
    vouching help is not shown); a refusal stands. Asking for a system
    role (`trysystem`, the singleton's lookup) is not enough to take
    root: a system server is taken as any other.
    `pmix_ptl_base_root_requested()` (0 is listed) and
    `pmix_ptl_base_uid_taken()` (the list where given, else our own or a
    `users=` entry) ask the same of the globals, for the file and
    directory rules below; a search looks in the `pmix-user` directories
    of the listed uids in place of the `users=` ones, and a `groups=`
    entry takes a file of any owner only where no list was given. A
    `users=` entry naming root is the site's own choice and is taken like
    any other, where no list was given. The list is
    `pmix_ptl_base.server_uids`, parsed in `do_connect` (validated by
    `pmix_ptl_base_check_connect_directives`), copied into the
    event-driven op (`required`), and cleared by every connect like
    `server_expect_*`. `PMIx_server_init` hands its connect directives,
    this one included, to the connect it makes for
    `PMIX_CONNECT_TO_SCHEDULER` and the other connect directives.
    `PMIX_CAP_SERVER_UID_LIST` says a library has all of this.
  - Before any of that, over TCP: a far end `getpeername` cannot give -
    the server has closed the connection - is `PMIX_ERR_UNREACH`, with no
    help text; one at an address `local_addr()` does not call this
    host's is refused with `PMIX_ERR_UNREACH` (`server-not-local`) -
    another host, or another network namespace; a `PMIX_ERR_NOT_FOUND` is
    asked again (`check_peer()`'s `check_wait_t`), and any failure other
    than `NOT_SUPPORTED` then refuses the server (`server-unidentified`;
    `PMIX_ERR_NOMEM` is returned as is), including
    `PMIX_ERR_OUT_OF_RESOURCE`. Both connects ask again on the same
    terms, with the same delays (`CHECK_DELAY_USEC`): for as long as
    `handshake_wait_time` runs - or, with no deadline, ten times. A
    server still not listed then is, for the blocking connect, refused as
    unidentified (`server-unidentified`, `PMIX_ERR_INVALID_CRED`) - or,
    where it was the connect's own `PMIX_TIMEOUT` that ran out,
    `PMIX_ERR_TIMEOUT` - and
    for the event-driven one ends in `PMIX_ERR_TIMEOUT`, as any silent
    server does. A server that closes its end meanwhile
    (`peer_closed()`) is `PMIX_ERR_UNREACH` at once. The blocking connect
    sleeps between asks (`CHECK_WAIT`, `wait_listed()`, its deadline the
    what is left of the connect's `PMIX_TIMEOUT`, else `handshake_wait_time`
    from the first ask - `pmix_ptl_base_connect_left()`; `ptl_check_server.c`, with
    `pmix_util_getid_test_unlisted`). The event-driven one (`cnct_check()`)
    must not hold the progress thread: it asks once (`CHECK_ONCE`) and
    asks again from a timer while the connect's own deadline runs
    (`tool_attach_nb.c`), `CHECK_LAST` being the last with none. The asking again is not optional: our end is
    connected on the server's SYN-ACK, and the server's is not
    `ESTABLISHED` until its kernel has taken our ACK, which on loopback
    can come a moment later - until then macOS shows it in
    `SYN_RECEIVED`, and Linux and FreeBSD not at all, and Linux lists a
    connection still in the accept queue with inode 0 and the
    listener's owner, which `pmix_getid` treats as not found yet.
- **`vouched` is `pmix_ptl_base.server_release_vouched`**, carried with
  the connect like `server_expect_*` and reset by every connect. It
  says the address came from a source the user or the launcher answers
  for. It is set when:
  - the server that started us named itself in our environment
    (`pmix_ptl_base_set_peer`), whatever its release;
  - a URI was passed directly (`PMIX_SERVER_URI`/`PMIX_TCP_URI`), which
    is also how a launcher's `PMIX_LAUNCHER_RNDZ_URI` arrives. Only a
    local-socket URI gets this far: `do_connect` refuses a TCP one before
    any connection, `PMIX_ERR_NOT_SUPPORTED` with `tcp-uri-alone`, as a
    server of this release takes us on its local socket only and one of
    an earlier release needs the version its file gives;
  - the caller named the server's file (`parse_uri_file` - `file:<path>`
    or `PMIX_TOOL_ATTACHMENT_FILE` - not `parse_rndz_file`) and
    `pmix_ptl_base_named_file_vouches()` passes it:
    `pmix_ptl_base_rndz_file_sound()` (the file at the name - `lstat`
    dev/ino = the opened file's - with one name, a regular file, not
    group- or world-writable), and owned by the expected uid or a uid
    `pmix_ptl_base_uid_taken()` takes - the `PMIX_SERVER_UID` list where
    it was given, else our own or a `users=` entry. An owner from outside
    our user namespace vouches for nothing: it used to (a process inside
    a namespace cannot make such a file, so it was made outside), and
    was dropped 2026-12-20 - an id the process cannot name is no user it
    trusts, and the user who named the file can name the uid instead.

  A file found by a search, or at a fixed name, never vouches. What
  release a file names, and whether anything holds its lock, play no
  part. The version is still read: it chooses the wire format
  (`select_compat`), and a v3.2 to v6.1 server has no v70 to be spoken
  to with.

Both connect through `pmix_ptl_base_make_connection` (`ptl_base_fns.c`)
when blocking - its steps are below - and `pmix_ptl_base_start_connection`
(the `cnct_*` state machine, the same steps on the progress thread) when
event-driven:

```
uri_to_addr()               the transport whose scheme the URI has parses it
                            ("tcp4://host:port", "usock:///path") into a sockaddr
server_on_host()            a TCP address that is not this host's is not dialled
pmix_ptl_base_connect()     socket() + connect(), retrying
check_server()              the far end must be a server we may talk to
send_connect_ack()          construct_message() builds the blob
recv_connect_ack()          client or tool handshake, per our own role
                            assign the LOWER half of the dynamic tag space
```

then `pmix_ptl_base_complete_connection` records the server and arms the
steady-state events.

The discovery matrix in `connect_to_peer` is the bulk of that file: a
caller-specified connection **order**, an explicit URI, a rendezvous or
attachment file, a server pid, a server nspace, a session server's
rendezvous ID (`PMIX_SESSION_RNDZ_ID`), or a search for a session server.
Things to keep straight:

- **A session server is named by its rendezvous ID.** `setup_listener`
  refuses `PMIX_SERVER_SESSION_SUPPORT` without `PMIX_SESSION_RNDZ_ID`
  or, as the default, `PMIX_SESSION_ID` (`session-server-no-id`) before
  anything is made, and writes
  `<host>/session/<id>` - not optional, so a second server with the
  ID on the node fails on the held lock (`rndz-name-held`). The ID is the
  host's, for naming the file only, so a host - a DVM that makes one up -
  need not pass a value of its own as `PMIX_SESSION_ID`, the scheduler's
  ID of the session, which clients and tools read. A tool finds the
  server by `PMIX_SESSION_RNDZ_ID` only: `PMIX_SESSION_ID` to a tool
  means other things. A tool given an ID looks for that file through
  `trysearch`, exact. Told
  nothing, `trysessions` looks in the `<host>/session` directory of its
  own `pmix-user` directory only, taking every file there: one server is taken
  (`take_connection`, shared with `trysearch`), several are refused with
  their namespaces listed (`too-many-sessions`), and with legacy servers on
  and none found it falls back to the `pmix.<host>.tool` search for a
  server of an earlier release. A tool told nothing therefore does not
  find a server that is not a session server through its pid or
  namespace file. The default server namespace,
  when the host names none, is `pmix-server-<host>-<pid>`, so the file
  by namespace is one per server.

- **The session and namespace files belong to a namespace on a node, not
  to a server.** Every server of a namespace - a DVM's daemons - shares
  the namespace and the session's rendezvous ID, so two of them on one
  node (a daemon placed beside the DVM's controller) would both claim
  `<host>/session/<id>` and `<host>/ns/<nspace>`, and the
  second to start would fail on the held lock. The host picks which one
  tools are to find there and tells the other `PMIX_SERVER_RNDZ_DEFER`
  (`pmix_ptl_base.rndz_defer`): `write_tool_files` then writes only its
  file by pid, so its namespace and session lead a tool to the other.
  Nothing is detected - which server holds the names is the host's call,
  and a server not told to defer still fails on a held name as in any
  other role. `PMIX_CAP_RNDZ_DEFER` says the attribute is understood.

- **Where files are looked for is `pmix_ptl_base_rndz_dirs()`'s.** A
  search (`trysearch`) looks in each `pmix-user.<uid>` directory - our
  own, then our `$XDG_RUNTIME_DIR/pmix` (`pmix_ptl_base_runtime_dir()`),
  root's only when the connect requires uid 0 (`PMIX_SERVER_UID`), then
  each `ptl_base_server_access` user's - with
  `pmix_ptl_base_df_search_depth(..., 0)`, not below, collecting every
  match; a file `pmix_ptl_base_search_owner_ok()` refuses - owned by a
  user whose server `check_peer` would not take, root's included unless
  `pmix_ptl_base_root_requested()` - is dropped
  (`drop_unowned`, also in `trysessions`) before `check_connections`
  counts them, so another user's running server beside ours is not
  `too-many-conns` (`pmix_ptl_base_check_found`, `ptl_search.c`); a system role (`trysystem`, and the
  singleton's lookup in `ptl_base_client.c`) tries the system tmpdir the
  host named, else `/run/pmix` and `/var/run/pmix`, then root's and our
  own `pmix-user` directory, our `$XDG_RUNTIME_DIR/pmix` and the listed
  users', the first whose server is running wins - root's three only for
  root, or where `pmix_ptl_base_root_requested()`. Both use
  `pmix_ptl_base_find_system()`, which collects the sound files of owners
  this process takes and, where there are several, has
  `pmix_ptl_base_running_first()` move the first not found to be gone to
  the front: gone by its lock (`pmix_connection_t.gone`, noted rather than
  acted on for a file at a fixed name), or - another user cannot open the
  lock file, which is 0600 - because the local socket it would be
  connected to at answers `ECONNREFUSED` or `ENOENT`. That connection
  sends nothing, and is made only to a server that passed every other
  test: one it would not take is never connected to. One file alone, or
  all of them stale, is tried as it stands (`rndz_dirs.c`,
  `test_stale_system`).
  The old places - the whole system tmpdir walked `search_depth` deep,
  and the system tmpdir itself for a system role - are looked in only
  when `pmix_ptl_base_legacy_walk()`: legacy servers on. A
  `PMIX_QUERY_AVAIL_SERVERS` query (`pmix_ptl_base_query_servers`) uses
  the same directories, walking the system tmpdir only then, and not
  looking in a `pmix-user` directory below it twice.
- **A file found is believed only of its writer.** `parse_conn_file`
  passes over a file found by a search or at a fixed name that is not
  `pmix_ptl_base_rndz_file_sound()`, and records its owner in the
  `pmix_connection_t` (`owner_known`/`owner`). `take_connection`
  (a search, or a fixed name - the system roles) and the singleton's
  lookup set `pmix_ptl_base.rndz_owner_given`
  and `rndz_owner` from it, and the lookup by pid `rndz_pid`; all three
  are reset by every connect, and the event-driven connect copies them
  into the op (`claim`). `check_peer` then refuses a server the kernel
  names as another user (`server-not-file-owner`) or, on the local
  socket, another process (`server-not-file-pid`). A system role's file
  must also be `pmix_ptl_base_system_owner_ok()`: our own user's, a
  listed user's, or root's where `pmix_ptl_base_root_requested()`.
  `pmix_ptl_base_find_system` checks it for each directory's file and goes
  on to the next directory when it fails: a file at the
  system tmpdir owned by some other user would otherwise hide a system
  server's file in a later directory (`rndz_dirs.c`, as root).
- **The server's side is `write_tool_files`/`write_system_files` in the
  listener.** The tool files go through a descriptor from
  `pmix_ptl_base_open_user_dir()` (`write_rndz_file`'s `given_dirfd`),
  so they are made in the directory that was checked. When what is at
  the `pmix-user` name is not ours, they go in `$XDG_RUNTIME_DIR/pmix`
  instead - `open_runtime_dir()`: `XDG_RUNTIME_DIR` absolute, a
  directory of our euid nobody else can write, and `pmix` in it made or
  checked by `own_dir()`, mode 0700 - reported once
  (`rndz-dir-elsewhere`). Readers of our user look there after our
  `pmix-user` directory; tools of other users cannot reach it. With no
  such directory the one at the name is reported once
  (`rndz-dir-not-ours`) and its files are skipped, not fatal. A non-root
  system server's file takes the same path, through
  `pmix_ptl_base_open_system_dir()`. A host-named system tmpdir still
  goes through `open_dir` - made if missing, and held in `system_dir`
  for removal - as before; `/run/pmix`, `pmix-user` directories and
  `$XDG_RUNTIME_DIR/pmix` are never removed, except our own `pmix-user`
  directory in a system tmpdir we made (`remove_made_user_dir`): ours,
  as the tmpdir is, which cannot go while it is there. It goes only
  while it is an empty directory of our euid.

- **Every branch must produce a URI before jumping to `complete:`.**
  Falling through with a NULL `suri` reaches `setup_connection`, which
  dereferences it. "Optional" governs whether a failure is worth
  complaining about, not whether we have an address.
- **The info array the caller passed is theirs.** Copy before you carve
  a string up; a caller may legitimately hand us a string literal.
- **There is one parser for a server URI, and it splits at the last
  `.`.** A URI is `nspace.rank;tcp4://host:port`, and an nspace may
  contain dots of its own (Slurm's are `slurm.pmix.<jobid>.<stepid>`).
  `pmix_ptl_base_parse_uri` searches from the end for that reason. A
  second, inline parser in `connect_to_peer` searched from the front, so
  a tool given `PMIX_SERVER_URI` reached the right address and then
  recorded its server as `slurm`, rank 0 — and because
  `pmix_ptl_base_complete_connection` runs *after* the tool handshake, it
  overwrote the correct identity the handshake had just delivered. Call
  `pmix_ptl_base_parse_uri`; do not split one by hand.
  `test/unit/tool_nspace.c` gives its server a dotted namespace to hold
  this.
- **A list-valued directive may split to nothing.** `PMIx_Argv_split`
  returns NULL for `""` and `","`, so a `PMIX_CONNECTION_ORDER` of either
  used to fault indexing the result. An empty order means no preference.
- **Every directive `connect_to_peer` reads is vetted first, by
  `pmix_ptl_base_check_connect_directives()`, and nothing else in the
  loop validates.** They come straight from the caller of
  `PMIx_tool_init` or `PMIx_tool_attach_to_server`, and the string ones
  used to be read out of the union as pointers whatever they held — a
  `bool` in `PMIX_SERVER_URI`, `PMIX_TCP_URI`,
  `PMIX_TOOL_ATTACHMENT_FILE`, `PMIX_SERVER_NSPACE` or
  `PMIX_CONNECTION_ORDER` was a SIGSEGV. The check covers each
  directive's type, a URI that does not parse (address included — no
  name resolution, so it cannot block), two different servers named by
  nspace, a connection order entry that is not a connection target, and
  a `PMIX_TIMEOUT` that is not a count of seconds (a negative one, or one
  that is not a number). It acts on nothing, so a bad value is refused
  before any `pmix_ptl_base` global is overwritten. Add a new directive
  to it, not to the loop.

  **It is exported because "no connection was attempted" has to be
  decidable.** A malformed directive is `PMIX_ERR_BAD_PARAM` even when the
  caller asked for an optional connection, and `PMIx_tool_init` calls the
  check itself, before the attempt, to know that — `connect_to_peer`'s
  status cannot tell it, because a host refusing a tool may answer
  `PMIX_ERR_BAD_PARAM` too. See `src/tool/AGENTS.md`.

  After the check, the loop leaves through `badinput:` only for a failed
  allocation, and that must fail the call too: losing the copy of a URI
  or an attachment file does not stop anything, it silently falls through
  to discovery and can attach the tool to a different server than the one
  it named. `test/unit/tool_api.c` sends each directive a `bool`, both
  with and without `PMIX_TOOL_CONNECT_OPTIONAL`.
- **`pmix_attributes_lookup()` never returns NULL for a name.** It hands
  back the attribute's string value, or the input unchanged when it knows
  no such name — so "is it NULL?" tells you nothing. The connection-order
  check used to ask exactly that, which made its `unknown-attribute`
  diagnostic unreachable: a misspelled entry, an attribute that is not a
  connection target, or an entry with a space after its comma was
  skipped without a word, and the tool connected in some other order than
  the one it asked for. Test the result against the values you accept.
- **`connect_to_peer` hands back `*suriout` on every path**, failure
  included, so every caller frees it whether or not the connection was
  made.
- **`pmix_ptl_base_complete_connection` can fail, and does its failing
  first.** It copies the server's identity into the peer before it sets
  `pmix_globals.connected` or arms an event, and on failure closes the
  socket the handshake just finished on, since nothing will ever service
  it. Keep anything fallible above the `connected` flag. It sets the
  flag only for a peer that is `pmix_client_globals.myserver`: a tool
  attached to a server it did not make its primary is not connected
  (`test/unit/tool_servers`).

### Searching a directory for a server

`pmix_ptl_base_df_search` (behind `trysearch` in `connect_to_peer`) and
`query_servers` (behind `PMIX_QUERY_AVAIL_SERVERS`) search a directory tree
for `pmix.*` contact files. **That tree is the system tmpdir, which
defaults to `$TMPDIR` or `/tmp` and is shared by everything on the
node**, so the walk makes no assumption about what it finds there,
including what kind of file each entry is. These rules, each of which
was once broken:

- **Both searches are one walk, and it works by descriptor.**
  `search_files()` opens the directory it starts from and `walk_dir()`
  opens each entry from the directory it was listed in; what is then
  checked is the descriptor, by `fstat()`. Nothing is looked at by path
  first and opened after. What to do with a file is the caller's:
  `server_found()` for a tool, `query_found()` for the query, each handed
  a `conn_file_t` - the open file, its `stat`, and the directory
  descriptor and name its lock is looked for by.
- **No symbolic link is followed below the directory servers' own are made
  in.** `open_search_dir()` resolves that one - the system tmpdir,
  `$XDG_RUNTIME_DIR`, `/run`, `/var/run` - the ordinary way, since on
  macOS `/tmp` is a link, and opens each component below it `O_NOFOLLOW`
  from the one above, checking each one's owner. A path below none of
  them is resolved the ordinary way. In the walk, a link back up the tree
  would make it revisit everything below at every level until the path
  length ran out, and two of them made that exponential - the walk never
  came back.
- **Only a regular file is read, and only a wanted name is opened as a
  file.** Any other entry is opened only as a directory, and only where
  the walk may go deeper, so a FIFO or device of another program is never
  opened. A wanted name is opened `O_NONBLOCK | O_NOFOLLOW | O_NOCTTY |
  O_CLOEXEC` (`CONN_FILE_FLAGS`), and the type checked is that of the file
  opened. A file the caller
  named explicitly (`PMIX_TOOL_ATTACHMENT_FILE`, `file:<path>`, a fixed
  rendezvous name) is opened the same way: a FIFO, a device or a
  symbolic link at the name fails the read at once, with the
  `file-not-found` topic saying it is not a regular file, rather than
  holding `PMIx_tool_init`. Nothing in this tree or in PRRTE relies on
  following a link there: the report file the listener writes is itself
  written without following one. A named file is not refused for its
  size, only read no further than any server writes. The listener's
  check for an existing `PMIX_LAUNCHER_RENDEZVOUS_FILE` takes only a
  regular file at the name as one; anything else there is handled by
  `write_rndz_file` as for any role.
- **Only a directory of an accepted owner is read.** `search_dir_ok()`
  checks the owner of each directory opened
  (`pmix_ptl_base_search_dir_ok()`): root, our own user, a user whose
  server this process takes, or an id from outside our user namespace,
  counted as root as `pmix_ptl_base_check_tmpdirs()` counts it. The
  directory that servers' own are made in - the system tmpdir,
  `$XDG_RUNTIME_DIR`, `/run` - is not judged when the search is of one
  below it (`open_search_dir()`). So where a host gives a root server a
  system tmpdir another user owns, the files directly in it are not
  searched, nor is the walk for earlier releases' files made, though
  files are still written there and still found at their fixed names;
  root's `pmix-user.0` below it is searched as anywhere else.
- **A file's owner and soundness are checked before it is read**, by both
  searches: `query_found()` through `pmix_ptl_base_named_file_vouches()`,
  `server_found()` through `pmix_ptl_base_rndz_file_sound()` and
  `pmix_ptl_base_search_uid_ok()`. Soundness is judged by the `stat` of
  the open file alone: it was opened without following a link, so with
  one name it is the file at that name.
- **One search has one set of limits**, shared by every level it descends
  (`search_walk_t`, `walk_spent()`): entries per directory, bytes read,
  time (`PMIX_PTL_MAX_DIR_ENTRIES`, `PMIX_PTL_MAX_SEARCH_BYTES`,
  `PMIX_PTL_MAX_SEARCH_MSECS`). It ends with what it has found. The
  `search_max_*` fields of `pmix_ptl_base` hold them so that a test can
  lower them; they are not MCA parameters.
- **The descriptor read stays non-blocking.** Some files of a kernel file
  system are regular by their mode and have reads that wait; a read of one
  returns `EAGAIN`, and the file is taken as empty.
- **A candidate that cannot be read or parsed is skipped, not fatal.**
  The search used to return the first such failure, which hid any valid
  file `readdir()` happened to list after it — and a server killed while
  writing its file leaves exactly that behind. Only `PMIX_ERR_NOMEM`
  ends the walk.
- **The tool files form a tree, and no name repeats its path.** In the
  `pmix-user` directory (or `$XDG_RUNTIME_DIR/pmix`) they are
  `<host>/session/<id>`, `<host>/pid/<pid>` and `<host>/ns/<nspace>`
  (`PMIX_PTL_RNDZ_*_DIR`). The flat `pmix.<host>.tool.<nspace>` they
  replace put a host name and a namespace - each up to 255 characters,
  and in PRRTE's `prte-<host>-<pid>@0` the host twice - into one name,
  past the 255 bytes most file systems take for a name; a server with a
  long namespace on a long-named host failed `PMIx_server_init`. Now each
  component is held to its own limit, a namespace of `PMIX_MAX_NSLEN`
  fitting exactly. Writers go through `pmix_ptl_base_open_kind_dir()`
  (each level checked by `own_dir`, as the `pmix-user` directory is),
  readers through `pmix_ptl_base_rndz_kind_path()`; both answer nothing
  for a host name that cannot be a directory, and
  `pmix_ptl_base_rndz_name_ok()` keeps a namespace with a `/` or a
  leading `.` out of `ns/` - such a server has no file by namespace. The
  directories are left at finalize, as the `pmix-user` directory is,
  except where the server made the system tmpdir: `prune_rndz_tree()`
  removes the empty ones so the tmpdir can go. A legacy walk still looks
  for the names an earlier release writes, `pmix.<host>.tool.<pid>` and
  `pmix.<host>.tool.<nspace>`. A server that takes legacy clients writes
  those two names as well, flat beside the tree (`write_legacy_file()`,
  the `legacy_*_filename` fields): a tool before v7.0 searches for
  nothing else, and without them could find a server of this release
  only by its URI. They are optional - a name too long for the file
  system (checked against `_PC_NAME_MAX` before anything is made) or
  held by another server is passed over, never failing the init, so the
  long-name failure the tree removed does not come back through them -
  and the one by namespace follows `rndz_defer` as the tree's does.
  `rndz_dirs`'s legacy-names case pins it in a build with legacy
  clients. The query for available servers reads
  every file in the three kind directories, and the system roles' files
  by their fixed `pmix.` names, which are unchanged.

- **The file of a server that is gone is passed over.** A server that is
  killed or crashes leaves its file behind, and a tool's search compares
  the URIs of every match: one leftover next to a running server's file
  was `too-many-conns`, and a tool could not find a server it could
  reach. Beside each rendezvous file it writes, a server takes and holds
  a lock (`flock`, `LOCK_EX`) on a file of its own,
  `.<name>.lock` (`pmix_ptl_base_lock_name`, `pmix_ptl_base_take_lock`:
  mode 0600, ours, one name, and still the file at that name once
  locked), keeps the descriptor in `pmix_ptl_base.rndz_lockfd` until
  `pmix_ptl_close` removes both files, and says so on a `lock:flock`
  line. A file of the rendezvous tree has its lock at `.lock/<name>`
  in its own directory instead, and says `lock:flock-dir`: a namespace
  of 255 characters leaves no room for a dot and a suffix around it in a
  name. Which of the two a file uses is recorded per file
  (`rndz_lockdir`) for finalize, and the reader takes it from the line.
  Where `.<name>.lock` holds a file `take_lock` may not use - another
  user's, a link, a directory, one others can open: anyone can leave one
  in a host-named system tmpdir others share - `lock_at` answers
  `PTL_LOCK_NOT_OURS` and `take_lock` makes, `O_EXCL`, a lock of a name
  of its own, `.<name>.lock.<16 hex>` (`pmix_util_random_bytes`, eight
  tries at a clash), hands its name back in `*alt`, and the file says
  `lock:flock-at:<that name>` (`PMIX_PTL_LOCK_FLOCK_AT`). The listener
  says so once per process (`rndz-lock-elsewhere`) and keeps the name in
  `rndz_lockalt` for finalize, `pmix_ptl_base_lock_path()` building the
  path from it; a reader takes only a name
  `pmix_ptl_base_lock_alt_ok()` passes - beside the file, its own name in
  it, exactly 16 lower-case hex digits - and checks the file as it does
  the usual one. Not in the rendezvous tree, whose `.lock` directory is
  our own. The reclaim's shortcut - holding the lock the existing file
  names shows its server is gone - applies only when the lock line we
  would write is the one the file has (`rndz_reclaim_t.held`): holding
  the usual lock says nothing of a file whose lock has a name of its own,
  nor ours of one of its own of a file naming the usual one. A stale
  file's own-name lock is removed with it (`rndz_file_owner`'s
  `stale_alt`): no server takes that name again. `pmix_ptl_base_lock_state()` says GONE when a shared lock on it
  can be taken, HELD on `EWOULDBLOCK`, and UNKNOWN otherwise - no line,
  no lock file, one not the rendezvous file's owner's, one this process
  holds itself (never opened: closing a descriptor on it lets go of our
  lock where `flock` is done with `fcntl` locks, as over NFS). Why each
  part:
  - **Not the pid.** In another pid namespace - another container
    sharing the directory - a pid is another process or none.
  - **Not the rendezvous file itself.** It is world-readable for foreign
    tools, `flock` does not check the open mode, and anyone could queue a
    lock that the kernel hands them when the server dies, so that its
    file never looks gone and the next server never starts.
  - **A leading dot.** A name ending in `.lock` beside
    `pmix.<host>.tool.<pid>` matches every search's prefix, and a v6.1
    search stops at the first file it cannot parse.
  - **A free lock does not take a file.** A tmp cleaner can remove the
    lock file from under a running server; a new server then holds a
    fresh one. So the listener's reclaim (`rndz_file_owner`) takes a file
    as in use while its lock is HELD, whatever its pid, and otherwise
    judges it by its pid as before - a container restarted usually gives
    its server the old pid, which is our own.
  - **A held lock refuses the name.** `take_lock` answers
    `PMIX_PTL_LOCK_BUSY` when another server holds it (a reader's
    momentary `LOCK_SH` is waited out, up to 200 ms), and the server
    refuses the name (`rndz-name-held`) - whether that server's file is
    there yet or not: two servers starting at one name otherwise both
    went ahead, each removing the other's file. The one exception is
    `pmix.<host>.tool.<pid>`, which collides only across pid namespaces
    and is one of several names: it is not written.
  - **The lock file the reader checks is the one `take_lock` would
    take:** one name, mode 0600, the rendezvous file's owner. A hard link
    to some other file of that user, or a file others could open and
    lock, says nothing.
  - **Finalize removes each file only while it is the one we wrote**
    (`remove_rndz_file`, by the dev/ino in `rndz_dev`/`rndz_ino`), and
    the lock file only while it is the one we hold: another server can
    take a name from under us, and a tmp cleaner can remove a lock file,
    which says nothing either way. A directory the server made - the
    rendezvous file's, or the system tmpdir - goes only if it is empty
    after that (`remove_made_dir`): another server may have put its files
    there. Our `pmix-user` directory in a system tmpdir we made goes
    first, on the same terms (`remove_made_user_dir`).
  A search keeps a file whose lock is not GONE. Files larger than any
  server writes (`PMIX_PTL_MAX_CONN_FILE`) are not read, and every read
  of one (`pmix_ptl_base_getline`) comes out of a budget of that many
  bytes - a file can grow while it is read - with no more than
  `PMIX_PTL_MAX_TAG_LINES` lines past the positional ones. Where `flock`
  does not reach every reader - a tmpdir on NFS mounted `nolock`, or
  shared between a host and a VM - a lock held elsewhere reads GONE, and
  a child a host forks without exec keeps a dead server's lock held.

`test/unit/ptl_search.c` builds a directory holding each of these next
to one valid file and drives both walks under a watchdog.

### What a URI parse accepts

- **A transport takes only its own scheme.** tcp's `uri_to_addr`
  (`../tcp/ptl_tcp.c`) answers `PMIX_ERR_NOT_SUPPORTED` for anything that
  does not begin `tcp4://` or `tcp6://`, before any other check, so the
  base can ask the next transport.
- **The port is strict.** tcp's `uri_to_addr` accepts only a whole
  decimal field in 1..65535. It used `atoi()`, so `""` and `"x"` were
  port 0 and `70000` wrapped to 4464 — a mistyped URI connected to some
  other port instead of being refused. The IPv6 branch additionally
  never stepped past the `:` it split at, so every `tcp6://` URI came
  out as port 0; nothing noticed because IPv6 is disabled by default.
- **The rank is deliberately lenient — do not tighten it.**
  `pmix_ptl_base_parse_uri` reads the rank with `strtoull()` and no end
  check. v3.2 servers write the URI with `"%d"`, so a wildcard or
  invalid rank arrives as a negative number, and `strtoull()` wraps it
  back onto the same `pmix_rank_t`. A digits-only parse would refuse
  those servers, which are inside the interoperability floor.

## Only this host

A server takes connections from its own host only, and a process
connects only to a server on its own host. There is no exchange for a
peer on another host, and none of the remote-tool machinery (an
authentication file, a connector flag for it, bound credentials,
alternate listeners) exists any more.

- **The server** refuses a TCP peer whose address
  `pmix_ptl_base_addr_on_host` does not claim, in `validate()`, with
  `PMIX_ERR_NO_PERMISSIONS`, before the security module is asked. A
  connection on the local transport is always on this host. A host that
  sets `PMIX_SERVER_REMOTE_CONNECTIONS` true fails
  `pmix_ptl_base_setup_listener` (`remote-connections-not-supported`);
  false is accepted and changes nothing. The attribute is in
  `pmix_deprecated.h`: it has been in a release, so it stays defined.
- **The process** does not dial a TCP address that is not this host's
  by `local_addr()` (`pmix_ptl_base_server_on_host`, `PMIX_ERR_UNREACH`),
  and `check_server` refuses one it finds itself connected to anyway.
- **Which hosts are this host.** The server asks
  `pmix_ptl_base_addr_on_host`: a loopback address, or one on the
  interface list (an IPv4 peer arriving v4-mapped is unwrapped first). A
  link-local IPv6 address is ours only with the scope id of the
  interface that holds it. The process asks `local_addr()`, which also
  takes an address the kernel's own list says an interface holds. A TCP address that
  leads elsewhere through this host - a port forward, a proxy - reaches
  a server that sees its peer at an address not its host's, and is
  refused there.

## A process that execs loses its connection

Every socket the library creates or accepts is close-on-exec
(`PMIX_SOCK_CLOEXEC` where the platform has it, then
`pmix_ptl_base_own_socket`), so a program a process execs does not
inherit a connection it cannot use - a client's or a tool's, on the local
socket or over TCP. So is every file this directory opens: connection
files (`pmix_ptl_base_open_regular`), lock files, the listener's look at
an existing rendezvous file, and `/proc/<pid>/cmdline`
(`pmix_fd_fopen_cloexec`, which is `fopen` with the descriptor
close-on-exec - fopen's `"e"` mode is not portable; macOS ignores it). An exec therefore closes the process's connection,
and the server handles that in `lost_connection` like any other close:
the rank is lost at once, whether the process runs on or not. Nothing
keeps a rank for the program the process execs, and nothing lets a new
connection take a live one's place.

A peer of an earlier release leaves its socket open across an exec. Its
rank stays connected until the exec'd program exits, and a connection
that program makes for the rank meanwhile is refused as a second one.

`test/unit/ptl_exec.c` covers a real client whose process execs, over the
local socket and over TCP, and one that dies; `ptl_accept.c` covers a
connection that closes while its process runs on, and a second
connection from the rank's pid.

## Steady state

`ptl_base_sendrecv.c`. The framework doc describes the flow; the details
that bite:

- **No write may raise `SIGPIPE`.** A peer that resets while we write to
  it would otherwise end the whole process - a host or an application -
  and its signal disposition is not ours to set. So every socket PMIx
  creates or accepts goes through `pmix_ptl_base_set_nosigpipe()`
  (`SO_NOSIGPIPE`, where the platform has it), and every write passes
  `PMIX_PTL_NOSIGNAL` (`MSG_NOSIGNAL`): `send()` directly, and the
  vector writes through `pmix_ptl_base_writev()`, which is `sendmsg()`
  because `writev()` takes no flags. A new socket or a new write path
  needs the same treatment.

- **Descriptors travel with a message.** A buffer carries open
  descriptors (`pmix_buffer_t`'s `fds`/`nfds`, managed with
  `pmix_bfrops_base_buffer_add_fd()`, `_add_fd_ref()`, `_take_fd()`,
  `_copy_fds()`, `_own_fds()` and `_close_fds()`). A message's payload
  names one by its index in that list. Each entry is either the
  buffer's own - `add_fd` stores a duplicate, and the buffer's destruct
  closes it - or borrowed from a `pmix_fd_holder_t` (`src/util/pmix_fd.h`)
  the buffer holds a reference on (`fdrefs`), released instead of closed.
  Borrowing is for a descriptor many messages carry: gds/shmem3 sends
  each segment's that way, so a reply queued to a client that is not
  reading costs a reference, not a descriptor, and however many wait,
  the server holds one descriptor per segment. `copy_fds` borrows a
  borrowed entry again; `take_fd` hands the taker a duplicate of one; a
  send to ourselves turns them all into the buffer's own first
  (`own_fds`), since the delivered message holds plain descriptors.
  Every received descriptor is the buffer's own. They are how a server
  hands its clients what they may only open through it - gds/shmem3's
  segments - and they go only over the local socket, since `SCM_RIGHTS`
  is a Unix-socket facility; whoever attaches one decides that the peer
  is on it.
  - **Out:** `send_msg` attaches them to its `sendmsg` calls, at most
    `PMIX_PTL_FDS_PER_SEND` (253, Linux's `SCM_MAX_FD`) to a call. Each
    batch rides on the bytes of the call that carries it, so while
    another batch is to follow, a call carries one batch and one byte.
    `fds_sent` says how many have gone. The sender's copies are closed,
    and its references released, with the message's buffer once it is
    sent.
  - **In flight.** Linux counts every descriptor sent and not yet read
    against the sending user's open-file limit, and refuses a
    `sendmsg` past it with `ETOOMANYREFS` - nothing of that write goes
    out. `send_msg` answers `PMIX_ERR_OUT_OF_RESOURCE` for it, and the
    send handler takes the peer's send event off for
    `PMIX_PTL_FD_RETRY_SEC` (`fd_wait()`/`fd_resume()`), since the
    socket is still writable and the event would fire again at once.
    `send_ev_active` stays set while it is off, so a message queued
    meanwhile does not re-add it early and every teardown still finds
    it to clear; the timer re-adds it only if `send_ev_active` is still
    set and the socket open. `flush_sends` retries it as it does a full
    socket. A server starting many local clients at once - each connect
    reply carries up to about ten - meets it at a soft limit of 1024.
  - **In:** every read is a `recvmsg` with room for one batch, since a
    `read()` drops descriptors that came with the bytes it returns.
    `take_fds` collects them in the message, in the order they were
    sent - close-on-exec, with `MSG_CMSG_CLOEXEC` where there is one -
    and `process_msg` hands them to the buffer it delivers. One the
    callback takes (`take_fd`) is the callback's; the rest are closed
    with the buffer. A message nothing is posted for is closed with its
    descriptors.
  - **Only from one's own server.** A process keeps the descriptors that
    come from its server (`pmix_client_globals.myserver`, or a peer marked
    `upstream`); the message from any other peer - a server's client or
    tool - is delivered without them. On Linux that peer is read with no
    control buffer, so the kernel discards what it attached and never
    installs it: closing one can block (a FUSE file's flush waits on its
    daemon) and drops every record lock the process holds on that file.
    macOS installs descriptors even into a read with no control buffer,
    where nothing could find them to close, so there they are taken and
    closed (`PMIX_PTL_DISCARDS_UNREAD_FDS`). It installs those that do
    not fit in the control buffer as well, so the buffer has room for more
    than a sender may attach (`PMIX_PTL_FDS_PER_RECV`). The bytes of a
    connection request are read the same way
    (`pmix_ptl_base_recv_no_fds()`). A
    batch the kernel truncated (`MSG_CTRUNC`) from one's server loses the
    connection: the payload would name descriptors that are gone.
  - `test/unit/ptl_fds.c` covers it.

- **Tag space is split in half per connection** so the two ends of a
  bidirectional socket never collide. The side that *accepted* takes the
  upper half (set in the connection handler), the side that *initiated*
  takes the lower half (set by either connect path on completion). `UINT_MAX` is the
  wildcard the server posts to catch every client command.
- **A message can outlive its connection.** It is delivered by an event of
  its own, so the peer may have been torn down since it was read.
  `process_msg` drops a message whose peer is marked `closed`, except one
  from our own server or an `upstream` peer: what a server sent before it
  went away - an event, a reply - is still wanted.
- **A dynamic-tag recv is one-shot**; `process_msg` removes it after
  firing. The reserved tags below `PMIX_PTL_TAG_DYNAMIC` are persistent
  and are never removed.
- **`lost_connection` completes the lost peer's dynamic-tag recvs, and
  only that peer's.** It hands each an empty buffer so a blocked
  `SEND_RECV` caller unwinds, then takes it off the list. Three ways to
  get this wrong, all of which the code once did:
  - completing *every* peer's recvs. A tool can be attached to several
    servers and switch its primary with `PMIx_tool_set_server`, so the
    list holds recvs for more than one peer. Completing another server's
    recv answers a live request; its real reply then runs the callback a
    second time, on a caddy the first run freed.
  - completing nothing when the lost peer is not `myserver`. That is the
    tool losing a non-primary server, and every request outstanding on
    it waited forever.
  - leaving a completed recv posted. Nothing else removes it, and it
    points at a peer that may be freed and its address reused.

  The persistent recvs (notification, IOF, IOF flow control) have nobody
  waiting on them; giving them that buffer only makes them fail to
  unpack a message that was never sent.
- **A sendrecv that cannot be sent is still answered.**
  `pmix_ptl_base_send_recv` can find the peer's socket already closed —
  the connection dropped after the caller checked `connected`, before the
  thread-shift ran. It gives the callback the same empty buffer instead
  of dropping the request, which left a blocking caller waiting forever.
  The same goes for an allocation failure on that path.
- **A server's request to itself is a real round trip, and its two
  halves share a tag.** A server's `myserver` is its own peer, which has
  no socket, so `pmix_ptl_base_send_recv` posts the request through
  `pmix_ptl_base_post_loopback()` and the switchyard's answer comes back
  the same way — `PMIX_SERVER_QUEUE_REPLY` loops a reply to
  `pmix_globals.mypeer` back instead of queuing it. Each message records
  its kind in `pmix_ptl_recv_t.loopback`, and `process_msg` keeps them
  apart:
  - a `REQUEST` never matches a dynamic-tag recv. The reply recv for it
    is posted first, on the same tag, and prepended, so the request
    would otherwise be handed to the caller as its own answer.
  - a `REPLY` never matches the wildcard. One that nobody waits for
    would otherwise be read as a command, and the error that draws is
    itself a reply to ourselves — the two go round forever. An unmatched
    reply is dropped without an event.

  Three things broke this before: the closed-socket screen ran ahead of
  the loopback branch, so nothing was ever sent; the request matched its
  own reply recv; and the reply sat forever on a peer with no socket to
  send it on. A process with no server half answers a request to itself
  with the empty buffer instead — nobody would read it. Note that every
  API entry point gates on `connected`, which is false whenever
  `myserver` is `mypeer`, so no caller issues one today.
  `test/unit/ptl_loopback.c` pins each piece.
- **A header is read into the message, through its cursor.** The
  receive handler must resume a header that arrived in pieces. It once
  read into a local copy that each call restarted, so the first piece
  was lost and every later header was read from the wrong offset. A
  sender splits a header whenever its kernel buffer fills part-way
  through one — `send_msg` has a branch for exactly that.
- **The queue to a peer is bounded.** Nothing makes a peer read what it
  is sent, so a peer that asks and never reads the answers has them all
  queued for as long as its connection lasts. Every send to a peer is
  queued by `pmix_ptl_base_enqueue`, which adds its header and payload
  to `peer->queued_bytes` - the memory it holds (`buffer_charge`: the
  buffer's allocation plus the send and buffer objects, so a queue of
  short replies is charged what it holds, not its wire length) - and counts it in `peer->queued_fd_msgs` if
  its buffer carries descriptors (`nfds`, which does not change while it
  is queued); every one that leaves - sent, dropped by a flush, or
  dropped by `lost_connection` (`drop_queue`) - is taken out by
  `send_done`. Before any of the three send paths queues a message it
  asks `pmix_ptl_base_queue_full(peer, buf)`. Two bounds:
  - bytes: a message that would take what waits behind the message on
    deck past `pmix_ptl_base.max_queued_bytes`
    (`ptl_base_max_queued_bytes`, default 64 MiB, 0 for no limit). The
    message on deck is being written, so it is not counted: a peer
    reading a message larger than the bound is not closed by the next
    one;
  - descriptors: a message carrying descriptors when
    `PMIX_PTL_MAX_QUEUED_FD_MSGS` (16) such messages are queued. A
    descriptor sent by reference costs a reference, not bytes, but keeps
    what it names - a retired gds/shmem3 segment stays in memory while a
    queued reply holds it (see "Descriptors travel with a message").
    Hardcoded, not a parameter.
  A message past either is refused, `peer->queue_overflowed` is set,
  the `queue-bound` or `queue-bound-fds` help is shown once per process
  each, and the peer's socket is `shutdown`: its receive handler sees
  the close and handles it as the loss of the peer, and every message
  after is refused too. Two exceptions, for both bounds:
  - a message to a peer with nothing queued is always taken, whatever
    its size - job data for a large job can pass the bound alone;
  - a server of ours (`pmix_client_globals.myserver`, or a peer marked
    `upstream`) is never held to them: a client or tool has one server,
    and closing that connection ends the process's own session.
- **`flush_sends` has one deadline for the whole queue**,
  `PMIX_PTL_FLUSH_DEADLINE_USEC` (10 ms), in waits of at most
  `PMIX_PTL_FLUSH_RETRY_USEC`. It used to wait up to ten of those per
  message, so a peer reading just fast enough to finish each message in
  time held the progress thread for as long as it took to read them all.
  Whatever is still queued at the deadline is dropped.
- **`flush_sends` must not `FD_SET` a descriptor at or past
  `FD_SETSIZE`.** `FD_SET` does not check, and a server hosting a few
  hundred local procs has descriptors well past 1024. Such a socket just
  waits out the retry interval.
- **Loopback bypasses the socket entirely.** A send whose peer is
  `pmix_globals.mypeer` goes through `pmix_ptl_base_post_loopback()`.
  A one-way send (kind `NONE`) matches like anything off a socket; that
  is how a server receives its own IOF.
- **`send_msg` handles partial writes** by tracking `hdr_sent` plus the
  `sdptr`/`sdbytes` cursor; `EAGAIN` returns `PMIX_ERR_RESOURCE_BUSY` and
  the event refires. Do not simplify this into a single `write`.
- **Two size limits apply before and during a send.**
  - A buffer larger than `UINT32_MAX` is refused before it is queued
    (`PMIX_PTL_MSG_TOO_BIG`, on all three send paths). The header holds
    the payload length in 32 bits; framing one anyway truncated the
    length, and the peer read the rest of the payload as the next
    message. A refused sendrecv is answered with the empty buffer.
  - No single `writev` carries more than `pmix_ptl_base.max_write`
    (`INT_MAX`). macOS refuses a larger one with `EINVAL` instead of
    writing part of it, which dropped the connection on any message over
    2 GB. `send_msg` loops over capped writes, and waits on the socket
    only after a genuinely short one. `read_bytes` caps each `read()`
    the same way. `max_write` exists for `test/unit/ptl_sendrecv.c`,
    which lowers it to drive the chunking with a small message; it is
    not a tuning knob.
- **A received message is allocated as its bytes arrive, not from its
  header.** `nbytes` is what the sender says it will send. `recv_grow`
  allocates the first `PMIX_PTL_RECV_FIRST` (1 MiB) - or the whole
  message, if smaller - and doubles the region each time `read_bytes`
  fills it, up to `nbytes`; `rdalloc` is how much is allocated so far.
  The payload used to be `malloc`ed and `memset` to the full `nbytes` on
  the header alone, so a header naming 4 GiB made 4 GiB resident before
  a byte of it had arrived - which is the only reason a size limit was
  ever needed to keep memory in step with what is received. The limit
  (`bfrops_base_max_unpack_size`) is now an optional ceiling and is still
  checked against `nbytes` before anything is allocated.
  `test/unit/ptl_sendrecv.c` holds a header naming 64 MiB against the
  memory its first few MiB cost.

## The listener

`pmix_ptl_base_setup_listener` takes the directives that are not a
transport's, has the highest-priority transport that listens open the
socket (`pmix_ptl_base_listen`), publishes the URI into `gds`, and drops
rendezvous files. The tcp transport (`../tcp/ptl_tcp.c`) picks the
interface (a loopback one, or none), binds, and makes the URI.

- **A scheduler or a system controller serves tools without being told
  to.** Only tools reach those roles, so `setup_listener` sets
  `tool_support` for them when the host passes no
  `PMIX_SERVER_TOOL_SUPPORT`, and fails the init
  (`role-needs-tool-support`) when the host passes it false - a host's
  explicit answer is not overridden. `ptl_accept.c` covers both, for
  each role.
- **The TCP listener is on a loopback interface, or nowhere.** It is
  opened only for legacy clients. A loopback candidate must carry a
  loopback address (`pmix_net_islocalhost`): any other address on a
  loopback device counts as public, and tcp never takes a public one -
  directives that leave no loopback interface fail the init
  (`no-loopback-interfaces`). `PMIX_SERVER_REMOTE_CONNECTIONS` set true
  fails it too (`remote-connections-not-supported`).
- **Never put a second address in the URI itself, in
  `PMIX_SERVER_URI`/`PMIX_MYSERVER_URI`, or in the `PMIX_SERVER_URI*`
  environment variables**: every released parser (`parse_uri` wants
  exactly two `;` fields, `setup_connection` one `host:port`) refuses it,
  and a client refused that way silently runs as a singleton. Likewise
  never write an extra *file* per address - tool discovery compares the
  URIs of every matching file and refuses (`too-many-conns`) when they
  differ.

- **A process that finds a server through a file learns from it what to
  speak.** The connect message names one wire format (bfrops component)
  and one security mechanism (psec component), and the server takes them
  or drops the connection - it never answers with what it would accept.
  A client is told by its environment (`PMIX_SERVER_URIxy`,
  `pmix_ptl_base_set_peer`); nothing starts a tool, so the server writes
  `PMIX_PTL_BFROPS_TAG` (`bfrops:`) and `PMIX_PTL_PSEC_TAG` (`psec:`)
  lines - its active components, in priority order, as its MCA
  parameters left them - after the other lines of every rendezvous file
  and the report-URI file. Older readers ignore them. Wherever a file is
  read (`tryfile`, `trysearch`, and the client's look for a system server),
  `pmix_ptl_base_select_compat()` takes the highest of ours the server
  lists, keeps our psec if the server lists it, and refuses to try at all
  (`no-common-module`) when there is no match. For a server too old to
  write the lines it falls back to the server's version - the highest of
  our formats named for a release no later than the server's - which a
  restricted server can make wrong; that is the legacy case only. Its
  security mechanism is then munge if we have it, else native; with
  neither, the connection is not attempted. A bare
  URI carries neither, so we send our newest, as always; if the server
  then closes without sending a status, `hint_closed_no_reply()` (both the
  blocking and the event-driven reader) suggests `file:<path>`, once, and
  only when the server's version is unknown. The choice goes
  on the server's peer, and on ours only for the primary server - which
  is why `construct_message` builds the connect message from the
  server's peer, not from `pmix_globals.mypeer`. `test/unit/ptl_search.c`
  covers the parse and the selection, `test/unit/ptl_listener.c` the
  lines a server restricted to `v41,v21` writes.

- **The port scan opens a socket per attempt.** Close it before moving to
  the next port, and detect the case where the whole range is taken —
  `listen()` on an unbound socket succeeds and silently gets a port of
  the kernel's choosing, which is not what the user asked for.
- **`sockerror:` returns `rc`.** `rc` starts at zero, so every path that
  jumps there must set a real status first or the caller is told the
  listener came up.
- **`created_*` bookkeeping must stay honest.** Every file and directory
  the listener creates is recorded so `pmix_ptl_close` removes exactly
  what we made and nothing a peer owns.
- **Another user's file at the name is foreign.** `rndz_reclaim` checks
  the owner first (`fstatat`, not following a link): one that is not our
  euid - root's included, unless we are root - is reported
  (`rndz-file-foreign`), left alone, and `write_rndz_file` returns
  `PMIX_SUCCESS` with `*file_created` false, so the server runs on
  without that file. Its pid and lock are never read: they are not ours
  to judge, and a live pid there would otherwise have made it "in use"
  and stopped the server.
- **A stale rendezvous file is reclaimed, not fatal.** `write_rndz_file`
  reads the pid the existing file records; if that process is gone the
  orphan is unlinked and replaced, and if it is alive we fail with the
  `rndz-file-in-use` topic and `PMIX_ERR_SILENT` so the generic "listener
  thread failed to start" message does not bury it.
  `test/unit/rndz_stale.c` pins both halves. The recorded pid must fit
  a `pid_t` before it is handed to `kill()`: `4294967295` narrows to -1,
  and `kill(-1, 0)` asks about every process we may signal, so a garbled
  line always looked like a live owner.
- **An `accept()` failure pauses the listener; only a few stop it.**
  `pmix_ptl_base_accept_failed()` decides, by errno:
  - a connection that was reset or hit a network error in the backlog
    (and `EINTR`/`EAGAIN`) is ignored; it says nothing about the
    listening socket.
  - out of descriptors or memory (`EMFILE`, `ENFILE`, `ENOBUFS`,
    `ENOMEM`) pauses the listener and resumes it a second later, for as
    long as the error lasts. It clears as connections finish or close.
    It used to stop the listener for good, so a server that ran out of
    descriptors once never accepted another connection.
  - any other error is retried the same way 60 times
    (`PMIX_PTL_ACCEPT_MAX_RETRIES`, a minute), and the next one stops the
    listener. A successful accept starts the count again.
  - `EBADF`/`ENOTSOCK` stop it at once: the descriptor is no longer our
    socket, and a number we keep may be handed to something else.

  A pause deletes the accept event and arms `lt->retry_ev`, leaving the
  socket open. Without it, a connection Linux leaves in the backlog
  would fire the event again at once. **The platforms differ on that
  connection**: Linux checks for a free descriptor before it dequeues,
  so the connection waits and is accepted on resume; macOS dequeues it
  and closes it, so the peer sees its connection closed and only later
  connections benefit. The warning is printed once per run of failures.

  A paused listener is not `active` but still has a socket and an armed
  timer, so `pmix_ptl_base_stop_listening` cannot stop at "not active";
  `disarm_listener()` handles both states. A stop must stop all of it:
  `abandon_listener()` disarms and closes `lt->socket` through
  `CLOSE_THE_SOCKET`, which sets it to -1. Closing only the descriptor
  the handler was passed once left `lt->socket` naming a number the
  kernel reuses, and the stale event and finalize then acted on whatever
  got it.
- **The directives are the host's, and typed by nothing but their key.**
  The string ones (`PMIX_TCP_IF_INCLUDE`/`_EXCLUDE`, `PMIX_TCP_REPORT_URI`,
  `PMIX_SERVER_TMPDIR`, `PMIX_SYSTEM_TMPDIR`) go through
  `pmix_ptl_base_replace_string()`, which refuses any other type — a
  `bool` there was a SIGSEGV. A port goes through tcp's `port_directive()` and
  `pmix_ptl_base_set_ports()`, and the bind loop parses each entry
  strictly: a number past 65535 used to be narrowed to 16 bits and
  bound, so 70000 listened on 4464.
- **`report_uri` names the file `pmix_ptl_close` removes.** The open
  copies the MCA value into `urifile`, but a `PMIX_TCP_REPORT_URI`
  directive replaces `report_uri` later. The listener therefore records
  the name it actually wrote when it writes it. An empty value reports
  nowhere; it used to read as pipe descriptor 0, and stdin was written
  and closed. A file already at the name is reused only if `geteuid()`
  owns it (`report-file-not-ours` otherwise, fatal: the caller is
  waiting for it), and is `fchmod`ed to 0644 before it is truncated, so
  neither the umask nor an earlier run sets its mode. It is opened with
  `O_NONBLOCK`, cleared once it has passed the type check: a blocking
  open for writing of a FIFO at the name waits for a reader, and held the
  init there (`report_uri_fifo_child` in `ptl_listener.c`).
- **A root server's report file is opened from a directory it walked to**
  (`pmix_ptl_base_open_report_file()`, `ptl_base_tmpdir.c`).
  `pmix_ptl_base_open_safe_dir()` opens the path from `/` a component at a
  time, judges each directory by the descriptor with
  `pmix_ptl_base_judge_dir()` - the last with `last` false, so one of the
  job's user's does not pass, as a tmpdir of theirs does - and follows a
  link only if a trusted id owns it. `pmix_ptl_base_check_tmpdirs()` could
  not be reused: it resolves the links first, so it never sees whose they
  are. Only where `geteuid()` is 0: `prte --report-uri` into a
  group-writable project directory is ordinary use, and
  `test/unit/ptl_tmpdir.c` holds that a server that is not root still
  writes there.
- **The tmpdirs' paths are checked before anything is made in them**
  (`pmix_ptl_base_check_tmpdirs()`, `ptl_base_tmpdir.c`, called from
  `setup_listener` once the directives are read). The rule is in the
  file's header and `docs/how-things-work/ptl.rst`; the verdict is
  `pmix_ptl_base_judge_dir()`, kept pure so `test/unit/ptl_tmpdir.c`
  can drive it case by case. `ptl_base_tmpdir_check` (`refuse`, `warn`,
  `silent`) is read only there: clients and tools never check a path,
  they check the server's uid. The user-private-group lookup
  (`getgrgid_r`) runs only for a group-writable directory, at init. A
  path it cannot judge - `realpath()` failing other than `ENOENT`, a
  relative path that is not there, an `lstat()` failing other than
  `ENOENT`, or no memory to copy it - fails the check
  (`tmpdir-unresolved`), as an unsafe directory does; it once passed.
- **A directory a server makes for a file is walked below its tmpdirs.**
  `open_dir()` makes it through `make_dir()`: the part of the path below
  the session or system tmpdir with `pmix_os_dirpath_create_under()` -
  one component at a time, no symlink followed, an existing component
  used only if our euid owns it - and the tmpdir itself, or a path
  outside both, with `pmix_os_dirpath_create()` as named. That is what a
  host-named `PMIX_LAUNCHER_RENDEZVOUS_FILE` goes through;
  `test/unit/rndz_stale.c` names one through a link below the tmpdir.

## Framework open and close

`ptl_base_frame.c`. The framework can be opened, closed and opened again
in one process — a server init after a finalize does exactly that — so
three rules apply:

- **`pmix_ptl_close` puts every global back to its initializer value.**
  That covers more than the allocated strings. The listener's role flags
  (`legacy_clients`, `tool_support`, `system_tool`, `session_tool`,
  `allow_foreign_tools`, `host_uid_given`) are set only from the
  directives the caller passes, never cleared by the listener itself. A
  flag left over from the last cycle once made a second server listen on
  a public interface it never asked for. Add a new flag to the reset.
- **A failed `pmix_ptl_open` must clean up after itself.**
  `pmix_mca_base_framework_open()` answers a failed open by closing the
  framework, but a framework that never reached OPEN is closed *without*
  calling `pmix_ptl_close`. `open_cleanup()` is the unwind; keep it in
  step with what open allocates.
- **Register can run twice without a close in between.** The port
  arrays are built in `pmix_ptl_register`, and a framework that was
  registered but never opened is registered again by the next open.
  `pmix_ptl_base_set_ports()` frees the old array first.

`pmix_ptl_recv_t` owns its `data`. `pmix_ptl_base_process_msg` hands the
payload to a buffer and clears the pointer; every other ending — no recv
for the tag, a recv without a callback, a connection lost mid-message —
releases the message with the payload attached, and the destructor frees
it.

## Threading

Two regimes, described in the framework doc. What matters *here*:

- `pmix_ptl_base_send_blocking` / `_recv_blocking` and everything in the
  blocking connect-ack exchange are genuinely blocking. On the
  **outbound** side that is acceptable only on the caller's own thread -
  `PMIx_Init`, `PMIx_tool_init`, a server connecting upstream.
  `pmix_ptl_base_set_timeout` applies `handshake_wait_time` to each
  reply there, `bound_sends()` in `ptl_base_fns.c` to each send, and
  `bounded_connect()` in `ptl_base_connect.c` to each `connect()`
  attempt; it defaults to 60 seconds (0 means no
  bound). On the **inbound** side it is the server's progress thread:
  the connect-ack itself is read without blocking, within
  `connect_ack_timeout`, and the replies written after it are blocking
  sends of a few words with no time limit — see *The inbound
  connect-ack never blocks the server's progress thread*. `set_timeout`
  is not called inbound.
- **A `PMIX_TIMEOUT` is one deadline, not a bound on each step.**
  `connect_deadline` is set where the directive is read
  (`pmix_ptl_base_read_timeout()`), and every step of the blocking connect
  takes what is left of it: `bounded_connect()`, the pauses between
  attempts, `wait_listed()`, and each read and send of the handshake -
  which must therefore go through `pmix_ptl_base_connect_recv()` and
  `_connect_send()`, never `_recv_blocking()` and `_send_blocking()`,
  which know only the socket's own timeouts. (The server's side uses those
  two, on a thread where another connect's deadline is no concern of its.)
  Past it the connect fails with `PMIX_ERR_TIMEOUT`, and a client looking
  for a system server must not turn that into `PMIX_ERR_UNREACH`, which
  would make it a singleton. `PMIx_Init` and `PMIx_tool_init` read the
  directive too, and give the job data what the connect left
  (`pmix_ptl_base_wait_reply()`): when that passes, the recv posted for the
  reply stays, with no callback, so a late reply is matched and dropped -
  the `pmix_cb_t` it would have used was on the init's stack. With no
  `PMIX_TIMEOUT` each step has `handshake_wait_time`, and the job data is
  waited for as long as the connection lasts (`init_timeout.c`).
- `pmix_ptl_base_set_timeout` only ever *clears* its `sockopt`
  out-parameter, on failure. That is not a bug: the caller initializes it
  to `true`, and it means "restore the saved timeout afterwards".
- **A connect made from the progress thread must not wait on the
  server - use `connect_to_peer_nb`.** `PMIx_tool_attach_to_server`, a
  tool connecting to its parent at init, and a server attaching
  upstream all reach `pmix_tool_retry_attach`, a thread-shift handler.
  It used to run the blocking connect there, so the whole progress
  thread waited on the server - forever, while `handshake_wait_time`
  defaulted to 0. It now calls the module's `connect_to_peer_nb`
  (`pmix_ptl_base_connect_to_peer_nb` for the tool and server roles;
  a client has none and falls back to the blocking call). That locates the server exactly as the blocking form
  does - it shares `do_connect()` with it - and then hands the connection
  to the event-driven connect in `ptl_base_fns.c`: a non-blocking
  `connect()`, the same connect-ack sent as the socket accepts it, and
  each reply field read as it arrives, in the order
  `pmix_ptl_base_client_handshake` / `_tool_handshake` read them. One
  timer, `handshake_wait_time`, bounds the whole connect. **The wire
  does not change, so keep the two readers in step**: a field added to
  the blocking handshake has to be added to `cnct_field()` too.
  The callback never runs inside the starting call - the connect begins
  on the next pass of the event loop - and connects still under way at
  finalize are completed with `PMIX_ERR_NOT_AVAILABLE` by
  `pmix_ptl_base_abandon_connects()`. A server that asks for a security
  handshake is refused at once (`server_status`), on both paths.
  `test/unit/tool_attach_nb.c` holds this: an event registration made
  while an attach waits on a silent server has to complete promptly.
- **The file-wait loops pause through `retry_wait()`, and nothing else.**
  `pmix_ptl_base_parse_uri_file` pauses between looks at a connection
  file — once while it does not exist yet, and again while it exists but
  is still being written. A file a directory walk has just listed is
  never waited for at all: `query_found` (on the progress thread) and
  `server_found` (a tool's search) read it once, and an empty one is not a server. Each used to look at
  an empty file three more times, 10 ms apart: 30 ms for every empty
  `pmix.*` file. A server still writing its file is found by the next
  query or search instead. The pause is normally an
  evtimer on `pmix_globals.evbase` with the caller parked on a lock the
  timer releases. That cannot work on the progress thread: the timer
  fires only when that thread gets back to its loop, and it is the one
  waiting. All four loops used to open-code that pattern, so an attach
  to an attachment file that did not exist yet deadlocked the tool's
  progress thread, and the caller of the attach with it.
  `retry_wait()` sleeps for the interval instead when it finds itself on
  the progress thread; off it, nothing changed. Do not add a fifth loop
  that open-codes the timer. `test/unit/tool_api.c` holds the attach
  case.

## Tests

| Test | Covers |
|------|--------|
| `test/unit/ptl_uri.c` | URI/version parsing and version comparison, including every malformed input; a version component past 254, 255 itself, and one that is not a number are refused, and `PMIX_SET_PEER_VERSION` reads them as no release; a `PMIX_SERVER_LOCAL_URI` value with and without the server's user namespace, and a malformed one refused |
| `test/unit/ptl_handshake.c` | the `PUT_*`/`GET_*` pair as a round trip, plus truncated-field rejection |
| `test/unit/ptl_frame.c` | a released message frees its payload, an oversized `max_msg_size` means no limit of its own, the message limit follows `bfrops_base_max_unpack_size`, port-list fallback, and role flags reset across an init/finalize cycle |
| `test/unit/ptl_sendrecv.c` | lost-connection completion per peer, a split header, a sendrecv to a closed peer or to a tool itself, a message too large to frame, writes split by the cap, a message allocated as it arrives rather than from its header, the queue to a peer that does not read held to `ptl_base_max_queued_bytes` and the peer's connection closed (a server of ours not held to it, a message larger than the bound sent to a peer with nothing queued, and a small one behind it while it is written), its messages carrying descriptors held to `PMIX_PTL_MAX_QUEUED_FD_MSGS` the same way (messages without descriptors, and a server of ours, not held to it), `flush_sends` to a slow reader done within its one deadline, and `flush_sends` past `FD_SETSIZE` |
| `test/unit/ptl_fds.c` | descriptors that travel with a message: they arrive with it, in order, also with no payload and across more than one `sendmsg`'s worth (300); one the callback takes stays open and every other is closed, the sender's and the receiver's; one sent by reference arrives after its holder lets go of it, and `PMIX_PTL_MAX_QUEUED_FD_MSGS` queued to a peer that is not reading hold no descriptors of their own; on Linux, more than the open-file limit sent to a slow reader in that many messages, with no lost connection; from a peer that is not the process's server they are not delivered, and on Linux a record lock the receiver holds on the file survives (a descriptor taken in and closed would drop it) |
| `test/unit/ptl_legacy_ack.c` | a v4.1-shaped connect-ack, pad byte and all, sent by a separate process with its rank's token in its environment, connects as a client and as a tool, and the host is given that process's pid (and, for the client, its release); with no token in its environment, or another rank's, it is refused `PMIX_ERR_INVALID_CRED`; declaring 4.1 and naming `v70` is refused `PMIX_ERR_NOT_SUPPORTED`, client and tool; a second process started with the token the first was accepted with is refused `PMIX_ERR_INVALID_CRED`, the token being bound to the first's pid; the first process connects again, but is refused `PMIX_ERR_INVALID_CRED` while it looks as if it took its pid later (`pmix_util_proc_start_test_shift`); with `pmix_util_getpid_test_denied` (the server may not look at the owner's processes) a tool naming no rank is taken and the host given no pid, and a client is refused; with `ptl_base_legacy_search_max_fds` 1 a client is refused and the server's message names the parameter; with `ptl_base_max_pending_connections` 1 a client connecting while another waits to be looked for is refused `PMIX_ERR_OUT_OF_RESOURCE`, the one waiting is taken, and one connecting after it has gone is taken; a scheduler of an earlier release given no name (`PMIX_SCHEDULER_WITH_ID`, empty) is named by the host and sent no name |
| `test/unit/ptl_loopback.c` | a server's request to itself reaches its switchyard and is answered once; a loopback reply nobody waits for is not read as a command |
| `test/unit/ptl_listener.c` | accept out of descriptors pauses the listener and it accepts again; finalize while paused; the retry policy for each kind of accept error; mistyped, out-of-range and empty directives; a directive-named report file is removed; the report file has no group or other write bit |
| `test/unit/rndz_dirs.c` | (among its cases) a `pmix-user` directory others can write: the tool files go in `$XDG_RUNTIME_DIR/pmix` and a tool finds the server there, and an `XDG_RUNTIME_DIR` others can write is not used; as root, a singleton passes over a system file at the system tmpdir owned by a user it does not take and reaches the server whose file is in root's `pmix-user` directory |
| `test/unit/rndz_stale.c` | reclaiming (or refusing to reclaim) a rendezvous file, including one whose pid does not fit a `pid_t`; a directory at the lock's name: the server starts with a lock of a name of its own, which a reader finds held while it runs and gone after, a server taking the usual lock meanwhile refuses its file, and the next server reclaims the file and removes both its own lock and the dead one's, leaving the directory; `pmix_ptl_base_lock_alt_ok` takes only the name a server chooses |
| `test/unit/ptl_search.c` | `test_search_owner`: two running servers' files of our own are `too-many-conns`, and with one another user's it is passed over and ours taken; both tmpdir walks survive a FIFO, symlink loops and unreadable contact files, and still find the valid one, each passing fifty empty contact files without waiting; `test_limits`: each walk ends at its limit on entries, bytes and time; `test_nonblocking`: the descriptor read is non-blocking; `test_dir_owner`: whose directories are searched, and as root that neither walk reads another uid's; `test_query_foreign_owner`: as root, the query does not list another uid's file; `test_walk_components`: neither search follows a link put in place of the `pmix-user`, host or session directory, nor, as root, reads below another uid's; `test_walk_skips_fifo`: a FIFO of a name not looked for is not opened; `test_vouched`: a named file vouches for its server whatever release it names and whether or not its lock is held; not group-writable, nor at a fixed name nobody named; as root, not another known user's, nor one whose owner is from outside the user namespace (a fake map), and yes for another user `PMIX_SERVER_UID` names but not where it names someone else; `test_named_file`: a FIFO or a symbolic link given as a named file is refused at once, the file itself read; `test_cloexec`: a contact file, `pmix_fd_fopen_cloexec` (read and append) and `pmix_os_dirpath_open_file` give descriptors an exec'd child does not have |
| `test/unit/ptl_accept.c` | (among its cases) a rank's token bound to the first client pid on the local socket: that pid connects again, a client in a forked child is refused before the host is asked (after a lost connection or a finalize), and preparing, re-registering, or deregistering and preparing the rank again lets another pid connect; a tool on the rank is taken from the bound pid once the rank has no live connection and gets `PMIX_ERR_EXISTS` from another pid, gets `PMIX_ERR_EXISTS` while a client of it is live, and binds nothing, so a client in another pid connecting after it binds the token; connections still sending their connect-ack hold no more than `ptl_base_max_pending_bytes` between them, the oldest are dropped with `PMIX_ERR_OUT_OF_RESOURCE` to make room for a newer one's step, one that outgrows the limit alone is dropped itself, the total returns to zero, and a client still connects; a uid other than the server's and root's has a quarter of the waiting-tool cap, root and the server's uid fill it, and the host's `PMIX_USERID` waits beyond the share; three foreign uids at their shares fill three quarters of it, a fourth is refused, and the server's uid still gets in; without `PMIX_SERVER_ALLOW_FOREIGN_TOOLS` a tool of the host's `PMIX_USERID`, or root's, is put to the host and one of another uid refused; `next_tool` passes over a queue of tools of one name once per run; a client naming an unregistered namespace or rank is answered `PMIX_ERR_INVALID_CRED`; a connect-ack naming 263.0.0, 6.1.256 or 255.255.255 is `PMIX_ERR_BAD_PARAM`; a client of an earlier release over TCP is taken with its rank's token in its process's environment (the test reads its own, `pmix_util_proc_getenv_test_current`) and refused with none there, with the token under another server's name, or with another token; the host is given the pid of the process holding the connection; tools of other uids over TCP are faked with `pmix_util_getid_test_owner`; a 7.0 client and a tool on its rank are taken from the bound pid even when the process looks as if it took the pid later (`pmix_util_proc_start_test_shift`): their binding is the pid alone; a rankless tool whose process the server may not look for (`pmix_util_getpid_test_denied`) is taken and the host given no pid, not the one its info sent; with the search held two seconds (`pmix_ptl_base_legacy_search_test_delay`) a 7.0 client on the local socket is accepted within one and the legacy tool after; a named legacy tool refused once looked for makes way for one of its name queued behind it, which is taken; a server finalized with three searches queued finishes only the one under way (under two seconds, not three), tells all three peers `PMIX_ERR_UNREACH`, never asks the host and has no search thread after; a tool whose handshake wait is over before its search begins is refused `PMIX_ERR_TIMEOUT`, and one that closes its connection first is never put to the host; with `ptl_base_legacy_search_max_fds` 1 a legacy client is refused `PMIX_ERR_INVALID_CRED`; a server taking no legacy clients has no search thread |
| `test/unit/ptl_stalled_peer.c` | with no timeout, a server keeps servicing requests past an idle, one-byte or partial connection; a connect-ack in pieces is waited for and parsed, an oversized one refused on its header; finalize closes the unfinished ones; the timeout drops them; at the pending-connection cap the oldest is dropped, and the default cap follows the descriptor limit |
| `test/unit/ptl_nosigpipe.c` | a blocking send and a vector write to a peer that has reset return an error, with `SIGPIPE` at its default action |
| `test/unit/ptl_choice.c` | a tool given a choice naming no wire format it offered (a list, `v41,v70`) closes without sending its credential, and init fails with `PMIX_ERR_NOT_SUPPORTED`; one it offered is taken |
| `test/unit/ptl_recv_timeout.c` | `pmix_ptl_base_recv_blocking` ends a blocking socket's receive at its timeout, and still waits out `EAGAIN` on a non-blocking one |
| `test/unit/ptl_send_timeout.c` | `pmix_ptl_base_send_blocking` ends a blocking socket's send at its timeout and still completes a late-read one with none; a tool connecting to a server that answers its offer and then stops reading fails its init with `PMIX_ERR_TIMEOUT` |
| `test/unit/tool_nspace.c` | a real tool connection leaves exactly one namespace object, and the peer resolves through the one on the list |
| `test/unit/ptl_server_uid.c` | `PMIX_SERVER_UID`, against a real server, by `PMIx_tool_init` and by `PMIx_tool_attach_to_server`: our own uid is connected to, any other refused with `PMIX_ERR_INVALID_CRED`; a list naming our own among others connected to, one not naming it refused; and a string that is no list of uids refused with `PMIX_ERR_BAD_PARAM` |
| `test/unit/ptl_sched_id.c` | against a real server, a scheduler given no name asks for one and is known by the host's; one given a name keeps it |
| `test/unit/ptl_transport.c` | the listener, the server's peer for a tool, and the tool's peer for its server - by a blocking connect and by an event-driven attach - each record the transport that carries them |
| `test/unit/ptl_legacy.c` | by default a server has no TCP listener and reports its local socket in the rendezvous file and `PMIX_SERVER_URIxx`; legacy clients on (the attribute, `ptl_base_legacy_clients` or `ptl_base_legacy_peers`) make the TCP listener and report it, with the local socket beside it; `ptl_base_legacy_servers` alone does not; the attribute overrides the parameters, true as well as false; asking by `ptl_base_legacy_clients` in a build without legacy clients fails the init, while the attribute and `ptl_base_legacy_peers` there start a server with no TCP listener; a tool given `ptl_base_legacy_servers` fails its init in a build without legacy servers and initializes in one with them, and one given `ptl_base_legacy_peers` initializes in either |
| `test/unit/ptl_tcp_server.c` | over TCP a tool checks a server on its host by the kernel's TCP table: a server on loopback the table does not show (Linux `TCP_DEFER_ACCEPT`) is refused before anything is sent; as root, a server of another user is refused before anything is sent, and one `ptl_base_server_access` names gets past it; a server of the tool's own user is taken |
| `test/unit/ptl_pfexec_token.c` | a process a launcher starts itself (pfexec) gets no token, not even one in the launcher's environment, and connects back without one |
| `test/unit/ptl_token.c` | setup_fork's token: hex after the making server's name in the environment, added to a connect-ack only for a server of that name, different per rank, replaced when the rank is prepared again; only the kept token is taken (another, none, short, long, non-hex, one digit off refused); a rank never prepared takes anything; a bound token is taken from its pid or with no pid, refused from another, not rebound, unbound by registering the rank again and by preparing it again; bound to this process, refused once `pmix_util_proc_start_test_shift` makes its start time differ (where the platform reports one); a rankless process gets none and loses an inherited one; deregistering the rank, then the job, forgets them |
| `test/unit/ptl_remote.c` | which peer addresses are this host's; a server at an address not this host's is not dialled (`pmix_ptl_base_server_on_host`, `PMIX_ERR_UNREACH`, saying why) and one on loopback is; `PMIX_SERVER_REMOTE_CONNECTIONS` true fails the init, false does not; directives leaving no loopback interface fail the init rather than take a public one |
| `test/unit/ptl_unnamed.c` | end to end with no TCP table on either side (`pmix_util_getid_test_no_tcp_table`): a real server with legacy clients, which refuses a tool of this release over TCP (`PMIX_ERR_LOCAL_URI_REQUIRED`), real tools by `PMIx_tool_init` and by an event-driven attach - a bare TCP URI passed directly taken; a named file taken whatever release it names, with or without its lock held or a lock line; a group-writable file refused, and a symbolic link to the file not read (`PMIX_ERR_UNREACH`, not a regular file); an off-host address `PMIX_ERR_UNREACH`, saying it is not this host's |
| `test/unit/tool_attach_nb.c` | (among its cases) an attach does not dial the URI an earlier attach was given |
| `test/unit/init_timeout.c` | a `PMIX_TIMEOUT` given to `PMIx_Init` or `PMIx_tool_init` bounds the connect, the handshake and the job data together: a stand-in server never answers, answers a byte at a time, never sends the job data, or sends it once the init has given up (dropped, with nothing of the init's touched); a client that finds a silent system server is not a singleton; with none, or 0, an init waits on for its job data; a negative one is `PMIX_ERR_BAD_PARAM` |
| `test/unit/ptl_check_server.c` | while the table does not list the connection (`pmix_util_getid_test_unlisted`) the check asks again until `handshake_wait_time` runs out and then refuses the server (`PMIX_ERR_INVALID_CRED`), a server listed after 1.5 s is taken, one that closes meanwhile is `PMIX_ERR_UNREACH`, and with no wait it is refused soon, unless the connect has a `PMIX_TIMEOUT`, which is then its deadline (`PMIX_ERR_TIMEOUT`); a server of our own is ours the moment we are connected (the `NOT_FOUND` retry, with the listener accepting from a thread of its own, as a server does: Linux lists a connection not yet accepted with inode 0, which is not found yet), one whose end has closed is refused soon; with no table (`pmix_util_getid_test_no_tcp_table`) a server nothing vouches for is refused and one its file vouches for is taken; `test_judge`: `pmix_ptl_base_judge_server` with fake map files - mapped and unmapped uid and gid, identity given and not, vouched and not; an identity given by a server in our user namespace matches only as the numbers are, by one in another only as the maps translate them (a process of ours with the server's numbers is refused), and with no word on it only under the identity map; the overflow ids, where a subordinate-id map gives them an entry, match no identity - by number or mapped - and are taken only vouched, while with the identity map they are ids like any other; `pmix_ptl_base_judge_required` keeps a taken server only of the uid required, refuses one taken only vouched as unnamed, and lets a refusal stand; with a socket, a server of the uid required is taken and of another refused, and with no table a vouched server is refused once a uid is required; a server the kernel names as root is refused unless 0 is listed, taken with it, and never in place of an identity given; a listed user is taken though not our own or a `users=` one, our own refused where unlisted, root refused where the list lacks 0, and an id from outside our namespace not named by being listed; `test_uid_lists`: the parse of a number and of lists (blanks, the highest uid) and its refusals (empty, leading, trailing or doubled comma, blank entry, a name, negative, (uid_t)-1, past 32 bits, junk), copy, clear, print, and `pmix_ptl_base_uid_taken` with and without a list; with a socket, a server of one of a list's uids is taken; `test_root_request`: `pmix_ptl_base_root_requested` only where 0 is listed; a file of our own user's passed over where the list names only root, one of a listed other user taken, and a listed user's `pmix-user` directory searched; a file of root's passed over, by a system server's lookup and by a search alike, unless uid 0 is required, and one of our own user's taken by the lookup; root's `pmix-user` directory - and, for a system server, `/run/pmix` - looked in only then |
| `test/unit/ptl_userns_peer.c` | (Linux, as root) a server in a user namespace mapping only its own user and group refuses a peer outside it - root, or its own user with an unmapped group - on the local socket, and over TCP one whose owner the kernel reports as the overflow uid; a server running as the overflow id, which its namespace maps, takes a peer of that user both ways |
| `test/unit/ptl_local_connect.c` | (among its cases) a tool given a FIFO by `file:<path>` or `PMIX_TOOL_ATTACHMENT_FILE`, or a symbolic link to the report file, fails init at once, and the report file named either way connects; a launcher whose rendezvous file name has a FIFO at it finishes init promptly; every connect-ack buffer a client releases is zero (`pmix_ptl_base_wiped_hook`) |
| `test/unit/tool_cycle.c`, `client_cycle.c` | repeated connect/finalize cycles through this code |
| `contrib/dockerswarm/run-ptl-tests.sh` | the paths a single node cannot reach: a tool refusing the TCP address of a server on another node, and discovery by nspace that is node-local |

Anything in here that can be expressed as a pure function of its inputs
should get a unit test — the parsers and the handshake macros both went
years with missing length checks, because nothing exercised them with
input the library had not written itself.

## Building

All of `base/` compiles into `libpmix` unconditionally; there is no
`configure.m4` here. A plain `make` from the repo root is enough for a
source change, and in a git clone that includes `help-ptl-base.txt`,
whose content is compiled into the library and regenerated by every
`make` (see the top-level guide for a tarball).
