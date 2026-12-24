<!--
  Copyright (c) 2026      Nanook Consulting  All rights reserved.

  $COPYRIGHT$

  Additional copyrights may follow

  $HEADER$
-->

# AGENTS.md: The PMIx Client Library

This document orients AI agents and human contributors working in
`src/client`, the client-role implementation of the PMIx APIs. It assumes
you have already read the top-level [`AGENTS.md`](../../AGENTS.md) — the
golden rules (prefix conventions, `pmix_config.h`-first include order,
constant-on-the-left comparisons, brace-everything, warning-free under
`--enable-devel-check`), the **thread-safety / progress-thread model and
the caddy pattern**, the backward-compatibility and wire-format rules,
and the copyright-header requirement all apply here and are not repeated.
This file covers what is specific to `src/client`: which public API each
file implements, the two recurring control-flow shapes (the blocking↔`_nb`
wrapper and the PTL send/recv round-trip), the client's global state, and
the invariants that are easy to break.

Like `src/class`, **`src/client` is not an MCA framework.** There is no
framework header, no components, no selection logic — just a set of `.c`
files compiled straight into `libpmix` (see [Building](#building)). It
does, however, lean heavily on nearly every framework: `ptl` for
transport, `bfrops` for pack/unpack, `gds` for the local datastore,
`psec` for the connection handshake, `pmdl`/`pnet` for spawn/fabric
support, and `preg` for regex proc expansion.

## What this directory is

`src/client` is the code that runs inside an application process (a
"client") that called `PMIx_Init`. It owns:

- the **connection lifecycle** to the local PMIx server (`pmix_client.c`);
- the **client half of every public `PMIx_*` operation** — get, fence,
  publish/lookup, spawn, connect/disconnect, group, resolve, fabric,
  topology — each of which either satisfies the request locally or packs
  a command and round-trips to the server;
- the client's **global state** (`pmix_client_ops.h`:
  `pmix_client_globals`).

A parallel `src/server` tree implements the server role and `src/tool`
the tool role; the three share `src/common`, `src/include/pmix_globals.*`,
and the frameworks. Many APIs in this directory contain role branches
(`PMIX_PEER_IS_SERVER`, `PMIX_PEER_IS_SCHEDULER`, `PMIX_PEER_IS_TOOL`)
because a server or tool process also links this same client code and may
enter these entry points.

## The two control-flow shapes

Almost every function in this directory is an instance of one of two
patterns. Learn to recognize them before editing.

### 1. The blocking ↔ non-blocking wrapper

The public API is offered in two forms: a blocking `PMIx_Foo` and a
non-blocking `PMIx_Foo_nb` that takes a user callback. The blocking form
is almost always a **thin wrapper** over the `_nb` form:

```c
PMIx_Foo(...) {
    pmix_cb_t cb;                        // or PMIX_NEW(pmix_cb_t)
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    rc = PMIx_Foo_nb(..., internal_cbfunc, &cb);  // pass an internal cb
    if (PMIX_SUCCESS != rc) { ...; return rc; }
    PMIX_WAIT_THREAD(&cb.lock);          // block until the cb fires
    rc = cb.status;
    PMIX_DESTRUCT(&cb);
    return rc;
}
```

The internal callback (commonly `op_cbfunc` / `mycbfunc` / `wait_cbfunc`)
records the result into the `pmix_cb_t` and calls `PMIX_WAKEUP_THREAD`.
When `cbfunc == NULL` is passed down, the `_nb` code recognizes the
blocking case: the caddy pointer it receives *is* the caller's stack `cb`,
so it must **not** `PMIX_NEW` its own and must **not** `PMIX_RELEASE` it.
Every `_nb` branch keys off `NULL != cbfunc` to decide whether to allocate
a caddy or reuse the passed-in one — getting that test wrong frees (or
double-frees) a stack object.

> **This wrapper is *not* the "don't call thread-shifting public APIs
> internally" hazard.** The `_nb` variants here do their work and then
> `PMIX_PTL_SEND_RECV` (or compute locally); they do not thread-shift, so
> a blocking wrapper calling its own `_nb` sibling is safe and is the
> sanctioned pattern. The hazard the top-level guide warns about is
> calling a *different* public API that posts a caddy to the progress
> thread — e.g. calling `PMIx_Notify_event`/`PMIx_Register_event_handler`
> and then `PMIX_WAIT_THREAD` from code that is *already on* the progress
> thread. `pmix_client_group.c` does exactly that on the caller thread
> during invite/join and would deadlock if driven from a handler (see its
> own header comments).

### 2. The PTL send/recv round-trip

When the request cannot be answered locally, the `_nb` code:

1. builds a `pmix_buffer_t` and `PMIX_BFROPS_PACK`s a command
   (`PMIX_*_CMD`) plus the operation's arguments;
2. allocates or reuses a `pmix_cb_t` holding the caller's callback and a
   pointer to any output object (a `pmix_fabric_t`, a `pmix_pdata_t[]`,
   etc. — **by pointer, not copied**, per the no-copy caddy rule);
3. calls `PMIX_PTL_SEND_RECV(rc, myserver, msg, recv_cbfunc, cb)` — this
   **takes ownership of `msg`** and registers `recv_cbfunc` to fire on the
   progress thread when the server replies.

`recv_cbfunc` runs on the progress thread. It first checks
`PMIX_BUFFER_IS_EMPTY(buf)` — a **zero-byte buffer means the connection
was lost** and the recv is being completed synthetically — then unpacks a
`PMIX_STATUS`, then any payload, stores payload via the GDS as needed, and
finally either invokes the user callback and `PMIX_RELEASE`s the caddy
(non-blocking) or `PMIX_WAKEUP_THREAD`s the waiter (blocking).

Getting the release/wakeup discipline right on **every** exit path
(including the pack-failure and send-failure early returns) is where most
of the bugs in this directory live. When a `PMIX_PTL_SEND_RECV` returns an
error, the caddy's recv callback will *not* fire, so the send site must
clean up the caddy itself — and then **return**, not fall through into the
blocking wait.

## The files

| File | Public API | Notes |
|------|-----------|-------|
| `pmix_client.c` | `PMIx_Init`, `PMIx_Finalize`, `PMIx_Initialized`, `PMIx_Get_version`, `PMIx_Abort`, `PMIx_Put`, `PMIx_Commit` | Connection lifecycle; the big one. |
| `pmix_client_get.c` | `PMIx_Get`, `PMIx_Get_nb` | Local-query parser, realm resolution, pending-request coalescing. |
| `pmix_client_fence.c` | `PMIx_Fence`, `PMIx_Fence_nb` | Collective barrier + modex. |
| `pmix_client_pub.c` | `PMIx_Publish[_nb]`, `PMIx_Lookup[_nb]`, `PMIx_Unpublish[_nb]` | Publish/lookup data store. |
| `pmix_client_spawn.c` | `PMIx_Spawn`, `PMIx_Spawn_nb` | Harvests envars, deep-copies the apps array, dispatches to host/pfexec/server. |
| `pmix_client_connect.c` | `PMIx_Connect[_nb]`, `PMIx_Disconnect[_nb]` | Collective connect; round-trips job data for all participating nspaces. |
| `pmix_client_group.c` | `PMIx_Group_construct/destruct/invite/join/leave[_nb]` | Largest file; invite/accept handshake via events; leader-failure watches. |
| `pmix_client_fabric.c` | `PMIx_Fabric_construct/register/update/deregister[_nb]` | Results written directly into the caller's `pmix_fabric_t`. |
| `pmix_client_topology.c` | `PMIx_Load_topology`, `PMIx_Parse_cpuset_string`, `PMIx_Get_cpuset`, `PMIx_Get_relative_locality`, `PMIx_Compute_distances[_nb]` | Mostly synchronous hwloc pass-throughs. |
| `pmix_client_resolve.c` | `PMIx_Resolve_peers`, `PMIx_Resolve_nodes` | Host-query → local-compute → server round-trip, with local fallback. |
| `pmix_client_convert.c` | `pmix_client_convert_group_procs`, `pmix_client_proc_is_included` | Internal helpers: expand PMIx-group nspaces into real members. |
| `pmix_client_ops.h` | — | Declares `pmix_client_globals` and the few cross-file helpers. |

## Client global state (`pmix_client_ops.h`)

`pmix_client_globals` (defined in `pmix_client.c`, declared in the header)
is the client's singleton state, initialized with `*_STATIC_INIT` macros
and torn down in `PMIx_Finalize`. The load-bearing fields:

- **`myserver`** (`pmix_peer_t *`) — the peer object for the local server;
  the target of every `PMIX_PTL_SEND_RECV`, `PMIX_BFROPS_PACK`, and
  server-side `PMIX_GDS_*` call. Its `sd < 0` on the singleton path.
- **`singleton`** and **`local_iof`** — **two independent booleans that
  must not be conflated.** `singleton` means "no server to talk to";
  `local_iof` means "this process constructed the server-side IOF lists."
  Finalize must tear the IOF lists down based on `local_iof`, never on
  `singleton`, or it will double-free or leak. See the comment blocks in
  `PMIx_Init`/`PMIx_Finalize`. (A prior latent crash traced to exactly
  this conflation.)
- **`grouplock`** (`pmix_mutex_t`) — guards `groups` (below). The one
  piece of client state that is genuinely shared between the caller's
  thread and the progress thread; see the rules under
  [Invariants](#invariants-and-gotchas).
- **`pending_requests`** (`pmix_list_t` of `pmix_cb_t`) — outstanding
  `PMIx_Get` requests awaiting a server reply. Gets for the same
  `nspace:rank` *and the same key*, carrying no directives, are
  **coalesced**: only the first sends; the rest are appended and
  satisfied together when the reply arrives (see `rides_on()` in
  `pmix_client_get.c`, and "A request rides on another only if that
  reply is its answer" below).
- **`groups`** (`pmix_list_t` of `pmix_group_t`) — PMIx groups this client
  currently belongs to; consulted by `pmix_client_convert_group_procs` to
  expand group references in collective calls. **Always hold `grouplock`
  across a traversal and across any use of a group's `members`** — unlike
  `pending_requests`, this list is not confined to the progress thread.
  **It stays empty when the server is v7.0 or later**
  (`pmix_client_server_has_groups()`): that server holds the membership
  (`src/server/pmix_server_grpmbr.c`), so the client sends group
  references as the caller wrote them, skips `pmix_client_proc_is_included`
  (the server checks and answers `PMIX_ERR_NOT_A_MEMBER`), destructs and
  leaves naming only the group, and finds the answer to a `PMIx_Get` of a
  group rank under the member's name in the reply (`member_in_reply` in
  `pmix_client_get.c`). The list, and every path that reads it, remains
  for a server that predates v7.0. A new path that needs a group's
  membership must either ask the server or keep that fallback.
- **`peers`** (`pmix_pointer_array_t`) — cached peer objects for data ops.
- **`iof_stdout` / `iof_stderr`** — the two static IOF sinks for forwarded
  output.
- the many `*_output` / `*_verbose` pairs — per-subsystem
  `pmix_output_verbose` channels, so debug output for get/connect/fence/
  pub/spawn/event/iof/group/base can be enabled independently.

Cross-file helpers declared here: `pmix_parse_localquery`,
`pmix_client_convert_group_procs`, and `pmix_client_proc_is_included`.
(There used to be a `pmix_client_group_cleanup` here to drain
leader-watch trackers still live at finalize. The observer registry owns
those trackers now and releases them when the event lists are
destructed, so the private survivor list and its finalize hook are
gone — see [openpmix#4059][i4059].)

## What a commit sends, and the fallback that makes it safe

`PMIx_Commit` used to fetch this process's whole local and remote store
on every call — two `PMIX_GDS_FETCH_KV`s with a `NULL` key — so one new
`PMIx_Put` re-sent everything and n put/commit cycles moved O(n²) bytes
(openpmix#4087). `_putfn` now records which keys each scope owes the
server in `pmix_client_globals.dirty_local`/`dirty_remote`/`dirty_global`,
and `pmix_client_pack_commit` (called by `_commitfn`, and by
`test/unit/client_commit.c` to read the message back) fetches only those.

**A global value is sent once.** A `PMIX_GLOBAL` put is recorded in
`dirty_global` only, and goes out in a `PMIX_GLOBAL` block that every
server back to v3.2 files at both scopes. `mark_dirty` keeps a key on one
side - global, or local and/or remote: a global put takes it off the
other two, and a local or remote put after a global one moves it to
both, because the other scope still owes the global value - the
datastore moves the global value to the other scope's table the same
way (see "Each value is held once" in `src/mca/gds/hash/AGENTS.md`).
Every fetch the commit makes is exact (`cb->scope_exact`): each block is
read from its own table only, so a resync commit sends a global value
once too, in the global block. A key that misses makes the commit a
resync. A resync used to send global values in both the local and the
remote block, because the datastore held them in both tables and a
cumulative read could not tell them from a matching local and remote
pair; every process's first commit is a resync.

**The cumulative fetch is still there and must stay.** It is not a legacy
path: `pmix_client_globals.commit_resync` selects it, and it is the only
correct answer for everything the per-key record cannot express. Set the
flag — through `pmix_client_commit_resync()` — at any new such point
rather than trying to make the record cover it. The existing ones:

- **A `PMIX_QUALIFIED_VALUE`.** Every qualified value is stored under
  that one key with the real key and its qualifiers inside the array, and
  `lookup_keyval()` in [`src/util/pmix_hash.c`](../util/pmix_hash.c)
  deliberately will not match a qualified entry against an unqualified
  fetch — so there is no key to ask for it back by.
- **A tool repointing `pmix_client_globals.myserver`** (four sites in
  [`pmix_tool.c`](../tool/pmix_tool.c)). The incoming server has seen
  nothing we sent the outgoing one. This is the case that makes the
  fallback load-bearing rather than defensive: a tool that puts, commits
  to server A, then switches to B would otherwise send B nothing at all.
- **Finalize**, so a second `PMIx_Init` in the same process starts
  cumulative instead of trusting what a previous cycle told a previous
  server. The static initializer starts `true` for the same reason.
- A per-key fetch that misses, which means the record and the datastore
  disagree; `pack_commit_scope` falls back for that scope rather than
  sending something quietly short. **Judge that miss by how much the
  result list grew, not by the status the fetch returned.** One caddy
  serves the whole loop and its `kvs` list is cumulative across the
  keys, and `pmix_gds_hash_fetch()` reports success whenever that list
  is non-empty — so from the second key onward a genuine miss came back
  as success and this fallback could never fire.

Three properties are easy to break:

- **Record on the success path only.** `_putfn` marks a key after
  `PMIX_GDS_STORE_KV` succeeds — a key whose store failed has nothing to
  fetch back. (It used to set the old `commits_pending` either way, which
  was harmless only because the fetch was cumulative.)
- **Record even when there is no server.** `PMIx_Init`'s re-entrant
  branch clears `pmix_client_globals.singleton` when a later init
  connects, so a process that published while it was a singleton must
  still owe that data to whatever server it eventually reaches. Do not
  add a `singleton` guard to `_putfn`. The *role* guard is different and
  is correct: a server that is not also a tool never commits at all.
- **Append uniquely.** A key published repeatedly between two commits is
  one key to send — the datastore replaces such a value in place. A
  record that grew per put would make a republishing loop send far more
  than the cumulative fetch it replaced, which is the opposite of the
  point. `test_repeat_put_recorded_once()` in
  [`test/unit/client_commit.c`](../../test/unit/client_commit.c) holds
  that line.

The record is cleared once `PMIX_PTL_SEND_RECV` has taken the message,
and deliberately **not** on the failure paths above: nothing was sent, so
it still describes exactly what the next commit owes. `_putfn` and
`_commitfn` both run on the progress thread, so nothing can be recorded
between packing and clearing.

**Nothing here changes the wire.** The commit message is the same
sequence of `{scope, buffer}` blocks it always was, and the server
accumulates what arrives, so a client and server of different releases
interoperate in both directions.

### A deletion is stated, not recorded

`PMIX_DEL_LOCAL`/`_REMOTE`/`_GLOBAL`/`_INTERNAL` remove a key rather than
storing one, and they cannot use the record above: it names keys for the
commit to *fetch back*, and a deleted key is exactly the one the fetch
will not find. `mark_deleted()` keeps them in `del_local`/`del_remote`
instead, and `pack_delete_scope()` states them directly — each as a kval
with a `PMIX_UNDEF` value, because the server's delete path ignores the
value and an empty one packs where a `NULL` would not.

Three things about it are load-bearing:

- **The delete blocks are emitted before the data blocks.** The server
  applies them in order, so a key deleted and then published again in one
  interval ends up present, and one published and then deleted ends up
  absent.
- **A delete forces the commit to be cumulative.** That is what removes
  any need to order the per-key record against the deletions — the data
  blocks are then built from the datastore, which already reflects both.
- **`pmix_client_commit_resync()` drops the pending deletions too**, and
  that is correct rather than lossy: every reason to resync is that the
  server about to be talked to has never seen anything we published, so
  there is nothing there to delete.

A delete also has to be applied to the module that actually serves the
namespace, not only to our own peer's "hash": our committed data is in
the modex, which belongs to that module and answers ahead of the hash.
`del_key_in_nspace_module()` does that — **except for
`PMIX_DEL_INTERNAL` reaching it from `_putfn`.** That scope names data
this process put internally, which by definition never left it and never
reached the modex, so the only thing the namespace module could hold
under that key is job-level data somebody else published — and
`del_key` takes no scope with which to spare it. `mark_deleted()`
declines to tell the server for exactly the same reason. The
`PMIX_DEL_INTERNAL` a *server* announces is the opposite case and must
reach the module: see `retract_from_namespaces()` in
[`pmix_server_setup.c`](../server/pmix_server_setup.c), where the thing
being retracted is job-level data.

`_putfn` handles a delete **above** everything that reads `cb->value` — a
delete carries none — and `PMIx_Put` relaxes its `NULL == val` check only
for these scopes. It also refuses them outright when the server is too
old to act on one: an unrecognized scope block used to be discarded
silently, so the delete would otherwise appear to succeed and do
nothing.

## Invariants and gotchas

- **Read the identity variables through `pmix_idenv_get`, never
  `getenv`.** `PMIx_Init` takes `PMIX_NAMESPACE`, `PMIX_RANK`, the server
  URIs, the token and the rest out of `environ` before it reads any of
  them (`src/common/pmix_idenv.h`), so nothing the application starts
  inherits them. `getenv` finds none of them after that - in this init,
  and in a later one of the same process.
- **`PMIx_Init` returns `PMIX_ERR_UNREACH`, not `PMIX_SUCCESS`, on the
  singleton path.** A process with no server still initializes; callers
  must treat `PMIX_ERR_UNREACH` from init as "up but unconnected," not as
  failure.
- **`PMIX_RELEASE` dereferences its argument — it is *not* a no-op on
  `NULL`.** (`pmix_obj_update()` reads the reference count straight off
  the pointer.) Any caddy field that is only sometimes populated —
  `cb->lg`, `cb->info`, a tracker's `members` — must be `NULL`-checked
  before release. This is not a defensive nicety; it is the difference
  between a working call and a segfault, and it is exactly how
  `PMIx_Get_nb(NULL, PMIX_PROCID, …)` used to crash.
- **Anything a caddy hands to the request parser must be initialized
  first.** `process_request()` both reads and writes through the `val`
  pointer it is given (`PMIX_GET_STATIC_VALUES` dereferences it to find
  the caller's storage), so passing an uninitialized local means the
  parser's own "did they provide storage?" test reads the stack.
- **Every server round-trip must gate on being connected.** The pattern
  is `pmix_client_globals.singleton ||
  !pmix_atomic_check_bool(&pmix_globals.connected)`. A helper that packs a
  command without that check (`refresh_cache` did) will happily build a
  message for a peer that was never given a transport.
- **`PMIX_PTL_SEND_RECV` only fails when the peer is already
  `finalized`, and in that case it has *not* taken the buffer.** So the
  send site owns the message on the failure path and must `PMIX_RELEASE`
  it — but must *not* release it on success, where the transport frees it.
  Several sites in this directory leaked the message here.

  **Which role makes those failure paths reachable is worth knowing
  before you decide one is dead code.** The peer these sites send to is
  `pmix_client_globals.myserver`, and *nothing in the client role ever
  sets `myserver->finalized`* — only `mypeer->finalized` is set, by
  `PMIx_Finalize`. The paths become live because the **server and tool
  roles alias the two**: `src/server/pmix_server.c` and two paths in
  `src/tool/pmix_tool.c` assign `pmix_client_globals.myserver =
  pmix_globals.mypeer`, so once `PMIx_server_finalize` /
  `PMIx_tool_finalize` marks that object finalized, every send from this
  directory fails. Keep the cleanup on those branches: it is not
  defensive padding, it is the self-served case.

  Note also the *other* way a send never completes, which the failure
  return does **not** cover: `pmix_ptl_base_send_recv()` drops the
  message and returns without ever invoking the recv callback when the
  peer has `sd < 0` or a NULL `info`/`nptr`. `PMIX_PTL_SEND_RECV` has
  already reported `PMIX_SUCCESS` by then, so a blocking caller waits on
  a lock nothing will wake. That is why `PMIx_Finalize` arms a timer
  around its wait rather than trusting the reply.
- **A `PMIX_WAIT_THREAD` after a call that might not have fired its
  callback is a hang.** `PMIx_Notify_event` and
  `PMIx_Register_event_handler` invoke the completion callback only when
  they return `PMIX_SUCCESS`; waiting on the lock unconditionally (as the
  group invite path did) blocks forever on any error. Guard every wait
  with `if (PMIX_SUCCESS == rc)`.
- **An event our server forwarded that no local handler accepted is
  parked, not dropped.** `pmix_client_notify_recv` hangs
  `pmix_event_notify_complete` (in [`src/event`](../event/AGENTS.md)) on
  the chain's `final_cbfunc`, and that is the one completion in the tree
  that is told whether anything matched — `pmix_invoke_local_event_hdlr`
  reports `PMIX_ERR_NOT_FOUND` when the walk finds nothing. Arriving
  unmatched is ordinary rather than exceptional: a handler's source range
  never leaves this process, so the server cannot filter on it. Until
  August 2026 this callback released the chain and nothing else, so such
  an event was lost to a handler registering a moment later; the parking
  code sat in `src/tool` instead, where it could not fire. See
  [openpmix#4101](https://github.com/openpmix/openpmix/issues/4101) and
  `test/unit/event_forward.c`.
- **A zero-byte recv buffer means the connection was lost.** Every PTL
  recv callback must check `PMIX_BUFFER_IS_EMPTY(buf)` before unpacking.

  **`buf` itself is never NULL, and the callbacks here disagree about that
  only cosmetically.** Both places the PTL invokes a recv callback pass
  the address of a real stack `pmix_buffer_t` — see
  [`ptl_base_sendrecv.c`](../mca/ptl/base/ptl_base_sendrecv.c), where the
  lost-connection sweep constructs an empty buffer (setting `buf.type` so
  a zero-byte unpack does not error) and hands `&buf` to every posted
  recv, and the normal path does the same around `PMIX_LOAD_BUFFER`. So
  the `NULL == buf` guards scattered through this directory are dead
  code, and the callbacks without one — `frecv`, `direcv`,
  `pmix_client_fence.c`'s `wait_cbfunc`, `pmix_client_notify_recv`,
  `client_iof_handler` — are correct as written.

  This entry used to say the two styles should be made "consistent"
  without saying which way, which is worse than useless: the empty-buffer
  check is the one that carries meaning and must never be removed, while
  the NULL check is merely redundant. Do not add NULL guards to the
  remaining callbacks on the theory that it is a real hazard, and do not
  drop an empty-buffer check on the theory that the NULL check subsumes
  it.
- **A recv callback that gives up must still complete every waiter.**
  The pending-request list in `pmix_client_get.c` is shared: the caddy the
  reply was addressed to is itself on that list, and other gets for the
  same `nspace:rank` were coalesced behind it. Releasing the caddy and
  returning (as the status-unpack failure path did) both strands a
  blocking `PMIx_Get` on a lock nothing will ever wake and frees the
  object it is still waiting on. Fall into the delivery loop instead.
- **The `_nb` entry points use `cbfunc == NULL` to mean "the caddy is in
  `cbdata`".** That is an internal convention of their blocking wrappers
  (`PMIx_Fabric_register_nb`, `PMIx_Fabric_update_nb`), but these are
  *public* APIs, so user code can call them with both arguments NULL and
  reach a `cb = (pmix_cb_t *) cbdata` that yields NULL. Validate the pair
  up front. Where the API genuinely has no other completion route — as in
  `PMIx_Compute_distances_nb`, whose reply handler calls the callback
  unconditionally — reject a NULL `cbfunc` outright.
- **An out-parameter the caller may hand you as NULL is a crash, not a
  courtesy.** `PMIx_Get` writes `*val` on both the success and the failure
  path, so it has to reject `val == NULL` before doing anything else.
  Define every OUT parameter *before* the first thing that can fail, so
  the caller can read it on an error return too.
- **The groups list is the one piece of client state that is not
  single-threaded.** `pmix_client_globals.groups` is touched by both the
  progress thread and the caller's thread, so
  `pmix_client_globals.grouplock` guards it — the list spine *and* the
  `members` array of every group on it, because the `PMIX_GROUP_LEFT`
  handler shifts that array down underneath a reader. Two rules:
  **(1)** never hold it across anything that waits on the progress
  thread — a blocking `PMIx_Notify_event`, say — because the handler on
  the other side wants the same lock; copy out what you need and release
  it first, as `PMIx_Group_destruct_nb` and `PMIx_Group_leave_nb` do.
  **(2)** it is a plain, non-recursive mutex, so nothing called while
  holding it may take it again. Do allocations and anything that can
  fail before acquiring, so error paths do not have to unwind through
  it.
- **`PMIX_CHECK_NSPACE` answers a different question than "are these
  the same namespace".** It reports a match whenever *either* side is
  NULL or empty, because it is written for "does this proc belong to
  that job?", where an unset namespace is documented shorthand for our
  own (`process_request()` in [`pmix_client_get.c`](pmix_client_get.c)
  relies on that reading). Two questions in this directory are the
  opposite kind — *is this the same proc*, and *does this namespace name
  a group I belong to* — and for those the macro turns the caller's
  shorthand into a false positive. `pmix_client_convert.c` asked the
  second one with it, so a proc named with an empty namespace expanded
  to whichever group happened to sit first on
  `pmix_client_globals.groups`, and the collective went out over that
  group's membership in place of the process the caller asked for, with
  no error anywhere. Use a plain bounded `strncmp` when byte equality is
  what you mean; `same_nspace()` in that file is the local spelling.
- **`PMIX_BFROPS_PACK` dereferences the buffer in the macro body, so a
  NULL one faults rather than reporting.** The macro reads `(b)->type` to
  pick the peer's wire version before it ever reaches a pack routine —
  there is no NULL screen anywhere on that path, and none of the `PMIX_`
  status codes come back. Every `msg = PMIX_NEW(pmix_buffer_t)` feeding a
  pack therefore has to be checked at the allocation, not relied on to
  surface as a `PMIX_ERR_BAD_PARAM` from the first pack. `PMIX_BFROPS_UNPACK`
  reads `(b)->type` the same way.
- **`PMIX_PROC_CREATE(n)` with `n == 0` yields the same NULL an
  allocation failure does.** Test the count first wherever zero is a
  legal answer — a group expansion that matched nothing, or a group
  whose membership has drained (the `PMIX_GROUP_LEFT` handler decrements
  `nmbrs` and keeps the group) — or a valid empty result is reported as
  `PMIX_ERR_NOMEM`.
- **The construct watch must be armed before the request it waits on is
  sent, and nothing fallible may follow the arming.** Both halves have
  been broken, one at a time.

  *No error after the arming.* `setup_leader_watch()` hands the observer
  registry a tracker carrying the caller's `cbfunc`/`cbdata`, and from that
  moment the watch fires on a `PMIX_GROUP_CONSTRUCT_COMPLETE` or `_ABORT`
  that names its group id and comes from its leader or our server.
  An `_nb` entry point that then returns an error has told the caller no
  callback is coming, and the caller is entitled to free what `cbdata`
  points at; for the blocking wrappers that object is a
  `pmix_group_tracker_t` on a **stack frame**. Disarming from the entry
  point is not a way out: from the handoff the tracker belongs to the
  progress thread (`watch_regcb` writes `cb->ref`, `leader_watch_observer`
  reads `cb->cbfunc`/`cb->completed`), and an entry point reaching back in
  races both.

  *No send before the arming.* Both `_nb` entry points used to send first
  and arm afterwards, on the reasoning that both calls merely thread-shift,
  so the registration would be active before any reply could arrive. It is
  not so: the send is written by the progress thread the moment it is
  shifted, and the whole construct can complete while the caller's thread
  is still descheduled between the two calls. The outcome is delivered to
  the application's handlers, the watch registers after it, and
  `PMIx_Group_invite` never returns. A construct outcome that reached a
  handler is not cached, so the registration's replay does not recover it.
  This hung `run_grpinvitesuppress.pl` about 1 run in 250 on loaded
  machines, and every time with a 300 ms pause inserted between the calls.

  So the entry points now pack the request, put it in a `watch_send_t`,
  and arm the watch with it; `watch_send_regcb()` sends it from the
  registration callback, where the observer is known to be on its list.
  A failed registration or a failed send there is reported through the
  caller's callback — the entry point has already returned success. The
  join path does this only for an acceptance that waits on a leader; a
  decline or a leaderless accept is completed by its send and sends
  directly.

  *A construct that will have no outcome completes the caller too.* The
  request's tracker holds a reference to the watch, and a reply carrying
  the server's refusal completes the caller through `watch_failed()`. The
  watch is also registered for `PMIX_ERR_LOST_CONNECTION`, and acts on it
  when `pmix_globals.connected` is false. `watch_failed()` does nothing if
  an outcome came first. Two requests made one after the other may reach
  the server in either order, since each waits for its own registration.
  `test/unit/invite_refused.c` covers it.
- **Record the group before you build the results, not after.**
  `construct_cbfunc()` reports the server's status in `ret` and assembles
  the caller's results separately, so every failure in that assembly is
  invisible to the caller — it is still told the construct succeeded. When
  the registration sat after the assembly, one failed
  `PMIx_Info_list_add()` jumped past it, and the caller was handed a
  successful construct for a group nothing local knew about: the next
  `PMIx_Group_leave` or `PMIx_Group_destruct` answered `PMIX_ERR_NOT_FOUND`
  with nothing having reported an error anywhere. The registration is the
  part that must not be skipped, so it goes first. `add_group()`'s status
  is worth logging at both call sites for the same reason — it is the only
  trace an OOM there will ever leave.
- **`PMIx_Group_leave_nb` drops the group before it notifies, and that
  order is deliberate.** The membership snapshot, the removal from
  `pmix_client_globals.groups` and the release all happen under
  `grouplock`; the `PMIx_Notify_event` that announces the departure is
  issued after the lock is dropped, because the `PMIX_GROUP_LEFT` handler
  it drives — including the local delivery to ourselves — takes that same
  lock and shifts members out of exactly this array. A failure of that
  notification therefore returns an error to a caller whose group is
  already gone, and a retry answers `PMIX_ERR_NOT_FOUND`. That is not a
  defect to repair by re-adding the group: we have in fact left, the API
  defines the operation as complete once the event is locally generated,
  and re-publishing a group we have already released would put a tracker
  back on a list the progress thread is reading.
- **Nothing half-built may go on the groups list.** Every caller
  expanding a group reference compares against `grp->grpid` and indexes
  `grp->members`, both without a NULL check, and they run on the other
  thread. So `add_group()` has to finish the tracker before it publishes
  it and unwind completely if it cannot: a failed `strdup` or
  `PMIX_PROC_CREATE` leaves the list exactly as it found it. The same
  reason makes the duplicate scan guard `grp->grpid` — it is comparing
  against entries other paths built.
- **A datastore *write* from the caller's thread is worse than a read
  from it, and `PMIX_GDS_DEL_NSPACE` is the one that bites.** The
  fourteenth sweep's rule is about fetches, but the reason behind it —
  every store runs on the progress thread and `gds/hash` takes no locks —
  applies with more force to a deletion, which tears down the trackers a
  concurrent store or fetch is standing in. `PMIx_Disconnect_nb` used to
  drop the other participants' cached data inline, so an application
  calling it while a reply for an outstanding `PMIx_Get` on one of those
  namespaces came in was a use-after-free. The delete now happens in the
  reply handler, which is the progress thread by construction. Every
  other `PMIX_GDS_DEL_NSPACE` in the tree is already inside a
  thread-shifted handler — `_deregister_nspace()` in
  [`src/server/pmix_server_registration.c`](../server/pmix_server_registration.c);
  keep it that way.
- **Cleanup that a collective's success is supposed to authorize belongs
  in the reply handler, not in front of the send.** The same disconnect
  delete also ran before the message was packed, so a pack failure, a
  dead transport or a server that answered with an error left this
  process still connected *and* holding no copy of its peers' job data.
  Whatever a completed operation entitles you to throw away, throw it
  away once the reply says the operation completed — and not on the
  `PMIX_ERR_UNREACH` path, which is a lost connection rather than a
  finished disconnect.
- **`pmix_cb_t`'s destructor does not free `procs`.** It is a borrowed
  pointer on every other path, so a caddy that is given ownership of one
  — as the disconnect caddy is, to carry the participant array over to
  its reply handler — has to free it explicitly, on the send-failure path
  as well as in the handler.
- **Never unpack a wire count straight into the caller's
  out-parameter.** The check itself is the tree-wide one —
  `pmix_bfrop_count_fits(buf, ninfo, PMIX_INFO)` before the count sizes
  anything, and a check of the allocation it sizes (see
  [`src/server/AGENTS.md`](../server/AGENTS.md)). What is specific to
  this directory is *where the count lands*. `frecv()` in
  [`pmix_client_fabric.c`](pmix_client_fabric.c) unpacked it directly
  into `cb->fabric->ninfo`, which is a field of the `pmix_fabric_t` the
  application handed in — so every failure after that point returned an
  error *and* left the caller holding a count standing in front of a NULL
  or short array. Unpack into a local, allocate, fill, and assign the
  pointer and the count to the caller's object together, as the last
  thing you do.
- **Put every check that can refuse the call above anything the refusal
  would have to clean up.** The entry points here open with a run of
  screens — `initialized`, `connected`, `progress_thread_stopped`,
  parameter validation, and `pmix_progress_thread_check_blocking()` on
  the blocking ones — and each is a bare `return`. `PMIx_Lookup` built
  its key argv *between* two of them, so the one exit that returns
  without freeing it was `PMIX_ERR_WOULD_BLOCK` — leaking an argv per
  call in exactly the case the screen exists to catch, a caller on the
  progress thread. Keep the screens contiguous.
- **Realm directives change where data comes from.** In `PMIx_Get`, the
  `PMIX_NODE_INFO` / `PMIX_APP_INFO` / `PMIX_SESSION_INFO` directives and
  the hostname/nodeid/appnum/sessionid qualifiers redirect the lookup to a
  different realm; the parser in `process_request`/`get_data` augments the
  info array (setting `cb->infocopy = true` so the *new* array is freed,
  never the caller's). A **NULL key is legal** ("all data for this proc"),
  so realm code must not assume `cb->key` is non-NULL.
- **`pmix_globals.sessionid` is a cache, and usually an empty one.**
  It is filled only when job data carries `PMIX_SESSION_ID` as a value
  of its own; the server sends the id inside the job's
  `PMIX_SESSION_INFO_ARRAY`, which binds the job's session in the
  datastore and leaves the cache at `UINT32_MAX`. So `get_data()` uses
  it only when it is set, and otherwise asks the datastore
  (`lookup_sessionid()`), which both modules answer from the session
  the job is bound to - or "not found" for a job registered without a
  session. Every form of `PMIx_Get(..., PMIX_SESSION_ID, ...)` for the
  caller's own job used to answer `UINT32_MAX` under PRRTE. Covered by
  `check_client_session()` in `test/unit/get_api.c`.

  The id worked out that way answers a request for `PMIX_SESSION_ID`
  and nothing else. Any other session-realm request goes out with
  `UINT32_MAX` unless the caller named a session, which every datastore
  and the server read as "the session of the job this proc belongs to".
  Naming the number instead looks harmless and is not: `gds/hash` files
  a server's answer to such a request as the job's own session data
  (`accept_kvs_resp()`), and a client whose job data lives in
  `gds/shmem3` has no record in `hash` of which named session its job is
  in - so after a session update it could not map, the client stored the
  server's answer and then missed it when it asked by number.
  `test/unit/update_attach_fail` fails every run that way on Linux.
- **Local GDS fetches on the progress thread must set `PMIX_OPTIONAL`.**
  Otherwise the GDS may try to up-call the server, which deadlocks the
  progress thread. `pmix_client_resolve.c` relies on this.
- **`cb->infocopy` governs info-array ownership**; `fcd->copied` governs
  the spawn caddy's info/apps ownership; the group tracker's fields and
  the fabric `cb->fabric` are pointer-shared with the caller. When you add
  an allocation to a caddy, make sure the matching destructor frees it and
  the ownership flag is actually set.
- **`PMIX_RELEASE(x)` nulls `x`.** After releasing a caddy you cannot
  touch it (or dereference it in a later fall-through). The blocking paths
  in particular must `return` immediately after releasing on an error, not
  fall into a `PMIX_WAIT_THREAD`.
- **Some entry points run on the caller's thread by design**, doing their
  pre-send work (validation, group expansion, GDS reads) before handing
  off to the PTL/progress thread. Group invite/join issue events from the
  caller thread precisely because the blocking event APIs would deadlock
  on the progress thread. The client's `groups` list is also mutated from
  the caller thread in some paths and the progress thread in others; treat
  concurrent multithreaded use of these APIs with suspicion.
- **Wire compatibility.** These files pack/unpack command messages;
  the order and content of packed fields is ABI across versions. Append
  only at the end, tolerate `PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER` on
  trailing reads (older peers), and never reorder — see the top-level
  "Version Interoperability" rules.
- **An optional trailing field must be packed through a scratch buffer,
  and a pack failure on one is not necessarily an error.** The receiver
  reads these with a trailing unpack and treats
  `PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER` as "the peer sent none", so
  *omitting* one is a supported wire state — and sometimes the only
  possible one. A `PMIX_DATA_ARRAY` of `PMIX_INFO` (which is what both
  of `PMIx_Connect_nb`'s trailing blobs are) **cannot be packed for a
  pre-v4 peer at all**: its bfrops has no registered array-element
  handler for `PMIX_INFO`. Two consequences:
  - Packing straight into the message is wrong even when you ignore the
    status, because the failure is partial — the element type and count
    are written before the elements fail — so the wire gets a
    half-encoded field the receiver has to trip over and skip.
  - Turning that failure into a hard error breaks cross-version connect
    outright. This is not hypothetical: it is what the
    `run-xversion` v3.2 job caught (`--test-resolve-peers`, which drives
    a multi-nspace connect, hung).

  `append_optional()` in `pmix_client_connect.c` is the pattern: pack to
  a scratch `pmix_buffer_t`, `PMIX_BFROPS_COPY_PAYLOAD` it onto the
  message only if that succeeded, and report success either way. Reserve
  a hard error for failing to append something you *did* manage to pack.
- **Reproduce cross-version failures locally rather than guessing.** The
  `run-xversion` workflow just runs `test/pmix_test` from one build
  against `test/pmix_client` from the other, so a checkout of the release
  branch beside your tree reproduces any of its cases directly, e.g.
  `…/v3.2/test/pmix_test -n 5 --test-resolve-peers --ns-dist "1:2:2" -e
  …/master/test/pmix_client`. Run it both directions — the two are
  separate CI steps and fail independently.
- **Tolerating a short read is not the same as reporting one.** A recv
  callback that treats `PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER` as
  acceptable — the server had nothing more to send — must then *reset*
  `rc`, because that value is usually what gets handed to the user's
  callback. `frecv` and `direcv` both tested for it and then fell
  through to the completion with it still set, so a fabric register or a
  distance computation the server said had succeeded was reported to the
  application as an unpack error.
- **A blocking API that discards the server's reply always returns
  success.** Two entry points used a generic "just wake the caller"
  recv callback that throws the buffer away — `PMIx_Commit` (fixed in
  the first pass) and `PMIx_Abort` (fixed in the second). The server
  packs a status for both. If you add a command whose reply carries a
  status, give it a callback that unpacks one; `unpack_ack()` in
  `pmix_client.c` is the shared helper.
- **Put a `pmix_output_verbose()` call *after* the parameter checks, not
  above them.** It is a macro (`src/util/pmix_output.h`) that tests the
  stream's level before evaluating anything, so its arguments cost
  nothing while the channel is off — but they *are* evaluated once it is
  on. A verbose line sitting above the validation therefore turns a
  clean `PMIX_ERR_BAD_PARAM` into a segfault for anyone who raises the
  verbosity, which is the worst possible shape: the crash appears only
  while being debugged. `PMIx_Put` printed `key` and dereferenced
  `val->type` before validating either.

  Note this cuts the other way too: because the arguments are skipped
  when the channel is off, there is no reason to hand-guard a verbose
  call with a verbosity test of your own. That is what the macro does,
  and `pmix_output_get_verbosity()` is a real function call, so the
  "optimization" is slower than the thing it replaces.
- **`PMIX_BFROPS_PACK` rejects a NULL source before the type-specific
  packer sees it.** `pmix_bfrops_base_pack()` fails `NULL == src && 0 <
  num_vals` with `PMIX_ERR_BAD_PARAM`, so a packer that handles NULL
  (`pmix_hwloc_pack_topology`, `pmix_hwloc_pack_cpuset`) can never be
  reached that way. To send "I have none of this, use yours", pack an
  *empty object* — a zeroed `pmix_topology_t`/`pmix_cpuset_t` — not a
  NULL pointer. `PMIx_Compute_distances_nb` had exactly this wrong and
  its entire ask-the-server fallback failed with BAD_PARAM instead of
  sending.
- **A recv callback that fills a caller-owned object must free what was
  already in it.** `PMIx_Fabric_update` refreshes a `pmix_fabric_t` that
  `PMIx_Fabric_register` already populated, and both `frecv` and `fcb`
  simply `PMIX_INFO_CREATE`d over `fabric->info`, orphaning the previous
  array on every update.
- **Ownership flags govern the caddy, not everything the caddy touched.**
  `cbdes()` does *not* release `cb->value`, so any path that copies out
  of it rather than handing it over owns the original. `PMIx_Get` under
  `PMIX_GET_STATIC_VALUES` xfers into the caller's storage and used to
  walk away from the library's copy.

## Testing

There are two tiers, and the split is forced by the architecture: almost
every function here either answers locally or round-trips to a server, so
a test with no server can only reach the first half.

**Tier 1 — `test/unit/client_api.c` (in `make check`).** Runs as a
singleton. Covers what a client decides by itself: the `PMIx_Get`
shortcuts that `process_request` answers outright, the pointer/static
value forms, and the parameter validation on `PMIx_Get[_nb]`,
`PMIx_Put`, `PMIx_Spawn[_nb]`, `PMIx_Compute_distances[_nb]`,
`PMIx_Resolve_peers`/`PMIx_Resolve_nodes`, the group out-parameters, the
fabric APIs and the topology entry points. Every case in it is a
regression for a specific defect listed below; several of them
segfaulted before. See [`test/unit/AGENTS.md`](../../test/unit/AGENTS.md).

> **Know what a singleton can and cannot reach.** Most entry points here
> check `initialized` → `connected` → `progress_thread_stopped` *before*
> validating their arguments, so with no server the state checks answer
> first and the parameter checks are unreachable. That is why the
> coverage above is exactly the set of APIs that validate before (or
> without) gating on `connected` — `PMIx_Get`, `PMIx_Put`,
> `PMIx_Compute_distances`, the resolve pair, the fabric calls, the
> `pmix_client_topology.c` entry points (which answer out of hwloc and
> never round-trip, so they gate on `initialized` alone), and
> `PMIx_Spawn`, whose apps check deliberately precedes its connected
> check. For the group APIs only the OUT-parameter defaults are
> testable, because those are established ahead of every check. Don't
> "fix" a group parameter check by hoisting it above the state checks
> just to make it testable — the ordering is the convention here.

**Tier 1b — `test/unit/resolve_api.c` (in `make check`).** The one
place in `make check` that reaches the *local computation* behind
`PMIx_Resolve_peers`/`PMIx_Resolve_nodes` rather than just their argument
checks. It comes up as a server with a stub host module — no `query`
entry point, so both APIs fall through their host branch to the
thread-shifted local path — and registers two namespaces on this one
node, one with peers here and one whose `PMIX_LOCAL_PEERS` is explicitly
the empty string. That is the input behind the ninth sweep's findings.
Note the second namespace must be registered with a node-info array and
**no proc map**: the map-driven derivation in `store_map()` replaces a
host-supplied `PMIX_LOCAL_PEERS`, so a proc map would overwrite the value
under test.

**Tier 1c — `test/unit/spawn_api.c` (in `make check`).** The same
stub-host-server trick, applied to `PMIx_Spawn`. It exists because a
singleton *client* cannot reach spawn's argument handling at all —
`PMIx_Spawn_nb` gates on `connected` before it looks at `job_info`, and
the apps copy sits below that gate too, so the only argument check a
singleton reaches is the `apps`/`napps` one that deliberately precedes it
(covered in `client_api.c`). A **server** is let through that gate so it
can hand the request to its own host, so the directive scan and the apps
copy both run and the call then stops at the absent
`pmix_host_server.spawn`. `PMIX_ERR_NOT_SUPPORTED` is therefore the "got
all the way through the argument handling" marker, and every case in the
file asserts it. Use the same shape for anything else in this file whose
input handling sits below a `connected` gate.

**Tier 1a — `test/unit/run_grpinviteothers.pl` (in `make check`).**
Drives `examples/group_invite_others` through `test/simple/simptest`:
four clients, with rank 0 attempting to invite ranks 1..3 without
joining. That is not a legal group, and the test asserts the refusal —
`PMIx_Group_invite` answers `PMIX_ERR_NOT_A_MEMBER` - the same status
`PMIx_Group_construct` gives for the same mistake - and no invitation is
issued. It fails loudly if a group forms anyway.

**Tier 2 — `contrib/dockerswarm/run-client-tests.sh`.** Drives the
`examples/` clients through PRRTE across the ten-container swarm, so the
ranks sit behind *different* PMIx servers. That is the only way to
exercise the real subject of this directory: a `PMIx_Get` whose answer is
on another node takes the whole
pack → `PMIX_PTL_SEND_RECV` → `_getnb_cbfunc` → GDS-store → deliver path,
including the pending-request coalescing; `PMIx_Fence` has something to
modex; publish/lookup resolves up through the daemons; `PMIx_Spawn` plus
`PMIx_Connect` exercise the multi-nspace job-info exchange. Requires
`./build.sh` first, so the clients link the PMIx you are reviewing rather
than one baked into the image.

Do not diagnose functional failures against an `--enable-test-build`
tree — its shimmed `pcompress`/`psec` components are non-functional (see
the top-level guide).

## Defects found in the July 2026 review

Recorded so the same ground is not re-covered, and because each one names
a pattern worth checking whenever you touch a sibling function. All are
fixed on `topic/client-review`; the first three are the ones with
regression coverage in `test/unit/client_api.c`.

*Crashes:*

- `gcbfn()` released `cb->lg` unconditionally, but the caddy built for a
  locally-answered request never has one — so **every**
  `PMIx_Get_nb(NULL, PMIX_PROCID, …)` (and the `PMIX_VERSION_NUMERIC` and
  `PMIX_RANK` shortcuts) segfaulted.
- `PMIx_Get_nb` passed an uninitialized `val` to `process_request`, which
  dereferences it under `PMIX_GET_STATIC_VALUES`.
- `refresh_cache()` dereferenced the caller's `proc`, which `PMIx_Get`
  explicitly allows to be NULL, and packed a message with no server to
  send it to.
- `PMIx_Get` wrote through `val` without checking it for NULL.
- `PMIx_Spawn_nb` called `pmix_basename(aptr->cmd)` on the branch where
  the caller supplied `argv` but no `cmd` — a documented-legal
  combination, and `pmix_basename(NULL)` returns NULL straight into a
  `strcmp`.
- `PMIx_Spawn` copied `cb->pname.nspace` without checking it, which the
  server-role path leaves NULL when the spawn fails.
- The fabric `_nb` entry points and `PMIx_Compute_distances_nb`
  dereferenced a NULL caddy / callback (see the invariant above).

*Hangs and use-after-free:*

- `_getnb_cbfunc()` released the caddy and returned when the status
  unpack failed, stranding blocked callers on a freed lock.
- `invite_setup()` waited on a lock unconditionally after
  `PMIx_Register_event_handler` and after `PMIx_Notify_event`.

*Leaks and lifetime:*

- `PMIX_PTL_SEND_RECV` failure paths leaked the message in `PMIx_Init`,
  `PMIx_Finalize`, `PMIx_Abort`, `_commitfn`, `get_data`,
  `refresh_cache`, `fallback_to_hash` and both `PMIx_Resolve_*`.
- `get_data()` left `cb2` undestructed when a GDS fetch failed.
- `PMIx_Connect_nb` leaked `cb2` on the info-list error paths, and
  constructed a `pmix_buffer_t pbkt` it never used.
- `respeer()`/`resnode()` allocated `cb->info` without setting
  `cb->infocopy`, so the caddy destructor never freed it.
- `PMIx_Fabric_deregister` freed `fabric->info` but left the pointer
  dangling, so a second deregister freed it again.
- `construct_cbfunc()` adopted `darray` from `PMIx_Info_list_convert`
  without checking the return, handing the tracker an uninitialized
  pointer for its destructor to free.

*Correctness:*

- `pmix_client_convert_group_procs()` silently dropped a proc whose group
  rank was past the end of the membership, producing a short participant
  list that failed much later as `PMIX_ERR_NOT_A_MEMBER` or as a
  collective that never completed. It now returns `PMIX_ERR_NOT_FOUND`.
  Its wildcard branch also `continue`d the group loop where it meant to
  `break`.
- Several GDS fetches took `pmix_list_remove_first()` without a NULL
  check on paths where the siblings around them have one.

*Concurrency and API contract (second pass):*

- **`pmix_client_globals.groups` had no lock**, but is not confined to
  one thread: the progress thread appends to it (`add_group` from
  `construct_cbfunc`, and `record_group()` from the construct watch) and
  *edits a live membership
  array in place* (the `PMIX_GROUP_LEFT` handler shifts a departed proc
  out), while the caller's thread reads and removes from it in
  `PMIx_Group_leave_nb`, `PMIx_Group_destruct_nb`, and every collective
  that expands a group reference through
  `pmix_client_convert_group_procs()`. It is now guarded by
  `pmix_client_globals.grouplock` — see the rules below.
- `_commitfn()` ignored the server's reply. The generic `wait_cbfunc` it
  used discards the buffer, so the status the server returns for
  `PMIX_COMMIT_CMD` was thrown away and every commit reported success —
  including one the server rejected, which is exactly the case a caller
  needs to hear about. It now has its own `commit_cbfunc` that unpacks
  the reply.
- `PMIx_Group_join` declared `results`/`nresults` unused, leaving the
  caller's pointers as whatever was on the stack. Both are now defined
  before anything can fail, and a NULL for either is honored (the man
  page documents them as optional). See the known gap below for why they
  come back empty.

*Known, left alone (deliberately):*

- **The library's own event handlers could be silently suppressed by the
  application — [openpmix#4059][i4059]. Mostly fixed; read this before
  touching the group event code.** Both registrations here
  (`invite_setup`'s answer counter and `setup_leader_watch`'s watch)
  were ordinary multi-code handlers, and the chain visits `first` →
  `single-code` → `multi-code` → `default` → `last`, so an application
  handler registered for a *single* one of those codes ran first and
  ended the chain with the ordinary `PMIX_EVENT_ACTION_COMPLETE`. That
  hung `PMIx_Group_invite` forever and kept the leader-failure watch
  from ever firing.

  Both are now **internal observers**
  (`pmix_event_register_observer`, see the "Internal observers" section
  of [`src/event/AGENTS.md`](../event/AGENTS.md)): they run ahead of the
  application's chain and cannot be pre-empted. Two rules follow for
  anyone editing them. **If you need the library to see an event here,
  register an observer, not a handler** — a handler is exactly the
  defect. And **an observer must not block**: it runs inline on the
  progress thread, so bookkeeping, `invite_wake()`, a non-blocking
  `PMIx_Notify_event`, and `pmix_event_deregister_observer()` are fine,
  while `PMIX_WAIT_THREAD` and the blocking public APIs are not.

  The follow-ons that work unblocked have since landed too: the
  announcement is now a chain of non-blocking notifications driven from
  the progress thread (which is what makes `PMIx_Group_invite_nb` work
  at all), and `PMIx_Group_join[_nb]` completes when the construct
  resolves, returning the group id and membership. See
  `PMIX_CAP_GROUP_JOIN_COMPLETES`.

  Do **not** re-derive any of this from the code: an earlier comment in
  this file blamed the construct event "not being guaranteed to reach
  the acceptor", which sent readers after a protocol problem that does
  not exist. The event always arrived reliably; the library just could
  not see it.

  Regression coverage: `test/unit/run_grpinvitesuppress.pl` drives
  `examples/group_invite_suppress`, whose leader registers exactly the
  chain-ending `PMIX_GROUP_INVITE_ACCEPTED` handler that used to hang
  it; `test_observer` in `test/unit/event_chain.c` covers the mechanism
  itself.

[i4059]: https://github.com/openpmix/openpmix/issues/4059

## Defects found in the August 2026 review (second sweep)

A second pass over the same directory. Grouped the same way; everything
here is fixed on `topic/client-review-2` unless the entry says otherwise.
The regression cases are in `test/unit/client_api.c` and (for the group
one) `test/unit/run_grpinviteothers.pl` plus the swarm suite.

*Crashes on inputs the API permits:*

- `PMIx_Put` dereferenced `val->type` and printed `key` in a
  `pmix_output_verbose()` that sat **above** the validation meant to
  catch them — and never checked `val` at all, so `_putfn` dereferenced
  it again. Both NULLs were segfaults.
- `PMIx_Compute_distances`, `PMIx_Resolve_peers` and `PMIx_Resolve_nodes`
  each set their OUT parameters to a default on the way in without
  checking them, so a NULL for any of them was a store to address zero.
- `PMIx_Group_construct` and `PMIx_Group_invite[_nb]` wrote `*results` /
  `*nresults` unchecked, though the man page documents both as optional
  (this is the same defect fixed in `PMIx_Group_join` last pass, in the
  three siblings that were missed).
- `PMIx_Group_join[_nb]` never validated `grp`, and `setup_leader_watch()`
  hands it straight to `strdup()`.
- `PMIx_Spawn[_nb]` never validated `apps`/`napps` before walking the
  array, so `apps == NULL` with `napps > 0` dereferenced NULL. An `argv`
  whose first element is NULL reached `strdup()`/`pmix_basename()` the
  same way.
- `PMIx_Fabric_deregister[_nb]` was the one fabric entry point with no
  `initialized` gate, yet it reaches `PMIX_PEER_IS_SCHEDULER(mypeer)` —
  and `mypeer` does not exist until `PMIx_Init` has run.
  `PMIx_Fabric_construct(NULL)` dereferenced its argument.
- `PMIx_Init` took `pmix_list_remove_first()` for the debugger-stop key
  without a NULL check and then dereferenced `kv->value` (and leaked
  `kv` on the unrecognized-type return).
- `process_request()` `strdup`'d a `PMIX_HOSTNAME` qualifier's string
  without checking its type or the string itself.

*Functional defects:*

- **`PMIx_Compute_distances_nb` could never ask the server.** The
  fallback deliberately passes a NULL topology (and, on one path, a NULL
  cpuset) to mean "use your own" — which the server explicitly supports
  — but `pmix_bfrops_base_pack()` rejects a NULL source before the
  hwloc packer that understands it is reached. Every request that could
  not be answered locally therefore returned `PMIX_ERR_BAD_PARAM`
  instead of being sent. Now packs empty objects, and
  `pmix_hwloc_pack_topology()` treats an empty topology the same as the
  NULL it already handled. **No automated coverage** — forcing a client
  whose local hwloc computation fails is not something the test
  environments can arrange; verified against the server handler
  (`pmix_server_device_dists`) by inspection.
- **`PMIX_GROUP_NOTIFY_TERMINATION` was never recorded on a group.**
  `PMIx_Group_construct` scanned the directives and stored the flag on
  its own wrapper tracker; `construct_cbfunc` reads it from the *inner*
  tracker built by `PMIx_Group_construct_nb`, where it was always false.
  Worse, `construct_cbfunc` calls `add_group()` first and `add_group()`
  ignores a repeat request for a group it already holds — so the
  correctly-flagged call that followed from `info_cbfunc` could not
  correct it. `PMIx_Group_destruct` therefore never re-applied the
  policy for anybody. The scan now happens in `_nb`, on the tracker that
  is actually consulted.
> **Note (invite/join moved to the server).** `PMIx_Group_invite` and
> `PMIx_Group_join` now send `PMIX_GROUP_INVITE_CMD` /
> `PMIX_GROUP_JOIN_CMD` and the operation runs in `pmix_server_group.c`;
> `invite_setup()`, `invite_observer()`, `invite_wake()`,
> `invite_finish()`, `announce_step()`, `invite_timeout()`,
> `invite_teardown()` and `get_endpts()` are gone from this file. A member's
> contribution is what it has *committed*, which only its server knows, so
> the client could never assemble it correctly. Entries below that name
> those functions are kept as a record of what the reviews found — they
> describe code that no longer exists here.

- **`invite_setup()` resolved an invitation one answer early whenever
  the leader was not itself an invitee.** It credited the leader's own
  answer unconditionally (`nanswered = 1`) but only set the matching
  per-member flag if it found itself in the `procs` array.

  Superseded: a leader that is not a member is not a legal invitation at
  all, and is now refused where the invitation is created - the detection
  openpmix#3850 asked for, since the failure it otherwise produces (the
  leader waiting out a completion event addressed to a group it is not in)
  is very hard to chase down. The defect
  above was a real one in the accounting, but the shape that exposed it
  cannot arise. `examples/group_invite_others.c` now asserts the
  refusal.
- `PMIx_Abort` discarded the server's reply and always returned
  `PMIX_SUCCESS`, so a host that refused the abort (or does not support
  one) never reached the caller. Same shape as the `_commitfn` defect
  from the first pass.

*Leaks and lifetime:*

- `PMIx_Fabric_update` orphaned the fabric's previous info array —
  `frecv()` and `fcb()` both `PMIX_INFO_CREATE`d straight over
  `fabric->info`, and update is precisely the call made against an
  already-populated fabric.
- `PMIx_Get` under `PMIX_GET_STATIC_VALUES` copied into the caller's
  storage and abandoned `cb->value`, which no destructor frees.
- `resolve_peers()` leaked its `tmp` argv when the aggregate walk
  collected entries but resolved no peers (an nspace whose local-peer
  list is an empty string).

*Correctness, lesser:*

- `frecv()` and `direcv()` tolerated a trailing
  `PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER` and then reported it to the
  caller as the result of an operation the server had said succeeded.
- `PMIx_Connect_nb` ignored the pack status when appending the
  job-level info array, silently sending a message missing the data the
  server waits for. Every other pack in that function is checked.
  **Simply checking it was wrong too** — see the optional-trailing-field
  invariant above. Both of its trailing blobs now go through
  `append_optional()`, which omits what a peer cannot represent and
  errors only on a genuine failure. The first attempt at this fix broke
  connect against every pre-v4 server; caught by the `run-xversion` v3.2
  job, and the endpoint blob had the same latent exposure even before
  this pass.
- `destruct_cbfunc()` dropped the group from the local list on the
  empty-buffer path but not on the NULL-buffer path.
- `PMIx_Spawn_nb`'s "find the end sentinel" loop tested `m < SIZE_MAX`
  *after* dereferencing `aptr->info[m]`, so the guard below it was dead.
- `PMIx_Group_join_nb` carried a `PMIX_TIMEOUT` loop that recognized the
  directive and did nothing with it. Removed, and the unused parameters
  named as such — join takes no directives today.

*Known, left alone (deliberately):*

- **`PMIx_Group_invite_nb` and the join completion point are fixed** —
  both were left open here after the second sweep, and both landed with
  the [openpmix#4059][i4059] work.

  `PMIx_Group_invite_nb` used to be inert: it resolved the invitation,
  fired the caller's callback and stopped, announcing nothing, so no
  group formed and it leaked its tracker and registration on every call.
  The cause was structural — `invite_announce()` was a straight line of
  *blocking* `PMIx_Notify_event` calls, so it could only run on the
  blocking form's own thread after it woke, and the `_nb` form has no
  such thread to borrow. It is now `announce_step()`, a chain of
  non-blocking notifications driven from the progress thread with the
  teardown hung off the end, which both forms share. Two things to know
  if you touch it: the chain's position lives on the tracker
  (`astate`/`aidx`/`ainfo`) because nothing else survives between the
  steps, and each notification's info array must outlive the call that
  carries it — which is why it is built on the heap into `cb->ainfo` and
  freed by the completion callback.

  `PMIx_Group_join[_nb]` now completes when the construct resolves, per
  its man page, carrying the group id and membership; the construct
  watch is what completes it. Ownership of the caller's completion is
  decided *before* the acceptance notification goes out, because once
  that is away its own completion can fire at any moment — get that
  ordering wrong and the caller is either completed twice or never.

- The `resolve_peers()` items are closed: its pre-v3.2 branch has been
  removed (see "Smaller items carried forward" in
  `docs/review-notes.rst`). The handler-suppression problem from the first
  pass is fixed; see the updated entry in the previous section for what
  that did and did not cover.

## Defects found in the August 2026 review (third sweep)

A third pass, reading every file in the directory again. Everything here
is fixed unless the entry says otherwise. The two topology ones have
regression coverage in `test/unit/client_api.c`; the rest are on paths a
singleton cannot reach (see [Testing](#testing)) and were verified by
inspection against the code that consumes them.

*Type confusion:*

- **`PMIx_Init` announced "ready for debug" to a target that does not
  exist.** The `PMIX_EVENT_CUSTOM_RANGE` directive was loaded straight
  from `pmix_client_globals.myserver` — a `pmix_peer_t *` — as
  `PMIX_PROC`. `PMIx_Value_load()` for `PMIX_PROC` `memcpy`s
  `sizeof(pmix_proc_t)` out of whatever it is handed, and a
  `pmix_peer_t` begins with its `pmix_object_t` header, so the
  notification's target nspace/rank was the object's class pointer and
  reference count reinterpreted as a string and an integer. The event
  went nowhere and no debugger ever saw the `PMIX_READY_FOR_DEBUG`.
  It now loads the server's real process ID from
  `myserver->info->pname`. The general rule: **`PMIX_INFO_LOAD` is a
  `memcpy` behind a type tag, so it cannot catch a mismatched
  argument** — nothing between the call site and the consumer will
  either. `pmix_client_group.c` has this right in every one of its five
  custom-range loads; this was the odd one out.

*Crashes on inputs the API permits:*

- **`PMIx_Load_topology(NULL)` segfaulted.**
  `pmix_hwloc_load_topology()` reads `topo->source` as its very first
  act. Its two siblings — `pmix_hwloc_parse_cpuset_string()` and
  `pmix_hwloc_get_cpuset()` — had already been given exactly this
  screen, with a comment saying they are reachable from a public API
  with whatever the caller passed; load_topology was the one missed.
- **`PMIx_Get_relative_locality(l1, l2, NULL)` stored to address zero.**
  It writes `*loc` on every path that gets past its input checks. Note
  the shape of the reproducer: two *well-formed* locality strings, so
  the computation actually runs to the store. A test that passes
  garbage strings stops at the payload check and proves nothing —
  `test_topology_bad_params()` covers both.
- `_putfn()` gave the kval a raw `malloc()`ed `pmix_value_t` and only
  filled it in on the transfer paths. The compression-failure branch
  (`compress_string` reporting success with a NULL buffer) jumps to
  `done:`, which `PMIX_RELEASE`s the kval — and the kval destructor
  reads `value->type` to decide what to free. It now uses
  `PMIX_VALUE_CREATE`, which zeroes and sets `PMIX_UNDEF`. The rule
  worth carrying: **anything a destructor will inspect has to be valid
  from the moment the object exists**, not from the moment the happy
  path fills it in. (The compression branch itself is gone as of
  August 2026 — `_putfn` stores the value exactly as the caller gave it.
  See "Strings are not compressed individually" in
  [`src/mca/pcompress/AGENTS.md`](../mca/pcompress/AGENTS.md) for why,
  and do not reintroduce a conversion here: it compressed the copy the
  *datastore* keeps, so a `PMIx_Get` of our own put came back as bytes
  the caller has no API to expand.)
- `PMIx_Spawn_nb` took `PMIX_PARENT_ID` straight to `PMIX_XFER_PROCID`
  without checking that the value really carried a `pmix_proc_t`. Same
  defect as the `PMIX_HOSTNAME` qualifier fixed in `process_request()`
  last pass, in the one other place this directory reads a
  caller-supplied union member by key.

*Correctness:*

- **A client could not use `PMIX_SETUP_APP_ENVARS` at all.** The `pmdl`
  framework that performs the harvest is opened only by the server
  (`pmix_server_init`) and tool (`pmix_tool_init`) roles, so
  `pmix_pmdl_base_harvest_envars()` answers a plain client with
  `PMIX_ERR_INIT` — which means "no programming-model support is open in
  this role", *not* "the library is not initialized".
  `PMIx_Spawn_nb` treated it as fatal and failed the whole spawn, giving
  the caller a reason that pointed nowhere near the cause. Nothing is
  lost by continuing: the directive is carried in the job-level info the
  client is about to send, and whoever launches for it does the harvest
  with its own `pmdl` (see `PMIx_server_setup_application`,
  `src/server/pmix_server_setup.c`). Both harvest sites now tolerate
  `PMIX_ERR_INIT` specifically, and nothing else.

  **This is why the role matters when reading this file.** `PMIx_Spawn_nb`
  is entered by clients, tools, launchers and servers, and which
  frameworks are open differs between them. A branch that is correct for
  the role you happen to be picturing can be dead — or fatal — in another.
- **`PMIx_Spawn_nb` permanently edited the caller's `const pmix_app_t
  apps[]`.** `PMIX_SETUP_APP_ENVARS` was harvested while scanning
  `job_info`, which happens *before* the "sadly, we have to copy the
  apps array" copy — so `PMIx_Setenv()` ran against `apps[m].env`, the
  caller's own array, and the copy then picked the results up. A caller
  that reused its `pmix_app_t` for a second spawn got the envars again
  on top of the ones already added. The harvest is now deferred until
  after the copy and applied to `fcd->apps`. Worth remembering when
  reading this function: the copy is not just a lifetime convenience,
  it is the boundary at which the caller's data stops being ours to
  touch, and anything that runs above it is running on their memory.
  Note this only ever bit the roles that *have* a `pmdl` open — tool,
  launcher, server (PRRTE's `prun` spawning, for instance) — because a
  client harvests nothing; see the entry above.
- `get_data()` did `strdup(kv->value->data.string)` on a `PMIX_HOSTNAME`
  fetched from the datastore without checking the type or the string.
  The datastore is fed by the host, so this is no more ours to assume
  than a caller's qualifier is.
- The spawn reply handler printed the namespace with `"%s"` on a path
  where a tolerated short read leaves it NULL. Passing NULL to a `%s`
  conversion is undefined, not a portable `"(null)"`.

*Noted, not changed:*

- **`test/simple/simptest` cannot host a spawn**, which is why the new
  `examples/spawn_reuse` coverage lives in the swarm suite rather than
  in `make check`. Its `spawn_fn` calls `set_namespace()`, which calls
  `PMIx_server_setup_application()` — a thread-shifting API — and then
  `DEBUG_WAIT_THREAD`s on the result. But `spawn_fn` is the host
  callback and runs *on* the server's progress thread, so the thing it
  is waiting for can never be serviced and the fake launch deadlocks.
  No test drives it, so this has never been noticed. Fixing it means
  making that path asynchronous; until then, do not add a `run_*.pl`
  that spawns.
- **FIXED — `refcb()` overwrote the `PMIX_GDS_STORE_KV` status with the
  next unpack's** before anyone read it, so a store failure while
  absorbing a cache refresh was silently dropped. The loop is driven by
  the unpack, which is the right termination condition, so the store
  status now lives in a variable of its own: the first failure is
  logged and reported, and the unpack still ends the loop.

  **The behavior decision this entry used to defer is worth stating
  rather than re-deferring, and so is the reason for it.** Reporting the
  store failure does fail a `PMIx_Get` that would previously have
  succeeded — `refresh_cache()`'s return aborts the enclosing get. The
  reason to accept that is not that a partial refresh is rare; it is
  that **the caller cannot recover from one**. This data is the
  library's, not theirs: they asked through `PMIX_GET_REFRESH_CACHE` for
  what the server holds now, and if only some of it landed there is
  nothing they can inspect to tell which keys are current and which are
  stale. An error over the whole operation is the only answer they can
  act on.

  **Know what such a failure can and cannot be**, because the obvious
  guess is wrong. It is never a duplicate: `pmix_hash_store()` ignores a
  repeat whose value is unchanged and *replaces* one whose value
  differs, reporting success either way, so nothing about re-delivering
  a key can fail. What is left is an allocation failure — the job
  tracker, the proc entry, the key registration, the value copy — or a
  kval we cannot make sense of, meaning a NULL key or a
  `PMIX_QUALIFIED_VALUE` whose payload is not a non-empty data array.
  The array-expansion arms of `pmix_gds_hash_store()` (including the
  duplicate node/proc-map detection, which *does* refuse) are not
  reachable from here: `pmix_server_refresh_cache` fetches
  `PMIX_REMOTE` scope for one rank, so what comes back is per-proc put
  data rather than job-level arrays.

  The status the *server* sent is still discarded, deliberately: a
  "nothing to refresh" `PMIX_ERR_NOT_FOUND` must not fail gets that
  succeed today. See the matching note in
  [`src/server/AGENTS.md`](../server/AGENTS.md).
- **FIXED — `pmix_client_convert_group_procs()` held `grouplock` across a
  `PMIX_GDS_FETCH_KV` for `PMIX_JOB_SIZE`**, which was safe only because
  the hash module answers locally and never up-calls the server. It now
  snapshots the memberships under the lock and expands them after
  releasing it, which is what the lock's own rules ask for and what let
  the fetch become one the progress thread may have to run. See the
  fourteenth sweep.

## Defects found in the August 2026 review (fourth sweep — `pmix_client_group.c`)

A pass devoted to the one file the third sweep did not read line by line.
Every finding is the *same defect*, in five places: **a
caller-supplied or wire-supplied `pmix_value_t` union member read without
first checking the type tag.** Read that as the standing hazard of this
file rather than as five separate bugs.

The type tag is the only thing that says which union member is valid, and
nothing downstream will catch a mismatch — `PMIX_INFO_LOAD` and
`PMIx_Value_load` are `memcpy` behind a tag, and the bfrops copy/pack
path dereferences whatever it is handed. So the check has to happen where
the value is first believed.

*Caller-supplied (an ordinary application mistake, so it must be an error
return, not a SIGSEGV):*

- **`construct_msg()` read `PMIX_GROUP_INFO` as a data array unchecked.**
  `info[n].value.data.darray->array` and `->size`, then `iarray[0]`. Hand
  `PMIx_Group_construct` a `PMIX_GROUP_INFO` carrying an integer and
  `darray` is that integer reinterpreted as a pointer, dereferenced
  twice. A NULL or zero-length array failed one step later at
  `iarray[0]`. Covered by `test/unit/run_grpbadinfo.pl`.

*Wire-supplied (packed by another process or by the server, so the type
tag has to be checked here too):*

- `invite_observer()` took `PMIX_EVENT_AFFECTED_PROC` straight to
  `PMIX_CHECK_PROCID`, which dereferences it.
- `leader_watch_observer()` did the same, and additionally handed a
  `PMIX_GROUP_ID` to `strcmp()` without checking it was a string.
- `construct_cbfunc()` read the group-info blob the *server* sent —
  `grpinfo.value.data.darray->array` — and then, in the nested form,
  `iptr[m].value.data.darray->array` per element, all unchecked. It now
  checks each type tag and rejects any other shape, such as one an older
  peer might send.

*The one that was not in this directory at all:*

- **`pmix_bfrops_base_tma_copy_darray()` dereferenced a NULL source.**
  This is the reason the `construct_msg` fix alone was not enough, and it
  is worth understanding before adding a type check anywhere else: a
  value tagged `PMIX_DATA_ARRAY` whose `darray` is NULL survives the
  check above (it *is* a data array), then reaches `PMIX_INFO_XFER` →
  `value_xfer` → `copy_darray`, which read `src->type` and `src->size`
  with no guard. Any application that builds an info by hand can produce
  that value, and every `PMIX_INFO_XFER` in the tree is exposed to it. It
  now yields the same empty array the function already produces for a
  zero-length source. See [`src/mca/bfrops/AGENTS.md`](../mca/bfrops/AGENTS.md).

  The general lesson: **a type check at the entry point does not protect
  the copy/pack layer behind it.** The `run_grpbadinfo.pl` test was
  written against the entry-point fix and still segfaulted, which is how
  this was found — the fix was verified by reverting each half
  independently and confirming the test fails for each.

*Noted, not changed:*

- `PMIx_Group_leave_nb()` removes the group from
  `pmix_client_globals.groups` *before* issuing the `PMIX_GROUP_LEFT`
  notification, so a notification failure returns an error to a caller
  whose group we have already forgotten. Recovering would mean putting it
  back under the lock; leaving is terminal in practice, so this is
  recorded rather than restructured.
- `invite_setup()` registered the answer observer before it had finished
  populating the tracker. **Closed by the eighth sweep** — the directive
  scan, the range info and the timer are all established before the
  registration now, and that sweep's section explains why registering an
  observer is a *publication*. Left here only as a pointer, because this
  entry sat under "not changed" for four sweeps after it had been fixed.

## Defects found in the August 2026 review (fifth sweep — the union sweep)

Having established the type-tag hazard as this directory's signature defect,
this pass swept **every** union read in `src/client` for it rather than
reading file by file:

```sh
grep -n "\.value\.data\.\|value->data\." src/client/*.c \
    | grep -vE "PMIX_INFO_LOAD|PMIX_VALUE_LOAD|PMIx_Value_load|= *&|PMIX_INFO_XFER"
```

That is the right tool for this class, and it is worth re-running after any
change here. Two clusters survived the earlier sweeps:

- **`info_cbfunc()` read `PMIX_GROUP_MEMBERSHIP` and `PMIX_GROUP_ID`
  unchecked.** On the join path this array is a copy of the *leader's*
  `PMIX_GROUP_CONSTRUCT_COMPLETE` event (see `join_complete`), so it was
  packed by another process — and `add_group()` is handed the results.
  Same class as the fourth sweep's findings, in the one place they missed.
- **The three `PMIX_QUALIFIED_VALUE` unwrap sites in `pmix_client_get.c`**
  reached `kv->value->data.darray->array` and then `iptr[0]` on nothing
  more than the key having matched. They now share a `qualified_value()`
  helper that returns NULL unless the kval really is shaped like one.

  **Be precise about what this one is worth.** `PMIx_Put` screens the
  shape on the way in (`_putfn`), and the GDS rejects a malformed
  qualified value on store — verified, it returns `PMIX_ERR_BAD_PARAM`
  rather than storing it. So this is *not* reachable from a local put,
  and there is no singleton reproducer. It hardens the case where the
  datastore was filled from the server. Defensive, not demonstrated.

*The one the sweep missed, closed later:*

- `process_request()` took `PMIX_DATA_SCOPE` as `info[n].value.data.scope`
  with no type check, and this entry used to call that an open choice
  between "reject" and "ignore". It was neither: **every other typed
  qualifier in that same loop already rejects** — `PMIX_HOSTNAME` with an
  explicit check, `PMIX_NODEID`/`PMIX_APPNUM`/`PMIX_SESSION_ID` through
  `PMIx_Value_get_number` — and so does the server's own scope read in
  `_register_resources`. Scope was simply the one left out, and it now
  rejects with `PMIX_ERR_BAD_PARAM` like its neighbors.

  Two things about it are worth keeping. It is the only member of this
  class that **cannot crash**: a scope is compared against
  `PMIX_LOCAL`/`PMIX_REMOTE`/`PMIX_GLOBAL` and never used as an index,
  and `PMIx_Scope_string()` is a `switch` with a `default`, so the whole
  cost of trusting it was a confidently wrong answer — which is why it
  outlived the crashing members of its class by four sweeps. And the
  **server had the same read**, in `pmix_server_get.c`, where the info
  array came off the wire rather than from a local caller; that one is
  fixed too. Only the type is checked, at both sites: nothing in the tree
  range-checks an enum value, and a well-typed nonsense scope still falls
  through to "no match".

### The stale-install trap — read this before believing any hand-built reproducer

Most of this sweep was spent chasing a segfault that did not exist.

A probe compiled by hand against this tree — `cc … -Lsrc/.libs -lpmix
-Wl,-rpath,$PWD/src/.libs` — **does not load the library you just built.**
`libpmix`'s `install_name` is the absolute installed path, so dyld resolves
it to `$prefix/lib/libpmix.2.dylib` and ignores both `-L` and the rpath. The
probe silently exercises whatever was last `make install`ed, which in a
review session is code from before your fixes.

The symptom is very convincing: a crash that reproduces every time, in a
function whose source visibly contains the guard that should prevent it, on
a library whose timestamp is newer than the source. Instrumenting the
function does nothing, because the running code is not that code — which is
itself the tell. Confirm with:

```sh
DYLD_PRINT_LIBRARIES=1 ./probe 2>&1 | grep libpmix
```

`make check` and the swarm suite are both immune — the former runs through
libtool wrappers bound to the build tree, and the latter deliberately
insists on the PMIx `build.sh` put in the shared volume (see
[`contrib/dockerswarm/README.md`](../../contrib/dockerswarm/README.md) §12).
The exposure is exactly the ad-hoc probe, which is the thing you reach for
when you want a quick answer. Either `make install` first, or add the case
to `test/unit/client_api.c` and run it under `make check`.

## The sixth sweep found nothing — what it covered, so you need not repeat it

A pass devoted to caddy and buffer lifetime, which the earlier sweeps had
touched only where a specific defect led. It produced **no code changes**,
and that is the useful result: the following are audited and correct as of
this sweep, so a future reviewer can start elsewhere.

- **Every `PMIX_PTL_SEND_RECV` failure path** in the directory (thirteen of
  them) releases both the message and the caddy, and every one that is
  followed by a `PMIX_WAIT_THREAD` returns before reaching it. The two
  fabric sites correctly release the caddy only when they allocated it
  (`NULL != cbfunc`), leaving the blocking wrapper's stack caddy alone.
- **Every recv callback completes its caller exactly once on every exit**,
  including the pack-failure and short-read paths. `destruct_cbfunc` drops
  the group from the local list before any of its early exits, so the two
  failure paths can no longer disagree about whether it is still
  registered.
- **`buf` is never NULL** — see the invariant above, which this sweep
  settled by reading the PTL rather than by inference.

The audit was mechanical and is worth repeating the same way:

```sh
grep -n "PMIX_PTL_SEND_RECV" -A 7 src/client/*.c \
    | grep -E "PMIX_PTL_SEND_RECV|RELEASE|WAIT_THREAD|return|^--"
```

*Noted, not changed:*

- `construct_cbfunc()` hands the caller `relfn` as its release function and
  returns; a user-supplied `pmix_info_cbfunc_t` that never calls it leaks
  the tracker. That is the documented contract for the callback signature,
  not a defect here, but it is the one place in this directory where a
  caller's mistake leaks library memory.

## The seventh sweep, and the things it deliberately left alone

Each file in this pass was audited five times over, through one lens per
pass — memory and lifetime, threading and the PMIx boundary, error paths
and control flow, portability and representation, and caller contracts —
rather than re-read the same way five times.

**A group can outlive its membership, and expanding it yields nothing.**
The `PMIX_GROUP_LEFT` handler in
[`pmix_event_notification.c`](../event/pmix_event_notification.c)
decrements `grp->nmbrs` as each member departs and does *not* drop the
group when the count reaches zero — so a `pmix_group_t` with
`nmbrs == 0` is a reachable state on `pmix_client_globals.groups`.
`pmix_client_convert_group_procs()` expanded a `PMIX_RANK_WILDCARD`
reference to such a group into no participants at all and called that
success, handing back `*outsize == 0` and the **NULL** that
`PMIx_Proc_create(0)` returns for a zero count. `PMIx_Get`'s caller then
`memcpy`'d out of `procs[0]`: a SIGSEGV on a documented-legal call.
Expansion to nothing is now the same `PMIX_ERR_NOT_FOUND` the function
already returns for a group rank past the end of the membership, and
`pmix_client_get.c` additionally requires exactly one proc back rather
than merely not-more-than-one. **Those two are redundant, not two halves
of one fix** — either alone closes the crash — so if you rework one,
check what the other is still doing rather than assuming it is
load-bearing. Regression: `test_get_empty_group()` in
`test/unit/client_api.c`.

Two general points fall out of it. `PMIx_Proc_create(0)` returning NULL
means **any `PMIX_PROC_CREATE` whose count is computed rather than
literal needs the count checked before the array is indexed.** And this
function is the directory's one exception to the "define every OUT
parameter before the first thing that can fail" rule — it sets
`*outprocs`/`*outsize` only on success. All five callers return
immediately on a failure status, so that is safe today; it is the kind
of thing to preserve deliberately rather than discover.

**`pmix_client_connect.c` came through all five with nothing to fix**,
which is worth recording because two of its shapes look alarming and are
not. `PMIx_Connect_nb` hands the same `darray` to `PMIX_INFO_LOAD` and
then destructs both it and the resulting `pmix_info_t` — that is correct,
not a double free: `PMIx_Info_load` routes `PMIX_DATA_ARRAY` through
`pmix_bfrops_base_copy_darray()`, so the info owns a deep copy. (The two
call sites destruct the source in a different order relative to
`append_optional()`; both are fine for the same reason.) And
`wait_cbfunc`'s per-namespace blob loop never leaks `bo`, because
`PMIX_LOAD_BUFFER` *takes* the bytes — it NULLs the source pointer and
zeroes its length — so the `pmix_buffer_t` it fills is what frees them.
Use `PMIX_LOAD_BUFFER_NON_DESTRUCT` if you ever need the byte object to
survive.

**`pmix_client_fence.c` also came through all five with nothing to fix.**
The one shape to understand before touching it is that
`pmix_client_convert_group_procs()` always hands back a **fresh**
`PMIX_PROC_CREATE`d array on success — never the caller's `procs` — so
`PMIx_Fence_nb`'s `created` flag guarding `PMIX_PROC_FREE(rgs, nrg)` is
freeing library memory, not the application's `const pmix_proc_t
procs[]`. All four exits below the conversion honor it. The other thing
worth knowing is that `nrg` is `>= 1` by the time `pack_fence()` runs:
the zero-length expansion is caught one step earlier by
`pmix_client_proc_is_included()`, which cannot find the caller in an
empty array and returns `PMIX_ERR_NOT_A_MEMBER`.

*Noted, not changed:*

- **A NULL `cbfunc` means "run this as the blocking form", and
  `PMIx_Fence_nb` is where that convention is visible in this
  directory.** It allocates its caddy, sends, and then takes a
  `PMIX_WAIT_THREAD` branch of its own; `wait_cbfunc` wakes that lock
  rather than invoking a callback for exactly this case. This entry used
  to call it an anomaly — "the only `_nb` in this directory that blocks",
  one of "four different meanings". That reads the exceptions as the
  rule. **The convention is the project's, and it is not confined to this
  directory**; what varies is whether a given entry point can express it.

  It can be honored wherever the operation's whole result is a status.
  Where the result can only come back *through* the callback, there is
  nothing to honor it with — the `_nb` signature has no out-parameter its
  blocking sibling would have — so those reject a NULL with
  `PMIX_ERR_BAD_PARAM` and say why at the site: `PMIx_Get_nb` ("no way to
  return the result"), `PMIx_Compute_distances_nb`, `PMIx_Group_invite_nb`.
  Read those as the convention being inapplicable, not contradicted.

  Two other readings live here and are worth knowing before you copy a
  NULL test between entry points. The two fabric `_nb` entry points use
  NULL to mean "the caddy is in `cbdata`" (see the invariant above) —
  their blocking wrappers' internal signal, and the reason `frecv` writes
  the *caller's* status field directly. And `PMIx_Group_construct_nb`,
  `PMIx_Group_join_nb`, `PMIx_Group_leave_nb`, `PMIx_Group_destruct_nb`
  and `PMIx_Spawn_nb` accept it as fire-and-forget: their reply handlers
  test `NULL != cb->cbfunc` (`NULL != fcd->spcbfunc` for spawn, in both
  `wait_cbfunc` and `_lclcbfunc`) and the operation still takes effect,
  but nobody is told when it finishes.

  This entry used to name `PMIx_Group_construct_nb` among the rejecters.
  It does not reject: it has never tested `cbfunc` at all, and
  `construct_cbfunc` is written for the NULL case. Do not "restore" a
  check that was never there.

  **The deadlock half of this is now closed; the shape is not.** Both
  blocking paths — `PMIx_Fence` and the NULL-`cbfunc` form here — screen
  `pmix_progress_thread_check_blocking()` and return
  `PMIX_ERR_WOULD_BLOCK` rather than waiting on the progress thread from
  the progress thread. The screen is deliberately *only* on the NULL
  case in `PMIx_Fence_nb`: with a callback that entry point is meant to
  be driven from a handler. What is left alone is whether an `_nb`
  entry point should have a blocking mode at all, and that is a behavior
  change to a released public API rather than a fix — rejecting NULL
  breaks any caller relying on the block, and returning without waiting
  silently converts their synchronization into a fire-and-forget.
  Nothing in the library depends on the answer: `PMIx_Fence` passes
  `op_cbfunc` and does not take this branch.

  **Every blocking entry point in the tree now carries that screen** —
  sixty-one call sites, swept in one pass rather than a file at a time,
  because the exposure was never particular to fence: a `PMIx_Get`,
  `PMIx_Connect` or `PMIx_Group_construct` issued from a handler hung
  exactly as a fence did. `PMIx_Get` and the three `PMIx_IOF_*` entry
  points already had it before that sweep, as did thirteen
  `PMIx_server_*` ones; `src/server/pmix_server_setup.c` remains the
  shape to copy.

  Two rules for adding an entry point here. **If it can wait, screen
  it**, immediately before the first thing that can block and *after*
  the early-outs that return without blocking — a singleton fence, an
  unconnected client and a `PMIX_OPERATION_SUCCEEDED` all answer
  without waiting, and turning those into `PMIX_ERR_WOULD_BLOCK` would
  break calls that work. **And screen only the blocking path**: where
  the wait is conditional on a NULL `cbfunc` (fence, notify, the two
  event registrations), the guard carries the same condition, because
  with a callback those entry points are meant to be driven from a
  handler.

The sweep found two leaks, both on error paths that only a failing
server can reach, and both fixed: `job_data()` dropped the `nspace`
string the unpack had just allocated when the identity did not match
our own (the only exit of that function that did not free it), and
`PMIx_Init` walked away from the `suri` the connect handed back — and,
on the first of the three server-ID stores, from its `kval` too — on
three of the error returns between `connect_to_peer` and the point
where the URI is finally stored. The three stores now release and free
identically; they used to disagree.

**A blocking wrapper that reads `cb.status` needs a recv callback that
writes it.** `PMIx_Fabric_update` reported `PMIX_SUCCESS` for a fabric
refresh that never happened. It is the one blocking wrapper here that
passes `cbfunc == NULL` — so the caddy `frecv` completes *is* its stack
`pmix_cb_t`, and the wakeup branch runs rather than the callback branch.
But `frecv` wrote `cb->status` in exactly one place: the unpack of the
server's own status. Every other exit — the lost-connection empty
buffer, a failed status unpack, a failed `ninfo`/`PMIX_INFO` unpack —
carried its outcome only in the local `rc` that the *callback* branch
passes along, leaving `cb->status` at the `PMIX_SUCCESS` `cbcon()` gave
it. The wrapper then returned success with the caller's `pmix_fabric_t`
untouched and stale. `frecv` now assigns `cb->status = rc` at
`complete:`, where `rc` is authoritative on every path.

Note the sibling did not have this: `PMIx_Fabric_register` passes
`mycbfunc`, which records the status it is handed, so only the
`cbfunc == NULL` shape is exposed. **When you add a blocking wrapper,
check which of the two it is** — the "caddy is in `cbdata`" convention
means the recv callback is writing the *caller's* status field directly,
and every early exit has to set it. No automated coverage: a singleton
returns `PMIX_ERR_UNREACH` at the `connected` gate long before the PTL
round-trip, and no in-tree host implements `pmix_server_module_t.fabric`.

**A short-circuit that declines must leave the caddy as clean as it
found it.** `try_local_fetch()` in `pmix_client_get.c` answers a get on
the caller's thread when the GDS module says its store is safe to read
there, and returns false to mean "not answered, take the ordinary path".
Its failed-*fetch* return drains `cb->kvs` and rebuilds it for exactly
that reason. Its failed-*`process_values()`* return did not — and
`process_values()` does not drain the list either, since on the path it
is written for the kval stays alive to own the value. So a decline after
a **successful** fetch fell through to `get_data()` with the fetched
entries still on `cb->kvs`, and `get_data()`'s own `PMIX_GDS_FETCH_KV`
appends to that same list. That matters because `process_values()`
distinguishes "the value" from "an aggregate of everything this proc
put" by **counting** the list: one stale entry turns a scalar `PMIx_Get`
into a `PMIX_DATA_ARRAY`. It now drains on both returns.

Nothing leaks either way — `cbdes()` destructs `kvs` — which is why this
is a wrong-answer bug rather than a leak, and why it would not show up
under valgrind. Reachability is narrow: `process_values()` declines only
on a malformed `PMIX_QUALIFIED_VALUE` in the datastore (see the fifth
sweep — not producible by a local `PMIx_Put`) or an allocation failure.
The rule to carry is the one the function's own comment already
states: **a short-circuit is never a partial one.** If you add an early
return to it, ask what state the slow path is about to inherit.

Far more useful is what was examined and **rejected**, because each one
looks like a defect until you chase it down. Do not re-open these
without new evidence.

- **`PMIX_ACQUIRE_OBJECT(cb)` sitting above the line that assigns `cb`**
  — in `_value_cbfunc()` and `get_data()` — is not a read of an
  uninitialized pointer. The macro is `#define PMIX_ACQUIRE_OBJECT(o)
  pmix_atomic_rmb()` ([`pmix_threads.h`](../threads/pmix_threads.h)): it
  discards its argument entirely, so the operand is never evaluated.
  Reordered here for readability, but do not go looking for a bug behind
  the same shape elsewhere in the tree.
- **FIXED — `PMIx_Value_get_number(kv->value, …)` was called without a
  NULL check on `kv->value`** at the nodeid, appnum and sessionid
  fetches in `get_data()`, and that function dereferences `value->type`
  as its first act. The hostname fetch beside them always checked. It
  sat open for several sweeps on the grounds that nothing demonstrates a
  local GDS fetch producing a kval with a NULL value —
  `pmix_kval_t.value` is documented as legitimately NULL-able by
  [`src/mca/bfrops/AGENTS.md`](../mca/bfrops/AGENTS.md), but that is
  about what arrives off the wire through `pack_kval`, and these three
  read the local datastore.

  **The screen went into `PMIx_Value_get_number` itself, not here**, and
  that is the part worth carrying: there are thirty-odd callers in the
  tree and every one of them was equally exposed, so three checks in
  this file would have been the least useful place to put it. A NULL
  value or a NULL destination is now `PMIX_ERR_BAD_PARAM`. Regression:
  `test_null_arguments_are_refused()` in
  [`test/unit/bfrops_get_number.c`](../../test/unit/bfrops_get_number.c),
  which segfaults rather than fails against the unfixed library.
- **`strdup(pmix_globals.hostname)` in `get_data()`'s invalid-rank
  branch is unguarded** where the branch above it tests
  `NULL != pmix_globals.hostname` first. It is safe:
  [`pmix_rte_init`](../runtime/pmix_init.c) resolves the hostname from
  the directive, then `PMIX_HOSTNAME`, then `gethostname()`, so the
  field is non-NULL for the entire life of an initialized library. The
  guarded sibling is being defensive, not covering a real state.

- **A client's `PMIx_Fabric_deregister` never tells the server, and
  cannot.** There is no `PMIX_FABRIC_DEREGISTER_CMD` — the command enum
  in [`pmix_globals.h`](../include/pmix_globals.h) has only
  `PMIX_FABRIC_REGISTER_CMD` (30) and `PMIX_FABRIC_UPDATE_CMD` (31). So
  the client frees `fabric->info` locally and stops, while the
  registration `pmix_server_fabric_register` made on its behalf stays on
  `pmix_pnet_globals.fabrics` for the life of the server. Closing it
  means a new wire command and a server handler, which is a protocol
  addition rather than a review fix; recorded so the local-only
  deregister is not mistaken for an oversight in this file.
- **`pmix_pnet.register_fabric` returning `PMIX_OPERATION_IN_PROGRESS`
  would break `PMIx_Fabric_register`'s blocking wrapper**, which treats
  anything that is neither `PMIX_SUCCESS` nor `PMIX_OPERATION_SUCCEEDED`
  as an error and destructs its stack caddy before the module's callback
  can fire. [`pnet.h`](../mca/pnet/pnet.h) does document that return, but
  the gap is not in this directory: `pmix_pnet_base_register_fabric`
  records the fabric on `pmix_pnet_globals.fabrics` only for
  `PMIX_OPERATION_SUCCEEDED`, so an async component's fabric could never
  be resolved by a later update or deregister either. No shipped
  component takes that path (see
  [`src/mca/pnet/AGENTS.md`](../mca/pnet/AGENTS.md)). Fix the base first
  if one ever does; patching the wrapper alone would hide half of it.

- **`PMIx_Finalize` throws the server's reply away, and that is not the
  `_commitfn`/`PMIx_Abort` defect.** The server *does* ack
  `PMIX_FINALIZE_CMD` with a status — `op_cbfunc2()` in
  [`pmix_server_switchyard.c`](../server/pmix_server_switchyard.c) packs
  whatever the host's `client_finalized` returned — and `finwait_cbfunc`
  discards the buffer, exactly the shape flagged for commit and abort
  above. It stays that way on purpose: the caller cannot act on it (the
  process is leaving), and `PMIx_Finalize` returning anything but
  `PMIX_SUCCESS` would newly fail applications that check it. Changing
  it is a behavior decision about a universally-called API, not a fix.
- **FIXED — `PMIx_Init`'s debugger-wait handler was left registered,
  holding a pointer into a stack frame that was about to die, if the
  `PMIX_READY_FOR_DEBUG` notification failed.**
  `PMIX_EVENT_RETURN_OBJECT` is stored as a bare `cbobject` pointer (see
  the parser in
  [`pmix_event_registration.c`](../event/pmix_event_registration.c)), and
  it points at `releaselock` on `PMIx_Init`'s stack. On the success path
  the handler is `PMIX_EVENT_ONESHOT` and removes itself when it fires,
  so only the notify-failure return left it behind.

  The reason this sat open for several sweeps is worth keeping, because
  it is the same trap for anything else this function has to undo:
  **`PMIx_Init` runs before `pmix_globals.initialized` is set, so every
  public entry point is a no-op from inside it.**
  `PMIx_Deregister_event_handler` gates on exactly that. The way out is
  the one the *registration* already uses forty lines above — threadshift
  straight to the internal handler — so `dereg_event_hdlr` is now
  exported as `pmix_internal_dereg_event_hdlr`, the mirror of the
  `pmix_internal_reg_event_hdlr` beside it, and `dereg_debugger_wait()`
  posts to it and blocks. Blocking is the point: the registration holds a
  pointer into the frame we are leaving, so the removal has to land
  before we return.

  Two things fall out that are easy to get wrong if you touch this.
  **The handler index arrives as a status** — `mycbfn` assigns the
  `refid` into `cd->status` on success, which is why the registration is
  checked with `0 > rc` — so it has to be saved into `evref` before `rc`
  is reused by the notify below it. And the internal handler **releases
  its own caddy** after invoking `cbfunc.opcbfn`, so the poster must not.

  The reachability the earlier entry weighed this against is unchanged
  and still narrow: the process must ignore a failed `PMIx_Init`, keep
  running, and then be sent a `PMIX_DEBUGGER_RELEASE` it never asked
  for. There is no `make check` coverage — reaching it needs the
  debugger-stop key set on the namespace *and* the ready-for-debug
  notification to fail.

  Note what is **not** a problem here, so it is not "fixed" later: on the
  success path the oneshot deregistration happens on the progress thread
  *after* `notification_fn` has already woken `releaselock`, so
  `PMIx_Init` can return and the frame die before the handler object is
  released. That is safe because nothing in the teardown reads
  `cbobject` — `relfn` is NULL for an ordinary handler, only observers
  set one.
- **FIXED — `pmix_globals.init_called` was set with
  `__atomic_test_and_set` and cleared with a plain `= false`.** It is a
  bare `bool`, not an `atomic_bool` like `initialized` beside it, so the
  clear was a non-atomic store racing an atomic RMW. It was left alone
  for several sweeps because it is not a `src/client` decision —
  `pmix_client.c`, `pmix_server.c` and `pmix_tool.c` all did exactly
  this, and the only interleaving that reaches it is a concurrent
  `PMIx_Init`/`PMIx_Finalize`, which the comment at the top of
  `PMIx_Init` already declines to support.

  It is closed the way it had to be closed — in all three roles at once,
  with `pmix_atomic_clear()`, the required partner of the builtin that
  sets it (see [`src/include/AGENTS.md`](../include/AGENTS.md)). Note
  the type is deliberately unchanged: `__atomic_test_and_set` and
  `__atomic_clear` both take a pointer to an ordinary object, and
  `_Atomic`-qualifying the flag would mean doing the same to the three
  init counters beside it.
- **The re-entrant `PMIx_Init` returns `PMIX_SUCCESS` where the first
  call returned `PMIX_ERR_UNREACH`.** A second library in the same
  process therefore reads "connected" from a singleton that is not, and
  discovers otherwise only when a server round-trip fails. Recorded
  rather than changed: the multi-init refcount path exists precisely for
  those second callers, so altering what it returns is a contract change
  affecting all of them.
- **A singleton's re-entrant `PMIx_Init` connects on the progress
  thread.** Given connection info, it hands the connect to
  `reinit_connect` and waits for it. The connect rewrites
  `myserver`'s namespace and compat modules and the `pmix_ptl_base`
  globals, and arms the connection's events, all while the progress
  thread is running; it used to do that from the caller's thread. The
  `pmix_progress_thread_check_blocking` screen above it is what keeps
  the wait safe. `test/unit/init_paths.c` (`singleton-later`) checks
  which thread the attempt runs on.
- **That connect decides the re-entrant call.** It runs before the
  reference is counted, and a status other than `PMIX_SUCCESS` or
  `PMIX_ERR_UNREACH` is returned, as a first `PMIx_Init` would return
  it: the call is not counted and the process stays a singleton.
  `PMIX_ERR_UNREACH` - no server described - still gives the ordinary
  repeat `PMIX_SUCCESS` (above). It used to return `PMIX_SUCCESS`
  whatever the connect said, so a singleton refused by the server it
  was pointed at - Open MPI's, joining the DVM it started - believed it
  had joined. `test/unit/client_connect_fail.c` holds the re-init
  cases.
- **`PMIx_Abort`'s server-role branch used to call
  `pmix_host_server.abort()` with `NULL` for both `cbfunc` and `cbdata`
  and return the host's status verbatim.** Fixed in the fifteenth sweep
  — see below. The reasoning recorded here for leaving it alone was
  wrong on both counts: the library's own abort up-call in
  [`pmix_server_ops.c`](../server/pmix_server_ops.c) passes a real
  `op_cbfunc`, so this was a divergence rather than a convention, and
  "nothing available demonstrates the failure" was a statement about the
  in-tree host, not about the contract.

## The eighth sweep — `pmix_client_group.c` and the setup/progress-thread seam

A second pass devoted to this one file, five lenses over it. The theme is
not the type-tag hazard the fourth and fifth sweeps established — that
ground held — but a different seam: **the moment a group tracker becomes
the progress thread's, and what is still being written to it afterwards.**

**Registering the invitation observer publishes the tracker, and the
invitation can resolve inside that call.** `pmix_event_register_observer`
runs `check_cached_events()` (see
[`pmix_event_registration.c`](../event/pmix_event_registration.c)) before
it acknowledges the registration, and that hands every matching cached
notification to the brand-new observer (`pmix_invoke_one_event_hdlr`) —
synchronously, on the progress thread, with the observer already on the
list. So a leader inviting procs that
have *already* terminated, whose `PMIX_PROC_TERMINATED` events were cached
because nothing was watching for them, has `invite_observer()` count every
answer and call `invite_wake()` from inside the registration call itself.

`invite_setup()` then went on to do three things to a tracker that the
announcement chain already owned:

- it set `cb->optional` from `PMIX_GROUP_OPTIONAL` *after* `announce_step()`
  had read it, so an invitation the caller marked optional was aborted
  under the default all-or-nothing policy;
- it armed the timeout timer on a tracker the chain might already have
  retired, leaving a live `pmix_event_t` on freed memory;
- and in the `_nb` form it kept reading `cb->info` to notify the invitees
  after `invite_finish()` had released the tracker — a use-after-free.

The directive scan, the range info and the timer are now all established
**before** the registration, and `invite_setup()` holds a reference of its
own (`PMIX_RETAIN`/`PMIX_RELEASE`) across the registration and the
notification so nothing can free the tracker underneath it. It also
reports success when `cb->completed` is set on the way out, because the
caller has been completed and the tracker retired by then — returning an
error there had `PMIx_Group_invite_nb` run `invite_teardown()` on a
tracker that was already torn down.

**The rule worth carrying:** in this file, *registering an observer is a
publication*. Everything the resolution path reads must be on the tracker
before it, nothing may be armed on the tracker after it, and any use of
the tracker below it needs a reference. The same reasoning applies to
`setup_leader_watch()`, which is why that one hands the registry ownership
via `watch_relcb` and touches nothing afterwards.

**That rule is what shapes the two things the invite path gained in
August 2026** — a context ID ([openpmix#4068][i4068]) and the members'
endpoint data ([openpmix#4082][i4082]) — so read it before touching
either.

`cb->assignid` and `cb->endpts` are both established in `invite_setup()`
*above* the observer registration, for exactly the reason `cb->optional`
is: the invitation can resolve inside that call. The endpoint array is
sized `nmembers + 1` there and never grown, so `invite_observer()` can
harvest an acceptance's contribution without allocating on the progress
thread; note `gtdes` frees it against the **allocated** count, not
`nendpts`.

The context ID is fetched in a new announcement state,
`PMIX_GRP_ANNOUNCE_CTXID`, between reporting the non-accepters and
broadcasting the completion. Three things about it are deliberate. It runs
*there* rather than in `invite_setup()` because an ID requested up front is
burned whenever the construct goes on to abort. It goes out through
`PMIx_Job_control_nb` — a public API, which is allowed here because the
rule against calling those internally is about the ones that *block*; this
one packs and sends, or thread-shifts and returns, and queueing onto the
thread you are already on is fine. And its directive array is `cb->ainfo`
rather than a local, because that call borrows the array across the shift
and `announce_next()` is what frees it.

**A host that cannot answer is not a failure.** `ctxid_cbfunc` leaves
`cb->ctxid` at `SIZE_MAX` and the group forms without an ID, which is what
happened on this path in every case before. PRRTE answers
`PMIX_ERR_NOT_SUPPORTED` for a job-control directive it does not know, so
an older host degrades to the old behavior with no version gate.

**`store_endpts()` is the inverse of `get_endpts()`, and the qualifier is
load-bearing.** With an ID assigned, each contributed value is stored as a
`PMIX_QUALIFIED_VALUE` tagged with it, matching what
`pmix_server_process_grpinfo()` does on the collective path; without one
they are stored plain. `lookup_keyval()` in
[`src/util/pmix_hash.c`](../util/pmix_hash.c) will not match a qualified
entry against an unqualified fetch, so the two cases are not
interchangeable and a reader has to know which it is looking for. Both
callers pass the whole info array and let the helper pick the
`PMIX_PROC_INFO_ARRAY` elements out of it; everything it reads came off an
event from another process, so it screens the shape and skips what it
cannot parse rather than failing a group that has already formed.

**Whether it skips our own contribution depends on the qualifier, and the
asymmetry is the point.** Without an ID there is nothing to add — the
values are already in our store, plain, exactly as `PMIx_Put` left them.
With one, the qualified copy is a *second* entry that only this function
can make, and `pmix_server_process_grpinfo()` makes it for every
contributor on the collective path, our own process included. Skipping
ourselves unconditionally therefore left a member able to fetch every
peer's key under the group qualifier but not its own — the same loop over
the membership worked for a group built by `PMIx_Group_construct` and
failed on one built by invitation.

Coverage is `test/unit/run_grpinviteendpts.pl`, and the absence of a
`PMIx_Commit` in its client is the test — see
[`test/unit/AGENTS.md`](../../test/unit/AGENTS.md). Its read-back loop
covers the caller's own rank as well as its peers, which is what
discriminates the case above.

**Who a construct outcome is taken from.** The leader's server runs the
invitation and raises its outcome with the leader as the source (the
leader arms a construct watch on itself, `setup_leader_watch(grp,
&pmix_globals.myid, ...)`, so it learns the outcome like every other
member). A watch acts on `PMIX_GROUP_CONSTRUCT_COMPLETE` or `_ABORT` only
when the event names the watch's group and comes from the watched leader
or from our own server - compared exactly, not with `PMIX_CHECK_PROCID`,
which lets a wildcard match anyone. An event naming no group is nobody's
outcome. Only then does the watch record the group (`record_group()`,
sorted membership) and store the contributions (`store_endpts()`), and
`store_endpts()` stores only contributors in the group's membership. A
termination ends the watch only when it names the leader and comes from
the leader (hosts report a loss with the lost process as the source, as
PRRTE does) or from our server. An acceptor that names no leader arms no
watch, so it has no outcome to act on and records nothing. Covered by
`test/unit/group_event_source.c`, which forks a real joiner and raises
outcomes at it under chosen sources.

Either way the caller of `PMIx_Group_invite` was handed nothing: the
`results`/`nresults` pair its man page documents came back empty on every
path, so a leader that had just asked for a context ID had to register a
handler for the event it broadcast in order to read the answer, while the
collective `PMIx_Group_construct` simply returns it. `announce_step()` now
builds `cb->results` — group id, final membership, and the context id when
there is one — alongside the event's own info, the blocking form hands
them over the way `PMIx_Group_join` does, and `invite_finish()` passes
them to the `_nb` callback, which copies what it wants to keep.

[i4068]: https://github.com/openpmix/openpmix/issues/4068
[i4082]: https://github.com/openpmix/openpmix/issues/4082

*Wire format:*

- **`PMIx_Group_destruct_nb` packed a field the server never unpacks.**
  Both group commands are unpacked by the same routine,
  `pmix_server_group()` in
  [`pmix_server_group.c`](../server/pmix_server_group.c), which reads the
  proc array only under `if (0 < nprocs)`. `construct_msg()` guards its
  pack to match; destruct packed unconditionally — and
  `pmix_bfrops_base_pack()` writes an element count even for a zero-length
  array, so destructing a group whose membership had drained put bytes on
  the wire that the server never consumed. Its next unpack read that stray
  count as the directive count and *succeeded* having unpacked nothing
  (`pmix_bfrops_base_unpack` then reported `PMIX_SUCCESS` with
  `*num_vals = 0` when the stored count was zero - it now refuses that as
  a short count), leaving the server's `ninf` uninitialized
  to size an allocation and then index it. Both halves are closed: the
  client guards the pack, and `ninf` is initialized.

  The general point: **a guarded unpack demands a guarded pack.** When two
  commands share an unpack routine, they have to agree with it
  field-for-field, and "pack it anyway, the count is zero" is not a no-op
  on this wire.

*Unchecked wire- or caller-supplied input:*

- `pmix_server_process_grpinfo()` read `pinfo[0]` and dereferenced
  `pinfo[0].value.data.proc` on nothing more than the key matching
  `PMIX_PROCID`. All three of its callers — this file's
  `construct_cbfunc()`, `pmix_server_setup.c` and `pmix_server_group.c` —
  hand it an array unpacked from a message, so the helper now checks both
  the length and the union member before reading. The guard went into the
  helper, where it covers all three; `construct_cbfunc()` additionally now
  requires a non-empty array, which it was already checking for non-NULL.
- `invite_setup()` fetched each wildcard's job size **twice** — once to
  size `cb->members` and once to fill it — and wrote the second pass's
  count into the first pass's allocation. An elastic job that grew between
  the two overran the array. The writes are bounded now and a disagreement
  is an error rather than a short membership.
- `construct_cbfunc()` unpacked the returned membership into an unchecked
  `PMIX_PROC_CREATE` result, and `construct_msg()` filled an unchecked
  `PMIX_INFO_CREATE` one.
- `PMIx_Group_construct[_nb]` accepted `procs == NULL` with `nprocs > 0`
  and walked the array. A NULL `procs` is legal for an add-members or
  bootstrap participant, but only when it is declared empty.

*Leaks:*

- `get_endpts()` was the one exit of that function that returned without
  `PMIX_DESTRUCT`ing its `pmix_cb_t`, dropping the kvals the GDS fetch had
  just handed it.
- `invite_finish()` took `pmix_event_deregister_observer()` on trust. That
  call fails once the library is shutting down, and when it does no
  callback comes, so the tracker was never released. `invite_teardown()`
  checks the same return for the same reason.

*Correctness, lesser:*

- `PMIx_Group_leave_nb()` treated the NULL from `PMIX_PROC_CREATE(0)` as an
  allocation failure, so leaving a group whose membership had drained
  returned `PMIX_ERR_NOMEM` — and returned *before* dropping the group, so
  the caller could never leave it. An empty membership means there is
  nobody to notify, which is not an error. (See the seventh sweep for why
  `nmbrs == 0` is a reachable state.)

*Noted, not changed:*

- **`PMIx_Group_invite_nb` deadlocks if called from an event handler.**
  `invite_setup()` runs on the caller's thread and takes two
  `PMIX_WAIT_THREAD`s on operations that thread-shift — the observer
  registration and the `PMIX_GROUP_INVITED` notification — so driving it
  from a handler waits on the progress thread from the progress thread.
  For the blocking `PMIx_Group_invite` that is merely the documented
  property of this file; for the `_nb` form it is a contract defect, since
  being callable from a handler is the whole point of the non-blocking
  variant. Closing it means making the setup itself a chain of
  non-blocking steps, the way `announce_step()` already is — a
  restructure, not a review fix.
- `cb->completed` and `cb->timer_active` are plain `bool`s read from the
  caller's thread and written from the progress thread. Every read is
  downstream of a mutex operation today, so the ordering is incidental
  rather than declared. Left as-is because it matches the rest of the
  file; if one more cross-thread flag appears here, the tracker wants a
  lock rather than a fourth ad-hoc barrier.
- `info_cbfunc()` calls `add_group()` with its own tracker's `notterm`,
  which is always false — the flag lives on the tracker
  `construct_cbfunc()` reads. That is harmless only because
  `add_group()` ignores a repeat request and `construct_cbfunc()` gets
  there first with the right value. On the *join* path there is no first
  call, so a joiner never records `PMIX_GROUP_NOTIFY_TERMINATION` — which
  is correct, since a joiner supplied no construct directives.

*No regression coverage was added, and none is possible in `make check`.*
Every finding above sits behind either a server round-trip or a cached-event
replay, and the group entry points check `connected` before their
arguments (see [Testing](#testing)), so a singleton cannot reach any of
them. The thirteen `run_grp*.pl` tests do cover the reordered
`invite_setup` end-to-end through `simptest` — construct, invite,
invite-nb, join, decline, leave, destruct, both timeout cases, both abort
cases, and the suppression case — and all pass.

## Defects found in the August 2026 review (ninth sweep — `pmix_client_resolve.c`)

Five lenses over the resolve pair. Almost everything found is one fact
wearing four hats, so learn the fact rather than the four sites.

**`PMIx_Argv_split()` returns NULL for a string with no tokens, not an
empty array** — see `pmix_bfrops_base_tma_argv_split_inter()`, whose loop
never runs for an empty source. Every list this file gets out of the
datastore can legitimately be the **empty string**, because a namespace's
map can name a node it placed nothing on, and `store_map()` records
`PMIX_LOCAL_PEERS` for such a node as `strdup("")`. The `NULL == string`
guards that are everywhere in this file do **not** cover that state; they
are a different one. Three sites indexed the NULL:

- `resolve_peers()`'s aggregate walk recorded an `"nspace:"` entry for the
  empty namespace and then split every recorded entry back apart to fill
  the proc array — a SIGSEGV on the progress thread, taken as soon as any
  *other* namespace contributed a proc and made the transfer pass run.
  Entries are now counted before they are recorded, so an empty one is
  never recorded at all.
- `resolve_nodes()`'s aggregate walk did the same with `PMIX_NODE_LIST`.
  That one is hardening rather than a reproduced defect: `PMIX_NODE_LIST`
  is derived by joining the node map, so the hash datastore cannot
  produce an empty one — only a host storing the key itself could.
- `pmix_server_locally_resolve_peers()` and `..._node()` in
  [`pmix_server_resolve.c`](../server/pmix_server_resolve.c) are the
  *same walk* and had the *same* defects. See the twin rule below.

**And `PMIX_PROC_CREATE(0)` returns the same NULL an allocation failure
does**, which is the seventh sweep's rule meeting the same empty list.
Asking for a namespace by name on a node it placed nothing on counted
zero peers, handed the count to `PMIX_PROC_CREATE`, and reported
`PMIX_ERR_NOMEM` — where `PMIx_Resolve_peers(3)` documents an empty result
as `PMIX_SUCCESS` with a NULL array and a zero count. Both the client and
the server had it. Regression: `test/unit/resolve_api.c`.

### `pmix_client_resolve.c` and `pmix_server_resolve.c` are twins

`resolve_peers()`/`resolve_nodes()` here and
`pmix_server_locally_resolve_peers()`/`..._node()` there are the same
computation over the same datastore, written twice. **Every defect found
in one of them was present in the other**, in both directions: the empty-
list crash and the `PMIX_PROC_CREATE(0)` report went client → server this
sweep, and the per-namespace rank reset went server → client (the server
had already fixed it, with a comment saying why, while the client had
not). When you change one, read the other before you stop.

The rank reset is worth understanding rather than copying. `try_fetch()`
mutates `cb->proc->rank` to `PMIX_RANK_WILDCARD` for its retry and does
not put it back, and it *declines outright* for a rank that is not
`PMIX_RANK_UNDEF` — so a single aggregate walk gave its first namespace a
different lookup from all the rest, and the answer depended on the order
the namespaces happened to sit in `pmix_globals.nspaces`. It was benign
against today's `hash` module, and it is worth knowing exactly why before
anyone decides the reset is unnecessary: for a `PMIX_NODE_INFO`-qualified
fetch, `pmix_gds_hash_fetch()` sends both `UNDEF` and `WILDCARD` down the
`!PMIX_RANK_IS_VALID` branch to `fetch_nodeinfo()`, and only `WILDCARD`
additionally gets the `doover` retry against the job-level table. So
`WILDCARD` is a superset there, and nothing was lost — by accident, and
only for one module.

### The caddy outlives the reply, and both halves must agree about it

Both `PMIx_Resolve_peers` and `PMIx_Resolve_nodes` **reuse their
`pmix_resolve_caddy_t`** when the server round-trip fails: they reset the
lock and re-shift the *same* object into the local computation, because a
server that does not recognize the command is the expected reason to fall
back. Two rules follow, and neither is visible from the recv callback
alone:

- **The recv callback must leave `procs` and `nprocs` agreeing with each
  other on every failure path.** `wait_peers_cbfunc()` freed the array on
  a failed unpack and left the count standing; the local fallback then
  found nothing, reported `PMIX_SUCCESS`, and the caller was handed a
  NULL array with a non-zero count to index. `PMIX_PROC_FREE` nulls the
  pointer it is given, so the caddy destructor was safe — this is a
  wrong-answer bug, not a double free, which is why it would not show up
  under valgrind.
- **Report what actually arrived, not what the peer said it was
  sending.** `pmix_bfrops_base_unpack()` used to report `PMIX_SUCCESS`
  having filled *fewer* entries when the wire count exceeded the payload,
  writing the real number back through `num_vals`, and this handler read
  that number back, as `_lookup_cbfunc()` in `pmix_client_pub.c` did.
  The unpack now refuses a short array outright (see
  [`../mca/bfrops/base/AGENTS.md`](../mca/bfrops/base/AGENTS.md)), so a
  success has filled every entry and the read-backs are gone. The
  wire-sized `PMIX_PROC_CREATE` still needs its NULL check.

*Correctness, lesser:*

- `resolve_nodes()` `PMIX_ERROR_LOG`ged `PMIX_ERR_INVALID_VAL` for a
  `PMIX_NODE_LIST` that was not a string and then fell through to a
  `done:` where `rc` was still `PMIX_SUCCESS` — so the caller was told the
  call succeeded and handed a NULL `nodelist` it is entitled to parse. Its
  sibling `resolve_peers()` set the status in the same spot. Note the two
  halves of that test are *not* the same thing and are now split: a wrong
  **type** is a datastore that has garbage under a reserved key and is an
  error; a **NULL string** is "no nodes", which is the documented empty
  answer.
- Both host-query branches called `pmix_host_server.query` with a query
  they had failed to build — the `PMIX_ARGV_APPEND` status was unchecked
  and `PMIX_INFO_CREATE(iptr, 2)` was dereferenced unchecked. They now
  skip the up-call and work the answer out locally, which is what the
  branch already does for a host that cannot answer.
- `respeer()`/`resnode()` dereferenced an unchecked `PMIX_INFO_CREATE`.
- Two `strdup()` results were handed back as the answer without being
  checked, so a failed allocation was reported as `PMIX_SUCCESS` with a
  NULL string.
- `resolve_peers()` recorded the *counted* peer total rather than the
  number it actually transferred, so a failed `PMIx_Argv_append_nosize`
  would have handed the caller phantom entries.

*Noted, not changed — do not re-open these without new evidence:*

- **`PMIX_NEW` is checked in some of this directory and not others, and
  which you are looking at is not a convention — it is an open
  inconsistency.** This entry used to assert that `PMIX_NEW` "is not
  NULL-checked anywhere in this directory" and that adding a check would
  therefore be the odd one out. **That is false, and it was false when it
  was written.** Of the 81 `PMIX_NEW` sites in `src/client`, 14 are
  followed immediately by `if (PMIX_UNLIKELY(NULL == …))` — six tracker
  allocations in `pmix_client_group.c` and eight in `pmix_client.c`,
  including `req = PMIX_NEW(pmix_buffer_t)` at
  [`pmix_client.c`](pmix_client.c):395, which is the very "buffers" case
  the old entry said nobody checked. Meanwhile `pmix_client_spawn.c`
  leaves both its caddy and its message unchecked.

  Do not read either half as settled. Deciding the convention and making
  the directory consistent is tracked work, not something to resolve
  ad hoc in whichever file you happen to be editing — and in particular
  do not cite this entry as a reason to leave a new `PMIX_NEW`
  unchecked, which is what it was used for.
- **`pa[np].rank = strtoul(p[m], NULL, 10)` validates nothing** — a
  non-numeric token yields rank 0 and a value past `UINT32_MAX` truncates
  silently. There are ten such sites in the tree, including the exact
  mirror of this line in `pmix_server_resolve.c`. (This entry said
  fourteen; ten is what the tree holds.) If this is ever worth closing it
  wants a shared helper, not a screen here.
- **`kv->value` is dereferenced without a NULL check** at all four
  datastore reads. `pmix_kval_t.value` is legitimately NULL-able off the
  wire (see [`src/mca/bfrops/AGENTS.md`](../mca/bfrops/AGENTS.md)), but
  these are local GDS fetches — the same reasoning the seventh sweep
  recorded for `get_data()`.
- **A lost connection between the `connected` check and the send hangs
  these two APIs forever.** `pmix_ptl_base_send_recv()` drops the message
  without invoking the recv callback when the peer has `sd < 0`, after
  `PMIX_PTL_SEND_RECV` has already reported success — so the
  `PMIX_WAIT_THREAD` below it waits on a lock nothing will wake. This is
  the tree-wide condition described under [Invariants](#invariants-and-gotchas);
  `PMIx_Finalize` is the only entry point that arms a timer against it.
  Fixing it in this one file would be an inconsistency, not a fix.
- **The `singleton` half of the "gate every round-trip" pattern is
  genuinely redundant here.** `pmix_globals.connected` is set in exactly
  one place — `ptl_base_fns.c` after a successful connect — so a
  singleton never has it, and every sibling in this directory gates on
  `!connected` alone.
- `PMIX_INFO_LOAD(&iptr[0], PMIX_NSPACE, str, PMIX_STRING)` with a NULL
  `str` is safe: `pmix_bfrops_base_value_load()` zeroes the union for a
  NULL source rather than reaching `strdup`. A NULL nspace is the
  documented "all namespaces" request and reaches both host queries.
- The dead `PMIX_ERR_DATA_VALUE_NOT_FOUND` arm in both functions is
  unchanged and still carries its explaining comment. `try_fetch()`
  returns only `PMIX_SUCCESS`, `PMIX_ERR_INVALID_NAMESPACE` and
  `PMIX_ERR_NOT_FOUND`. (The `proc.rank = PMIX_RANK_WILDCARD` store this
  entry used to name beside it has since been deleted — see the first
  sweep's entry for what that did and did not close.)

## Defects found in the August 2026 review (tenth sweep — `pmix_client_spawn.c`)

Five lenses over the spawn pair. The theme is **the boundary between the
caller's arrays and ours**, which the third sweep opened when it moved the
envar harvest below the apps copy. Everything above that copy is running on
the application's memory and reading counts the application owns, and three
of the findings are that boundary being crossed in one direction or the
other.

*The caller's arrays are the caller's:*

- **`PMIx_Spawn_nb` wrote the computed directive count back into the
  caller's `const pmix_app_t apps[]`.** An app may declare its directives by
  terminating them with an end-marked info instead of setting `ninfo`; the
  scan that counts them stored the result into `aptr->ninfo`, and `aptr` is
  a cast-away-`const` alias for `&apps[n]`. The value written happens to be
  the right one, which is why nothing ever misbehaved — but a caller whose
  apps sit in read-only storage takes a SIGSEGV on the store. The count is a
  local now. **This is the same defect the third sweep fixed for
  `PMIx_Setenv()`, in the one other place above the copy that writes
  through `aptr`** — if you add a third, put it below the copy or give it a
  local.
- **`(info, ninfo)` is a pair, and a zero count means "no directives"
  whatever the pointer is.** The directive scan entered on `NULL !=
  job_info` alone, built an info list from zero entries, and handed it to
  `PMIx_Info_list_convert()` — which reports `PMIX_ERR_EMPTY` for an empty
  list. `PMIx_Spawn(job_info, 0, …)` therefore failed the whole spawn with
  a status that names nothing the caller did wrong. Every sibling that
  builds an info list here already guards it: `pmix_client_connect.c` and
  `pmix_client_group.c` both gate the `convert` on a `found` flag rather
  than on the pointer. Regression: `test/unit/spawn_api.c`.

*Correctness:*

- **An app-level `PMIX_SETUP_APP_ENVARS` harvest served only the first app
  that asked for one.** The per-app branch set the same `jobenvars` flag
  that says "the job-level directive already covered every app", so after
  app 0 harvested, app 1's own directive was never looked at. The two are
  not the same thing — a job-level harvest is applied to *all* apps' `env`
  (see the loop below `joblevel_envars`), an app-level one only to that
  app's — so an MPMD spawn whose second app asked for its own programming
  model's envars silently got none. The redundant flag is gone; the scan
  gates on `joblevel_envars` alone. Note this only ever bit the roles that
  *have* a `pmdl` open — tool, launcher, server — for the reason the third
  sweep's entry gives.

*Unchecked allocations that are then indexed:*

- `PMIX_APP_CREATE(fcd->apps, …)`, the per-app `PMIX_INFO_CREATE`, and the
  bare `malloc(2 * sizeof(char *))` for a synthesized `argv` were all
  dereferenced on the next line. The server's own unpack of this very
  message (`pmix_server_spawn`, `pmix_server_ops.c`) checks both of the
  same two macros, so this was a divergence between the two halves of one
  wire operation rather than a house style. `fcd->copied` is now set at
  construction rather than after the arrays are filled, so the new error
  returns between the two actually free what the caddy already holds.

  This is the class the earlier sweeps have consistently closed
  (`respeer()`, `construct_msg()`, `construct_cbfunc()`). The rest of the
  loop was left at the time — the `strdup()`, `PMIx_Argv_copy()` and
  `PMIx_Argv_prepend_nosize()` results, and the two `PMIX_NEW`s the whole
  function hangs off — on the grounds that doing half of it is worse than
  none. **That is now done; see the twelfth sweep below.**

*Noted, not changed — do not re-open these without new evidence:*

- **A host `spawn` that returns `PMIX_OPERATION_SUCCEEDED` is now
  refused, and the reason generalizes.** The tree-wide up-call
  convention (see [`src/server/AGENTS.md`](../server/AGENTS.md)) is that
  the status means "done now, I will not call back — you invoke the
  completion yourself". That works only where the operation's whole
  result is a status. **Spawn's result is the namespace of the job that
  was started, and the callback is its only channel** — so an atomic
  completion has nowhere to put the answer. Until August 2026 this site
  passed the status straight back, and the blocking `PMIx_Spawn` wrapper
  mapped it to `PMIX_SUCCESS` with the caller's nspace left empty; the
  remote path did the same by way of a synthesized status-only reply.
  Both now emit the `atomic-completion-unsupported` diagnostic naming
  the operation and fail the request with `PMIX_ERR_NOT_SUPPORTED`.

  Two things follow. **The library always supplies a non-NULL `cbfunc`
  to this up-call** — `localcbfunc` here, `pmix_server_spcbfunc` in
  `src/server` — so a host that completed the work immediately loses
  nothing: it invokes the callback, which it may do *before returning*,
  and returns `PMIX_SUCCESS`. Both call sites are safe with an inline
  callback, since each releases the caddy only when `rc != PMIX_SUCCESS`.
  And **`PMIx_Spawn_nb` no longer returns `PMIX_OPERATION_SUCCEEDED` to
  its caller**, which the Standard never defined for it — its return
  section is a bare `\returnsimplenb`, unlike `PMIx_Fence_nb`, which
  lists the status explicitly. The atomic-completion arm in the blocking
  wrapper is gone with it; do not restore one.

  `direct_modex` is the same class for the same reason (its product is a
  data blob delivered through the callback) and now carries the same
  diagnostic. Those two are the only up-calls in this position.
- **FIXED — two spawns in flight at once shared one set of output
  directives, and the entry that recorded it had ruled out the fix.**
  `stash_spawn_iof_flags` writes `pmix_globals.spawn_iof_flags`, a single
  process-wide slot, from the caller's thread; `spawn_or_global_flags()`
  in [`pmix_iof.c`](../common/pmix_iof.c) reads it on the progress thread
  when output arrives naming a namespace we have no record of. The second
  spawn overwrote the first's flags, and the first reply to land cleared
  the slot for both — so whichever job's output arrived first was
  formatted with the other's directives, or with none.

  This entry used to say the problem "cannot be closed by making the slot
  per-request", which is true and was mistaken for the whole answer. The
  reader really does have nothing in scope but the unknown namespace and
  the stream, and really cannot learn more until the reply arrives — so
  **the output waits for the reply** rather than being formatted on a
  guess. `PMIx_Spawn_nb` now calls `pmix_iof_spawn_begin()` before the
  send, `wait_cbfunc` calls `pmix_iof_release_pending(nspace)` right
  after it records the flags on the namespace and `pmix_iof_spawn_end()`
  on every exit, and the held bytes are written with that spawn's own
  directives. See the pending-cache section of
  [`src/common/AGENTS.md`](../common/AGENTS.md) for the rules, and
  `test/unit/iof_pending` for coverage.

  Two things fall out that are easy to get wrong here. **`begin` and
  `end` must ask the same question**, which is why both go through
  `spawn_iof_tracked()` rather than repeating the `PMIX_PEER_IS_TOOL &&
  flags->set` test — a spawn counted in and not counted out holds output
  indefinitely, and the failed-`PMIX_PTL_SEND_RECV` path is the one that
  is easy to miss, since no reply is coming to do it. And **the release
  goes above the `end`**, not below: `end` at zero flushes what is left
  with the process-wide flags, so releasing after it would hand this
  spawn's output the defaults it was waiting to escape.

  The stand-in itself stays, as the answer for output past
  `pmix_globals.iof_pending_limit`. Its thread-safety argument is
  unchanged and still worth knowing: the store happens before
  `PMIX_PTL_SEND_RECV`, and forwarded output cannot arrive before the
  request goes out, so the send path's peer lock publishes it.
- **FIXED — the server branch read `pmix_server_globals.clients` from the
  caller's thread.** `pmix_get_peer_object()` walks that pointer array
  unlocked to resolve a `PMIX_PARENT_ID`, and `PMIx_Spawn_nb` in a server
  role runs on whatever thread the host called it on, while the progress
  thread adds and removes clients. Everything below the "can this host
  spawn at all?" screen now runs in `_spawn_for_host` on the progress
  thread, which is where the rest of the tree assumes that array is only
  ever touched. **Know what the fix costs**: the parent-not-found and
  host-refused failures are now reported through the caller's callback
  rather than as the return of `PMIx_Spawn_nb`. That is what a
  non-blocking form promises anyway, and `PMIx_Spawn` is unchanged
  because its wrapper reads the status the callback delivers — but a
  host driving the `_nb` form and checking only the return will no longer
  see those two. Covered by `test/unit/spawn_api.c`.

  Note this was the *only* exposed caller. The sibling in
  `pmix_monitor.c`, which this entry used to name as having "exactly the
  same exposure", does not: it sits inside `pmix_monitor_processing()`,
  which is reached by `PMIX_THREADSHIFT` and so already runs on the
  progress thread.
- **`req->flags = cd->flags` in `pmix_server_process_iof()` aliases the
  caddy's `file`/`directory` strings**, which `scaddes` frees when
  `_lclcbfunc` releases the caddy — so the IOF request is left holding two
  dangling pointers. It is harmless today only because **nothing reads
  `req->flags.file` or `req->flags.directory`**: the output path formats
  from `nptr->iof_flags` (the namespace's copy, which `wait_cbfunc`
  deliberately NULLs those two members on). Worth knowing before adding a
  reader.

## Defects found in the August 2026 review (eleventh sweep — `pmix_client_topology.c`)

Five lenses over the topology entry points. Four of the five are thin
hwloc pass-throughs with nothing in them; everything below is in the
`PMIx_Compute_distances` pair, and all of it is one rule — **a count and
the array it describes have to agree on every path**, which is the ninth
sweep's rule about `procs`/`nprocs` meeting a different payload type.

- **`distcb()` set `cb->nvals` before it had an array**, then indexed an
  unchecked `PMIX_DEVICE_DIST_CREATE`. The count is what `cbdes()` frees
  against and what the blocking wrapper reads, so it now moves inside the
  branch that allocated.
- **`direcv()` sized a `PMIX_DEVICE_DIST_CREATE` from the wire and did not
  check it**, then unpacked into it. This is the same site class the ninth
  sweep closed for the wire-sized `PMIX_PROC_CREATE` in
  `wait_peers_cbfunc()`: the wire count sizes the allocation, so a NULL
  can mean an oversized count as well as a short heap, and both are now
  an error return.
- **`direcv()` reported the count the peer promised, not the one that
  arrived.** `pmix_bfrops_base_unpack()` used to write the number it
  actually filled back through `num_vals` and return `PMIX_SUCCESS` when
  the payload was shorter than the declared element count, so the
  application was handed `ndist` entries of which only some were written.
  This was the third occurrence in this directory, after
  `_lookup_cbfunc()` (`pmix_client_pub.c`) and `wait_peers_cbfunc()`
  (`pmix_client_resolve.c`), and it was closed once for all of them by
  making the unpack refuse a short array: the count it is asked for must
  equal the count packed, so none of these reads the count back any
  more. Its failure arm now frees against the *allocated* count before zeroing
  the pair, because a failed element unpack may already have `strdup`'d
  into some entries.

*The reason one of these five entry points thread-shifts and four do not
— read this before "making them consistent":*

`PMIx_Load_topology` builds a stack caddy and `PMIX_THREADSHIFT`s to run
`pmix_hwloc_load_topology()` on the progress thread. That is not
ceremony: the function reads and writes **`pmix_globals.topology`**, the
process-wide cached topology, on the "if we already have a suitable
version, just return it" path. The stack caddy is safe for the usual
reason — `PMIX_WAIT_THREAD` holds the frame until the handler wakes it.

Its four siblings call straight into hwloc on the caller's thread, and
two of them touch that same global: `pmix_hwloc_get_cpuset()` reads
`pmix_globals.topology.topology`, and `PMIx_Compute_distances_nb` calls
`pmix_hwloc_load_topology(&pmix_globals.topology)` and
`pmix_hwloc_get_cpuset(&pmix_globals.cpuset, …)` outright — doing on the
caller's thread precisely the write the sibling goes to the trouble of
shifting for. Two application threads, one in `PMIx_Load_topology` and
one in `PMIx_Compute_distances`, can therefore have the progress thread
comparing `pmix_globals.topology.source` with `strncasecmp` while the
caller's thread is assigning it.

**Recorded, not changed.** Closing it means either shifting the other
four — which `PMIx_Compute_distances_nb` cannot do, being the
non-blocking form — or putting a lock around `pmix_globals.topology`,
which is a `pmix_globals` decision rather than a `src/client` one. It is
also the case the directory already warns about generally ("treat
concurrent multithreaded use of these APIs with suspicion"). What is
worth keeping is *why* the asymmetry exists, because from the code alone
the shift looks removable.

*Verified and clean, so a later sweep need not redo it:*

- **The wire agrees.** This command packs cmd → topology → cpuset →
  `ninfo` → info-under-`0 < ninfo`, and `pmix_server_device_dists`
  ([`pmix_server_fabric.c`](../server/pmix_server_fabric.c)) unpacks the
  same five in the same order with the same guard on the last. No
  guarded-unpack/unguarded-pack mismatch of the kind the eighth sweep
  found in the group commands.

  **The directives it relays are not always the caller's.** A
  `PMIX_DEVICE_ID` or `PMIX_DEVICE_DIST_ORIGIN` given as a
  `pmix_device_t`, or as an array of them, is rewritten by
  `pmix_hwloc_device_ids_to_strings()` into one string per device before
  it is packed, and the packed `ninfo` is the rewritten count. Every
  server before v7.0 reads both keys as strings without checking the type
  tag, so sending the structure would be misread there rather than
  refused. See [`src/hwloc/AGENTS.md`](../hwloc/AGENTS.md). Like the rest
  of this reply path, the relay has no automated coverage; the
  conversion itself is covered by `test_device_struct_inputs`.
- **The `cnt = cb->nvals` narrowing (`size_t` → `int32_t`) is
  unreachable.** A wire count above `INT32_MAX` would go negative in
  `cnt`, but it has to survive `PMIX_DEVICE_DIST_CREATE` first — over a
  hundred gigabytes — and the NULL check added above turns that into an
  error return. Do not add a redundant bound; do keep the check.
- **`notopo`/`nocpuset` are stack objects that never escape.** They are
  packed synchronously, before the function returns.

*Noted, not changed:*

- `dcbfunc()` hands the caller `icbrelfn` and returns, so a user
  `pmix_device_dist_cbfunc_t` that never calls it leaks the caddy. That
  is the documented contract for the callback signature, exactly as the
  sixth sweep recorded for `construct_cbfunc()` — the second of the two
  places in this directory where a caller's mistake leaks library memory.
- **No `make check` coverage is possible for any of the three.** Two are
  allocation failures and the third needs a server reply whose declared
  count exceeds its payload. Reaching `direcv` at all requires a client
  whose *local* hwloc computation failed, which the third sweep already
  recorded as something the test environments cannot arrange. The
  argument checks on both entry points are covered in
  `test/unit/client_api.c`; the reply handling is not covered anywhere.

*The one that was not in this directory:*

- **`pmix_hwloc_compute_distances()` indexed an unchecked
  `PMIX_DEVICE_DIST_CREATE` too**, and set its `*ndist` out-parameter
  *above* the `*dist` assignment, so a failure there would have handed
  the caller a nonzero count with a NULL array — the same disagreement
  the `direcv` fix closes, in the function that produces the answer when
  the client can compute it itself. Fixed in
  [`src/hwloc/pmix_hwloc.c`](../hwloc/pmix_hwloc.c).

## The twelfth sweep — `PMIx_Spawn_nb` survives an allocation failure

The tenth sweep closed the three `_CREATE` macros in the apps copy loop
and deliberately left everything else, on the grounds that hardening this
function against allocation failure end-to-end is one piece of work and
half of it is worse than none. This is that piece of work. It changes no
behavior on any path where nothing fails.

Every allocation in `PMIx_Spawn_nb` is now checked: the two `PMIX_NEW`s
the function hangs off (`fcd` and `msg`), `PMIx_Info_list_start()`, both
`strdup()`s per app, both `pmix_basename()` results, both
`PMIx_Argv_copy()` results, `PMIx_Argv_prepend_nosize()`, and
`PMIx_Setenv()` in both harvest loops. Three things are worth carrying:

- **The copy loop shares one exit** (`nomem:` at the foot of the
  function), because `PMIX_RELEASE(fcd)` is the whole cleanup however far
  the loop got. `fcd->copied` is set at construction and `PMIX_APP_CREATE`
  constructs every element, so an app the loop never reached is an empty
  one rather than garbage, and a half-filled one frees the members it did
  get.
- **`PMIx_Argv_copy()` answers NULL for a NULL source as well as for a
  failure**, so the two are told apart by the *source*, not the result.
  The `argv` copy is on a branch where `aptr->argv` is known non-NULL, so
  a NULL back there is a failure; the `env` copy is not, so it is guarded
  on `NULL != aptr->env` — an app that names no environment is the
  ordinary case. (An argv whose first element is NULL still yields a
  valid empty array, so that is not the ambiguous case it looks like.)
- **`pmix_basename()` returns NULL for a NULL input and on failure**, and
  both call sites in that branch pass something already known non-NULL —
  our own copy of the cmd, and `aptr->argv[0]`, which the bozo check at
  the top of the loop has already rejected as NULL. So a NULL there is an
  allocation failure too.

One behavior change came with it, and it is a consistency fix rather than
hardening: **the per-app directive copy used `PMIX_INFO_XFER`, which
discards its status by definition**, so a directive the copy could not
carry was dropped in silence and the spawn went up with an empty slot
where the caller had put something. The job-level directives twenty lines
above have always failed the spawn in that case, through
`PMIx_Info_list_xfer`. It now uses `PMIx_Info_xfer` and reports. Note
`PMIX_UNDEF` transfers successfully, so a flag-only directive is
unaffected.

Coverage is in [`test/unit/spawn_api.c`](../../test/unit/spawn_api.c).
**Nothing there tests the hardening directly** — a `make check` program
cannot make an allocation fail — so what it holds down is the other half:
that the argv-without-cmd, argv-not-starting-with-cmd and app-carrying-an-
environment shapes still reach the host up-call, which is what a screen
written the wrong way round would break. The `PMIX_INFO_XFER` change does
have a real regression case, and it fails against the unfixed library.

## The thirteenth sweep — the invite path's August 2026 additions

The eighth sweep read `pmix_client_group.c` on 2026-08-10; the context ID
([openpmix#4068][i4068]) and the members' endpoint data
([openpmix#4082][i4082]) landed on 2026-08-15, and the paragraphs those
commits added to the eighth sweep's section above are documentation, not
review. This pass is the review — five lenses over the new code and the
paths it changed. The two findings that matter are both **asymmetries
against the collective path**, which is the comparison worth making
whenever this file gains something: `PMIx_Group_construct` and
`PMIx_Group_invite` are supposed to produce the same group.

- **A member could not fetch its own contribution under the group's
  context ID.** `store_endpts()` skipped any contribution whose
  `PMIX_PROCID` was ours on the grounds that it is already in our store —
  true of the plain value, false of the *qualified* copy, which is a
  separate entry that only this function makes and which
  `pmix_server_process_grpinfo()` makes for every contributor, ourselves
  included, on the collective path. So a loop over the membership doing a
  context-id-qualified `PMIx_Get` worked for a group built by
  `PMIx_Group_construct` and failed on exactly one rank — the caller's
  own — for one built by invitation. The skip now applies only when there
  is no ID to qualify with. See the `store_endpts()` entry above.
- **`PMIx_Group_invite`'s `results` were never populated.** The pair its
  man page documents came back empty on every path, so a leader that had
  just asked for a context ID could only learn it by registering a
  handler for the event it broadcast itself — and a leader that did not
  name itself among the invitees is not a target of that event, so it had
  no route to the ID at all. `announce_step()` now assembles the group id,
  the final membership and the context id into `cb->results`. See the
  entry above for what the leader does and does not receive from its own
  notification.

*Unchecked wire-supplied values — not in this directory:*

- **The group bookkeeping in `pmix_invoke_local_event_hdlr` read three
  unions without checking their type tags.** `PMIX_GROUP_MEMBERSHIP`,
  `PMIX_GROUP_ID` and `PMIX_EVENT_AFFECTED_PROC` were read on the key
  alone, in the one place
  in [`src/event`](../event/AGENTS.md) that touches a `pmix_value_t`
  union — and this is the same event the handlers in this file screen
  field by field, so half of one delivery path was checked and the other
  half was not. Also hardened there: the `PMIX_PROC_CREATE` sized from
  the wire count, which was indexed unchecked.

*Unchecked allocations that are then indexed:*

- `construct_msg()`'s `PMIX_INFO_CREATE(iptr, niarray+1)` and the bare
  `pmix_malloc()` for the `pmix_data_array_t` beside it — the two the
  eighth sweep's `icopy` fix left. Same class as the tenth sweep's
  findings in `pmix_client_spawn.c`.
- `info_cbfunc()` sized `cb->results` from the reply and indexed it. The
  count is now assigned only once there is an array, and the scan that
  feeds `add_group()` runs either way: the group has formed, and
  recording it matters more than reporting it.

*Noted, not changed — with the reasoning, so it is not re-derived:*

- **FIXED — `get_endpts()` fetched this process's own store from the
  caller's thread**, with no `is_tsafe` screen of the kind
  `try_local_fetch()` in [`pmix_client_get.c`](pmix_client_get.c)
  applies. `gds/hash` declares `is_tsafe = false`, and the table it walks
  is written by `_putfn` on the progress thread — so an application
  thread in `PMIx_Group_construct` concurrent with one in `PMIx_Put` was
  a genuine race. This entry used to leave it on the grounds that it was
  not this function's to fix, which was half right: the *decision* is not
  this function's, and it is now `pmix_gds_base_fetch_kv_tsafe()` (see
  [`src/mca/gds/base/AGENTS.md`](../mca/gds/base/AGENTS.md)) — but
  choosing where to call that is exactly this directory's business, and
  four more sites had the same exposure. See the fourteenth sweep below.
- **A leader that does not name itself among the invitees never registers
  the group**, so a `PMIx_Group_destruct` or `PMIx_Group_leave` from it
  returns `PMIX_ERR_NOT_FOUND`. That follows from the target check in
  `pmix_invoke_local_event_hdlr` and is correct as it stands: such a
  leader is not a member of the group it built, and the destruct is a
  collective over the membership. Recorded because the symptom points at
  the group list rather than at the event's range.
- **The comment claiming the completion event "does not come back to its
  own source" was wrong** and is corrected. It does — `PMIx_Notify_event`
  delivers a client's own notification through the local chain rather
  than the server — and the direct `store_endpts()` call it justified is
  still needed anyway, for the real reason: the leader is the one process
  in the group that never called `PMIx_Group_join`, so it has no construct
  watch to do the storing. A right call resting on a wrong reason is worth
  correcting, because the next reader deletes one or the other.

## The fourteenth sweep — reading the datastore off the progress thread

The thirteenth sweep found `get_endpts()` reading this process's own
datastore from the caller's thread with no `is_tsafe` screen and recorded
it rather than fixing it. That was the wrong call: the exposure is not one
function's, and the reason given for leaving it — that two neighbors do
the same thing — is a reason to sweep, not a reason to stop.

**The rule.** Every store into a datastore happens on the progress
thread. A fetch that runs anywhere else is therefore walking a structure
that may be rewritten underneath it, unless the module says otherwise:
that is what `is_tsafe` on a `gds` module means, and `gds/hash` — what a
client normally has — says no, because `pmix_hash_store()` may grow the
very table a reader is in. `PMIx_Get` has always known this
(`try_local_fetch()` screens the flag and thread-shifts when it is
false); nothing else did.

`pmix_gds_base_fetch_kv_tsafe()` now packages the decision — fetch
inline when the module permits it, when we already *are* the progress
thread, or when there is no progress thread; otherwise post it there and
wait. The five sites in this directory that read a store from an
application thread use it:

| site | what it reads |
|---|---|
| `get_endpts()` (`pmix_client_group.c`) | our own puts at `PMIX_REMOTE` — the table `_putfn` writes |
| `invite_job_size()` (`pmix_client_group.c`) | a wildcard invitee's `PMIX_JOB_SIZE` |
| `PMIx_Connect_nb` (`pmix_client_connect.c`), twice | our own puts, and our namespace's job-level info |
| `pmix_client_convert_group_procs()` (`pmix_client_convert.c`) | a group member's `PMIX_JOB_SIZE` |

Note `PMIx_Connect_nb`'s first one is `get_endpts()` written out by hand;
if you touch either, they should probably become one function.

**Everything reached through a `PMIX_THREADSHIFT` handler keeps using the
macro directly** — `get_data()`, `respeer()`/`resnode()`,
`resolve_peers()`/`resolve_nodes()`, `_findpeer()` and
`pmix_parse_localquery()` are already on the progress thread, and routing
them through the helper would buy a branch and a thread-identity check
for nothing. The question to ask of a new call site is only "which thread
am I on?", and "I don't know" means use the helper.

**The one that could not simply be converted.**
`pmix_client_convert_group_procs()` held `pmix_client_globals.grouplock`
across its fetch — which this file already flagged as safe "only because
the hash module answers locally and never up-calls the server". Making
the fetch capable of waiting on the progress thread turns that into a
deadlock, because the group bookkeeping in `pmix_invoke_local_event_hdlr`
takes the same lock *on* the progress thread. It now takes a deep
snapshot of the groups and their memberships under the lock, releases it,
and expands the snapshot — which is rule (1) of the grouplock ("copy out
what you need and release it first") applied to the one function in this
directory that was not obeying it. The snapshot is deep because neither
the group nor its membership array is ours to hold a pointer into: the
progress thread shifts a departed member out of a live membership, and
another application thread can leave a group outright.

*How much of this is testable:* the shift path itself is, and is.
`make check` passes with every one of these five sites going through the
progress thread — on any build whose client uses `gds/hash`, which is
every macOS build, they all take the shifted branch — and
`run_grpinviteendpts.pl` additionally exercises the *inline* branch,
because ranks 1-3 reach `get_endpts()` from inside their
`PMIX_GROUP_INVITED` handler, which is the progress thread. A shift from
there would deadlock rather than fail, so the suite passing is the
assertion. The race the change closes is not reproducible on demand and
has no regression test; what the tests hold down is that the new control
flow is correct in both directions.

## The fifteenth sweep — what `PMIx_Init` does while the progress thread runs

The fourteenth sweep asked "which thread am I on?" of every datastore
*fetch* in this directory. It did not ask it of `PMIx_Init`, and that is
where the answer is most uncomfortable.

**`PMIx_Init` does a great deal of datastore work on the application's
thread, after the server connection is live.** Three
`PMIX_GDS_STORE_KV`s for the server-ID keys, everything
`pmix_hwloc_setup_topology()` records — a dozen more stores and fetches —
and the `PMIX_DEBUG_STOP_IN_INIT` fetch all run there, between the
job-data reply and the end of the function. None of that can be moved
without dismantling init, and until v7 none of it needed to be: the
progress thread had no writer into those tables during that window.
`job_data` stores, but the application thread is blocked waiting on it.

**The v7 key-deletion feature added the first one.**
`client_data_delete_handler` runs on the progress thread and stores a
`PMIX_DEL_*` into `pmix_globals.mypeer`, which reaches
`pmix_hash_remove_data()` on the *same* per-namespace tracker — the same
`trk->internal` — that the stores above are inserting into. The server
sends that message to any registered, non-finalized, ≥7.0.0 client, and
a client is all three from the moment its handshake completes, which is
partway through its own `PMIx_Init`. Two threads mutating one hash table
is corruption, not a stale read.

So the handler **holds** a deletion that arrives before the library is
initialized, on a file-static list, and `_init_complete()` drains it —
and only then sets `pmix_globals.initialized`. Both halves run on the
progress thread, which is what closes the gap: a deletion is either held
or applied inline, never dropped between the two. `PMIx_Init` reaches
that by threadshifting to `_init_complete()` and waiting, so its last act
is on the progress thread rather than the caller's.

**The rule this leaves behind:** anything new that writes a datastore
from the progress thread must be safe against `PMIx_Init` still running
on the application's. Today the deletion handler is the only such writer;
if you add a second, it needs the same treatment, and the place to add it
is `drain_and_mark()`. `PMIx_Finalize` gives the list back after
`PMIx_Progress_thread_stop()`, because it clears `initialized` early and
a deletion arriving after that is held with nothing left to apply it to.

**All of this belongs to the tool role too, and is shared with it.**
`pmix_server_notify_deleted()` walks `pmix_server_globals.clients`, and
an attached tool is in that array like any client; a tool caches what it
reads for the same reason a client does. So the three pieces are exported
rather than file-static — `pmix_client_post_data_recvs()` (both receives
plus the held-delete list), `pmix_client_mark_initialized()`, and
`pmix_client_release_held_deletes()` — and `PMIx_tool_init` /
`PMIx_tool_finalize` call the same three, in the same order.
`PMIx_tool_init` does at least as much datastore work on the caller's
thread after its connection is live as `PMIx_Init` does, so it needs the
drain for exactly the same reason. See `test/unit/tool_delete.c`.

`pmix_client_mark_initialized()` runs the drain **inline** under
`PMIX_EXTERNAL_PROGRESS` rather than threadshifting. There is no engine
spinning the event base in that mode — the host steps it through
`PMIx_Progress()`, and it cannot be doing so while it is still inside our
init — so the shift would never be dispatched and the wait would never
return. With nothing dispatching the base there is also no second thread
for the drain to race, which is the only thing the shift was buying.

### Two return codes from `PMIx_Init` that mean opposite things

`PMIX_ERR_UNREACH` from `PMIx_Init` is **not** a failure. It means no
server was found, the library is fully initialized as a singleton, and
`PMIx_Finalize` must still be called —
[`test/unit/client_cycle.c`](../../test/unit/client_cycle.c) treats it as
success for exactly that reason. Do not reuse it for a real init
failure. `job_data` therefore reports a lost connection as
`PMIX_ERR_LOST_CONNECTION`: reaching a server and then losing it before
the job data arrives leaves the library *un*initialized, and a caller
that could not tell the two apart would go on to use a library that is
not there.

### A failed `PMIx_Init` unwinds

Every failure after `pmix_rte_init()` goes to `errout`, which calls
`client_teardown()` and then gives back the reference count and the
"an init has been called" latch. The caller is told the library is not
available; it cannot call `PMIx_Finalize` to clean up after a call that
never succeeded, and it may quite reasonably want to try again with
different directives. So an init that fails has to leave nothing behind.

`client_teardown()` is the same function `PMIx_Finalize` uses, and that
is the point — the two cannot drift, because "what an init built" and
"what a finalize gives back" are one list. It is safe from the globals
block onward: everything it touches is either statically initialized
(the two IOF sinks, the lists, the peer array) or screened for `NULL`.
**A new allocation in `PMIx_Init` needs a matching line there**, and a
new failure point needs `rc = ...; goto errout;` rather than a `return`.

**The one exception is `pmix_rte_init()` itself failing**, which still
returns with the latch set. That function does not give back what it
managed to build before it failed, so there is nothing that could call
the counterpart safely, and letting a caller re-enter a runtime that is
open at an unknown depth is worse than telling it the library is
unusable. If `pmix_rte_init()` ever learns to unwind, this becomes a
`goto errout_early` and the exception goes away.

`retry_after_failure()` in
[`test/unit/client_cycle.c`](../../test/unit/client_cycle.c) holds the
line: a child gives `PMIx_Init` a malformed `PMIX_RANK`, is refused,
fixes it, and must then come up.

### `_check_for_notify()` counts keys, not matches

It keeps one pointer per model key and stores the *last* match for each,
so a caller naming `PMIX_PROGRAMMING_MODEL` twice is declaring one model,
not two. Both the allocation and `scd->ninfo` therefore have to come
from the pointers that ended up set, which is what the four `if (NULL !=
...)` tests after the loop are for. Sizing from the match count instead
left a tail of zeroed entries in the array; when `ninfo` came from the
same count those were handed to every `PMIX_MODEL_DECLARED` handler as
though they were real declarations, and once `ninfo` was corrected they
were merely a slot nobody used. `test_model_declared_duplicate_key()` in
[`test/unit/client_api.c`](../../test/unit/client_api.c) pins it, and
does so through the *second* `PMIx_Init` — the already-initialized
branch runs the same check, and by then a handler can be registered to
see what it produced.

### A host up-call answers through its callback

`pmix_server_abort_fn_t`, like every `pmix_server_*_fn_t`, is defined as
completing through the callback it is given — the typedef says the
requestor is held in a blocked state until the host invokes it. So the
server-role branch of `PMIx_Abort` supplies one and blocks on it, and
normalizes the `PMIX_OPERATION_SUCCEEDED` a host returns when it did the
work inline and will not call back. The application knows nothing of the
up-call and cannot be handed -157 as its answer.

Passing `NULL` there failed in three different ways depending on the
host: one honoring the contract dereferences it; PRRTE guards it, so
every abort answered "queued" and the rejection its `_client_abort` goes
on to produce never reached the caller; and one completing inline had
`PMIX_OPERATION_SUCCEEDED` reported to the application as a failure. Only
the second is what the in-tree host does, which is why five sweeps read
this branch and left it.

Screen for the progress thread *before* blocking — that branch sits
above the check the rest of `PMIx_Abort` does, so it needs its own.

### Who owns a reference on `pmix_globals.mypeer`

Two references can exist, and which ones do depends on the role:

- The one the pointer itself is, created by `pmix_rte_init()` and given
  back by `pmix_rte_finalize()`. Every role has this one.
- The one `pmix_client_globals.myserver` takes when it is pointed at
  that *same* object with a `PMIX_RETAIN` — which `pmix_server.c` and
  `pmix_tool.c` do, and **this directory does not**. A client's
  `myserver` is a peer of its own, allocated in `PMIx_Init`.

So on a client `mypeer` carries exactly one reference, and
`client_teardown()` must not release it: `pmix_rte_finalize()` already
did. It used to anyway, guarded by `if (NULL != pmix_globals.mypeer)` —
which looks like a defensive check and is really asking "did
`rte_finalize` already free it?", because `PMIX_RELEASE` NULLs its
argument when the count reaches zero. The answer was always yes
(measured: the count is 1 on both a singleton and a connected client),
so the line never fired. It would have stopped never firing the moment
anything else held a reference at that point — and would then have
freed a live object out from under its owner.

The rule to apply to a new one: **give back the reference through the
pointer that took it.** `pmix_finalize.c` gives back `mypeer`'s; a role
that aliases `myserver` gives back `myserver`'s.

### The wire counts the client's own recv handlers read

`src/server/AGENTS.md` records the count check —
`pmix_bfrop_count_fits(buf, n, TYPE)` — that every wire count passes
before it sizes an allocation. Every recv handler here that sizes an
array from the wire applies it. Two of them also rely on its `int32_t`
half for the arithmetic that follows:

- `pmix_client_notify_recv` sizes `ninfo + 2`, and
  `pmix_invoke_local_event_hdlr` later writes the handler name and
  callback object at `info[ninfo]` and `info[ninfo+1]`. The check keeps
  that sum from wrapping, so both slots are inside the array.
- `client_iof_handler` sizes `ninfo` and separately reads a request id it
  hands to `pmix_pointer_array_get_item()`, which takes an `int`. The id
  is range-checked so it cannot truncate into some *other* request's
  slot and reach the wrong callback.

### Refuted here, so you need not re-derive it

- **The debugger-wait registration `PMIX_RETAIN`s its caddy and releases
  it once**, which looks unbalanced against the event code releasing it
  too. Traced through all four exits and it balances. `PMIX_NEW` and our
  `PMIX_RETAIN` make two; `_add_hdlr()` takes a third for the `cd2` it
  builds, and gives it back on every path that does not return
  `PMIX_ERR_WOULD_BLOCK` — where it does, the reply handler
  (`regevents_cbfunc`/`_regcbfunc`) releases `cd2`, whose destructor
  releases ours. The handler drops its own reference either at the
  `WOULD_BLOCK` return or after calling `evregcbfn` at `ack:`, and we
  drop the last one after `PMIX_WAIT_THREAD`. Note `rsdes()` does not
  touch `info`, which matters because ours points at `PMIx_Init`'s stack.
  The `if (NULL != cd->evregcbfn)` guard around that release looks like
  a leak waiting to happen; it is unreachable — every entry point into
  `pmix_internal_reg_event_hdlr` substitutes `mycbfn` or `obs_regcb`
  when the caller passes none.

*What is and is not tested.* The abort up-call is covered by
`test_abort_upcall()` in
[`test/unit/server_control.c`](../../test/unit/server_control.c), which
stands up a server whose host answers inline, answers late from another
thread, and answers `PMIX_OPERATION_SUCCEEDED`; verified by re-breaking
each arm. The model-declaration count is covered by
`test_model_declared_duplicate_key()`, verified by re-breaking. The
`PMIX_RANK` screen and the unwind are covered by `check_rank_screening()` in
[`test/unit/client_cycle.c`](../../test/unit/client_cycle.c), which forks
a child per case so that each rejection is that process's first
`PMIx_Init`; both were verified by re-breaking. The held-deletion drain, the
two wire-count screens, and `PMIx_Finalize`'s always-tear-down path have
no unit coverage — the first needs a real server racing a real init, and
the other two need a peer that can be made to send a malformed message.
`pack_commit_scope()`'s growth check is likewise unreachable from
`test/unit/client_commit.c`, which runs as a singleton and so never
reaches `_commitfn` at all.

## The sixteenth sweep — `pmix_client_spawn.c`'s three dispatch paths

`PMIx_Spawn_nb` fans out three ways and they do not do the same work.
Most of what this sweep found sits in the gaps between them.

| path | taken when | parses IOF directives | who completes the caddy |
|---|---|---|---|
| `_spawn_for_host` | a server that is not a launcher or tool | yes, and `pmix_server_process_iof()` acts on `channels`/`inherit_iof` | `localcbfunc` → `_lclcbfunc` |
| fork/exec | a launcher with no server | yes, and `pfexec` acts on `channels` | `pmix_pfexec.c` |
| PTL send | everyone else | yes, and `wait_cbfunc` copies `flags` onto the namespace | `wait_cbfunc` |

**The completion paths have to agree about a NULL callback, and one did
not.** `PMIx_Spawn_nb` takes `cbfunc` straight from its caller with no
screen; `_lclcbfunc()` and `wait_cbfunc()` both guard `NULL !=
fcd->spcbfunc`, and `pmix_pfexec.c` did not — so a spawn issued with no
callback took the process down on the one path where it was meant to
simply tell nobody. Guarded there too. Whether `PMIx_Spawn_nb` ought to
refuse a NULL callback outright is a live question (the operation can
report *nothing* without one, not even failure) and is recorded in
`docs/todo.rst`; until it is answered, the three paths at least behave
the same way.

**`pmix_iof_spawn_end()` is progress-thread work, and one caller is not
on that thread.** When it takes the in-flight count to zero it resets
`pmix_globals.spawn_iof_flags` and calls `release_pending(NULL)`, which
walks and empties the list the progress thread appends forwarded output
to. `wait_cbfunc` reaches it from the right thread; `PMIx_Spawn_nb`'s
send-failure path reaches it from the application's. It now shifts and
waits when it is not already there, the same shape
`pmix_gds_base_fetch_kv_tsafe()` uses. If you add a caller, the question
to ask is only which thread it is on.

**The fork/exec path never parsed the request's IOF directives, and half
of that mattered.** This sweep recorded it as losing the formatting
directives too — that a `PMIx_Spawn` with `PMIX_IOF_TAG_OUTPUT` tagged
output from a connected launcher and not from a disconnected one. **That
half was wrong**, and only running it says so: `pfexec`'s
`register_nspace()` copies the spawn's job-level info into the job
description it registers, and `gds/hash`'s `apply_job_value_effects()`
runs the same `pmix_iof_check_flags()` over that description that the
parser would have. Tag, rank, timestamp, xml, output-to-file and
output-to-directory all reach the spawned namespace, and have since 2021.
Do not re-derive the loss from the call sites; the route is indirect and
the flags arrive before the first child is forked.

What was really lost is the **channel set**, which nothing but the parser
computes. `PMIX_FWD_STDOUT` set false is documented (see
`docs/how-things-work/iof_inheritance.rst`) as a request for silence, and
a connected launcher honors it by registering no subscription; a
disconnected one printed the output anyway. Fixed: the fork/exec dispatch
parses like the other two, `pmix_server_spawn()`'s own `pfexec` fallback
copies `cd->channels` onto the borrowing caddy, and
`pmix_pfexec_child_t` carries the mask so
`pmix_iof_read_local_handler()` can drain a silenced pipe without writing
it. `test/unit/pfexec_iof.c` holds both halves down.

### `PMIx_Spawn_nb` cannot answer `PMIX_OPERATION_SUCCEEDED`

Its entire product is the namespace, and the callback is the only place
that can be delivered — there is no output argument on the non-blocking
form. So an atomic completion would report success and say nothing about
what was started. `PMIx_Spawn` has no arm for it (an earlier one mapped
it to `PMIX_SUCCESS` with the caller's namespace left empty), and
`_spawn_for_host()` refuses a host that answers the up-call that way,
with a `show_help` and `PMIX_ERR_NOT_SUPPORTED`. `PMIx_Spawn(3)`
documented the opposite in two places — a return value callers "must
handle distinctly", and a claim that `PMIx_Spawn` "absorbs this case
internally and simply returns `PMIX_SUCCESS` with the namespace
populated", which was never true. Corrected.

### Refuted here, so you need not re-derive it

- **`_lclcbfunc()` frees `fcd->nspace` and then releases the caddy**,
  which looks like a double free waiting for `scaddes()` to catch up. It
  is not: `scaddes()` does not touch `nspace`, and `_lclcbfunc` is the
  only thing that sets it free. `pfexec` never sets the field at all.
- **`wait_cbfunc` memcpy's over `nptr->iof_flags`**, which would leak an
  already-allocated `file`/`directory` on that namespace. Nothing in the
  tree ever sets those to a non-NULL value on a namespace object except
  this one site, which NULLs them immediately after.
- **The `while (m < SIZE_MAX && !PMIX_INFO_IS_END(...))` walk** looks
  like it can run off the end of the caller's array. It can, and that is
  the API: an app that passes `ninfo == 0` with a non-NULL array is
  required to have marked the last element with `PMIX_INFO_SET_END`.
  Nothing in PMIx sets that flag for an application — `PMIx_Info_create`
  deliberately does not — so the bound is decorative either way.
  (`pmix_query.c` has the same walk with the test and the dereference in
  the other order; equally decorative, equally contract-dependent.)

*What is and is not tested.* The off-thread stand-down is covered by
`test/unit/iof_pending.c`, which calls `pmix_iof_spawn_end()` directly
from `main()` rather than through its thread-shifting helper; the branch
was confirmed taken by instrumenting it. The outcome is the same either
way, so what that case holds down is that the shifted path completes
rather than hanging — the race itself has no deterministic test. Nothing
here exercises a spawn end to end: `simptest` fakes the up-call, and
`simpdyn` under it loops on `PMIx_Fence` failures for reasons that
predate this work.

## Who owns the value `PMIx_Get_nb` hands to its callback

**The caller does.** This is the single most expensive thing to
re-derive in this directory, because every piece of local evidence
points the other way: `gcbfn()` invokes the user's callback and then
releases the caddy without touching `cb->value`, `cbdes()` does not free
`value` either, and instrumenting a loop of
`PMIx_Get_nb(NULL, PMIX_PROCID, ...)` shows RSS climbing by ~357 bytes a
call. It reads exactly like a per-call leak in the library.

It is not. `PMIx_Get_nb`'s description in the Standard is "See
`PMIx_Get` for a full description", and `PMIx_Get`'s says: *in the
absence of any directive, the returned `pmix_value_t` shall be an
allocated memory object, and the caller is responsible for releasing the
object when done.* That rule is inherited by the non-blocking form, so
the library hands the value over and is finished with it. The growth
that instrumentation shows is the **test's** leak, not the library's.

Two consequences worth keeping straight:

- Do not "fix" `gcbfn()` by releasing `cb->value`. That would free an
  object the application still owns, and for `PMIX_GET_POINTER_VALUES`
  it would free `pmix_globals.myidval` or a pointer into the datastore.
- A callback that drops the value is a leak *in that callback*. The two
  in-tree ones now release it, and are the examples people copy.

`PMIx_Get(3)` used to document the ownership rules under the heading
"Return of the value (blocking form)", saying nothing at all about the
non-blocking one; that omission is what makes this so easy to get wrong,
and it is corrected.

## Which rank a `PMIx_Get` actually asks about, and where job-level data lives

Read this before touching `pmix_client_get.c`. Everything here is one
fact wearing several hats, and the hats do not look related.

**Three rank values reach the datastore, and they select three different
searches.** `process_request()` maps a NULL `proc` to `PMIX_RANK_UNDEF`
(the legacy-PMI form: "this key is unique within my nspace, find it"),
the realm branches in `get_data()` set `PMIX_RANK_UNDEF` deliberately
("this request is required to ignore the procID"), and an application
asking for job-level data the documented way passes
`PMIX_RANK_WILDCARD`. `pmix_gds_hash_fetch()` answers them differently:

- `PMIX_RANK_WILDCARD` reads the job-level table — `trk->internal` under
  that rank, which is where a key handed to
  `PMIx_server_register_nspace` at the top level of its info array ends
  up.
- `PMIX_RANK_UNDEF` **searches the per-rank tables**, plus the job-info
  list `trk->jobinfo` — which is a *different* store, filled only by
  `PMIX_JOB_INFO_ARRAY` processing (`pmix_gds_hash_process_job_array()`).
- a valid rank reads that rank's tables.

**That is now the datastore's problem, not this file's**, and knowing
why matters more than the fix. `gds/hash` kept job-level data in two
places — the `internal` table under `PMIX_RANK_WILDCARD`, and a separate
`jobinfo` list for anything that arrived inside a `PMIX_JOB_INFO_ARRAY`
— and each of the two "job level" rank values saw only one of them.
`gds/shmem3` had the same field, never wrote it, and never consulted its
own table under `PMIX_RANK_WILDCARD` for a keyed request either. So
`PMIx_Get(NULL, key, …)` could not read job-level data from either
module. Both are fixed: there is one job-level store now, and an
`PMIX_RANK_UNDEF` search reaches it.

**`get_data()` briefly carried a retry at `PMIX_RANK_WILDCARD` for this
and it has been removed. Do not put it back.** It worked, and that was
the trouble: with the client compensating, both modules looked correct
from every test in the tree, which is how the defect survived in both of
them. `test/unit/get_api.c` now asks the question from a real client
with `PMIX_OPTIONAL` — so the request cannot leave the process and a
module that cannot answer fails immediately — and that is the level a
regression should be caught at.

**`process_values()` decides by counting, so an entry left behind by a
fetch that failed is a wrong answer.** It returns the single value when
`cb->key` is non-NULL and the list holds exactly one kval, and otherwise
builds a `PMIX_DATA_ARRAY` of everything on it. A gds fetch may append
and *then* fail — `pmix_gds_hash_fetch()` does, and the WILDCARD retry
above means `get_data()` now fetches into one caddy up to three times
before the same caddy goes on the pending list for `_getnb_cbfunc()` to
fetch into again. Every failed fetch therefore empties the list
(`DRAIN_KVS`), which is the rule the seventh sweep already wrote for
`try_local_fetch()`: **a short-circuit is never a partial one.** Nothing
leaks either way, since `cbdes()` destructs the list, so the symptom is
a data array where the caller asked for a scalar and valgrind says
nothing.

**A NULL key is legal on every path here, including the one that goes to
the server.** `_getnb_cbfunc()` used to demand exactly one kval back
from its post-reply fetch and answer `PMIX_ERR_INVALID_VAL` otherwise,
with a comment claiming a NULL key never reached it. It does:
`get_data()` has an explicit `NULL == cb->key` branch above the send and
`_pack_get()` simply omits the key, which the server reads as "all data
for this proc" (`keyprovided` in
[`pmix_server_get.c`](../server/pmix_server_get.c)). It now shapes the
answer with `process_values()`, the same function `get_data()` uses, so
the two paths cannot disagree about it again.

**A NULL-key get of another proc always goes to the server**, unless the
caller gave `PMIX_OPTIONAL`. The job data carries per-proc keys
(`pmix.grank`, `pmix.lrank`, `pmix.nodeid`, `pmix.hname`, …) for every
rank, so the local fetch always finds *something*, and this used to stop
there: the caller was told `PMIX_SUCCESS` and given only the host's part,
with nothing the peer had `PMIx_Put`. Finding data for a NULL key says
nothing about whether there is more, so `askserver` in `get_data()` sets
aside what the local fetches find. The server has the same trap, and
`have_posted()` in [`pmix_server_get.c`](../server/pmix_server_get.c) is
its half. The answer is then in two stores - the reply goes into our own,
the job data is in `myserver`'s - and `fetch_everything()` reads both.
Three things stay local: a get of our own data (we hold all of it), a
realm request, and a rank that names no proc. A reply of
`PMIX_ERR_NOT_FOUND` means the proc has nothing more to give, so what we
hold is the answer; any other error is returned.
`contrib/dockerswarm/run-gds-tests.sh` covers it across nodes with
`get_scope`, and `test/unit/get_api.c` the directives.

**Job-level data is stored against `myserver`'s module, not our own.**
`job_data()` in [`pmix_client.c`](pmix_client.c) hands the reply to
`PMIX_GDS_STORE_JOB_INFO(…, pmix_client_globals.myserver, …)`, while
`PMIX_GDS_ACCEPT_KVS_RESP` and `refcb()` store into
`pmix_globals.mypeer`. On a client whose server also uses `hash` the two
are the same tables — `pmix_gds_hash_get_tracker()` reads a
component-global list — which is why the distinction is invisible in
almost every test and why the hostname, nodeid and appnum lookups in
`get_data()` carry an explicit `PMIX_PEER_IS_CLIENT(mypeer) ? myserver :
mypeer` switch. The session-id lookup beside them did not, and a
`shmem3` client therefore failed to resolve another proc's session and
went on to ask with `sessionid` still `UINT32_MAX`. **If you add a
fourth lookup there, copy the switch.**

**A reply to the job data request can be a bare status.** The server sends
one when it has no job data to give. Unpacked as the namespace, a negative
status is a string of negative length, which comes out as a NULL pointer
and `PMIX_SUCCESS`, and `PMIX_CHECK_NSPACE` takes NULL to match anything.
Both `job_data()` callbacks (here and in `src/tool`) therefore test for
NULL before they compare, and `pmix_client_job_data_refused()` reads the
status, so that `PMIx_Init` fails with the server's reason. Covered by the
`refused` client in `test/unit/get_api.c`.

**The same switch is owed by every job-level lookup in this directory,
not just the ones in `get_data()`.** Two more asked `mypeer` alone:
`job_size()` in [`pmix_client_convert.c`](pmix_client_convert.c), which
walks a group's member namespaces to find which one holds a given group
rank, and `invite_job_size()` in
[`pmix_client_group.c`](pmix_client_group.c), which does the same for a
wildcard invitee. Measured on a `shmem3` client, both got
`PMIX_ERR_NOT_FOUND` for their *own* job's `PMIX_JOB_SIZE` through
`mypeer` and `PMIX_SUCCESS` through `myserver` — so every invitation
naming a wildcard invitee failed there and nowhere else. Both now ask
`myserver` and fall back to `mypeer` when the two modules differ, which
is the shape `PMIx_Connect_nb` already uses for its job-info fetch.

### Refuted here, so you need not re-derive it

- **`PMIx_Get` does not default `*val` before its early parameter
  checks**, which reads as a violation of this directory's "define every
  OUT parameter before the first thing that can fail" rule. It cannot:
  under `PMIX_GET_STATIC_VALUES` the argument is IN/OUT — `*val` is the
  caller's own storage on the way in, and `process_request()`
  dereferences it to find that storage — so nothing may be written
  through it until the info array has been parsed. The `PMIX_ERR_INIT`,
  `PMIX_ERR_NOT_AVAILABLE` and key-length returns therefore leave `*val`
  alone deliberately.
- **The `PMIX_OPTIONAL` that `get_data()` appends to a realm-redirected
  info array rides up the wire**, since that array is what `_pack_get()`
  sends. It is inert: nothing in `src/mca/gds` or `src/server` reads
  `PMIX_OPTIONAL` at all — the server's directive scan honors
  `PMIX_IMMEDIATE` for "do not ask anyone else". So this does not
  quietly confine a realm request to the server's own store.
- **The session branch of `get_data()` does not reset the rank to
  `PMIX_RANK_UNDEF` where its node and app siblings do.** That is not
  drift: `pmix_gds_hash_fetch()` answers a session-info request and
  returns *before* it looks at the rank, while the node and app arms sit
  under `!PMIX_RANK_IS_VALID(proc->rank)` and are unreachable without the
  reset.
- **`cb->proc` is left pointing at `_getnb_cbfunc()`'s stack `rproc`**
  after the caddy is delivered. Nothing reads it afterwards and
  `cbdes()` does not touch `proc`; the snapshot exists because the caddy
  the reply was addressed to is itself on the pending list and its `lg`
  is released partway through the delivery loop.
- **`_getnb_cbfunc()` fetches at `PMIX_SCOPE_UNDEF`, discarding the
  caller's `PMIX_DATA_SCOPE`**, which reads as a dropped directive. It is
  deliberate and must stay. The fetch it is about to make is over data
  the *server* just sent, stored under whichever scope the payload named,
  and the caller's scope describes where *they* expected to find it — so
  honoring it here would turn a reply that did arrive into
  `PMIX_ERR_NOT_FOUND` whenever the two disagree. The local paths
  (`get_data()`, `try_local_fetch()`) do honor it, because there the
  scope selects which of this process's own tables to search.
- **The `PMIX_RANK_WILDCARD` retry in `_getnb_cbfunc()` is a
  cross-version fallback, not compensation for our own datastore. Do not
  remove it.** It reads like the twin of the retry deliberately removed
  from `get_data()`, and that reading is wrong in the one way that
  matters. `get_data()`'s retry ran against *this process's* store, where
  answering `PMIX_RANK_UNDEF` is the module's job and a client working
  around a module that will not is a client that cannot tell you the
  module is broken. This one runs against what a **server** just sent us,
  and the commit that added it (`7ba403b52`, 2024) says why: "the server
  may have returned the data under that rank *depending upon version*".
  Which rank the payload is filed under is the peer's decision and it
  varies by release — the same class as the rewrite in `get_data()`
  forty lines above, which sends a NULL-key request for another
  namespace at `WILDCARD` while recording `UNDEF`, and so *creates* the
  mismatch this retry absorbs. `try_fetch()` in
  [`pmix_client_resolve.c`](pmix_client_resolve.c) is the third instance.

  **It has never been observed to fire, and that is not evidence against
  it.** Instrumented on both of its sites, it was not entered once
  across: the whole `contrib/dockerswarm` client suite; two purpose-built
  multi-node probes (a keyed `UNDEF` get of a peer's key, and a NULL key
  naming another namespace); and a **v3.2.5 server driving a master
  client** through five `UNDEF`-rank get shapes. v3.2 is the
  interoperability floor, so that last one is the oldest server that has
  to work.

  What those runs establish is *why* it is so hard to reach, which is the
  useful part. The branch needs two things at once: the server answered
  **successfully**, and the reply is being matched at `PMIX_RANK_UNDEF`.
  A keyed `UNDEF` get of a peer's key satisfies the second and never the
  first — a v3.2 server leaves it parked until `PMIX_ERR_TIMEOUT`, and
  PRRTE answers `PMIX_ERR_NOT_FOUND`, because neither will direct-modex
  an undefined rank; `_getnb_cbfunc()` then takes its error branch before
  any fetch happens. The shapes that *do* come back successfully — a NULL
  key naming another namespace, a job-level key at `UNDEF` — are answered
  by the primary fetch. So the retry is unreachable in every
  configuration that can be built here, and the case its author names is
  one no available server produces.

  Keep it anyway. The cost of carrying it is one extra failed lookup on a
  path that has already missed; the cost of being wrong about it is a
  silently stranded job on a mixed-version system, which is the failure
  this project spends the most to avoid. If you want to retire it, the
  thing to produce is a server that answers a `PMIX_RANK_UNDEF` request
  with data filed under `PMIX_RANK_WILDCARD` — not another run in which
  it stays quiet.

  **Two method notes, both of which cost a full cycle here.** The swarm
  runner prints verdicts, not client output, so the first "zero hits"
  came from logs that could not have carried one — `strings` the
  installed library for your marker and prove a client's stderr reaches
  you (`prterun … /bin/sh -c 'echo x >&2'`) before believing a silent
  instrument. And a hand-compiled probe binds to whatever
  `DYLD_LIBRARY_PATH` the harness hands it, which under an old
  `pmix_test` is that build's library, not yours: the in-tree clients work
  because libtool's wrapper script *prepends* their own `.libs`. Copy
  that, or you will measure the wrong library — and a probe whose every
  rank publishes the same key measures nothing at all, since the caller's
  own `PMIx_Put` answers it locally and the request never leaves the
  process.

- **`PMIX_GET_POINTER_VALUES` is honored only by the three shortcuts
  `process_request()` answers outright** (`PMIX_PROCID`, `PMIX_RANK`,
  and — inconsistently — not `PMIX_VERSION_NUMERIC`). Every other path
  hands back an allocated copy the caller must release. That is a real
  gap against what the attribute says, but closing it is a change to the
  ownership rules `PMIx_Get(3)` documents rather than a fix; recorded in
  `docs/todo.rst`.

## `pending_requests` is two tables, and both must ask it the same question

`pmix_client_globals.pending_requests` does two jobs. `get_data()`
consults it before it sends, so that several gets for one proc cost one
round trip; `_getnb_cbfunc()` walks it when a reply arrives, to deliver
that reply to every request waiting on it. **A request that the first
question accepts and the second rejects is lost** — nothing else drains
this list, so a blocking `PMIx_Get` waits on a lock nothing will wake and
a `PMIx_Get_nb` is never called back at all (its caddy is released,
silently, by the `PMIX_LIST_DESTRUCT` in `PMIx_Finalize`).

The two used different predicates. Coalescing matched with
`PMIX_CHECK_NAMES`, which reports a match whenever *either* rank is
`PMIX_RANK_WILDCARD`; delivery compared ranks exactly. So a get for a
specific rank issued while a get at `PMIX_RANK_WILDCARD` for the same
namespace was outstanding was folded onto that request, never sent, and
then never matched by its reply. Both directions do it, and it needs no
threads: two `PMIx_Get_nb` calls back to back are enough, and a get of a
job-level key the local store does not hold is exactly the kind of
request that reaches the server at `WILDCARD`.

Both call sites now go through `same_target()`, which is exact.
**Exact is the right answer, not merely the consistent one.** A reply
carries the data for the rank that was asked about, and job-level data —
what a `WILDCARD` request returns — is not any particular proc's data, so
answering a ranked request out of it would report "not found" for a
proc the server was never asked about.

Two details to preserve if you touch either site. The coalescing scan
compares what each request **recorded about itself** (`cb->pname`), not
the rank it is about to send: `get_data()` rewrites the outgoing rank to
`WILDCARD` for a NULL key in another namespace, while `cb->pname` keeps
the original — and `cb->pname` is what the reply
is matched against. And `same_target()` uses `PMIX_CHECK_NSPACE` for the
namespace half, which is empty-tolerant; that is safe here only because
`process_request()` fills `lg->p.nspace` on every path, so neither side
can carry an empty one.

Regression: `check_coalescing()` in
[`test/unit/get_api.c`](../../test/unit/get_api.c). Both of its requests
carry `PMIX_IMMEDIATE`, which is what makes the case bounded — without it
the server *parks* a request it cannot satisfy and neither call
completes, fixed or not, so the test would wedge instead of failing.

### A request rides on another only if that reply is its answer

The same target is necessary and not sufficient. A request used to ride on
*any* outstanding request for its proc, whatever key it named and whatever
directives either carried, and every rider was answered with the reply to
the one that was sent. A successful reply carries all of the proc's data,
so a rider asking for a different key usually found it there, which is why
this went unnoticed. An error reply was handed to every rider without its
own key ever being looked up. The server parks a get for a key a local
peer has not put, and fails it when the wait runs out (2 seconds unless
the caller gave a `PMIX_TIMEOUT`), so one get for a key the peer never
published failed every concurrent get for that peer, including gets for
keys it had committed long before. That is
[openpmix#4356](https://github.com/openpmix/openpmix/issues/4356): a
node-local peer's `PMIX_GLOBAL` key read back as `PMIX_ERR_TIMEOUT` after
two seconds, with no fence involved. Directives are the same defect from
the other side: a `PMIX_IMMEDIATE` get riding on a blocking one inherited
the blocking one's wait.

`rides_on()` is now the question both sites ask: same target, same key
(or both NULL), and **no directives on either**. A request with
directives always sends its own. The cost is a round trip whenever two
gets for one proc are in flight together, which is the price of each
being answered for what it asked. The delivery walk answers the request
the reply was addressed to, plus the requests that pass `rides_on()`
against it, and nothing else. Every other request for that proc was sent
on its own and has its own reply coming; answering it here would leave
that reply to arrive for a released caddy. The walk snapshots the sent
request's key and directive state before it starts, because that request
is itself on the list and is released partway through.

Regression: `test/unit/run_getconcurrent.pl`, which drives
`examples/get_concurrent` under `simptest` with three procs: one plain
case and one `PMIX_IMMEDIATE` case, each against a peer with a get for an
unpublished key already in flight. Both fail against the old rule.

## A lost connection is not a missing key

`_getnb_cbfunc()` seeds its status with `PMIX_ERR_NOT_FOUND` — the answer
for a reply that arrives and carries nothing — and the empty-buffer arm
that means "the connection died, this recv is being completed
synthetically" used to fall into the delivery loop with that seed still
standing. Every waiter on the proc was then told the key does not exist.

Those are different facts and callers act on them differently: a missing
key invites another key or a retry, while a dead server means nothing
this process asks will ever be answered. `refcb()`, the other recv
callback in this file, already reported `PMIX_ERR_LOST_CONNECTION`; the
get path now does too. The same distinction is why `job_data()` in
[`pmix_client.c`](pmix_client.c) reports a lost connection rather than a
generic failure — see "Two return codes from `PMIx_Init`" above.

No coverage: reaching it needs a server that dies with a request
outstanding, which `make check` has no way to arrange from inside the one
process that is both halves.

## A pre-v4.0 server's timeout is its "not found"

The reverse case: a status the server sends that does not mean what it
says. A v3.2 server answers a get for a same-node proc's key only from
what that proc committed, and when the key is not there it parks the
request and fails it with `PMIX_ERR_TIMEOUT` when its wait runs out
(2 seconds unless the caller gave a `PMIX_TIMEOUT`). It has no other
answer, because it cannot tell a key the proc never put from one the proc
put at `PMIX_REMOTE` scope - which a same-node reader may never see. v4.0
and later report the second at once (`PMIX_ERR_EXISTS_OUTSIDE_SCOPE`, sent
to the client as `PMIX_ERR_NOT_FOUND`). v3.2 clients never saw the timeout
either: their `_getnb_cbfunc()` ignored the server's status and answered
from a fresh lookup of their own store, which said "not found".

This client passes the server's status through, so against a v3.2 server
every get of a same-node peer's remote-scope key returned
`PMIX_ERR_TIMEOUT` - the `run-xversion` `--job-fence` steps' 20-odd errors
per run. `earlier_server_local_wait()` now turns that timeout into
`PMIX_ERR_NOT_FOUND` when, and only when, the server is earlier than v4.0,
the get named a key and a valid rank, carried no `PMIX_TIMEOUT` of its own
(then a timeout is what the caller asked for), and the target's
`PMIX_HOSTNAME` puts it on this node - the same locality test the
datastore uses (`pmix_gds_base_host_locality()`). A target on another
node goes to the host, and whatever the host answers, a timeout included,
passes through. The 2-second wait itself cannot be avoided: only the
server can end it.

Coverage: the `run-xversion` v3.2 job's two `--job-fence` steps, which
fail without it now that `test/test_fence.c` exits non-zero on any get
failure other than the "not found" it expects.

## Building the augmented info array a realm request sends

The `PMIX_NODE_INFO` / `PMIX_APP_INFO` / `PMIX_SESSION_INFO` branches of
`get_data()` all have to add a directive or two to what the caller
supplied, and the caller's `info[]` is never ours to edit — so each
copies it into a fresh array and sets `cb->infocopy` so the caddy
destructor frees the copy rather than the caller's. Six blocks did that,
identically, and all six discarded the copy's status.

`PMIX_INFO_XFER` discards it *by definition*, and the transfer sets each
destination's type before it can fail, so a directive that would not copy
does not leave an empty slot the server can skip: it leaves one naming a
type with nothing behind it, and this array is what `_pack_get()` puts on
the wire. The six blocks are now one call to `copy_directives()`, which
uses the function form and reports. Same defect and same fix as the
`PMIX_INFO_XFER` in the twelfth sweep's apps copy — **treat any
`PMIX_INFO_XFER` in this directory as an unchecked call until you have
looked**.

## The PTL never hands a recv handler a NULL buffer

Four handlers in this directory test for one — `wait_cbfunc()` and
`disconnect_cbfunc()` in [`pmix_client_connect.c`](pmix_client_connect.c),
and both in [`pmix_client_pub.c`](pmix_client_pub.c) — and the others do
not, which reads as a missing guard in the others. It is not. Both places
that invoke a posted recv's callback in
[`src/mca/ptl/base/ptl_base_sendrecv.c`](../mca/ptl/base/ptl_base_sendrecv.c)
pass the address of a stack `pmix_buffer_t`: the normal delivery path
loads the message into it, and the lost-connection sweep constructs an
empty one (setting `buf.type` so an unpack against it fails cleanly
rather than tripping over an undefined buffer type). **The zero-byte
buffer is the lost-connection signal, and `PMIX_BUFFER_IS_EMPTY` is what
tests for it.** The NULL checks are belt-and-braces; do not add more of
them, and do not read their absence as a defect.

## `PMIx_Connect`'s optional trailing blobs, refuted

Three things about [`pmix_client_connect.c`](pmix_client_connect.c) read
as defects and are not. They are recorded because each costs a careful
reader an hour.

- **The two OPTIONAL trailing blobs of a connect message are not
  positional.** `PMIx_Connect_nb` appends the caller's endpoint data and
  then its namespace's job-level data, and either may be absent — the
  endpoint blob when nothing was `PMIx_Put`, the job blob unless we are
  the lowest participating rank of our namespace. That reads like a
  framing bug, since the server does two trailing unpacks in order. It is
  not: `pmix_server_connect()` appends whatever it unpacks to `trk->info`
  as an ordinary `pmix_info_t`, and everything downstream selects on the
  key (`PMIX_PROC_INFO_ARRAY` vs `PMIX_JOB_INFO_ARRAY`), never on
  position. A job blob arriving where the proc blob would have been is
  therefore read correctly.
- **The reply's per-namespace byte object is not leaked.**
  `PMIX_LOAD_BUFFER` takes ownership of the pointer and NULLs the source
  — `PMIX_LOAD_BUFFER_NON_DESTRUCT` is the variant that does not — so
  the `PMIX_DESTRUCT(&bkt)` at the bottom of the loop frees it.
- **The reply's job data is stored against `mypeer`, not `myserver`.**
  That is the opposite of the rule stated above for job-level *lookups*,
  and it is still correct, for one reason: the reader has a fallback.
  `try_local_fetch()` in [`pmix_client_get.c`](pmix_client_get.c) asks
  `myserver` first and then `mypeer` whenever the two modules differ, so
  data put in either is found. The lookups that broke were the ones with
  no fallback at all.

One more, about a macro this directory otherwise gets wrong: the
multi-namespace test in `PMIx_Connect_nb` compares two *participants*
with `PMIX_CHECK_NSPACE`, so an empty entry would read as "same job as
`rgs[0]`" and suppress the job-level exchange. That is left alone
deliberately. Unlike the group expansion in
[`pmix_client_convert.c`](pmix_client_convert.c), where an empty
namespace is the documented shorthand a caller is entitled to use, a
participant array carrying one is malformed input that the server
rejects when it fails to find the namespace.

## Coding conventions specific to this directory

- **Mark the exceptional branch.** Error checks, parameter validation,
  allocation failures and the "should never happen" guards are wrapped
  in `PMIX_UNLIKELY()` (from
  [`src/include/pmix_prefetch.h`](../include/pmix_prefetch.h), which
  every file here includes explicitly). This is the idiom the rest of
  the tree uses; match it when you add a check. `PMIX_UNLIKELY` is for
  branches that really are rare — do **not** put it on ordinary control
  flow such as `NULL == proc` in `process_request()` (a documented,
  common way to call `PMIx_Get`) or `NULL == tp` in
  `PMIx_Compute_distances_nb` (the usual case, meaning "use mine").

  The directory was swept for gaps in this (480 sites now). What is
  deliberately left **unmarked** is worth knowing, because it is not
  oversight:

  - **Success branches.** Marking the error side `PMIX_UNLIKELY` already
    tells the compiler everything; adding `PMIX_LIKELY` to the inverse
    test is redundant. `if (PMIX_SUCCESS == rc)` stays bare.
  - **Expected-outcome dispatch.** `resolve_peers()`/`try_fetch()` branch
    on `PMIX_ERR_INVALID_NAMESPACE`, `PMIX_ERR_NOT_FOUND` and
    `PMIX_ERR_DATA_VALUE_NOT_FOUND` as *answers*, not failures — "that
    namespace is unknown", "the node is not in it", "the host did not
    supply it". Same for a lookup that misses, `get_data()`'s
    retry-as-wildcard fallback, and `PMIX_ERR_EXISTS_OUTSIDE_SCOPE`. A
    `PMIX_ERR_` prefix does not make a branch rare.

- **`PMIX_LIKELY` has no place in this directory, and that is on
  purpose.** It is used five times in the whole tree, all in genuinely
  hot code (`pmix_hotel.h`, the `ptl` byte-count loop) where the marked
  branch is the taken one and there is no error branch to mark instead.
  Nothing in `src/client` is on a per-byte or per-message-fragment path,
  and essentially every conditional worth hinting here is "did this
  fail?", which `PMIX_UNLIKELY` already covers. Adding `PMIX_LIKELY`
  alongside it would be noise that implies a hot path where there is
  none.

- **Wrap only the rare sub-expression.** `PMIX_UNLIKELY` expands to
  `__builtin_expect(!!(expr), 0)`, which *returns* its argument, so
  `PMIX_UNLIKELY(A) && B` is exactly `A && B` with a hint on `A` alone.
  Prefer that to hinting the whole test when only one half is rare — as
  in `if (PMIX_UNLIKELY(PMIX_SUCCESS != rc) && NULL != msg)`, where the
  failure is rare but the "did we allocate a message?" half is not.

## Building

`src/client` compiles straight into `libpmix` via `Makefile.include`
(which appends to the top-level `sources`/`headers` lists — there is no
`Makefile.am` here). Nothing is conditionally compiled, so a change takes
effect with a plain top-level `make` from an already-configured tree — see
the top-level guide's "Test-building your changes." You do **not** need
`autogen.pl`/`configure` unless you add or remove a source file (adding
one to `Makefile.include` then needs a `make`, which regenerates the
top-level `Makefile`). After a build, smoke-test with `make check` in
`test/` and `./simptest` in `test/simple/`, then see
[Testing](#testing) above for the two tiers that actually cover this
directory.

## When modifying code here

- **Match the surrounding pattern exactly.** Pick the nearest sibling
  function that already does what you need (a blocking wrapper, a recv
  callback, a role-branched `_nb`) and mirror its caddy allocation,
  ownership flags, error-path cleanup, and release/wakeup discipline. The
  files are internally consistent; divergence is usually a bug.
- **Walk every early-return path.** For each `return`/`goto` in a `_nb`
  function or recv callback, confirm the caddy and any packed buffer are
  released exactly once and that the correct completion (callback for
  non-blocking, wakeup for blocking) happens on that path — including the
  `PMIX_PTL_SEND_RECV`-failed path.
- **Prefer a new attribute to a new API**, and if you must add an API,
  give it the `pmix_info_t info[], size_t ninfo` pair (top-level "Role of
  Attributes"). Deprecate, never alter, an existing signature.
- **Keep it warning-free and portable** under `--enable-devel-check`; use
  the `__pmix_attribute_*__` / `PMIX_HIDE_UNUSED_PARAMS` wrappers rather
  than bare GCC attributes.
