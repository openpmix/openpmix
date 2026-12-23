<!--
  Copyright (c) 2026      Nanook Consulting  All rights reserved.

  $COPYRIGHT$

  Additional copyrights may follow

  $HEADER$
-->

# AGENTS.md: The GDS Framework

This document orients AI agents and human contributors working in the
`gds` (**G**eneralized **D**ata **S**tore) framework. It assumes you have
already read the top-level [`AGENTS.md`](../../../AGENTS.md) — the golden
rules, prefix conventions, thread-safety/caddy model, and MCA concepts
described there all apply here and are not repeated. This file covers what
is specific to `gds`: what the framework stores, the unusual
"assign-on-demand per peer" way its modules are selected, the large module
interface every component fills in, how the base routes calls through the
`PMIX_GDS_*` macros, and the two shipped components (`hash` and `shmem3`).
Each component subdirectory carries its own `AGENTS.md` with
component-specific detail.

## What GDS does

`gds` is the **datastore** underneath PMIx. Everything a process "puts"
(`PMIx_Put`), every job-level value a launcher hands a server at
`PMIx_server_register_nspace`, and every remote value received through a
fence/modex exchange is stored in, and later fetched from, a `gds` module.
It answers one question — *"where and how do I keep this key/value, and how
do I get it back for the process that is asking?"* — and it answers it
differently depending on which module a given peer negotiated.

Concretely, a `gds` module is responsible for:

- **Job-level data** — the node map, proc map, app info, session info, and
  every job-scoped key the host RM provides for an nspace. The server
  caches this (`cache_job_info`), packs a per-client copy on demand
  (`register_job_info`), and the client stores what it receives
  (`store_job_info`).
- **Peer "put" data** — key/value pairs a process publishes, tagged with a
  `pmix_scope_t` (`PMIX_LOCAL`, `PMIX_REMOTE`, `PMIX_GLOBAL`,
  `PMIX_INTERNAL`) that controls who may later see them (`store`).
- **Modex data** — the aggregated blob of remote-proc data produced by a
  collective fence with data collection (`store_modex`,
  `mark_modex_complete`, `recv_modex_complete`).
- **Retrieval** — resolving a `(proc, key, scope)` request into a list of
  `pmix_kval_t` for the *requesting* peer (`fetch`), formatting the answer
  to match that peer's version and module.

Everything about the *transport* of this data (sockets, framing,
handshake) belongs to `ptl`; the *serialization* belongs to `bfrops`; the
*node/proc-map regex* belongs to `preg`. `gds` is purely the store and the
retrieval logic layered on top of `src/util/pmix_hash.c` and (for
`shmem3`) `src/util/pmix_shmem.c`.

## The single most important structural fact: assign-on-demand per peer

`gds` is a **multi-select** framework — several modules are active at once
— but it does **not** dispatch the way `preg` or `bfrops` do (offer a
request to each active module until one claims it). Instead, **each peer is
bound to exactly one `gds` module for its whole lifetime**, and almost
every operation resolves the module *from the peer*, not from a global
active list.

The binding works like this:

1. At startup every runnable component's module is placed on
   `pmix_gds_globals.actives` in descending priority order
   (`gds_base_select.c`). Nothing is chosen yet — the list is the menu.
2. A server advertises its menu to connecting peers: the comma-delimited
   list `pmix_gds_globals.all_mods`, returned by
   `pmix_gds_base_get_available_modules()`, is sent as part of the `ptl`
   connection handshake.
3. When two peers connect, one side proposes a module (the client dictates,
   via the `PMIX_GDS_MODULE` attribute, which module the server should use
   for it). `pmix_gds_base_assign_module(info, ninfo)` walks the actives,
   asks each module's `assign_module` whether it will serve *these
   directives* and at what priority, and returns the **highest-priority
   responder**. The result is cached in
   `peer->nptr->compat.gds` — the module for that peer's whole namespace.
   (See `src/server/pmix_server.c`, `src/client/pmix_client.c`,
   `src/tool/pmix_tool.c`, and
   `src/mca/ptl/base/ptl_base_connection_hdlr.c` for the call sites.)
4. Thereafter, back-end code reaches "the right module for this peer"
   through the `PMIX_GDS_*` macros, which read the peer's namespace's
   module (see below).

So a module's `assign_module` return value — not the component's static
priority — is what actually decides who serves a peer, and it can depend on
the directives. With the two shipped components, when the caller does not
name a module, `shmem3` (priority 20) is assigned over `hash` (priority 10)
wherever `shmem3` is available; when the caller passes
`PMIX_GDS_MODULE="hash"`, `hash` bids 100 and wins.

### One datastore per namespace

A namespace has one datastore, `nptr->compat.gds`, and every peer of it
uses that one. [`PMIX_GDS_PEER_MODULE(p)`](gds.h) is the peer's
namespace's:

```c
#define PMIX_GDS_PEER_MODULE(p) ((p)->nptr->compat.gds)
```

There is no per-peer module. A job made of processes with different
datastores has never been supported, any more than one mixing PMIx
libraries.

**A tool uses `hash`, always.** So does a launcher and a scheduler, and
however it was started: `PMIx_tool_init` sets it for the tool's server,
the local-socket offer names nothing else, and a server's choice of
another is refused (`any_datastore()` in
`src/mca/ptl/base/ptl_base_fns.c`). A namespace holds tools or clients,
never both, so a tool's namespace is a `hash` one.

**At connect.** The first peer of a namespace to connect sets its module
(`adopt_modules()` in `src/mca/ptl/base/ptl_base_connection_hdlr.c`). A
later peer must use the same one: `choose()` refuses a client whose offered
list does not name it, and `accept_client()` a peer that names another. A
tool that names a namespace on another datastore - it was started with the
environment of a client job - is refused that name with `PMIX_ERR_EXISTS`
(`datastore_fits()`), and asks the host for an identity of its own.

**When a client cannot map shmem3.** A client is sent its job data in its
namespace's datastore, in answer to `PMIX_REQ_CMD`. If that is `shmem3`
and the client cannot map the segment at the address it needs,
`fallback_to_hash()` in `src/client/pmix_client.c` switches the client to
`hash` and reports it with `PMIX_GDS_FALLBACK_CMD`. The server's answer
depends on whether another client of the namespace is using `shmem3`:

- The server records, for each client, the datastore its job data went
  out in (`peer->jobdata_gds`).
- A client puts the namespace's datastore in use (`nptr->gds_in_use`)
  the first time it sends a command other than `PMIX_REQ_CMD`,
  `PMIX_GDS_FALLBACK_CMD` or `PMIX_ABORT_CMD`, holding job data in that
  datastore.
- **Each is answered once per peer.** The answer is the whole of the
  job data, packed afresh, so a second `PMIX_REQ_CMD` from a peer is
  refused (`PMIX_ERR_EXISTS`). `ndelivered`, which gds/hash compares
  with `nlocalprocs` to drop its packed copy, counts each rank once
  (`pmix_rank_info_t.jobdata_counted`): a process that connects again is
  answered as a new peer, but not counted again. gds/hash's own test of
  whether to keep or drop the copy (`delivery_counts()` in
  `hash_register_job_info`) counts the same way, so such a process does
  not drop it before the last rank has it. A
  `PMIX_GDS_FALLBACK_CMD` is taken only after job data was sent and
  only once (`peer->jobdata_fallback`); a client falls back to hash
  once. A process that initializes again connects again, as a new peer.
  `test/unit/gds_fallback.c` covers all three refusals.
- **A report of the namespace's datastore** is answered with the job
  data.
- **A report of another, while the datastore is not in use**, switches
  the namespace to it and is answered with the job data in the new
  format.
- **A report of another, once the datastore is in use**, is refused. The
  client's `PMIx_Init` fails with the `gds-fallback-refused` help message.
- **Any other command from a client whose job data went out before the
  namespace switched**, an abort aside, closes that client's connection
  with the `gds-client-dropped` help message. Its job data is in a
  datastore the server no longer updates. The server handles the close
  as the loss of the client and tells the host.

So when every client of a node fails to map, the first report switches
the namespace and the rest agree with it, and the job runs on `hash`. When
some map and some do not, one side fails, and the job with it. The help
messages tell the user to set `PMIX_MCA_gds=hash` for every process of
the job. All of this is in `pmix_server_switchyard.c`.

The record is checked only on an incoming command, and costs one pointer
comparison there; nothing else reads it.

## Module interface (`pmix_gds_base_module_t`)

Defined in [`gds.h`](gds.h). This is a **large** interface — far larger
than most PMIx frameworks — because a datastore has many distinct
server-side and client-side responsibilities. A component fills in the
subset it implements and leaves the rest `NULL`; several macros have
explicit fallbacks for the `NULL` case (see below).

| Field | Signature (typedef) | Role | Purpose |
|-------|---------------------|------|---------|
| `name` | `const char *` | both | module name string (`"hash"`, `"shmem3"`) — the identity used in `assign_module` and the handshake |
| `is_tsafe` | `const bool` | both | whether `fetch` may run outside the progress thread |
| `local_only` | `const bool` | both | whether the module hands its clients descriptors (`pmix_buffer_t.fds`), which only the local socket carries: a peer on another transport is never given it, and one joining a namespace that has it is refused. `shmem3` sets it |
| `init` / `finalize` | `init_fn_t` / `fini_fn_t` | both | per-module setup/teardown; `init` may reject (module can't run) |
| `assign_module` | `assign_module_fn_t` | both | bid to serve a peer given its directives; returns a priority (see selection) |
| `cache_job_info` | `cache_job_info_fn_t` | server | stash an nspace's job-level `pmix_info_t` until a local client's module is known |
| `register_job_info` | `register_job_info_fn_t` | server | produce the per-client reply buffer of job data for one connecting peer |
| `store_job_info` | `store_job_info_fn_t` | client | store the reply buffer produced above |
| `store` | `store_fn_t` | both | store one `pmix_kval_t` for a proc at a scope |
| `store_modex` | `store_modex_fn_t` | server | unpack + store an aggregated fence/modex blob |
| `fetch` | `fetch_fn_t` | both | retrieve `pmix_kval_t`s for a `(peer, proc, key, scope)` request; `visibility` says the fetch answers a `PMIx_Get` (see "What a `PMIx_Get` may see" below) |
| `setup_fork` | `setup_fork_fn_t` | server | add any env vars a child needs to reach this store |
| `add_nspace` | `add_nspace_fn_t` | server | note a new nspace (and per-nspace directives) |
| `del_nspace` | `del_nspace_fn_t` | both | drop an nspace and its data |
| `assemb_kvs_req` | `assemb_kvs_req_fn_t` | server | pack a server's answer to a client `get` |
| `accept_kvs_resp` | `accept_kvs_resp_fn_t` | client | unpack + store that answer |
| `fetch_arrays` | `fetch_array_fn_t` | server | pack info arrays for a peer |
| `mark_modex_complete` | `mark_modex_complete_fn_t` | server | finalize a modex (e.g. publish shmem contact info) |
| `recv_modex_complete` | `recv_modex_complete_fn_t` | client | receive that modex-complete payload |

There is **no** exported `pmix_gds` global module and **no** public
interface struct — `gds.h` says so explicitly. Unlike single-select
frameworks (`ptl`, `pstat`) there is nothing to "call through"; you always
call an *assigned* module, reached via the macros below.

## The `PMIX_GDS_*` macros — how the base routes a call

Because every call must resolve a per-peer module first, `gds.h` provides a
macro for essentially every module function. **Use the macro, not a direct
`module->fn(...)` call** — the macros encode the resolution rules and the
`NULL`-function fallbacks. There are four routing patterns; know which one
you are touching:

1. **Peer-resolved, direct.** Resolve `PMIX_GDS_PEER_MODULE(p)` and call
   the function. Examples: `PMIX_GDS_REGISTER_JOB_INFO`,
   `PMIX_GDS_STORE_JOB_INFO`, `PMIX_GDS_CACHE_JOB_INFO`,
   `PMIX_GDS_FETCH_KV`, `PMIX_GDS_FETCH_IS_TSAFE`. Of these,
   `PMIX_GDS_CACHE_JOB_INFO` also returns `PMIX_ERR_NOT_SUPPORTED` for a
   module that leaves the slot `NULL`; the rest are called by every
   shipped component and are not guarded.

   Every peer-resolved macro goes through `PMIX_GDS_PEER_MODULE(p)`, not
   through `p->nptr->compat.gds` directly. If you add a macro, resolve it
   the same way, so that what "the peer's module" means stays in one
   place.

2. **Peer-resolved with a `NULL`-function fallback.** `PMIX_GDS_STORE_KV`,
   `PMIX_GDS_ASSEMB_KVS_REQ`, and `PMIX_GDS_ACCEPT_KVS_RESP` first resolve
   the peer's module, then: if that module leaves the slot `NULL`, they
   return `PMIX_ERR_NOT_SUPPORTED` *if the module is `"hash"`*, otherwise
   they retry through `pmix_globals.mypeer->nptr->compat.gds` (the local
   server's own module). This is not cosmetic — `shmem3` deliberately sets
   `store`, `assemb_kvs_req`, and `accept_kvs_resp` to `NULL`, so these
   operations fall through to the local module. Do not "clean up" the
   fallback without understanding that a live component relies on it.

3. **Always-local.** `PMIX_GDS_STORE_MODEX`, `PMIX_GDS_MARK_MODEX_COMPLETE`,
   `PMIX_GDS_RECV_MODEX_COMPLETE`, and `PMIX_GDS_FETCH_INFO_ARRAYS` ignore
   the passed peer for resolution and always use
   `pmix_globals.mypeer->nptr->compat.gds` — modex assembly is the local
   server's job regardless of which peer contributed the bytes.
   `PMIX_GDS_FETCH_INFO_ARRAYS` returns `PMIX_ERR_NOT_SUPPORTED` for a
   `NULL` slot, because `shmem3` really does leave that one empty.

   **"Always-local" is doing real work here, and it is what makes the
   unguarded macros safe.** A server assigns *itself* `"hash"` at init
   (see `pmix_server.c`), so the local module is the one component that
   fills every slot. Anything that resolves a module some other way — or
   calls a slot by hand rather than through a macro — loses that
   guarantee.

4. **Fan-out across all actives.** `PMIX_GDS_ADD_NSPACE` and
   `PMIX_GDS_DEL_NSPACE` are the only macros that iterate the whole
   `pmix_gds_globals.actives` list, invoking every module that implements
   the slot. Because a peer's eventual module isn't known when an nspace is
   first added, *every* active module is told about it. This is the one
   place the "multi-select" nature is visible at call time.

`PMIX_GDS_CHECK_COMPONENT(p, s)` / `PMIX_GDS_CHECK_PEER_COMPONENT(p1, p2)`
are convenience string comparisons against the resolved module name — used,
e.g., to special-case `"hash"` behavior.

## What a `PMIx_Get` may see — the `visibility` parameter

Where a process put a value decides who may read it, and where the
target is relative to the reader decides what the reader sees
(`PMIx_Put(3)`, and "DATA SCOPE" in `PMIx_Get(3)`). The full answer for
every combination of scope and location is in
[`docs/how-things-work/data_scope.rst`](../../../docs/how-things-work/data_scope.rst).
In short:

| target | visible | never visible |
|---|---|---|
| on the reader's node | its `PMIX_LOCAL` and `PMIX_GLOBAL` data | its `PMIX_REMOTE` data |
| on another node | its `PMIX_REMOTE` and `PMIX_GLOBAL` data | its `PMIX_LOCAL` data |

A `PMIX_DATA_SCOPE` on a get names the target's location, not a table:
`PMIX_LOCAL` is "a target on my node", `PMIX_REMOTE` "a target on another
node", `PMIX_GLOBAL` either. A scope naming the location the target is not
at finds nothing, `PMIX_GLOBAL` data included. Data that exists but is not
visible comes back `PMIX_ERR_EXISTS_OUTSIDE_SCOPE`, so a server does not
park the request waiting for it.

**Both modules apply this only when the fetch's `visibility` argument is
true.** `PMIX_GDS_FETCH_KV` passes `pmix_cb_t.get_visibility`, and only
the get paths set it: `pmix_server_get` and `_satisfy_request` on the
server, `try_local_fetch` and `get_data` on the client. Every other fetch
reads a scope's table exactly as stored, and has to:
`PMIx_server_dmodex_request` answers *another* node with the target's
`PMIX_REMOTE` data, which the rule would hide from it.
`test/unit/server_dmodex.c` holds the two readers apart, and fails if the
flag is set on the wrong one.

Job-level data, `PMIX_INTERNAL` scope and the reader's own data are not
anybody's put data and are not subject to it.

Locality comes from the job data each module holds: the target rank's
`PMIX_HOSTNAME` (stated by the host or derived from the maps) against this
process's hostname and aliases - `pmix_gds_base_host_locality()` in
`base/base.h`. A rank with no hostname is of unknown location, and a
`PMIX_LOCAL`/`PMIX_REMOTE` scope on the get then stands in for it
(`pmix_gds_base_locality_or_scope()`). Node IDs are not used: a host may
number nodes as it likes, and derived ones are per-job map indices.
`gds/shmem3` reads the hostname from its job chain, which is safe on the
application's thread.

The host's own `PMIx_Get` does not apply the rule (`get_visibility` is
false for a server - see `get_applies_visibility()` in
`src/client/pmix_client_get.c`): the host is not a process of the job,
and its direct-modex check looks for exactly the data a same-node target
posted for other nodes.

Four module slots exist for a datastore that shares local clients' data
outside the server's own store. All are optional, and a module that does
not need one leaves it NULL:

| Slot | Macro | Filled by | Called from |
|---|---|---|---|
| `local_committing` | `PMIX_GDS_LOCAL_COMMITTING` | `shmem3` | `pmix_server_commit`, for every value, before anything is stored |
| `local_committed` | `PMIX_GDS_LOCAL_COMMITTED` | `shmem3` | `pmix_server_commit`, for every `PMIX_LOCAL`/`PMIX_GLOBAL` value, after it is stored |
| `build_local` | `PMIX_GDS_BUILD_LOCAL` | `shmem3` | the fence completion on every path, before the reply |
| `drop_published` | `PMIX_GDS_DROP_PUBLISHED` | `hash` | `shmem3`, for each value after a local generation is published |

The first three are resolved from the namespace's own module
(`nptr->compat.gds`), the last from `mypeer`'s. `gds/shmem3` builds its
local chain with them, and once a generation is published the chain is
the server's only copy of what it holds, so the server reads its
clients' data through `pmix_gds_base_fetch_committed()` (see
[`base/AGENTS.md`](base/AGENTS.md)). Adding `local_committing` and
`drop_published` took the framework version to 4.0.0. Components fill
the module by slot name, so a slot goes wherever it reads best.

Adding the parameter changed the module interface, so the framework version
went to 3.0.0. This was openmpi#14873, where a same-node peer was handed the
`PMIX_REMOTE` copy of a key put at both scopes. Coverage:
`test/unit/run_getscope.pl` (one node, both fence modes), and the get_scope
stage of `contrib/dockerswarm/run-gds-tests.sh` (two nodes, both modules).

## Selection and lifecycle

The `base/` directory has its own [`AGENTS.md`](base/AGENTS.md), which is
the authoritative document for the framework infrastructure — the
selection routine, the exported helpers, and in particular the callback
contract of the modex envelope walker. The summary below is orientation.

- **`base/gds_base_frame.c`** declares the framework
  (`PMIX_MCA_BASE_FRAMEWORK_DECLARE(pmix, gds, "PMIx Generalized Data
  Store", NULL, pmix_gds_open, pmix_gds_close, ...)`), instantiates the
  global `pmix_gds_globals` state, and defines the `PMIX_CLASS_INSTANCE`
  for `pmix_gds_base_active_module_t`. Note the fourth argument is `NULL` —
  **the framework registers no MCA parameters of its own** (the only `gds`
  MCA parameters live in the `shmem3` component). `pmix_gds_open` opens all
  components and constructs the `actives` list; `pmix_gds_close` finalizes
  each active module, tears the list down, and frees `all_mods`.
- **`base/gds_base_select.c`** (`pmix_gds_base_select`, guarded by
  `pmix_gds_globals.selected` so it runs once) queries each component,
  calls each returned module's `init` (skipping any that fail), wraps the
  survivors in `pmix_gds_base_active_module_t { pri, module, component }`,
  and inserts them into `pmix_gds_globals.actives` in **descending priority
  order**. If zero modules survive it emits the `no-plugins` `show_help`
  topic (from `help-pmix-runtime.txt`) and returns `PMIX_ERR_SILENT` —
  `gds` requires at least one component. At verbosity >4 it prints the
  resolved priority list.

Component priorities (from each component's `component_query`, before any
`assign_module` bid):

| Component | `component_query` priority | Runnable when |
|-----------|----------------------------|---------------|
| `shmem3`  | 20 | `/proc/self/maps` exists (Linux) *and* it was built (64-bit, non-Apple) |
| `hash`    | 10 | always |

Remember these are just the *default* priorities that seed the actives
list. The number that actually decides a peer's module is what
`assign_module` returns for that peer's directives — see the top section.

## The base routing/helper layer (`base/gds_base_fns.c`)

Four exported helpers live here; the first three are the machinery behind
the selection story above:

- **`pmix_gds_base_get_available_modules()`** — returns a `strdup` of
  `all_mods` (the priority-ordered comma list), used to build the server's
  handshake advertisement.
- **`pmix_gds_base_assign_module(info, ninfo)`** — the chooser.
  Walks the actives, calls each `assign_module(info, ninfo, &pri)`, and
  keeps the highest returned priority (a module returning `pri < 0` falls
  back to its component priority). Returns the winning module or `NULL`.
  `pmix_gds_base_assign_module_for(info, ninfo, local_socket)` is the same
  for a connecting peer, and skips a `local_only` module for one that is
  not on the local socket.
- **`pmix_gds_base_setup_fork(proc, &env)`** — rotates across *all* active
  modules, giving each its `setup_fork` turn (a fan-out, like
  add/del_nspace), tolerating `PMIX_ERR_NOT_AVAILABLE`.

The heaviest routine here is **`pmix_gds_base_store_modex(buff, cb_fn,
cbdata)`**. Both components' `store_modex` delegate to it. It walks the
nested envelope structure of an aggregated fence result — an outer
`PMIX_BYTE_OBJECT` per contributing server, each holding a compression flag
plus a byte object of rank-level blobs, each of those holding a
collect-flag byte and the per-proc blobs — decompressing with
`pmix_compress` where flagged, checking that the collect flag is consistent
across servers (else the `collection-mismatch` `show_help` in
`help-pmix-server.txt` fires), and calling the component-supplied `cb_fn`
once per proc blob to store it, then once per involved nspace with a `NULL`
buffer to signal "done." Keeping this envelope-walking in the base means
neither component reimplements the wire structure; they only supply the
"store this one proc's bytes" callback.

## Core data structures

### `gds.h` — the module, component, and version

`gds.h` defines `pmix_gds_base_module_t` (above), the trivial component
typedef `pmix_gds_base_component_t` (just
`pmix_mca_base_component_t` — `gds` components that need per-component
state, like both shipped ones, wrap it in a larger struct themselves), the
`PMIX_GDS_*` macros, and the three `PMIX_MCA_gds_*_VERSION` macros that
state the framework's interface version — the numbers
`PMIX_MCA_BASE_VERSION(gds)` stamps into every component struct. It also carries the load-bearing
comment that **the GDS is not guaranteed to be thread-safe** — see
Threading.

### `base/base.h` — globals and the active-module wrapper

- **`pmix_gds_globals`** (`pmix_gds_globals_t`) — the framework state:
  `actives` (the priority-ordered module list), `initialized`, `selected`,
  and `all_mods` (the advertised comma list).
- **`pmix_gds_base_active_module_t`** `{ super, pri, module, component }` —
  one entry on `actives`, pairing a module with the priority it was
  inserted at and its component.
`pmix_gds_modex_key_fmt_t` and the `PMIX_GDS_COLLECT_BIT` /
`PMIX_GDS_KEYMAP_BIT` blob-info flags used to be declared here too. They
were deleted in August 2026, having been dead since the modex keymap was
removed in 2024. See "The modex keymap, and why it is not coming back"
in [`base/AGENTS.md`](base/AGENTS.md) before reviving the idea.

## Directory layout

```
src/mca/gds/
├── gds.h                   Framework API: module struct, PMIX_GDS_* macros, version
├── base/                   Framework infrastructure (see above)
│   ├── base.h              Internal base API: globals, active-module wrapper
│   ├── gds_base_frame.c    open/close, framework decl (no MCA params), class instance
│   ├── gds_base_select.c   query components → build priority-ordered actives list
│   └── gds_base_fns.c      available-modules, assign module, setup_fork, store_modex
├── hash/                   in-process hash-table store (always available)
└── shmem3/                 shared-memory store (server writes, clients read-only)
```

## Threading

`gds.h` states it plainly: **the GDS is not guaranteed to be thread-safe**,
and GDS functions "should always be called in a thread-safe condition —
e.g., from within an event." In practice that means the progress thread:
the server ops, client ops, and `ptl` connection handler that drive these
modules are already on `pmix_globals.evbase`. There is **no caddy pattern
inside `gds`** — the modules are synchronous transforms of their arguments;
the thread-shift happens *above* them, in the caller. The one hook for
relaxing this is the module's `is_tsafe` flag, tested via
`PMIX_GDS_FETCH_IS_TSAFE`: a module that set it `true` would permit its
`fetch` to be called off-thread. Both shipped modules set it `false`, so do
not call any `gds` entry point from an arbitrary user thread without
thread-shifting first.

## Building

The framework core (`base/`) is always built into `libpmix`. Each component
builds as a standard MCA component and is wired through the generated
`base/static-components.h`. **Both** components ship a `configure.m4`:
`hash` is "always available" (its `configure.m4` unconditionally enables
it), while `shmem3` only builds on a **64-bit, non-Apple** host (it relies
on a large virtual address space and the `/proc/self/maps`-based VM-hole
finder). On macOS, therefore, only `hash` exists; on 64-bit Linux both
build and `shmem3` is preferred at runtime when `/proc/self/maps` is
present. Adding a component means creating `src/mca/gds/<name>/` with the
usual `Makefile.am` and (if it has build prerequisites) a `configure.m4`, a
component struct opened with `PMIX_MCA_BASE_VERSION(gds)`, and a module;
the framework picks it up through `static-components.h`.

Per the top-level golden rules: editing a `Makefile.am` only needs a plain
`make`; adding or removing a *component directory* or touching a
`configure.m4` changes the build wiring resolved by `configure`, so re-run
`./autogen.pl && ./configure ... && make`. `gds` ships **no** `show_help`
text of its own — the two topics it raises (`no-plugins`,
`collection-mismatch`) live in `help-pmix-runtime.txt` and
`help-pmix-server.txt` respectively — so the regenerate-the-help-content
golden rule does not usually bite here.

## When working in this framework

- **Resolve modules through the macros / `PMIX_GDS_PEER_MODULE`, never by
  hand.** The macros encode the routing patterns above, the
  `NULL`-function fallbacks among them, and keep what "a peer's module"
  means in one place.
- **`assign_module`, not component priority, chooses a peer's module.**
  When adding a component, implement `assign_module` to bid a high priority
  only when the caller explicitly names you (via `PMIX_GDS_MODULE`) or when
  you can genuinely serve the directives, and to disqualify yourself
  (priority 0) when the caller named a *different* module — exactly as
  `shmem3` does.
- **A `NULL` module slot is a real design choice with a defined fallback.**
  If you leave `store` / `assemb_kvs_req` / `accept_kvs_resp` `NULL`,
  understand you are opting into the local-module fallback in the macros.
- **Preserve wire/format compatibility.** Job-info, modex, and get-response
  buffers are packed and unpacked by these modules and travel between peers
  that may be built from different PMIx releases; treat their layouts as
  append-only per the top-level interoperability rules, and remember a
  client and server can even be on *different* `gds` modules — the
  `NULL`-slot fallbacks and the fetch-format-for-the-requesting-peer logic
  exist precisely to keep that working.
- **Everything runs on the progress thread.** No new path may call a `gds`
  entry point without first thread-shifting, unless the module's `is_tsafe`
  says otherwise. `shmem3` does say otherwise, and that is not theoretical:
  `try_local_fetch()` in `src/client/pmix_client_get.c` consults
  `PMIX_GDS_FETCH_IS_TSAFE` on every keyed `PMIx_Get`, so on a client
  that module's `fetch` runs on the application's own thread. (Setting
  `PMIX_GET_ON_PROGRESS_THREAD` in the environment forces the ordinary
  thread-shifted path instead - a development switch for testing a
  datastore both ways, not an MCA parameter.) A module that
  sets `is_tsafe` owns the synchronization for any process-local state its
  `fetch` walks — see the `is_tsafe` section in
  [`shmem3/AGENTS.md`](shmem3/AGENTS.md).
- **Check the shape of every job-level value before using it.** The
  `pmix_info_t` array a module is handed comes from a host environment
  (which is not this project) or off the wire from a peer (which may be a
  different release). A key does not guarantee its documented type, an
  array does not guarantee a non-zero size, and a `char *` in a value
  union does not guarantee a string. The checks this framework carries
  for that: `PMIX_GDS_MODULE` must be a usable string, `PMIX_HOSTNAME`
  must be a string, an empty `PMIX_QUALIFIED_VALUE` is rejected before
  `size - 1` is computed, and a key-index table is indexed only within
  its announced length. Check the shape before indexing it.

  **An `*_INFO_ARRAY` key does not make its value an array of
  `pmix_info_t`.** The element type travels with the array, and the
  unpacker allocates the block at that type's width, so an array is
  walked as `pmix_info_t` only once its element type says so. Every site in `hash` and `shmem3` that takes
  such a value - session, job, app, node and proc arrays, the qualified
  value, the job update - goes through `pmix_gds_base_info_array()` in
  [`base/base.h`](base/base.h), which checks the shape the array
  declares and hands back the array and its size. It cannot check what
  the memory holds, and needs to only off the wire: there the unpacker
  built the block from the declared type, so the declaration is the
  contents. An array a host built in-process is its word on both. Use it rather than writing the test out again:
  of the fourteen open-coded versions it replaced, thirteen checked
  everything but the element type. `test/unit/gds_datastore`'s
  `test_mislabeled_info_arrays()` covers each key, in-process and off the
  wire.
- **A module's `store_modex` callback must report `PMIX_SUCCESS` for a
  blob it consumed.** See [`base/AGENTS.md`](base/AGENTS.md) — returning
  the unpack end-of-buffer code instead silently drops every proc after
  the first in each server's contribution, and still reports success to
  the caller. Both shipped components serve this path: the three modex
  macros resolve from the peer they are given, so a fence spanning local
  clients on `shmem3` stores through `shmem3`. (Before `9d9842e5` they
  ignored that peer and resolved `pmix_globals.mypeer`, which both the
  server and the client pin to `"hash"` — which is why `shmem3`'s modex
  half, though written, had never executed. If you are reading older
  notes that say modex storage is excluded from `shmem3`, that is what
  they are describing.)

## Testing

- **`test/unit/gds_datastore`** — module selection (including malformed
  `PMIX_GDS_MODULE` directives), the base modex envelope walker and its
  callback contract, node/proc map decoding in all accepted forms at both
  the top level and nested in a `PMIX_JOB_INFO_ARRAY`, malformed
  job-level input, store/fetch scope routing including
  `PMIX_ERR_EXISTS_OUTSIDE_SCOPE`, and the rule that a per-proc value
  the datastore derives from the maps is only a default: the host's own
  `PMIX_PROC_INFO_ARRAY` wins, but per rank and per key, so a host that
  described some procs or some keys still gets the rest filled in.
- **`test/unit/gds_fallback`** — "One datastore per namespace":
  `PMIX_GDS_PEER_MODULE()`, the record a job-data request makes, the
  switch on a hash report while the datastore is not in use, the refusal
  once it is, and the closed connection of a client whose job data went
  out before a switch.
- **`test/unit/proc_array_id`** — `pmix_gds_base_proc_array_id()`.
- **`contrib/dockerswarm/run-gds-tests.sh`** — everything a single
  process cannot reach: `shmem3` itself (it does not build on macOS, so a
  developer there gives it no compiler coverage at all, let alone
  runtime), a client fetching a peer's data from a *different* server,
  and the fixed-address attach failure that drives a switch to `hash`.

### A note on what is *not* cleaned up

A session legitimately outlives the jobs in it — that is what a session
is — so `del_nspace` drops the *job* and its reference to the session,
and never the session itself. **The signal that a session has ended is
`del_session`,** driven by `PMIx_server_deregister_session`; see
"Sessions are said, not inferred" below.

`pmix_mca_gds_shmem3_component.sessions` works the same way, with one
addition of its own: jobs in a session share a single session object
*and a single shared-memory segment*, so the segment is given back when
the session's last holder — the list's reference, plus one per job —
lets go. See [`shmem3/AGENTS.md`](shmem3/AGENTS.md).

## Sessions are said, not inferred

Jobs have always been established and torn down explicitly. Sessions
were not: one existed only as a side effect of a
`PMIX_SESSION_INFO_ARRAY` riding inside some job's registration, which
left a session with no way to be described before its first job and no
way to survive its last.

**The library must not infer that a session has ended from its last job
being deregistered.** A session with no jobs running in it is an
ordinary state, not a finished one — a persistent DVM holds an
allocation across the gaps between the jobs run in it — so only the host
knows, and it says so through `PMIx_server_deregister_session`.

Two slots carry that, and both are **fan-outs** across
`pmix_gds_globals.actives` rather than peer-resolved, for the same
reason `add_nspace`/`del_nspace` are: which module will serve the jobs
in a session is not known when the session is established, and need not
be the same for all of them.

| slot | macro | driven by |
|------|-------|-----------|
| `add_session` | `PMIX_GDS_ADD_SESSION` | `PMIx_server_register_session` |
| `del_session` | `PMIX_GDS_DEL_SESSION` | `PMIx_server_deregister_session` |

Both are optional; a module that keeps no session data leaves them NULL
and the macro treats that as success.

The inference path still works — a job naming a session the library has
not been told about establishes it — because hosts that predate the API
depend on it. What the explicit call adds is the two ends that
inference cannot express. Consumers detect it through
`PMIX_CAP_SESSION_REGISTRATION` in `pmix_version.h`.

## Adding to a job that is already registered

The global resource cache (`pmix_server_globals.gdata`) is copied into a
namespace's datastore **once**, when that namespace is first registered.
So `PMIx_server_register_resources` on a running system used to govern
only the namespaces registered after it, and every job already running
kept the description it was given. The removal half of that is
`retract_from_namespaces()`; `add_job_data` is the addition.

It is a **fan-out**, like `add_nspace`, and for a reason worth stating:
more than one module holds a namespace's job data at once. A server
assigns *itself* `hash`, so its own copy lives there, while the segments
its clients read are `shmem3`'s. Neither is "the" module for the
namespace, so resolving from `nptr->compat.gds` reaches one and misses
the other — which is exactly what the first version of this did, and
what `test/unit/gds_datastore`'s late-resource case caught.

An update from `PMIx_server_register_nspace` reaches the modules the
same way, and may carry the job's **layout** besides job-level values:
`PMIX_NODE_INFO_ARRAY`, `PMIX_APP_INFO_ARRAY` and `PMIX_PROC_INFO_ARRAY`
entries. The modules do not work these out. The server derives them
from the update's maps and arrays and compares them against its own
copy (`src/server/pmix_server_job_layout.c`), so every layout entry a
module is handed is a change, applied as given. Two rules keep that
cheap and keep the modules in agreement:

- **A node or app array is whole.** It carries the object's identity
  and every key the server holds for it, not just the changed ones. A
  shmem3 segment's node and app lists are per segment, so a reader
  takes the newest array for a node or app and drops older ones
  (`drop_shadowed_arrays()` in `gds_shmem3_fetch.c`). Without that, a
  whole-node read returns the node once for every segment that
  describes it. `test/unit/nspace_grow`'s layout phase checks it.
- **A proc array is partial**, carrying only the keys that changed for
  its rank. Per-rank data shadows per key in both modules: hash
  replaces by key in `internal`, and shmem3's `job_fetch()` walks the
  chain.

hash keeps the changed layout entries, merged per object, in
`pmix_job_t.layout_updates` and packs them after the job-level ones, so
a running client receives them with the next update. Job-level values
are still compared by each module.

A **qualified** deregistration - one asking for part of a value to go -
rides the same path. The entry survives pruned, and what the namespaces
need is the pruned value, which is an ordinary addition: a store
replaces by key, and shmem3 publishes a segment shadowing what it
replaces. A deletion would be wrong there, since it would take from a
namespace more than the host asked to remove.

## Telling clients that data has changed

A client maps what a session said when it attached. When the description
changes, a client already running has to be told, or a job launched
after the change sees the new value and one already running does not.

Two slots carry that, and they are **peer-resolved** rather than
fanned out: what a peer needs depends on the module it is bound to.

| slot | side | what it does |
|------|------|--------------|
| `pack_update` | server | pack what THIS peer needs to catch up |
| `accept_update` | client | take delivery of it |

`pmix_server_notify_gds_update()` walks the local clients, asks each
peer's own module to pack, and sends whatever comes back on
`PMIX_PTL_TAG_GDS_UPDATE`. A module with nothing to say packs nothing
and the peer is not written to at all; both slots are optional.

**Both modules implement them, and that is not optional in practice.**
`hash` is the module every non-Linux developer runs, so leaving it
unimplemented would mean session updates silently never reach a client
there — the same divergence between the two components that the
first-writer-wins rule was corrected for. `test/unit/session_update`
is what catches it: it runs against whichever module is assigned, so it
covers `shmem3` on Linux and `hash` everywhere.

**What is packed is the whole description, not the delta.** Applying it
twice, or to a peer that is already current, has to land on the same
state - `shmem3` skips every segment it already holds, `hash` replaces
by key - so a notice that arrives twice costs a walk and nothing else.
That is what makes it safe to notify more peers than strictly need it.

**A session's description is written once.** Both components take the
first description offered — the host's registration, or the first job
whose registration carried a session array — and ignore later ones
rather than merging them. `hash` could merge; `shmem3` cannot, because
its session data lives in a segment local clients have mapped and a
segment a client can see is never written again. Two components
answering a host differently is worse than either answer, so both take
the behavior available to both.

Component-internal symbols (`pmix_gds_hash_*`, and `pmix_gds_shmem3_*`
other than the few marked `PMIX_EXPORT`) are hidden in a
default-visibility build, so a unit test cannot call them. Drive a
component through the `PMIX_GDS_*` macros — which call its
function-pointer table — and through the public server API, as
`gds_datastore` does.
