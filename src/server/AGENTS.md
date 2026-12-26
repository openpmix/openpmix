# AGENTS.md: The PMIx Server Subsystem

This document orients AI agents and human contributors working in
`src/server`, the RM-facing (server-role) heart of `libpmix`. It assumes
you have already read the top-level [`AGENTS.md`](../../AGENTS.md) — the
golden rules (prefix conventions, `pmix_config.h`-first include order,
constant-on-the-left comparisons, brace-everything, `#define` logical
macros to `0`/`1`, warning-free under `--enable-devel-check`), the
**thread-safety / progress-thread model and the caddy pattern**, the
backward-compatibility and wire-format rules, the "never call a
thread-shifting `PMIx_*()` from inside the library" rule, and the
copyright-header requirement all apply here and are not repeated. This
file covers what is specific to `src/server`: the switchyard dispatch
and its reply-ownership contract, the caddy zoo, the collective-tracker
machinery, the direct-modex and group engines, and the invariants that
are easy to break.

Like `src/client` and `src/event`, **`src/server` is not an MCA
framework.** There is no component structure — twenty `.c` files and
one header (`pmix_server_ops.h`) compiled straight into `libpmix` via
[`Makefile.include`](Makefile.include). But this code *drives* the MCA
frameworks heavily: nearly every command handler up-calls a `pmix_gds`,
`pmix_bfrops`, `pmix_ptl`, `pmix_pnet`, `pmix_psec`, or `pmix_preg`
module through the `PMIX_GDS_*` / `PMIX_BFROPS_*` / `PMIX_PTL_*` macros.

`src/server` is **role-aware but not role-shared** the way `src/event`
is: these functions run in a process that has taken the *server* role
(a resource manager, launcher daemon such as PRRTE, or a tool acting as
a server). A PMIx server almost always **also acts as a client** of
itself — hence the `#include "src/client/pmix_client_ops.h"` at the top
of `pmix_server.c` and the frequent `pmix_globals.mypeer` GDS fetches.

## What this directory is

A PMIx server sits between local client processes (and connected tools)
on one side and the **host environment** (the RM/launcher that
instantiated the server via `PMIx_server_init` and supplied a
`pmix_server_module_t`) on the other. Its job: accept wire commands from
clients/tools, satisfy them locally where it can, up-call the host
module where it cannot, and queue replies back. The file map:

| File | Owns |
|------|------|
| `pmix_server.c` | `PMIx_server_init` / `PMIx_server_finalize` and the machinery they stand up: the `pmix_server_globals` definition, `pmix_server_initialize()` and its counterpart `server_teardown()`, the singleton and parent-died plumbing, the server's own event handler, and `PMIx_server_setup_fork` (which passes the modes negotiated at init down to a child). Also `pmix_server_lock_opcbfunc`, the completion callback every blocking public API substitutes when its caller passes no callback. The MCA parameters that fill `pmix_server_globals` are **not** registered here — they live with every other one in [`src/runtime/pmix_params.c`](../runtime/pmix_params.c). |
| `pmix_server_switchyard.c` | **The switchyard** (`server_switchyard`), `pmix_server_message_handler`, and the generic status-only replies that a dozen arms hand out by name — `op_cbfunc`, `op_cbfunc2`, `resop_cbfunc` and their `_`-prefixed handlers. These stay `static` because the switchyard is in the same file. The canonical reference for the reply-ownership contract below. |
| `pmix_server_op_replies.c` | The host callbacks that complete a specific client operation and carry that operation's own payload: fence modex, direct-modex get, connect, disconnect, spawn, lookup, event registration, IOF register and deregister. |
| `pmix_server_info_replies.c` | The host callbacks that hand host-supplied results back — alloc, query, session control, job control, monitor, credential get and validate, fabric, device distances, resolve peers and node. All eleven share one shape, so diff a new one against its neighbor here. |
| `pmix_server_registration.c` | `PMIx_server_register_nspace` / `deregister_nspace`, `PMIx_server_register_session` / `deregister_session`, and `register_client` / `deregister_client`, plus the peer-departure bookkeeping that mirrors them (`remove_client`, `pmix_server_peer_finalized`, `pmix_server_purge_events`) and `pmix_server_execute_collective`, which fires a collective the registration just unblocked. The canonical both-paths (blocking and non-blocking) example. |
| `pmix_server_setup.c` | Everything that prepares a job before its processes run: `PMIx_server_register_resources` / `deregister_resources`, `PMIx_server_setup_application`, `PMIx_server_setup_local_support`, and the helper APIs a host uses to build that information (`PMIx_generate_regex`/`_ppn`, `PMIx_parse_regex2`, `PMIx_server_generate_locality_string`/`_cpuset_string`/`_cpuset`). |
| `pmix_server_dmodex.c` | The data calls the host makes down into us: `PMIx_server_dmodex_request` (modex data for one of our local clients) and `PMIx_Store_internal`. |
| `pmix_server_iof.c` | Standard-I/O forwarding: `pmix_server_iof_handler` (the PTL receive callback for output arriving from our host or another server), `PMIx_server_IOF_deliver`, `PMIx_server_IOF_flow_control`, and the client-driven commands `pmix_server_iofreg` / `iofdereg` / `iofstdin` plus `pmix_server_process_iof`. |
| `pmix_server_inventory.c` | `PMIx_server_collect_inventory` / `PMIx_server_deliver_inventory`. |
| `pmix_server_pset.c` | `PMIx_server_define_process_set` / `PMIx_server_delete_process_set`. |
| `pmix_server_ops.c` | The classic client commands dispatched by the switchyard: abort, publish/lookup/unpublish, spawn (including the fork/exec fall-through and `pmix_server_spawn_parser`). Also defines `pmix_host_server`, the host module the RM handed us at init. |
| `pmix_server_events.c` | The event family: `register_events` / `deregister_events`, the registration store and the bookkeeping that decides when our host must start or stop forwarding a code (`pmix_server_activate_events`, `pmix_server_deactivate_events`, `pmix_server_prune_reginfo`), the cached-event replay for a late registrant, and `pmix_server_event_recvd_from_client`. |
| `pmix_server_control.c` | The directive and service commands: query, log, allocate, job control, monitor, credential get and validate, session control, resource blocks, and the job-data cache refresh. |
| `pmix_server_fabric.c` | `fabric_register` / `fabric_update` and the device-distance computation. |
| `pmix_server_classes.c` | The `PMIX_CLASS_INSTANCE` con/destructors for every type declared in `pmix_server_ops.h` or `pmix_globals.h`, so the ownership rules a destructor encodes can be read in one place. A type private to a single file keeps its class beside it — `grp_block_t`/`grp_trk_t`/`grp_shifter_t` in `pmix_server_group.c`, `rank_blob_t` in `pmix_server_fence.c`, `pmix_dmdx_reply_caddy_t` in `pmix_server_get.c`, `pmix_srvr_epi_caddy_t` in `pmix_server_control.c`. |
| `pmix_server_fence.c` | The fence collective (barrier + modex data exchange) **and the shared collective-tracker engine** — `pmix_server_get_tracker`, `pmix_server_new_tracker`, `pmix_server_collect_data`, `pmix_server_commit`, plus the two predicates every family consults: `pmix_server_trk_complete` and `pmix_server_set_collective_status`, and the family's lost-connection accounting `pmix_server_trk_peer_lost` (the group family's counterpart lives in `pmix_server_group.c`). Also `PMIx_server_collect_job_info`, the public API a host uses to pull packed job-level info for a set of procs. |
| `pmix_server_connect.c` | The connect / disconnect collectives (built on the same tracker engine). |
| `pmix_server_group.c` | The group collectives (construct/destruct/leave/invite) — a **two-level** block/tracker engine distinct from the fence tracker, plus the peer-lost / member-left fault paths. |
| `pmix_server_grpmbr.c` | The membership of the groups this server's clients belong to (v7.0 on), and what it is used for: expanding a group named by its ID - in fence, connect, disconnect, group construct/destruct and get - and the participant check those collectives make. |
| `pmix_server_get.c` | Server-side `PMIx_Get` and direct modex (dmodex): the local-satisfy-vs-remote-fetch decision tree, the `local_reqs` / `remote_pnd` deferred-request lists, and the registration-completion re-entry points. |
| `pmix_server_resolve.c` | `resolve_peers` / `resolve_node` — prefer-the-host, else answer from local GDS on a thread-shifted local handler. |

The state all of this operates on is `pmix_server_globals` (defined at
the top of `pmix_server.c`, declared in `pmix_server_ops.h`): the
`clients` pointer-array, the `nspaces` list, the `collectives` and
`grp_collectives` lists, the `remote_pnd` / `local_reqs` dmodex lists,
`events` (client event registrations), `iof` / `iof_residuals`, `psets`,
`gdata`, and a bank of per-subsystem verbosity channels.

## The switchyard and the reply-ownership contract

This is the single most important thing to understand before touching
anything here. Inbound messages land in `pmix_server_message_handler`
(a registered PTL receive callback,
`pmix_server_switchyard.c:727`), which calls `server_switchyard`
(`pmix_server_switchyard.c:258`). The switchyard unpacks the
`pmix_cmd_t` and dispatches on it.

The receive callback it is registered under is a **wildcard** one, so it
sees every message that no more specific recv claimed — including
messages that are not commands at all. `pmix_server_message_handler`
therefore drops `PMIX_PTL_TAG_HEARTBEAT` before dispatching; see "An
unmatched message" in [`../mca/ptl/AGENTS.md`](../mca/ptl/AGENTS.md) for
why a beat can arrive with no recv of its own, and why letting it reach
`server_switchyard` sent a bogus error reply to a client that was not
listening for one.

**The return value of every command handler encodes who owns the reply
and the caddy:**

- **Return `PMIX_SUCCESS`** ⇒ "I have taken ownership. I will (via my
  async callback) queue the client's reply and release the caddy."
  The switchyard/message-handler does nothing further.
- **Return an error status** ⇒ "I did not take ownership." The switchyard
  releases the server caddy (`PMIX_RELEASE(cd)`), and
  `pmix_server_message_handler` synthesizes a reply carrying that status
  so the client's blocked call is answered.
- **Return `PMIX_OPERATION_SUCCEEDED`** ⇒ same as the error case for
  ownership (switchyard releases the caddy), but the message handler
  maps it to `PMIX_SUCCESS` in the synthesized reply. It means "done
  atomically, nothing async pending."

Most cases follow the identical shape:

```c
if (PMIX_SOMETHING_CMD == cmd) {
    PMIX_GDS_CADDY(cd, peer, tag);          // alloc pmix_server_caddy_t, RETAIN peer
    if (PMIX_SUCCESS != (rc = pmix_server_something(peer, buf, some_cbfunc, cd))) {
        PMIX_RELEASE(cd);                    // handler declined -> we free the caddy
    }
    return rc;
}
```

`PMIX_GDS_CADDY` (`pmix_server_ops.h`) allocates a
`pmix_server_caddy_t`, stashes the reply `tag` in `cd->hdr.tag`, and
**RETAINs the peer** so the peer object survives until the reply is
sent. It used to write through the result of `PMIX_NEW` without checking
it, so a single failed allocation killed the server and every client it
was hosting; it now leaves `cd` NULL and takes no reference, and every
dispatch arm tests `cd` and answers the requester `PMIX_ERR_NOMEM`. That
is 32 near-identical three-line checks, and they are the point: failing
one command is what a server does under memory pressure, and taking the
node's whole job down is not. The caddy's destructor (`cddes`, `pmix_server_classes.c:125`) releases
that peer retain plus `trk`, `info`, `query`, and `key`. So: **every
error path in a handler that returns non-SUCCESS must NOT release the
server caddy itself** (the switchyard does it); **every success path must
guarantee the caddy is released exactly once by the terminating async
callback.** Getting this wrong is the dominant bug class in this
directory (leaks when a success path forgets to release, double-frees
when an error path releases a caddy the switchyard will also release).

Three things about the switchyard read as defects and are not. Check them
against this list before "fixing" one:

- **`PMIX_SERVER_QUEUE_REPLY` has two failure modes, and only one of them
  means nobody is waiting.** `peer->finalized`, or `peer->closed` (its
  connection was open and has closed), is answered with
  `PMIX_ERR_UNREACH`, and there really is no client left to strand — the
  synthesized reply the message handler would send instead could not be
  queued either, so releasing the buffer and returning `PMIX_SUCCESS` is
  right. A failed allocation of the `pmix_ptl_send_t` is **not** that: the
  client is still there, still blocked. The macro used to dereference
  that NULL, which is why the one-failure-mode reading held; it now
  answers `PMIX_ERR_NOMEM`, and an arm that swallows it leaves a client
  waiting forever. `PMIX_REQ_CMD` and `PMIX_COMMIT_CMD` did, and now
  return the status so the message handler builds the error reply. The
  terminal `_*cbfunc` reply handlers in the two reply files have nothing
  to escalate to and still just release the buffer.
- **`PMIX_DEREGEVENTS_CMD` answers nothing, deliberately.** It is the one
  arm that returns `PMIX_SUCCESS` without queuing a reply and without an
  async owner to queue one later. The client sends that command through
  `PMIX_PTL_SEND_RECV` with a **NULL** callback
  (`pmix_internal_dereg_event_hdlr` in
  `src/event/pmix_event_registration.c`), so nothing is waiting on a tag.
- **Four wire commands have no dispatch arm, and none is ever sent.**
  `PMIX_GROUP_JOIN_CMD`, `PMIX_GROUP_INVITE_CMD`, `PMIX_GROUP_LEAVE_CMD`
  and `PMIX_REQ_SYSINFO_CMD` are known only to `pmix_command_string()`;
  nothing in the tree packs one. `PMIx_Group_leave` reaches the server as
  a `PMIX_GROUP_DESTRUCT_CMD` carrying a leave directive. A command with
  no arm falls out of the chain as `PMIX_ERR_NOT_SUPPORTED`, which is the
  right answer to give a peer that sends one. Do not add empty arms for
  them; do keep the codes, which are wire values and can never be reused.

**The outer host callbacks own the caddy on *every* arm that does not
thread-shift.** `op_cbfunc`, `op_cbfunc2` and `resop_cbfunc` each have
two: the `progress_thread_stopped` early-out and the failure to allocate
the `pmix_shift_caddy_t`. All three released the caddy on the first and
dropped it on the second, stranding the `PMIX_RETAIN` it holds on the
requesting peer — and with it the peer and everything hanging off it —
for the life of the server.

**And `resop_cbfunc` is not shaped like the other two.** `op_cbfunc`'s
`cbdata` really is the switchyard's `pmix_server_caddy_t`: the handlers
that name it (`pmix_server_abort`, `_publish`, `_unpublish`, `_log`,
`_iofstdin`) park it on `cd->cbdata` of a caddy of their own and drive
`cd->opcbfunc(status, cd->cbdata)` at the end. `pmix_server_resblk`
instead hands its **own `pmix_setup_caddy_t`** to the host as the
up-call's `cbdata`, with the server caddy nested inside it. So that
callback owns three things — the server caddy, the caddy's `nspace`
string, and the setup caddy — and neither destructor reaches the other
two. It was declared as taking the wrong type, and both of its early
returns released only the outermost object. When you add a callback
here, read the *producing* handler to see which caddy it actually passes.

### The host-callback → reply pattern

For any command the local server cannot answer itself, the handler
up-calls the host module with `PMIX_HOST_UPCALL`, giving it an internal
completion callback and the caddy as `cbdata`. The host is not handed
either: it gets the number of a record that holds them, and one of the
`pmix_host_answer_<kind>` functions. Its answer takes the record, and an
answer that finds none only gives back the data that came with it. So a
host may answer late (after `PMIx_server_finalize`, or after a new init),
twice, or after it returned an error, and no caddy is touched.
`pmix_host_requests_close()` drops the records at finalize and waits for
the answers in delivery on other threads. A caddy whose request the host
never answered is not freed. Do not call a member of `pmix_host_server`
that takes a callback in any other way (the two `log` calls, which return
nothing, make the record themselves; the client-connection up-calls in
`src/mca/ptl/base` and `pmix_server_connect.c` keep records of their own).
Covered by `test/unit/host_answers`. The completion callback (e.g.
`op_cbfunc`, `pmix_server_query_cbfunc`, `pmix_server_alloc_cbfunc`, …)
**may run on the host's own thread**, so it does nothing but
re-thread-shift onto the progress thread via a `pmix_shift_caddy_t`,
landing in a `_*cbfunc` handler (`_opcbfunc`, `_qrycbfunc`, …) that packs
the reply and calls `PMIX_SERVER_QUEUE_REPLY` / `PMIX_PTL_SEND_ONEWAY`,
then releases both caddies. Every one of these callbacks opens with a
`pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)` early-out
for the finalize race. When adding a command, copy the nearest existing
`cmd → handler → host_cbfunc → _host_cbfunc` quadruple verbatim and
preserve its release discipline.

**Only the outer callback is visible outside its file.** The two reply
files are named by the switchyard, so each outer callback there carries
the `pmix_server_` prefix and is declared in `pmix_server_ops.h`
(`pmix_server_query_cbfunc`, `pmix_server_modex_cbfunc`, …). The inner
`_*cbfunc` progress-thread handler stays `static` — its only caller is
the outer callback sitting directly above it, and keeping the pair
adjacent is what makes the quadruple readable. Add a new pair the same
way: outer prefixed and declared, inner static and adjacent.

Host up-calls use a tri-state return convention throughout:
`PMIX_SUCCESS` = "accepted, I will call your callback later";
`PMIX_OPERATION_SUCCEEDED` = "done now, I will *not* call back — you must
invoke the completion yourself"; any error = "rejected." Handle all
three on every up-call site.

**A tool relays no peer's request; a spawn is fork/exec'd only when we
are attached to nothing.** A downstream tool's command goes through the
logic tree like any peer's. `pmix_server_spawn` hands it to
`pmix_host_server.spawn` when there is one. Without one it fork/execs
when `pfexec` is open and we are not connected - the same rule
`PMIx_Spawn` applies to a launcher's own requests - and refuses
(`PMIX_ERR_NOT_SUPPORTED`) when we are connected: passing the request to
our own server would make it there under our identity, with nobody
deciding it should go, and that is a host's policy, not the library's.
`pmix_parse_localquery` follows the same rule for a peer's query (one
with `cd->requestor` set): the host's `query`, else
`PMIX_ERR_NOT_SUPPORTED` - never `send_for_help`, which is only for the
process's own queries. `pmix_pfexec_base_open()` is called from exactly
one place in the tree (`PMIx_tool_init`, for a launcher or scheduler), so
`pmix_pfexec_globals.initialized` really is the "can I fork/exec"
question and a plain PMIx server is unaffected. The pfexec
arm hands `pmix_pfexec_base_spawn_job` a *second* setup caddy that
borrows the first one's apps and directives with `copied` left false —
pfexec releases the caddy it is given, and the arrays belong to the one
holding the requester's callback. Covered by `test/unit/tool_relay`.

The fork/exec'd job runs as this process's user, so `pmix_server_spawn`
takes that arm only for a requester whose `info->uid` is our euid, and
answers anyone else `PMIX_ERR_NO_PERMISSIONS` before unpacking the
request. A host `spawn` is not subject to that check: the host decides
for itself, and is handed the requester's identity to do it with.
Covered by the foreign-peer case in `test/unit/pfexec_iof`.

**`PMIX_SUCCESS` from an up-call transfers ownership of the caddy to the
host.** This is the arm most easily lost, because it is usually the one
that needs no code: the handler returns and the host's callback does the
rest. A handler whose error cleanup sits under a bare `exit:` label
therefore has to *return* on the success arm, not fall into it. Both
`pmix_server_iofreg` and `pmix_server_iofdereg` fell through and released
the caddy the host was still holding, so the host's completion ran on
freed memory — and each carried a comment describing the very discipline
the code did not implement. When you add a handler, read the success arm
and the label as one thing.

**A release function belongs to whoever gave it to you, and so does its
argument.** The host hands down a `(relfn, relcbdata)` pair; `relfn` must
be called with *that* `relcbdata` and nothing else. The temptation is to
reach for whichever pointer is in scope — the tracker, the block, our own
caddy — and several sites had. Note the two spellings are not
interchangeable across files: `pmix_server_modex_cbfunc` parks the host's data in
`scd->relcbdata`, while `grpcbfunc` parks it in `scd->cbdata`, so the
correct expression differs between `_mdxcbfunc` and `_grpcbfunc`. Check
which one the *producing* callback set before copying a line.

**Honor the release contract on the paths that "can do nothing".** Every
host callback that receives a `(relfn, relcbdata)` pair owes the host that
call, including on the arm where it has just failed to allocate its own
thread-shift caddy and returns early. Five of them - alloc, query,
session-control, job-control and monitor - returned without it, stranding
the host's data for the life of the host process. `pmix_server_modex_cbfunc` and the
fabric/dist family show the shape to copy.

**That includes the `progress_thread_stopped` arm, which is the one it is
easiest to read as exempt.** Every callback in
`pmix_server_info_replies.c` opens with that early-out, in both halves of
the pair - the outer callback that may run on the host's thread and the
inner `_*cbfunc` that runs after the shift. All eighteen of those arms
tore down our own caddies and returned without calling `relfn`. The arm
is not unreachable and it is not a special case: the flag goes up while
`PMIx_server_finalize` is running, which is exactly when an in-flight
host completion lands, and the host process outlives our finalize - so
what is dropped there is stranded for good. Exactly one of the two arms
can fire for a given request (the outer returns before shifting, so the
inner never runs), which is why calling `relfn` in both is right rather
than a double release. The rule is not confined to that file: the two
relfn-carrying pairs in `pmix_server_op_replies.c` - modex and get - had
exactly the same four arms, and both now honor it.

**A payload the release function owns must be disowned on every path that
destructs the buffer holding it.** `PMIX_LOAD_BUFFER` does not copy and
does not allocate: it points the buffer straight at the payload it is
handed and NULLs the source pointer. So a `PMIX_DESTRUCT` of that buffer
frees memory that belongs to whoever gave us the `(relfn, relcbdata)`
pair, which is then freed a second time when the release function runs.
`_getcbfunc` NULLed `base_ptr`/`bytes_used` before destructing on its
success path and *not* on the arm where `PMIX_BFROPS_COPY_PAYLOAD`
failed, so a failed copy was a double free of the host's blob. Disown the
buffer immediately after the copy, before branching on its status - that
way one line covers both arms. The same reasoning is why `_mdxcbfunc`
uses `PMIX_LOAD_BUFFER_NON_DESTRUCT` and carries a comment saying not to
destruct `xfer`.

**A callback that thread-shifts must reach the shift on every path it can
still answer from.** Every one of these eleven callbacks is the *only*
thing that will ever reply to its client: the handler up-called the host
and returned `PMIX_SUCCESS`, so the switchyard let go of the request and
will synthesize nothing. `pmix_server_cred_cbfunc` copied the host's
credential unconditionally — and the copy screens a NULL source and
reports `PMIX_ERR_BAD_PARAM`, while a host that cannot issue one answers
with an error status and *no* credential, which is exactly what
`pmix_credential_cbfunc_t`'s contract says. So the ordinary refusal took
an error return that released the caddies and queued nothing, and the
client sat in `PMIx_Get_credential` for good. Record the failure in
`scd->status` and fall through to the shift; the packing that replaced
that copy keeps the same discipline, and every arm of it — a buffer that
could not be allocated, a payload that would not pack — still reaches
`PMIX_THREADSHIFT`. `pmix_server_validate_cbfunc` had the same shape.
Covered by `test/unit/server_control.c`.

**And when it genuinely cannot shift, it still owes the caddies.** The
`PMIX_NEW(pmix_shift_caddy_t)` failure arm is the twin of the
`progress_thread_stopped` arm right above it, and nine of the eleven
released nothing there — stranding a `pmix_server_caddy_t`, the
`PMIX_RETAIN` it holds on the requesting peer, and (where there is one) a
`pmix_query_caddy_t` with its queries and info arrays, for the life of
the server. `pmix_server_fabric_cbfunc` and `pmix_server_dist_cbfunc`
always had it right; diff a new one against those. Note that the explicit
`PMIX_QUERY_FREE`/`PMIX_INFO_FREE` some of these arms do before
`PMIX_RELEASE(qcd)` is belt-and-braces rather than required — `qdes`
frees both, and the macros NULL what they free, so doing it twice is not
a double free.

**A copy that fails is not a copy that did not happen.**
`pmix_server_lookup_cbfunc` has to copy - see the rule below - and the
copy runs through the *requesting peer's* `bfrops` module
(`PMIX_BFROPS_VALUE_XFER` dereferences `(p)->nptr->compat.bfrops`), so it
can fail without an allocation failure: an older peer's module need not
know every type a newer one published. Three things went wrong with that,
each hiding the next:

- The status stayed `PMIX_SUCCESS`, so a key the requestor asked for came
  back reported as found and empty. The right status is
  `PMIX_ERR_PARTIAL_SUCCESS`, and not by analogy - it is the one status
  the client side treats as data-carrying. `wait_lookup_cbfunc` unpacks
  the payload only under `PMIX_SUCCESS` or `PMIX_ERR_PARTIAL_SUCCESS`,
  and `lookup_cbfunc` transfers under the same two; any other error makes
  the client discard the whole array *including the elements that did
  copy*.
- `value_xfer` assigns the source type before it discovers it cannot copy
  the payload, so the failed element was left claiming a type this build
  cannot pack. Put it back to `PMIX_UNDEF`, or it takes the reply down
  with it.
- Which it did: `_lkupcbfunc` released the reply buffer and fell to its
  cleanup label on a pack failure, and it is the only thing that will
  ever answer that client - `pmix_server_lookup` up-called the host and
  returned `PMIX_SUCCESS`, so the switchyard synthesizes nothing. Abandon
  the payload, not the reply: build a fresh status-only buffer and queue
  that. The same rule as the fence family's completion loops, applied to
  a handler that has one reply to make rather than N.

Covered by `test/unit/server_op_replies.c`, which reads the reply back
off `send_msg` rather than out of a stub's arguments.

**An `argv` append that fails silently is a wrong answer, not a smaller
one.** `_cnct` builds the list of participating namespaces once and
assembles *every* participant's reply from it, so a namespace dropped by
a failed `PMIx_Argv_append_nosize` is missing from all of them - and each
of those clients then has no job-level data for a namespace it just
connected to. Fail the collective instead; the reply loop below hands
every participant the status and the tracker is torn down as usual.

**An IOF pull matches nothing until the host approves it.** The host
decides whether a requester may have a source's output - the requester's
`PMIX_USERID` and `PMIX_GRPID` are in the directives it is handed, and a
source in another namespace is legitimate (a debugger pulling the output
of the job it is attached to). `pmix_server_iofreg` still adds the
`pmix_iof_req_t` *before* the up-call, because its slot index is the refid
the client is told, but with `PMIX_FWD_NO_CHANNELS`: every matching path
goes through `pmix_iof_process_iof`, which drops a request whose channels
do not overlap, and `clone_iof_reqs` skips one with none. `_iofreg` sets
the real channels on the host's success, then replays the cache - so
output that arrived while the host was deciding, which found no match and
was cached, is delivered in order rather than lost. That is why the entry
is reserved early rather than added on approval: it keeps the refid
stable without the approval arm having to allocate.

`_iofreg` acts only if the slot still holds *its* request: the requester
can finalize while the host decides (`pmix_server_purge_events` removes
its entries), and the slot can then be given to another request. The
caddy holds a retain on the request (`cd->iofreq`), so the pointer
comparison is safe. A source must also name a valid namespace - an empty
one names no job for the host to approve, and `PMIX_CHECK_NSPACE` would
match it against every source.

**A peer's registrations are limited.** `pmix_server_register_events`
refuses a request that would take one peer past
`pmix_server_max_event_regs_per_peer` entries in the event registration
store (one per code, or one for a default handler), and
`pmix_server_iofreg` refuses a pull from a peer already holding
`pmix_server_max_iof_reqs_per_peer` requests, and
`pmix_server_group_invite` an invitation from a peer already leading
`pmix_server_max_invites_per_peer` unresolved ones (counted by the
leader's peer, `leader_peer`). All three answer
`PMIX_ERR_OUT_OF_RESOURCE` before anything is added or the host is asked,
all count by walking the store, and all default to 1024, with 0 meaning
no limit. Covered by `test/unit/server_events.c`,
`test/unit/iof_pull_approval.c` and `test/unit/server_invite.c`.

**So is whatever else a process can have the server hold.** The gets
waiting for it, the paths it registered for cleanup (ignores included) and
its groups are each kept to a limit, and so are the affected procs one
event registration names. For gets that is `PMIX_GET_LIMIT`
(`pmix_server_globals.get_limit`), 131072, and for the others
`PMIX_COUNT_LIMIT` (`count_limit`), 65536: no application comes near them,
so they are not parameters, and only a test lowers them. The counts are
`ngets`, `ncleanups` and `ngroups` in the rank's `pmix_rank_info_t`. The
memory taken by what one process sent with its gets, monitor requests and
cleanup paths is kept to `PMIX_BYTE_LIMIT` (`byte_limit`), 1 GiB, in
`nbytes` beside them. What is counted retains that
object and is taken off the count by its destructor, so no path that
releases one can forget to. A path is counted once for each process or job
it is registered with. It leaves the count when its removal is handed out,
which can take as long as the file system it is on, so the paths being
removed for the requester's user (`pmix_epilog_under_way()`,
`pmix_epilog_bytes_under_way()`) are added when a cleanup request is checked. A group is counted for the first of its
members connected here (`group_holder()`).

**An invitation goes with its leader.** `pmix_server_purge_events` -
a peer that finalizes or loses its connection, or a proc the host
deregisters - calls `pmix_server_grp_leader_departed`, which aborts every
unresolved invitation that peer (by pointer) or proc (exactly, wildcard
rank allowed) leads: `PMIX_GROUP_CONSTRUCT_ABORT` to the members, then
`invite_done`, which frees the ID. An invitation already waiting on the
host for a context ID (`completed`) is left to finish.

**Taking a refused registration back out must not depend on the reply.**
`_iofreg` is the arm that undoes a registration when the host refuses
asynchronously. That removal sat
below the reply construction, so an allocation failure there left the
entry in `pmix_globals.iof_requests` - pinning the requestor's peer with
its retain for the life of the server and going on matching output for a
pull that was never granted, which is the same defect the synchronous
refusal had. Do the removal first, and clear the array slot before
releasing the request so the array never holds a stale pointer.

**A callback signature with no release function must be *finished* with
what the host handed it before it returns.** `pmix_credential_cbfunc_t`
and `pmix_validation_cbfunc_t` - `pmix_server_cred_cbfunc` and
`pmix_server_validate_cbfunc` - carry no `(relfn, relcbdata)` pair, so
nothing the host passes survives the return of the call. It is not ours
to release either: there is no way to tell a host stack frame from
something malloc'd, so the host keeps ownership and reclaims it on the
next line. Both callbacks used to park the data and pack the reply later
on the progress thread, which meant copying it - and cred copied the
credential (`PMIX_BFROPS_COPY`) but parked the info array *by pointer*
beside it, so a host that answered from a stack frame, the natural thing
for a one-element reply, had the server pack that frame after it was
gone. Both now pack the whole reply where they stand, on the host's own
thread, and shift only the finished buffer (`scd->buf`, released by the
caddy's destructor if it was never queued); `_queue_sec_reply` does the
queueing, which is the only part that has to be on the progress thread,
since it writes `peer->send_msg`, the peer's send queue, and the send
event. Prefer that shape to a copy wherever a callback's data feeds
nothing but a reply. The regression case is in
`test/unit/server_control.c`, whose host stub destructs and overwrites
its array the instant the callback returns.

**An internal completion path must hand the callback the object that
callback casts.** `_fabric_response` exists to answer a fabric request the
`pnet` layer satisfied locally, and it called the switchyard's
`pmix_server_fabric_cbfunc` with `qcd->cbdata` — a `pmix_server_caddy_t` — where that
function casts to `pmix_query_caddy_t` and dereferences the result. The
sibling `pmix_server_fabric_update` did not set `qcd->cbfunc` at all.
Both were latent only because no in-tree `pnet` component answers a
fabric request — `pmix_pnet.register_fabric` returns
`PMIX_ERR_NOT_SUPPORTED` when no active component implements it, so every
arm of `pmix_server_fabric_register` above the host up-call is unreached
today. Read the rest of that function with the same caution.

**That same unreachability had hidden a progress-thread block, and it is
now gone.** `pmix_server_fabric_register`'s `PMIX_SUCCESS` arm — the
framework's way of saying "I will call you back" — used to answer it by
`PMIX_WAIT_THREAD`-ing on the switchyard's own thread. Every component in
this tree does its deferred work by posting an event to the progress
thread, which is precisely the thread that would have been sitting in
that wait, so the first `register_fabric` module anyone wrote would have
hung the whole library rather than merely crashing it. Two more things
were wrong with the arm besides: it handed the module the address of a
`pmix_fabric_t` on `pmix_server_fabric_register`'s own stack, which dies
when the function returns, and it then discarded the status it had
waited for and answered the client `PMIX_SUCCESS` regardless. So the arm
now refuses the deferral with `PMIX_ERR_NOT_SUPPORTED` and the up-call
passes `(NULL, NULL)` for the callback pair. **Making
`register_fabric` answer asynchronously means designing that path
first** — a heap-allocated fabric object owned by the caddy, and a
completion that thread-shifts into `_fabric_response` — not restoring
the wait.

**A callback that only thread-shifts has not consumed your data.** The
`(release_fn, release_cbdata)` pair is not decoration for the host path:
`pmix_server_dist_cbfunc` and `pmix_server_fabric_cbfunc` both park their
payload on a `pmix_shift_caddy_t` and pack the reply from it later, on the
progress thread. `pmix_server_device_dists` computed the distances
locally, passed `(NULL, NULL)` for the pair, and freed the array on the
next line — so every locally answered `PMIx_Compute_distances` packed
freed heap into the reply. A local producer needs a release function
exactly as much as a remote one does; `dist_relfn` in
`pmix_server_fabric.c` is the shape.

**The hwloc unpackers hand back a `source` string even when they hand
back nothing else.** `pmix_hwloc_unpack_topology` and
`pmix_hwloc_unpack_cpuset` both `strdup("hwloc")` unconditionally, and
`pmix_hwloc_destruct_{topology,cpuset}` free it only when they are also
freeing the object it describes. So the two "the client didn't supply
one, use ours" paths in `pmix_server_device_dists` — the common case for
both arguments — each leaked that string on every request: the topology
one because borrowing the global topology skips the destruct, the cpuset
one because `pmix_hwloc_parse_cpuset_string` overwrites the member with a
fresh `strdup`. Free it yourself on any path where you replace or borrow
past one of these.

## The caddy zoo

| Type | Defined | Role |
|------|---------|------|
| `pmix_server_caddy_t` | `pmix_globals.h:612` | The switchyard's per-request caddy. Holds the reply `hdr.tag`, the RETAINed `peer`, and optionally a `trk` back-pointer. |
| `pmix_server_trkr_t` | `pmix_globals.h:572` | Collective tracker (fence/connect/disconnect). See below. |
| `pmix_setup_caddy_t` | `pmix_server_ops.h:43` | The workhorse inner caddy for handlers that need to carry unpacked args across a thread-shift or a blocking wait (setup_app, iof, resblk, fabric, …). Its destructor frees `info`/`apps` **only when `copied==true`**. |
| `pmix_shift_caddy_t` | `pmix_globals.h:628` | Generic thread-shift caddy used to bounce host callbacks back onto the progress thread. |
| `pmix_trkr_caddy_t` | `pmix_server_ops.h:36` | Tiny caddy that carries a tracker into the event base (`PMIX_EXECUTE_COLLECTIVE`). |
| `pmix_dmdx_local_t` / `pmix_dmdx_request_t` / `pmix_dmdx_remote_t` | `pmix_server_ops.h:113/123/107` | Direct-modex deferral bookkeeping (see get.c). |
| `pmix_query_caddy_t`, `pmix_cb_t` | globals / ops.h | Query/fetch carriers. (There is no inventory roll-up caddy: `pmix_server_inventory.c` carries its request on a plain `pmix_shift_caddy_t`.) |

### `pmix_setup_caddy_t` does not own its members uniformly

This is the single most error-prone thing in the caddy zoo, because
`scaddes` (`pmix_server_classes.c:182`) frees three groups of member on
three different rules, and the rule is not visible at the assignment site:

| Member | Freed by the destructor? |
|--------|--------------------------|
| `procs`/`nprocs`, `units`/`nunits`, `bo`/`nbo`, `peer`, `flags.file`/`.directory` | **Always** |
| `info`/`ninfo`, `apps`/`napps` | Only when `copied` is true |
| `nspace`, `keys` | **Never** |

So a handler that parks the *caller's* proc array or byte object on a
caddy — `PMIx_server_IOF_deliver` and `PMIx_server_IOF_flow_control` both
do, and must, per the no-copy rule — has to detach it before the caddy is
released, or the destructor calls `free()` on memory the host owns, often
a stack frame. `_iofdeliver` and `_iofflowcontrol` do exactly that in
their "release the caddy" blocks; both of their `PMIX_ERR_WOULD_BLOCK`
early returns did not, so the blocking form called from the progress
thread freed the caller's proc and byte object. `PMIx_server_define_process_set`
shows the same idiom on a stack caddy ("protect the input"). Covered by
`test/unit/iof_output.c`, whose case aborts rather than fails against an
unfixed library.

Note the asymmetry the two free helpers add: `PMIx_Proc_free(p, n)` frees
`p` only when `0 < n`, but `PMIx_Byte_object_free(b, n)` frees `b`
whenever it is non-NULL — so leaving `nbo` at zero does *not* protect a
borrowed `bo`.

The other half of the rule is the "never" row. `nspace` and `keys` are
borrowed as often as they are owned - `PMIx_Register_attributes` parks the
host's own `function` string and `attrs` array there, and the pset stack
caddies park the caller's `pset_name` - so the destructor cannot free
them and every site that *does* own one owes it a `free()` on every path
that discards the caddy. Two forgot: `pmix_server_abort` unpacks the
abort message into `nspace` (an allocation) and leaked it on every abort,
and `PMIx_server_setup_local_support` leaked its `strdup` on the
`PMIX_ERR_WOULD_BLOCK` arm. Do not "fix" this by moving `nspace` into the
destructor - that turns the leak into a free of a string literal.

A related rule applies to `pmix_iof_flags_t`, which is copied by
assignment in three places while two of its members are `strdup`ed:
**a shallow copy of the flags owns nothing, so NULL `file` and
`directory` right after it.** The strings belong to whatever parsed
them - for `pmix_server_process_iof` that is the setup caddy, which is
released long before the `pmix_iof_req_t` it copied into. Both client-side
copies (`stash_spawn_iof_flags` and the spawn reply handler in
`pmix_client_spawn.c`) NULL them explicitly; the server-side one did not,
and left two dangling pointers in a long-lived request.

Note which flags the output path actually consults, because it is not
these: `pmix_iof_write_output` takes its formatting flags from
`nptr->iof_flags`, `stand_in_flags()` or `pmix_globals.iof_flags` - the
namespace and the process, never the request. `pmix_iof_req_t::flags` is
written and never read, which is why the dangling pointers were harmless
rather than a use-after-free. A reader added later would need its own
copy of the strings, not the caddy's.

### `pmix_cb_t` borrows its directives, and never owns its `proc`

`pmix_cb_t` carries two info arrays with two different ownership rules,
and one member the destructor deliberately ignores:

- `info`/`ninfo` are freed by `cbdes` only when `infocopy` is set.
- `directives`/`ndirs` are freed only when `dircopy` is set. **Every
  other site in the tree that fills this member borrows it** — it is the
  caller's array, handed down through `PMIx_Process_monitor_nb` or the
  IOF calls — so the flag exists for the one owner: `pmix_server_monitor`,
  which unpacks the directives off the wire. Without it the array leaked
  on every monitor command.
- `proc` is **never** freed by the destructor, because it is as often a
  pointer to a stack `pmix_proc_t` (`pmix_server_refresh_cache` does
  exactly that) as it is an allocation. A handler that
  `PMIX_PROC_CREATE`s one owes it a free on every path that does not
  reach the completion — `pmix_monitor_processing`'s `relcbfunc` is what
  frees it on the paths that do.
- `kvs` is **always** owned, whatever `copy` was set to. The flag reads
  like the usual borrow/own switch and is not one: it is a hint passed
  down to the gds module, and no module acts on it — `gds/hash` builds a
  fresh `pmix_kval_t` through `make_copy()` for every answer, and
  `gds/shmem3` names the parameter in `PMIX_HIDE_UNUSED_PARAMS`. So
  `PMIX_DESTRUCT` on a `pmix_cb_t` frees the fetched kvals either way,
  and `cb.copy = false` (in `_collect_job_info`, say) is neither a leak
  nor a double free. Do not "fix" one by changing the flag.

### What `scdes` does *not* free

`pmix_shift_caddy_t` is the generic bounce caddy, and its destructor
frees only `key`, `peer`, `pname.nspace`, `kv`, and the two info arrays
under `infocopy`/`dircopy`. Everything else parked on it is the
handler's to free by hand, on **every** path — `pdata` most of all, since
`pmix_server_lookup_cbfunc` builds a whole `PMIX_PDATA_CREATE`d array
there (it must: `pmix_lookup_cbfunc_t` carries no release function, so
nothing the host passes survives the return). `_lkupcbfunc` freed it only
on its success arm, so every pack failure and the finalize-race early-out
leaked the array and every value in it. Free it at the common label, not
beside the pack that consumed it.

A related trap sits one level down: **a stack `pmix_cb_t` must be
destructed on every path, not only where the fetch succeeded.** `cbcon`
constructs a lock unconditionally and `cbdes` is the only thing that
takes it down, and `pthread_mutex_init`/`pthread_cond_init` are allowed
to allocate. `_spcb` had the `PMIX_DESTRUCT(&cb)` inside its
`PMIX_SUCCESS == rc` arm, and a fetch that finds nothing is the ordinary
case for a job this server has not been told about yet.

### A blocking entry point that never reads its lock's status

The blocking pattern below is only half done if the handler wakes the
lock directly. `PMIx_server_define_process_set` and
`_delete_process_set` both set `cd.opcbfunc = pmix_server_lock_opcbfunc`
and `cd.cbdata = &cd.lock` — and then their handlers called
`PMIX_WAKEUP_THREAD(&cd->lock)` themselves and the entry points returned
a literal `PMIX_SUCCESS`. The waker was dead code and every failure the
handler could have reported was invisible to the host. Call
`cd->opcbfunc(rc, cd->cbdata)` on every arm out of the handler, and read
`cd.lock.status` back **before** `PMIX_DESTRUCT` takes the lock down.

Related: these two are public `PMIx_server_*` entry points, so the host
can hand them anything, and neither screened its arguments. A NULL pset
name reaches `strdup`, `strcmp` and `PMIX_INFO_LOAD`; a NULL member
array reaches `memcpy`; and a **zero** member count is the one that does
not look like a bug — `PMIx_Data_array_create` answers NULL for a
zero-element array exactly as it does for a failed allocation, and the
next line read `darray->array`. All three segfaulted the progress
thread. `test/unit/progress_threads.c` covers them, and its zero-count
case kills an unfixed library rather than failing it.

**And both screened the wrong initialization flag, which for a client is
the same crash one level up.** `pmix_globals.initialized` says only that
*some* PMIx role came up; `PMIx_Init` constructs exactly two lists in
`pmix_server_globals` (`iof` and `iof_residuals`, for the singleton
output path) and leaves `psets` at `PMIX_LIST_STATIC_INIT`, whose
sentinel carries NULL `next` **and** `prev`. So a client reaching the
define path writes through the NULL `prev` inside `pmix_list_append`,
and one reaching the delete path walks off the NULL `next` — in both
cases after the entry point has already answered `PMIX_SUCCESS`, so the
SIGSEGV lands on the progress thread with the call already returned.

**That is history now**: `PMIX_LIST_STATIC_INIT` takes the object it
initializes and points the sentinel at itself, so an unconstructed list
is an empty list rather than an unwalkable one, and the second
initialization flag these entry points briefly screened is gone. A
client calling either one is a programming error the library does not
try to diagnose — it gets an answer that means nothing and the process
survives. The forked cases in `test/unit/progress_threads.c` assert
exactly that, and nothing more.

**Defining a name that is already recorded is a redefinition, and
`psetdef` is the only insertion point that can keep the list unique.**
No API lets a host change a set's membership, so calling define again is
the only way to do it — and the definition used to be appended, leaving
the stale entry in front of the new one. `pmix_server_get.c`'s
`PMIX_PSET_NAMES` walk then reported every member of the *old* set as
still belonging, named the set twice for anyone in both, and
`psetdel` — which stops at the first match — removed the entry nobody
was using and left the live one, so the set survived its own deletion.
The replace happens only once the new `pmix_pset_t` is fully built, so a
redefinition that runs out of memory leaves the existing set standing
rather than destroying it.

**A set loses its members as their namespaces go.** `release_nspace()` calls
`pmix_server_pset_purge()`, which takes the procs of that namespace out of
every set and drops a set with none left, so a host need not delete the sets
of a job that has ended. It works on members, not on whole sets: one can hold
procs of several jobs, and the others are still in it, whether or not their
namespaces are registered here. No `PMIX_PROCESS_SET_DELETE` event is raised
- nobody deleted the set.

**The notification these two raise is a courtesy, and failing to raise
it does not fail the call.** `psetdef` says so at the refused-notify arm
and acts on it at its two allocation arms; `psetdel` reported
`PMIX_ERR_NOMEM` from the same two, which told the host that a deletion
it had already performed had failed — so a host acting on the status
would go on treating a set the library no longer holds as defined. The
rule is the same on both sides now, and the two man pages say it. What
*does* fail the call is the set itself not being recorded:
`psetdef`'s `PMIX_NEW`/`strdup`/`malloc` arms still report `NOMEM`.

Any struct handed to `PMIX_THREADSHIFT` **must** carry a `pmix_event_t ev`
as its thread-shift member (the caddy contract from the top-level guide).
Do not stack-allocate a caddy that outlives its creating function — the
one deliberate exception is the blocking process-set define/delete path,
which uses a stack caddy that is safe *only* because `PMIX_WAIT_THREAD`
blocks the creator until the handler wakes it.

## Coming up and going down

`PMIx_server_init` and `PMIx_server_finalize` are a matched pair, and the
thing that keeps them matched is `server_teardown()`: `PMIx_server_finalize`
is little more than the reference count, the flags, and a call to it.

**Every failure past `pmix_rte_init()` unwinds through that same
function.** The alternative — returning the status and leaving the process
as it stands — is not a smaller version of the same thing, it is a wedge.
`PMIx_server_init` latches `pmix_globals.init_called` with
`pmix_atomic_test_and_set` before it does anything, and the already-latched
arm answers `PMIX_ERR_INIT` whenever `pmix_globals.initialized` is clear.
So a bare `return rc` left the caller unable to retry *and* unable to
finalize — `PMIx_server_finalize` declines for the same reason, the
initialized flag was never set — for the life of the process. A host that
would quite reasonably correct a directive and try again (a different
`PMIX_SERVER_TMPDIR` after the listener could not bind, a corrected
`PMIX_SINGLETON`) got one answer forever. Failures land on one of two
labels: `errout` for everything past the runtime, `errout_early` for the
directive screens above it, and both give back the reference count and the
latch, in that order. `test/unit/singleton_register.c` drives a rejection
on each side of the runtime and then inits again.

The one deliberate exception is `pmix_rte_init()` itself, which does not
give back what it built before failing; that arm returns latched, and says
so. The same reasoning governs `PMIx_Init` in
[`src/client`](../client/AGENTS.md).

**`pmix_server_initialize()` therefore runs immediately after
`pmix_rte_init()`, before anything else that can fail.** Until it runs,
every list and pointer array in `pmix_server_globals` is only *statically*
initialized — and `PMIX_LIST_STATIC_INIT` leaves the sentinel's `next`
pointer NULL rather than pointing at itself. `PMIX_LIST_DESTRUCT` survives
that (it is gated on the length), but `PMIX_LIST_FOREACH` does not: it
starts at NULL, compares unequal to the sentinel's address, and
dereferences. The teardown walks two such lists (`pmix_iof_flush_residuals`
and the `local_reqs` drain), so the constructor has to be upstream of every
`goto errout`. Do not move it back down beside the code it used to sit
with.

**Finalize must not be called from the progress thread.** The teardown
waits on that thread and then stops it, so from the thread itself this is
not a deadlock, it is the thread ending itself mid-callback — a host
tearing down from inside a PMIx event handler or a server-module
completion is exactly there. `pmix_progress_thread_check_blocking` screens
it, and answers `PMIX_ERR_WOULD_BLOCK` after putting the reference back. A
host driving our event base with `PMIX_EXTERNAL_PROGRESS` is *not* caught
by this: the owning thread is recorded only for the duration of a
`PMIx_Progress()` pass, so an ordinary call from the host's main loop gets
through, and there is no engine to stop.

**The host's module is taken by the size the host says it is.**
`PMIx_server_init` in `pmix_server.h` is a function-like macro over
`PMIx_server_init2`, passing `sizeof(pmix_server_module_t)` as the host
compiled it, and `pmix_server_set_host_module()` (`pmix_server_ops.c`)
zeroes `pmix_host_server` and copies that many bytes, in whole members,
never more than our own size. The `PMIx_server_init` *symbol* survives
for hosts built against earlier headers and is defined as
`(PMIx_server_init)(...)` so the macro does not expand there; it passes
`PMIX_SERVER_MODULE_UNSIZED` - every member through `client_connected2`,
which is what a v4.0 host has and so what every pre-v7.0 host has.
Nothing tells that symbol where the host's structure ends (anywhere from
`client_connected2` to `resource_block`), so it takes only what all of
them have, and the first call in a process shows the `unsized-module`
topic, which names the members left out and says to rebuild. It used to
take more - first our whole size, then everything through
`resource_block` - and so read the memory past a v4.x or v5.0 host's
structure as the newer members and called whatever was there.
`PMIx_tool_set_server_module` has the same pair. So: **never copy the
module any other way, and give any member appended from now on no
special handling in the code** - the size covers it. The one thing an
appended member needs is a line in the `unsized-module` topic, since the
old symbols do not take it either. `test/unit/server_module_size.c`
places each module against an unreadable page, and checks the message is
shown once per process.

**Two file-scope statics in `pmix_server.c` are worth knowing about.**

- `pmix_server_globals.module_set` is what decides whether a module handed
  to `PMIx_server_init` is taken, so `server_teardown()` clears it. Left
  set across a cycle, the second init silently kept the first cycle's host
  module and discarded the one it was given.
- `myparent` is filled from the `pmix_cb_t` that
  `pmix_tool_retry_attach` hands back, and that is the **only** place the
  parent's identity ever appears — the caddy carrying it is released on
  the next line. Nothing assigned it before, so the `PMIX_PARENT_ID` the
  `PMIX_LAUNCHER_RNDZ_URI` block stores under our own procid was a
  namespace of `""` at `PMIX_RANK_UNDEF`: a `PMIx_Get` of that key
  succeeded and answered with nobody. `PMIx_tool_init` carries the same
  block and had the same defect; `test/unit/tool_rndz.c` now holds the
  stored value against the server it actually rendezvoused with.

**Init's tail runs on the caller's thread, and two things keep that
safe.** `pmix_rte_init()` ends by starting the progress thread, so
everything `PMIx_server_init` does afterwards is on the caller's thread.
`gds/hash` holds no lock of any kind — it is correct only because
everything that touches it is meant to be on one thread — so anything
init writes there is a race with whatever the progress thread is doing.

- **Nobody outside can get onto that thread during the window.** The
  listener's accept event is armed by `pmix_ptl_base_start_listening()`
  at the *foot* of init, separately from
  `pmix_ptl_base_create_listener()`, which binds the socket and publishes
  the URI where it always did. A peer that connects in between waits in
  the kernel's backlog rather than being refused. See "The listener" in
  [`../mca/ptl/AGENTS.md`](../mca/ptl/AGENTS.md) for why the split is
  shaped that way and why moving the whole call would not do.
- **The stores init still makes go through `store_internal()`**, which
  thread-shifts and blocks. The accept split does not cover a server we
  connected *out* to — the `PMIX_LAUNCHER_RNDZ_URI` and
  `connect_directed` arms both have a live peer whose receive is posted
  the moment `connect_to_peer` returns, and a message from it reaches the
  switchyard and the datastore on the progress thread. That helper runs
  inline under `PMIX_EXTERNAL_PROGRESS` or on the progress thread itself,
  the same bargain `PMIx_server_setup_fork` makes.

So: **do not add a bare `PMIX_GDS_STORE_KV` to init**, and do not move
either listener call. What is left on the caller's thread and not covered
is `pmix_ptl.connect_to_peer()` on the `connect_directed` arm; it is the
only connection in existence at that point, and the store that follows it
is shifted.

**`pmix_server_globals.tool_connections_allowed` is declared,
initialized to false, and never read or written.** The knob that actually
decides whether we answer a tool is `pmix_ptl_base.tool_support`, set from
`PMIX_SERVER_TOOL_SUPPORT` in `ptl_base_listener.c`. A scheduler or a
system controller, which only tools reach, has it set when the host passes
no such attribute, and fails init (`role-needs-tool-support`) when the host
passes it false.

There is no server-wide "pass these envars to every client" hook. A
`genvars` array that `setup_fork_body` replayed into each child used to
sit beside `gdata`; its only writer was the hwloc shared-topology setup,
which put `PMIX_HWLOC_SHMEM_*` there until 2021, when those values moved to
job data and the writer was removed. The array and its replay loop are
gone too. Envars a host wants in a job's environment go through
`PMIx_server_setup_application` and the job's own directives.

**What the host hands `PMIx_server_setup_fork` is unscreened.** It is a
public entry point and both arguments are dereferenced — the `proc` by the
verbose line, whose arguments are evaluated whether or not the channel is
open, and the `env` by everything the body sets. Same rule as the helper
APIs in `pmix_server_setup.c`.

**And what the *environment* hands init is unscreened too.** Both
`PMIX_SERVER_RANK` and `PMIX_KEEPALIVE_PIPE` were read with a bare
`strtol` whose result was never inspected, and `strtol` answers 0 for a
string it cannot read at all. So an empty or non-numeric `PMIX_SERVER_RANK`
made this server rank 0 — a rank another server in the namespace very
likely holds — and a malformed `PMIX_KEEPALIVE_PIPE` made us watch
descriptor 0 for readability, treat stdin becoming readable as our parent
dying, and `close(0)` at finalize. Both now reject the value with a
`show_help` message rather than guessing.

## Blocking vs. non-blocking public APIs

The public `PMIx_server_*` setters follow the standard pattern: when the
caller supplies a callback they thread-shift a caddy and return
immediately; when `cbfunc == NULL` they construct a local
`pmix_lock_t`, substitute the shared `pmix_server_lock_opcbfunc` that
wakes it, thread-shift, then `PMIX_WAIT_THREAD` and read the status back.
`_register_nspace` / `PMIx_server_register_nspace`
(`pmix_server_registration.c`) is the canonical both-paths example.
That waker lives in `pmix_server.c` and is declared in
`pmix_server_ops.h` because every one of these files needs it; do not
re-roll a private copy.
Never touch `pmix_server_globals` state before the thread-shift — do it
inside the `_worker(int sd, short args, void *cbdata)` handler that runs
on the progress thread.

**`PMIX_RELEASE` NULLs the pointer it is given** when that release drops
the last reference — both the debug and the optimized spelling end with
`object = NULL` (`src/class/pmix_object.h:543`). So a handler that
releases a caddy on an error arm and then falls into a shared exit label
that tests `NULL == fcd` is correct, not a use-after-free, and an
`x = NULL` written after a release is redundant rather than load-bearing.
`_setup_app` reads exactly that way and was audited as a UAF twice before
this was written down. The one case where it does *not* hold is an object
someone else still holds a reference to — there the pointer survives the
call, which is the intended meaning.

## Preparing a job (`pmix_server_setup.c`)

Everything here runs before a job's processes do. Three things in it are
easy to get wrong and were.

**A payload that lives in the caller's info array must be borrowed, not
loaded.** `PMIX_LOAD_BUFFER` does not copy: it points the buffer at the
payload it is handed and then NULLs the source pointer and zeroes the
size. `_register_resources` used it on the `PMIX_GROUP_JOB_INFO` byte
object, which sits inside `cd->info` — the host's own array, which the
host owns and keeps valid until our callback fires. So the handler
emptied the host's info element (a second registration with the same
array then silently found no job info) and leaked the blob, because the
buffer is never destructed — and destructing it would have been worse,
freeing memory the host still owns. Use
`PMIX_LOAD_BUFFER_NON_DESTRUCT` and do not destruct, the same bargain
`_mdxcbfunc` makes with `xfer`.

**An unpack loop that ends on `PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER`
must not report it.** Running the buffer dry is how the job-info walk
*finishes*, and that status was still in `rc` when the handler drove the
completion — so every registration carrying job info told the host it had
failed, and the blocking form returned the error instead of
`PMIX_OPERATION_SUCCEEDED`. The handler now keeps the status it reports
in a variable of its own that records the *first* failure, since the
transient `rc` of the last sub-operation is not the result of the call
either: a later success used to erase an earlier error just as readily.

**The global data cache appends, so deregistration has to clear every
match.** `_register_resources` adds a `pmix_kval_t` to
`pmix_server_globals.gdata` for any key that is not one of the four group
keys, without checking whether that key is already there — so a host that
re-registers a key to update its value leaves two entries, and
`gds/hash` walks the list in order when it seeds a namespace, which makes
the *later* one the one in effect. `_deregister_resources` stopped at the
first match, so it removed the shadowed entry and left the live one: the
deregistration silently did nothing. It now clears every entry carrying
the key, which is what the man page ("each matching entry") requires.

**A request element carrying a data array is a qualified removal, and the
two kinds of member in it do different things.** `PMIX_NODEID` and
`PMIX_HOSTNAME` are *identifiers*: they choose which entries the request
applies to, and an array carrying none applies to every entry with that
key. Anything else is a *target*: it chooses elements to remove from
inside those entries, matching an element directly or matching one that
contains it — which is how a `PMIX_FABRIC_DEVICE`, whose own array
carries the device's name and id, is named by either of them. An array
with identifiers and no target removes the whole entry. Removing the last
element an entry described removes the entry too, rather than leaving a
husk naming a node and nothing else, which would seed every namespace
registered afterwards with it. Before this, the walk matched on the key
alone, so the man page's own example — one node's fabric device — deleted
every node entry in the cache.

**What no version of this can do is retract data already handed out.**
`gdata` is copied into a namespace's hash tables once, when that
namespace is first registered (`hash_cache_job_info`, guarded by the
per-namespace `gdata_added`), and nothing re-reads it afterwards. So a
deregistration governs the namespaces registered *after* it and leaves
every running client's copy in place. Closing that needs a
delete-a-key entry point the `gds` module struct does not have, and it
cannot be built the obvious way for `shmem3`, whose lock-free read path
is the reason it is fast. See `docs/todo.rst`.

**The two resource calls once carried a second initialization screen.
They no longer do, and neither does anything else.**

`_register_resources` appends to `pmix_server_globals.gdata` and
`_deregister_resources` walks it. That list used to be unwalkable until
`pmix_server_initialize()` constructed it, because `PMIX_LIST_STATIC_INIT`
left the sentinel's `next` and `prev` NULL — so a client reaching either
one was answered `PMIX_SUCCESS` and then took a SIGSEGV on the progress
thread with the call already returned. The macro now points a static
sentinel at itself, which makes the append and the walk find an empty
list, so the screen has nothing left to prevent.

`PMIx_server_setup_application` and `_setup_local_support` look like they
want the same screen and must not have it. **A launcher that came up
through `PMIx_tool_init` is a legitimate caller.** `PMIx_tool_init` opens
`pmdl` unconditionally and `pnet` for a launcher, and says why at the
site — "we might need them if we are asking a server to launch something
for us". PRRTE's `prun` reaches `PMIx_server_setup_application` from
`prun_common.c` that way and never calls `PMIx_server_init` at all, so
adding the screen turned every `prun` launch into `PMIX_ERR_INIT`. The
frameworks already answer this correctly one level down and per role:
`pmix_pmdl_base_harvest_envars` returns `PMIX_ERR_INIT` when `pmdl` was
never opened, so a plain client gets an honest status *through its
callback* while a launcher gets a real answer. Do not "unify" these four.

The forked cases in
[`test/unit/server_setup.c`](../../test/unit/server_setup.c) pin both
halves: the two resource children die on signal 11 against an unfixed
library, and the two setup children assert the call is **accepted** and
its callback fires — deliberately not asserting the status it carries,
which depends on the caller's role.

**`PMIx_Data_array_create()` is two allocations and reports only the
first.** It hands back a non-NULL `pmix_data_array_t` whose `size` is the
count asked for and whose `array` is **NULL** when the element block
could not be had — `pmix_bfrops_base_tma_data_array_construct` assigns
`p->size` before it tries the block and has no way to report the
failure. `prune_entry` tested the descriptor alone and then wrote through
`darray->array`, so an allocation failure there was a NULL dereference
rather than the `PMIX_ERR_NOMEM` it meant to return. Test both.

**A `pmix_value_t` that is about to be filled in by `PMIX_VALUE_XFER`
must be zeroed first.** The transfer sets `p->type` from the source
*before* it fills the union, and every copy helper it dispatches to —
`copy_pinfo`, `copy_coord`, `copy_geometry`, `copy_device`,
`copy_devdist`, `copy_endpoint` — returns its out-of-memory status
**without** writing through the destination pointer. (`copy_darray` is
the exception: it assigns `*dest = NULL` first.) So a raw `malloc`ed
destination came out of a failed transfer with a pointer-backed type
sitting over whatever the heap happened to hold, and the value destructor
then freed that address. `_register_resources` uses `calloc` for exactly
that reason.

**The helper APIs are pass-throughs, so the public entry point is the
only place their arguments get screened.** `PMIx_generate_regex` /
`_ppn` hand `input` and `regexp` straight to a `preg` component, and
`preg/raw` `strncmp`s the one and writes through the other without
looking; `PMIx_server_generate_locality_string` / `_cpuset_string` hand
theirs to hwloc, which reports a bad cpuset *by writing NULL through the
output pointer* and therefore cannot be the code that screens it. All
four took the library down on a NULL. The `regex2` pair always screened
its arguments here; the others now match it. (`PMIx_server_generate_cpuset`
is the exception that needs nothing: `pmix_hwloc_parse_cpuset_string`
screens both of its arguments and says so.)

**And the group arrays a host registers need the same shape screen the
group collective applies to the ones a client sends.** The
`PMIX_GROUP_INFO` / `PMIX_GROUP_INFO_ARRAY` and `PMIX_GROUP_ENDPT_DATA`
arms read `value.data.darray` — and, inside an endpoint array,
`value.data.proc` and `value.data.scope` — on the strength of the key
alone. `pmix_server_valid_darray` is that screen, shared with
`pmix_server_group.c` through `pmix_server_ops.h`; positional element
types still need checking by hand, since the array being of the right
element type says nothing about what a given element carries.

One thing to know before writing a host against this: the array is
`pmix_server_build_proc_info()`'s, in
[`pmix_server_fence.c`](pmix_server_fence.c) — the
contributor's `PMIX_PROCID`, then the `PMIX_DATA_SCOPE` its remaining
elements are to be stored at — contributed to the construct as
`PMIX_PROC_INFO_ARRAY` and relabelled by the host when it hands each
contribution back through this API. `pmix_common.h` described the
attribute as a `pmix_byte_object_t` until August 2026; that was the
shape of a group-construct exchange the library stopped performing
several releases ago, and nothing in the tree had produced or consumed
it since. `PMIX_GROUP_JOB_INFO` immediately below it *is* a byte object
and is read as one.

## The collective-tracker engine (fence / connect / disconnect)

All three of these collectives share `pmix_server_trkr_t` and the engine
in `pmix_server_fence.c`. A tracker is keyed either by an `id` string or
by the tuple `{sorted participant set, cmd type}`. **Nothing in the tree
passes an `id` today** — `pmix_server_fence.c` and
`pmix_server_connect.c` are the only callers and both pass NULL — so the
whole `NULL != id` branch of `pmix_server_get_tracker` and
`pmix_server_new_tracker` is unexercised by any test or any run. Read it
as a facility awaiting a user, not as working code: its participant-merge
arm, for one, would `memcpy` from the NULL `trk->pcs` of an id-keyed
tracker created with no procs.
`pmix_server_get_tracker` goes through `pmix_server_globals.collectives`
one by one, and compares participants as sets (`same_participants()`): the
order does not matter, nor how often a list names a proc, but each has to
name every proc the other does;
`pmix_server_new_tracker` creates one, **copies** the participant array
into `trk->pcs` (it does not take ownership of the caller's `procs`),
appends the tracker to `collectives`, and walks the participating
nspaces to compute `nlocal` (expected local contributors), `local` (all
participants are local), and `def_complete` (every participating nspace
has been registered, so `nlocal` is final).

Each contributing client's `pmix_server_caddy_t` is appended to
`trk->local_cbs` (with **no** extra retain — the list borrows the
switchyard's reference). Completion is the single predicate
`pmix_server_trk_complete` (`pmix_server_fence.c:1189`):

```
def_complete && (len(local_cbs) - nduplicate + len(departed)) >= nlocal
```

`departed` holds local participants whose connection dropped **before**
contributing. **A rank is counted once, however many calls it makes.**
`pmix_server_trk_join` compares each contribution's `pmix_rank_info_t` -
shared by every connection of a rank - with the caddies already on
`local_cbs`, and counts a match in `nduplicate`. The repeat caddy stays on
`local_cbs` and is answered with the rest. This used to be done only for
a rank that had lost its connection and come back, so an ordinary second
`PMIx_Fence_nb` or `PMIx_Connect_nb` from one rank stood in for a rank
that had not called: a fence went up without it, and a connect naming
another job went to the host before that job had called.
`grp_member_joined` does the same for the group engine, whether or not
the block's definition is complete yet. It also releases a call the rank
made on a connection that has since closed - except the one that took the
block to the host (`blk->host_trk`), whose participants the host was given
and may read until it answers. `test/unit/collective_repeat.c`
and the repeat cases in `test/unit/server_group.c` cover them.
Participation is tracked **by identity**: a peer that
already contributed (is on `local_cbs`) is never moved to `departed`, so
its loss can neither complete the collective early nor discard its data.

**`departed` means gone for good, not finalized.** A rank becomes
departed in exactly two ways: its connection drops without a finalize,
or the host deregisters it (`PMIx_server_deregister_client`, which a host
calls once the process has terminated, finalized or not). Both go
through one routine, `pmix_server_rank_lost()` in
`pmix_server_registration.c`, which records the rank on every in-flight
tracker's `departed` (through `pmix_server_trk_proc_lost` and
`pmix_server_grp_proc_lost`) **and** takes it out of `nlocalprocs` - the
count a whole-namespace (`PMIX_RANK_WILDCARD`) collective started later
waits for. `pmix_rank_info_t::lost` makes it happen once, whichever of
the two arrives first.

They arrive in either order, and that is the trap. A host reaps a dead
process and deregisters it, and that can land before the server has read
the closed socket - after which `remove_client` closes the socket itself,
so `lost_connection` never runs for it. `remove_client` used to account
for nothing there: it set `peer->finalized`, which is the one flag that
makes a loss read as an orderly exit, so the rank stayed an expected
participant for the rest of its job. The survivors' next whole-job fence
- the one in `MPI_Finalize`, for a ULFM application - waited for it
forever. `test/unit/rank_lost.c` covers both orders.

A departed rank leaves `nfinalized` too (or is never added to it), so
`nlocalprocs == nfinalized` keeps meaning "every remaining local process
has finalized". When `lost_connection` decremented `nlocalprocs` and the
deregistration that followed counted the same rank finalized, that
equality was reached a finalize early, or never.

**A departed rank can come back, and must be counted back in.** A host
restarts a process under its old rank - registering it again, after a
deregistration or not, or just handing it the rank through
`PMIx_server_setup_fork` and letting it connect on the old entry.
`pmix_server_rank_returned()` puts it back into `nlocalprocs`, from
`_register_client` and from both accept paths in
`ptl_base_connection_hdlr.c`; a rank re-registered after a deregistration is
recognized by the namespace's `departed` list, which it also leaves, so a
request for its data stops being answered "not found". Collectives in
flight are not changed, since the new process may never join them; if it
does, `pmix_server_trk_join` (and `grp_member_joined`) count its
contribution exactly once - off `departed`, in from the tracker's
`excluded` list (ranks a count left out because they were lost), or as a
duplicate (`nduplicate`) of a contribution its lost connection already
made. A count leaves a lost rank out however the collective names it:
`pmix_server_count_local_participants` used to count a lost, not yet
deregistered rank that a collective named individually. A process that
execs does not come back - the program it becomes finds no identity and is
a singleton. Covered by `test/unit/rank_lost.c` (the fence family) and the
returning-member cases in `test/unit/server_group.c`; in each, the returned
rank calls before a live one, which is when an unfixed library completes
short.

**A rank that contributed and was then lost is counted when the count is
settled.** The count leaves a lost rank out (onto `excluded`), and a loss
never removes a contribution, so a rank that called while the count could
not be settled yet - a rank it names not registered, a namespace not yet
known - and was lost before it was, had its contribution on `local_cbs`
and no place in `nlocal`. It filled the slot of a rank that had not
called. `pmix_server_trk_count_nspace` and `check_definition_complete`
now take such a rank back off `excluded` and count it. Covered by the
"lost before count" cases in `test/unit/rank_lost.c` and
`test/unit/server_group.c`.

**A finalize is not a departure.** The peer-keyed entry points,
`pmix_server_trk_peer_lost` and `pmix_server_grp_peer_lost`, return
immediately for a peer with `finalized` set, and `lost_connection` does
not call `pmix_server_rank_lost` for one. A rank that dropped its socket
by calling `PMIx_Finalize` is still expected: `nlocalprocs` is
deliberately *not* decremented for it and its peer object is tombstoned
rather than retired, so it can `PMIx_Init` again and contribute.
Counting it in `departed` as well counts the rank twice and lets a
collective complete without it — which is how a client cycling
init/finalize (MPI Sessions) desynchronized its fence sequence by whole
cycles (#4113). Only the host's deregistration ends such a rank.

**`pmix_server_trkr_t::lock` is dead.** `tcon` constructs it and `tdes`
destructs it, and nothing anywhere in the tree waits on it or wakes it —
the header comment calling it a "flag for waiting for completion"
describes an arrangement that does not exist. A collective's participants
are answered through the caddies on `local_cbs`, never by a lock. It is
the same shape as `pmix_peer_events_info_t::enviro_events` and
`pmix_iof_req_t::flags`: written (here, constructed) and never read. Do
not build anything on it, and do not read its presence as evidence that a
blocking waiter exists somewhere.

**The tracker lifecycle contract (memorize this — it is the source of
the trickiest bugs):**

- A tracker's `PMIX_NEW` reference is the *only* reference; being on the
  `collectives` list is **not** a refcount.
- The tracker destructor `tdes` (`pmix_server_classes.c:93`) `PMIX_LIST_DESTRUCT`s
  `local_cbs` — thereby releasing every contributor caddy — but it does
  **not** unlink the tracker from `collectives`.
- Therefore the *only* correct teardown is: cancel any armed timer,
  `pmix_list_remove_item(&pmix_server_globals.collectives, &trk->super)`,
  then `PMIX_RELEASE(trk)` — exactly once. The canonical completion
  paths (`_mdxcbfunc`, `_cnct`/`_discnct` in `pmix_server_op_replies.c`)
  do this.
- **Never `PMIX_RELEASE` a tracker that is still linked in `collectives`**
  (dangling pointer → UAF on the next sweep), and **never release a
  tracker whose `local_cbs` still holds a caddy that the switchyard will
  also release** on a non-SUCCESS return (double free). When a host
  up-call is rejected, remove the current `cd` from `local_cbs` *before*
  returning the error, as the connect host-error path at
  `pmix_server_connect.c:421-434` demonstrates. Those paths also set
  `cd->trk = NULL`, which is a no-op: nothing in the tree ever assigns
  `pmix_server_caddy_t::trk` a non-NULL value, so `cddes`'s release of it
  is unreachable too. Removal from `local_cbs` is what does the work.

**A completion loop owes a reply to *every* caddy on `local_cbs`, and the
status it packs must survive the loop.** The three fence-family
completions (`_mdxcbfunc`, `_cnct`, `_discnct`) walk `local_cbs` packing
one reply per participant, and both halves of that were wrong:

- **Leaving the loop on a per-participant failure hangs the rest.** The
  timer was cancelled at the top and the tracker release at the foot
  frees the remaining caddies without a reply, so nothing in the tree
  will ever answer them. This is the fence-family twin of the group rule
  below ("detaching only the caller's and releasing answers that one
  client and silently frees the other N-1"). Serve the next participant
  instead: `continue` where the reply cannot be built, and — in `_cnct`,
  where the failure is per-participant job-info assembly rather than the
  status pack — hand *that* client the error and carry on.
- **`PMIX_GDS_MARK_MODEX_COMPLETE` assigns the variable it is given.**
  `_mdxcbfunc` passed it the same local that held the collective's
  status, one line after packing it, so every participant after the
  first was told a failed fence had succeeded. `gds/hash`'s entry point
  is a no-op returning `PMIX_SUCCESS`, so this fired on every ordinary
  server rather than in some corner. Keep the collective's status in a
  variable nothing else writes; use the pack-status local for the macro.
  Covered by `test/unit/server_fence.c`, whose two-participant case
  reads back what was queued for each.

The completion status is recorded into the tracker's info array by
`pmix_server_set_collective_status`, which locates the
`PMIX_LOCAL_COLLECTIVE_STATUS` slot **by key, never by position** —
connect appends per-participant endpoint info and job-level info *after*
that slot, so a positional write would clobber it. For the key to name one
slot, a participant's own entry under it has to be removed on arrival
(`pmix_server_is_collective_key()`): the caller's entries come first in the
array, so theirs would be the one found.

**Every collective upcall names who took part.** Just before each
`fence_nb`, `connect`, `disconnect` and `group` upcall (nine tracker sites
across `pmix_server_fence.c`, `pmix_server_connect.c` and
`pmix_server_registration.c`; three group sites through
`grp_set_participants()`), `pmix_server_set_participants()` puts
`PMIX_LOCAL_PARTICIPANTS` in the info array: the procs whose calls are on
`local_cbs` (for a group block, on each per-call tracker's), sorted, each
once, and a namespace all of whose local procs called given once as
`PMIX_RANK_LOCAL_PEERS`. It replaces any copy a caller sent, and goes
ahead of the trailing seeded slots (`PMIX_SORTED_PROC_ARRAY`,
`PMIX_LOCAL_COLLECTIVE_STATUS`) so those keep their places. A new upcall
site must call it too. The other direction is
`PMIX_COLLECTIVE_NONPARTICIPANTS`, which `_grpcbfunc` takes from the
host's group completion and appends to each participant's construct
reply - after the status alone when the construct failed - where
`construct_cbfunc` reads it if it is there. See
`docs/how-things-work/collectives/local_participants.rst`.

**A collective that runs out of time goes up as it stands.** When a
local timer fires (`fence_timeout`, connect's `collective_timeout`,
`group_timeout`) or the host calls `PMIx_server_collective_expire`, a
collective still collecting is handed to the host now -
`pmix_server_trk_expire` for a tracker, `grp_expire_block` for a group
block - with `PMIX_ERR_TIMEOUT` set as its local status and the
participants it has. Only when there is no host entry point to call (or a
strictly local fence) does it fail locally, as everything used to. The
`expired` flag on the tracker and the block then refuses a later caller
with `PMIX_ERR_TIMEOUT` (`pmix_server_fence`, both connect handlers,
`get_tracker` in the group code) rather than adding it to a collective
the host already has. The departed policy in `forward_to_host` is
skipped for an expired block: the host decides. A host must not complete
a `PMIX_ERR_TIMEOUT` collective as a success - `test/simple/simptest.c`'s
group entry point ignored the local status and did exactly that - while
`PMIX_ERR_LOST_CONNECTION` on a fault-tolerant construct is a degraded
success, not a failure.

**Finishing a tracker's definition is per-tracker, and adds to the
count.** `_register_nspace` and `_register_client` walk every incomplete
tracker when a registration lands, and both halves of that walk were
shared state when they should not have been. `all_def` - "are all of this
tracker's namespaces registered" - was initialized above the loop, so one
tracker naming a namespace we had not been told about left every tracker
behind it in the list marked incomplete, and whether a collective
completed depended on its position in `collectives`. And the
`PMIX_RANK_WILDCARD` arm *assigned* `trk->nlocal` where
`pmix_server_new_tracker` accumulates it, so a fence naming two wildcard
namespaces kept only the last-registered one's count: it went up to the
host as soon as that many local procs had contributed, and the rest
arrived to find the tracker gone and hung on a fresh one nobody would
complete. The count is now accumulated, guarded against double-counting by
the namespace's *previous* `nlocalprocs` - `SIZE_MAX` there is exactly the
question "could `new_tracker` have counted this one already?", since it
counts a namespace only when the count is known and every tracker on the
list predates this call. Both are covered by `test/unit/server_fence.c`.

**Every collective owes `PMIX_TIMEOUT` a local timer, because the host
cannot supply one.** The attribute is documented as bounding the whole
operation, and the directives do reach the host in `trk->info` - but only
once the collective is complete enough to be handed up. Until the last
local participant contributes, the host has never heard of the request,
so the case the attribute exists for (a participant that never arrives)
is exactly the case only we can bound. Fence and connect always armed
one; disconnect did not, and hung its callers forever on a missing
participant. `test/simple/simptimeout.c` covers all three, driven under
`simptest`.

Timers are armed with `PMIX_THREADSHIFT_DELAY(trk, ..._timeout, secs)`
guarded by `!trk->event_active`, and the fence family does **not** add a
retain when arming (the collectives-list reference is the sole
reference; completion cancels the timer before releasing). Follow the
fence pattern precisely — arming a timer with an unbalanced `PMIX_RETAIN`
or without the `event_active` guard leaks the tracker. A timeout handler
that has to tear the tracker down itself (no completion function was ever
attached) is bound by the same rule as everything else here: **unlink
from `collectives` first, then release.**

**Cancel the timer before the host up-call, at every site that makes
one.** `pmix_server_fence` does, and says why at the call site: once the
tracker is in the host's hands our timeout and the host's completion race,
and the host can return a tracker we already released. That cancel is
about *ordering* and is still owed at every up-call site;
`pmix_server_execute_collective` does it.

**The destructor is the backstop, not the ordering rule.** `tdes` deletes
an armed timer before freeing the tracker, so a path that tears one down
without completing it can no longer strand the event. It has to: the
teardown path does not complete what it destroys.
`PMIx_server_finalize` runs `PMIX_LIST_DESTRUCT` over
`pmix_server_globals.collectives` outright, and the event base outlives
that by a good distance — `PMIx_Progress_thread_stop` at the top of
`server_teardown()` only stops the loop, and the base is not freed until
`pmix_progress_thread_stop()` drops the last reference inside
`pmix_rte_finalize()`, several stanzas further down. So between those two
points libevent's timer heap held a pointer into a freed tracker, and
`event_base_free()` walks that heap calling `event_del()` on every entry
it finds. A host that finalizes while a `PMIX_TIMEOUT` collective is
still waiting on a participant reached it directly. The same backstop
covers the lost-connection sweep in
`src/mca/ptl/base/ptl_base_sendrecv.c`, which has never cancelled and is
reached precisely when a timer is most likely to be armed.

This is why `tcon` `memset`s `t->ev`: the guard on `event_active` is what
keeps the destructor from handing libevent an event that was never
assigned, and zeroing the member is what keeps that guard from being the
only thing standing between us and a garbage `ev_base` pointer.

**A handler that creates a tracker owes the collective a completion on
every path out.** Returning an error after `pmix_server_new_tracker` has
run — but before this caddy has been appended to `local_cbs` — answers
this caller through the switchyard and leaves the tracker parked on
`pmix_server_globals.collectives` with nothing in the tree that will ever
complete it. Any participant that contributed ahead of the failure waits
in its collective forever, and a later call over the same participant set
finds and reuses the stranded tracker along with whatever half-assembled
info was left on it. `pmix_server_disconnect` has no such window: it
appends the caddy on the line after it obtains the tracker.
`pmix_server_connect` does, because the optional endpoint and job-info
blocks were threaded in between the two, and its four error arms there
now drive `cbfunc(rc, trk)` — which replies to every caddy on
`local_cbs`, unlinks the tracker and releases it. There is no detach to
do first, precisely because this caddy never joined. Covered by
`test/unit/server_connect.c`, whose case drives the handler with
`pmix_server_cnct_cbfunc` rather than an inert stub — a stub cannot tear
a tracker down, so it cannot tell the two behaviors apart — and holds the
length of the collectives list against itself across the call.

**Driving a tracker's completion claims it — `trk->completion_fired` says
so.** `host_called` covers only the handoff to the host. A collective the
host never sees — a strictly local fence is the *ordinary* case under
`fence_localonly_opt`, and two error paths deliberately set `host_called`
back to false — is finished by calling the tracker's own completion
function, and every call site says the same reassuring thing: "the
modexcbfunc thread-shifts the call prior to processing, so it is okay to
call it directly from here." That is true about re-entrancy and
misleading about lifetime. The shift means the tracker is still on
`pmix_server_globals.collectives` when the call returns, and still
answers `pmix_server_trk_complete()` — `local_cbs` is drained by the
handler and by nothing earlier. So for that window the tracker looks, to
anything walking the list, exactly like a collective that is complete and
unclaimed.

Two handlers for one tracker is a double free: each unlinks it from
`collectives` and releases it, so the second reads and re-releases freed
memory and unlinks through freed links. The list corruption outlives the
event, and the abort usually lands much later — commonly in
`PMIX_LIST_DESTRUCT(&pmix_server_globals.collectives)` inside
`PMIx_server_finalize`, which is why openpmix#4112 reads as a teardown
bug. The trigger is routine: four ranks finalize right after a fence, so
a dropped socket reaches the sweep while the fence's own completion is
still queued.

The flag is set in `pmix_server_modex_cbfunc`, `pmix_server_cnct_cbfunc`
and `pmix_server_discnct_cbfunc` — one choke point per family, right
before the thread-shift — rather than at the dozen sites that drive a
completion, so a new site cannot forget it. It is set only once the shift
is certain: the `PMIX_NEW` failure returns above it leave the tracker
unclaimed, which is what lets a later sweep still rescue it. Everything
that can reach a tracker honors it: the lost-connection sweep, both
collective timeouts (a timer whose event is already queued fires even
though every handoff deletes it), and `pmix_server_get_tracker`, which
must refuse to join a new contributor to a dying tracker — that caddy
would be freed with the tracker and never answered, hanging a client
whose only mistake was to call its next collective promptly.

**`pmix_server_execute_collective` is the fourth up-call site, and it owes
everything the other three do.** It is what fires a collective that a late
`register_nspace` or `register_client` has just unblocked, and it had none
of the discipline its siblings carry: it never cancelled the timer, never
set `host_called`, never checked the host entry point was non-NULL (a
comment claimed `pmix_server_new_tracker` had done so - it does not), and
discarded the host's return value entirely, so a refusal left every
participant blocked forever on a tracker stranded on the `collectives`
list. Its own pack failures returned the same way. A collective reached
through this path has no switchyard caddy to hand back - every caddy on
`local_cbs` is already the tracker's - so the way to fail it is to drive
the completion function with the error, which replies to each participant
and tears the tracker down. That is what `pmix_server_fail_collective` is
for.

**Every up-call site owes the same five things, and the way to be sure is
to call `pmix_server_fail_collective`.** There are now four places that
hand a tracker to the host - `pmix_server_fence`, the two handlers in
`pmix_server_connect.c`, `pmix_server_execute_collective`, and
`pmix_server_trk_peer_lost`. Each owes: a screen on the host entry point
being non-NULL; the local-phase timer cancelled first; the modex bucket
built (fence only); `PMIX_OPERATION_SUCCEEDED` treated as a *success*
that says the host will not call back, so this site owes the replies; and
a failure return answered by driving the completion rather than releasing
the tracker. A tracker simply unlinked and released answers nobody - the
caddy destructor sends nothing - so every participant parked on it sits
in its collective until the job is killed.

`pmix_server_trk_peer_lost` was the site that had none of them: it
up-called with `NULL` data (so a `PMIX_COLLECT_DATA` fence lost this
node's contribution outright whenever a participant died before
contributing - the survivors' committed values were never circulated, and
the remote ranks, which know nothing of the loss, saw a fence complete
with those keys simply absent), read `PMIX_OPERATION_SUCCEEDED` as a
failure, and answered any failure by unlinking and releasing. Duplicating
the arms is what let them drift, which is why the helper is now exported
rather than static to `pmix_server_registration.c`.

**One namespace is counted into a tracker exactly once, and
`trk->nslist` is the ledger.** `nlocal` is the number of local
participants a collective waits for, and `pmix_server_trk_complete`
compares a *count* of contributions against it without asking which
ranks they came from - so any error in `nlocal` is silent. Undercount
and the collective goes to the host early, with the stragglers' data
never reaching the exchange and the stragglers themselves left on a
fresh tracker that the job's next collective over the same participant
set merges into. Overcount and it waits forever.

Three paths can learn that a namespace has local participants:
`pmix_server_new_tracker`, `_register_nspace` and `_register_client`.
All three now go through `pmix_server_trk_count_nspace()`, which is
all-or-nothing and idempotent: it counts a namespace only when it can
count it in full (every client registered, or a wildcard whose
`nlocalprocs` is known), and records it on `trk->nslist` so no other
path counts it again. A namespace it cannot settle yet is left off the
list and the tracker is marked definition-incomplete, so a later path
retries.

The three ways this went wrong, all producing the same silent short
collective:

- **A namespace we have never heard of** cannot be told apart from one
  that has no local procs, so `new_tracker` assumes the latter - and used
  to mark the tracker definition-complete anyway. Both registration paths
  then skipped it, because both skipped a `def_complete` tracker. The
  assumption is now *repaired* rather than avoided: the same counter runs
  again when that namespace registers and when one of its procs
  contributes (`pmix_server_trk_join`), either of which proves it wrong
  in time. Only a tracker that is `host_called` or `completion_fired` is
  past repair, and that is what those paths now skip on.
- **A namespace still registering its clients** had its already-registered
  ranks skipped by `new_tracker` (which waited for "all registered"),
  while `_register_client` only ever added the one rank it was
  registering - so a rank registered before the tracker existed was
  counted by nobody.
- **Counting in two places at once** is the overcount: `_register_client`
  incremented per rank without recording the namespace, so the
  namespace-keyed counter could add the same rank again and the fence
  would hang. That is why there is one counter and one ledger.

Symptoms to recognize: `PMIX_ERR_NOT_FOUND` from a `PMIx_Get` for a key
a collect-fence should have delivered, and `PMIX_ERR_INVALID_ARG` from a
later fence over the same participant set (the straggler's tracker has
its `collect_type` flipped to `PMIX_COLLECT_INVALID`). It shows up
against an *older* client, whose different startup timing widens the
window, which is why the cross-version CI job is where it was caught.

**A tracker the host already owns must not be *modified* either.**
`pmix_server_connect` assembles the request between the tracker lookup
and the `local_cbs` append: it drains the client's optional trailing
blobs and adds this rank's own contribution - unless a call of the rank is
on the tracker already, which brought it - both through `add_trk_info`,
which moves `trk->info` to a larger array and frees the old one. That
array is the one this server passed to `pmix_host_server.connect`, and
the host may read it until it calls back - so a late contributor freed
it underneath the host. Worse, a failure anywhere in that stretch jumps
to `trkerr`, which clears `host_called` and drives the completion:
replies go out, the tracker is unlinked and released, and the host's
eventual callback then runs `pmix_server_cnct_cbfunc` on freed memory.
`test/unit/server_connect.c` reproduces that as a SIGSEGV. Hence the
`if (!trk->host_called)` wrapper around the whole assembly. A late
contributor loses nothing by being skipped: its contribution is built
from `cd->peer->info`, and every connection of a rank shares its
`pmix_rank_info_t`, so it is exactly what the rank already sent.

**A tracker the host already owns must not be completed again.**
`pmix_server_get_tracker` matches on the participant set and the command,
and `completion_fired` is the only state it refuses. That leaves the
window between `fence_nb` returning and the host calling back - the
length of a global barrier - during which the tracker is on the list,
`host_called`, and joinable. A contribution arriving in that window is a
routine event: a rank that already called in calling again after it
reconnected, or a second `PMIx_Fence_nb` over the same set issued before
the first resolved. `pmix_server_trk_complete()` then answers "yes" again
(the repeat call is not counted, but the count it compares already
sufficed), and the handler
handed the host *the same tracker pointer* a second time. The host then
has two operations outstanding against one `cbdata` and completes both:
the first reply run unlinks and releases the tracker, and the second runs
`pmix_server_modex_cbfunc` on freed memory. Hence the `!trk->host_called`
test guarding the completion block in `pmix_server_fence` and in both
`pmix_server_connect.c` handlers; the late caddy needs nothing beyond
being on `local_cbs`, which the pending completion drains. The two sites
in `pmix_server_registration.c` are covered already - both skip a tracker
whose `def_complete` is set, which a `host_called` tracker necessarily
is. `test/unit/server_fence.c` pins this with a host stub that *accepts*
the operation; a declining stub tears the tracker down on the spot and
cannot reach the state at all.

**A successful unpack has filled every element it was asked for.** The
count passed to `PMIX_BFROPS_UNPACK` must equal the count that was
packed, and `pmix_bfrops_base_unpack` refuses a buffer holding fewer -
zero included - with `PMIX_ERR_UNPACK_FAILURE` and nothing unpacked (see
"`*num_vals` is the number of values the caller expects" in
[`../mca/bfrops/base/AGENTS.md`](../mca/bfrops/base/AGENTS.md)). So a
handler does not read `cnt` back after the unpack, and a `cnt = 1`
unpack into an uninitialized local cannot succeed without writing it.

It did not always: the driver used to unpack a short array as far as it
went and report success with `cnt` lowered. Fence, connect and group
read the count back to catch that; abort, publish, lookup, spawn, get,
query, the event and IOF commands, log, alloc, job control, monitor and
fabric did not, and used the elements that were never written - an
empty nspace, which `PMIX_CHECK_NSPACE` reads as a *wildcard*, or a
default-constructed info - or a count the unpack never set. The read-backs
were removed with the fix, which covers every handler at once.

What a handler still owes is the other half: **a guarded unpack demands a
guarded pack.** An entry packed with a count of zero cannot be unpacked,
so where a command's array may be empty, both the client's pack and the
handler's unpack are skipped on the count. Every PMIx client back to
v3.2 packs each array in one call and skips an empty one.

**Never build the modex bucket anywhere but `pmix_server_collect_data`.**
`pmix_server_execute_collective` used to assemble it inline, and the copy
had drifted: it shipped the bare collect-type byte plus rank blobs with
neither the compression flag nor the enclosing byte object that
`pmix_gds_base_store_modex` unpacks, and it packed with the first
participant's `bfrops` module rather than `pmix_globals.mypeer`'s. So
every fence that had to wait on a registration handed the host a blob no
receiving server could parse - invisible to `make check`, because a
single-node run never defers a fence. The per-rank de-duplication that
copy carried now lives in `pmix_server_collect_data`, where both callers
get it: two caddies of one rank - a second call, or a call made again
after the rank reconnected - share its `pmix_rank_info_t`, so identity
of `&peer->info->pname` is what tells them apart.

**A tracker handed to `PMIX_EXECUTE_COLLECTIVE` crosses an async hop, so
the caddy takes a reference.** `pmix_trkr_caddy_t` used to carry a bare
pointer, and anything that ran between `pmix_event_active` and the
handler - a departing participant completing the collective, a timeout -
could release the tracker underneath it. The caddy now retains and its
destructor releases. As with the dmodex tracker, **the reference keeps the
object alive but does not put it back on the `collectives` list**, so
`pmix_server_execute_collective` still asks `collective_is_pending` before
acting on it, exactly as `_process_dmdx_reply` asks `tracker_is_pending`.

**Read `PMIX_TIMEOUT` into a variable of the width you ask for.**
`PMIx_Value_get_number(value, dest, type)` writes exactly `sizeof(type)`
bytes through `dest`. Handing it `&tv.tv_sec` while asking for
`PMIX_UINT32` therefore fills four bytes of a `time_t` — the low half on
a little-endian host, which happens to work, and the high half on a
big-endian one, which multiplies every timeout by 2^32. Convert through a
`uint32_t` of its own and assign. The fence, connect and get handlers all
do this now; `pmix_server_group` always did.

**The modex blob handed *up* to the host belongs to the host.**
`pmix_server_fence` unloads the assembled bucket into a bare `char *data`
and passes it to `pmix_host_server.fence_nb`; so does
`pmix_server_execute_collective`. Neither frees it, and that is not an
oversight to "fix": the request direction carries no
`(release_fn, release_cbdata)` pair the way the reply direction does, and
a host is entitled to park the pointer and read it later from another
thread — `fencenb_fn` in `test/simple/simptest.c` does exactly that — so
freeing it on return would be a use-after-free. Ownership transfers on
the call, and `pmix_server_fencenb_fn_t` in `include/pmix_server.h` now
says so, as does the
[`pmix_server_module_t(5)`](../../docs/man/man5/pmix_server_module_t.5.rst)
man page. It did not until August 2026, and both in-tree hosts leaked it:
PRRTE still does ([prrte#2649](https://github.com/openpmix/prrte/issues/2649)),
and `simptest` was the reason a naive valgrind run of the simple suite
showed a per-fence leak here. `simptest` now hands it back through the
release function the modex callback takes — which is the point worth
carrying: `pmix_server_modex_cbfunc` only thread-shifts, so a host cannot
free the blob when that callback returns either.

**`pmix_cb_t::copy` is advisory and no fetch honors it.** Several sites
here set `cb.copy = false` with a comment about letting the GDS return a
pointer into local storage; `gds/hash` marks the parameter unused and
`pmix_hash_fetch` allocates a fresh `pmix_kval_t` for every value it
returns. So `PMIX_LIST_DESTRUCT(&cb.kvs)` is always correct and never
drops a reference the datastore still holds. Do not "optimize" a caller
on the theory that `copy = false` handed back a borrowed pointer.

**`cb.info` is inert on a fetch too**, and that is what makes
`check_req` safe: it re-runs `_satisfy_request` against a stack
`pmix_server_caddy_t` holding nothing but the requester's peer, so the
directives the requester sent are not carried into the second fetch.
Neither `gds/hash` nor `gds/shmem3` reads the member. Sites set it
because the signature has it, not because anything downstream looks. A
component that starts honoring a fetch qualifier would have to fix the
deferred path at the same time — `req->lcd->info` is where those
directives still live.

**That peer has to be the requester's, not `pmix_globals.mypeer`.**
`_satisfy_request` packs its answer with the caddy's peer - the datastore
assembler packs the proc and each value with it, and the byte object
around them is packed with it too - and `pmix_server_get_cbfunc` copies
that answer byte for byte into the reply. So the answer is read with the
requester's module and buffer type, and has to be written with them.
`check_req` used to hand it `mypeer`, and every get that had to wait -
for a local target's commit, or a remote target's direct modex - was
answered in this server's encoding, which a client of an earlier release
(a 3.2 client: fixed-width integers where this one sends flexible ones)
cannot read. The answer that goes out at once never had the problem,
since `pmix_server_get` passes the requester's own caddy. It takes the
peer from each parked request's `cbdata`, the requester's server caddy.
The assembly runs through that peer's datastore module, its namespace's
(`nptr->compat.gds`), which a connected peer's namespace always has - so
a unit test's stand-in requester's namespace needs one too, as
`server_dmodex_access.c`'s do.
Covered by the last case before the finalize one in
`test/unit/server_get.c`, which decodes a deferred answer as a requester
of the opposite buffer type (and of `v3`, in a build with the legacy
modules).

**`pmix_pending_resolve` always returns `PMIX_SUCCESS`.** Its callers
check the status anyway, which is harmless, but do not build error
handling on it — in particular `pmix_server_commit` returns that status
to the client as the status of its *commit*, which would report one
proc's `PMIx_Commit` as failed because some other proc's parked get could
not be drained.

### A contribution can be a delta

A server contributes, for each local participant, only what that set of
participants has not been sent yet, rather than the process's whole
published set. Which keys to send comes from the rank's **modex log**
(`pmix_rank_info_t::modex_log`); their values come from the datastore.
The log holds keys, not values: each value is stored once, and
`modex_values_get()` reads it when the contribution is packed.
`pmix_server_commit` puts it in `mypeer`'s `gds/hash` module (its remote
or global table, which a read at `PMIX_REMOTE` answers from); for a job
served by `gds/shmem3`, the next fence moves a `PMIX_GLOBAL` value into
the node's local chain and out of `gds/hash`. So the read goes through
`pmix_gds_base_fetch_committed()`, which reads `gds/hash` and then the
job's own module. A keyed fetch scans the rank's stored values, so a contribution of
more than `PMIX_MODEX_BULK_READ` (16) entries fetches everything the rank
holds once and indexes it by key (`modex_values_start()`); reading each
entry with its own fetch made a full contribution quadratic in the rank's
keys (a non-visibility fetch at `PMIX_REMOTE`, as
`pmix_server_dmodex_answer` does - a visibility fetch refuses a local
rank's data at that scope). A live entry the datastore no longer holds is
sent as a tombstone. Only a qualified value keeps its kval on the entry
(see below). The things that make all this sound are each easy to undo:

- **Each participant set has its own mark.** `modex_marks` holds one
  `pmix_modex_mark_t` per set the rank has contributed to, keyed by the
  set's digest (`participant_signature`), each remembering the highest
  log id that set has been sent. A contribution carries every entry above
  the mark; a set with no mark yet gets the whole log. A single mark per
  rank is not sound: a rank that contributed to a fence over one set
  would send nothing to a later fence over another, and the servers
  holding only the second set's processes would never learn its keys -
  two sub-communicators fencing independently is enough to reach it.

  **The marks are bounded, and forgetting one is always sound.**
  `modex_mark_get()` keeps the list most recently used first and drops
  from the tail past `pmix_server_max_modex_marks` (default 32, 0 for no
  limit). They used to be kept for the life of the rank, one per set it
  had ever fenced over, and every lookup walked them all. A forgotten
  set is a set with no mark, so it is sent the whole log, which is one
  entry per key; the receiver keeps the last value it is sent for a key,
  so the cost is resending what the set already holds. A fence in flight
  over a forgotten set completes without recreating the mark:
  `pmix_server_modex_contributed` looks marks up with
  `modex_mark_find()`, which never creates one. The tombstones the mark
  held back may have been reclaimed once it went, so the set must start
  again from nothing. Covered by the mark cases and the in-flight case
  in `test/unit/server_fence.c`.
- **The mark moves only once the fence has completed successfully.**
  `pmix_server_modex_contributed` is called from `_mdxcbfunc` when the
  collective's status is `PMIX_SUCCESS`, never from
  `pmix_server_collect_data` (its caller has arms that discard the bucket)
  and never on the `fence_nb` up-call being *accepted*. Acceptance is not
  delivery: a host may still end the collective without delivering
  anything - PRRTE does, on every daemon, when a `PMIX_TIMEOUT` expires
  or a participant is lost. Moving the mark at acceptance marked that
  data as sent to a set that never received it, and every later fence
  over the set skipped it for the life of the job. How far each
  participant was packed rides on its caddy (`modex_upto`) until the
  completion, because one rank can be in two fences over different sets
  at once.
- **A deletion is an entry, not an absence.** A `PMIX_DEL_REMOTE` or
  `PMIX_DEL_GLOBAL` commit puts a *tombstone* on the log - the key, with
  `deleted` set - and it is packed as the key with a `PMIX_UNDEF` value,
  because the exchange is additive and a contribution that merely stops
  naming a key removes nothing at the far end. The receiving `gds/hash`
  removes the key on reading one, and ignores one for a key it does not
  hold.
- **A tombstone goes once every mark has passed it.**
  `modex_log_reclaim()` takes off the log every tombstone at or below the
  lowest mark the rank holds - every such set has been sent it - and all
  of them when the rank holds no marks. A set with no mark needs none: it
  is sent the rank's data as it stands, flagged complete once any
  tombstone has gone. The walk runs only when a mark advances
  (`pmix_server_modex_contributed`) or is dropped by the bound. Appending
  a tombstone does not walk: every mark is below the new one, so nothing
  else can have become droppable, and when the rank holds no marks
  `modex_log_append()` drops the new tombstone itself. (Walking on every
  append made a rank deleting D keys over L entries cost D x L.)
  `modex_ntomb` counts the tombstones on the log, and `modex_dropped`
  records that one has been dropped.
- **Tombstones are bounded even when a set stops fencing.**
  `modex_log_bound()` holds a rank to no more tombstones than
  max(live keys, `PMIX_MODEX_MIN_TOMBSTONES`), the floor being 64 and
  fixed: past it, it drops the mark furthest behind and reclaims again.
  Without it, a rank deleting key after key while one set never fenced
  again kept every tombstone for that set.
- **A set sent everything after a tombstone went is told so.** Such a set
  may hold a deleted key whose tombstone is gone. Each rank blob carries a
  flag byte after the proc, and `pmix_server_collect_data` sets
  `PMIX_GDS_MODEX_COMPLETE` on it when the set has no mark and
  `modex_dropped` is set. The receiver takes out every key it holds for
  that rank that the blob does not carry (`pmix_gds_base_modex_stale()`
  finds them; see `src/mca/gds/base/AGENTS.md`).
- **The log holds one entry per key.** `modex_log_append()` - called only
  from `pmix_server_commit` - takes a key's existing entry off the log
  when the key is committed again or deleted, and appends the new one
  under a fresh id; `modex_keys` indexes the log by key so that costs a
  hash lookup. This is sound for every set at once because the new
  entry's id is above the old one's: a set whose mark is below the old
  entry is below the new one too, so it is still sent the key, and the
  receiver keeps the last value it is sent for a key, so it never needed
  the superseded one. It is what bounds the log. Every commit used to
  append and nothing was reclaimed, so a client re-committing one key -
  a progress counter, a status word - grew this server without limit,
  and a set that had been sent the old values was sent every one of the
  intervening ones on its next fence.

  **A qualified value is not identified by its key.** Every one travels
  under `PMIX_QUALIFIED_VALUE` with its own key and qualifiers inside, and
  the receiver keeps one value per key-and-qualifiers, so replacing by the
  outer key would drop values nobody superseded. `modex_log_index()`
  indexes such an entry by its packed value instead - two replace one
  another only when byte-identical. That is stricter than the receiver
  may be, which can only cost an entry the log could have dropped. Its
  value is not in the datastore under a key of its own, which is why the
  entry keeps the kval.

  So the log's live entries are bounded by the keys the rank holds, and
  its tombstones by the rule above.

Only what a client has **committed** belongs in a modex, and
`pmix_server_commit` is the log's only writer, so that is all it can
hold. Note the distinction: a value staged with `PMIx_Put` and not yet
committed has never reached this server, and no fence carries it. Data
that reaches our store by another route - the host's
`PMIx_server_register_resources`, or the group collective - is likewise
not on the log and must not be pulled into a contribution: the host has
put it where it is needed, and circulating it is the exchange those
paths exist to avoid.

Apart from the complete flag, how much a server sent is not stated on the
wire: the envelope's per-server flag byte says only whether that server
collected, which is a job-wide directive every server in one fence must
agree on. A receiver applies what it is given in order, so a short
contribution and a whole one are stored the same way.

**A fence result is not stored over this server's own ranks.** The result
carries every participant's blob, our own ranks' included, and the
datastore those ranks' log reads from may hold newer values: a rank can
commit while a fence over its earlier data is in flight. Storing the
result there would put the older value back, and the next contribution
would send it. The fence-result walker sets `PMIX_GDS_MODEX_OWN` on the
blob of any rank of ours with a modex log, and both `gds/hash` and
`gds/shmem3` skip it. `gds/shmem3` once stored it in its modex segment;
that was a copy nothing read, and the blob's walk also wrote to
`mypeer`'s hash copy (a held-back value stored over it, a key removed for
a tombstone or a complete blob, a delete notice), each of which turned an
in-flight commit into a job-wide deletion or an older value on the next
fence. In
that window a peer elsewhere holds the older value until the next fence;
an ordinary `PMIx_Get` that misses goes to `direct_modex`, but one with
`PMIX_OPTIONAL` or `PMIX_IMMEDIATE` reads not-found. See the note in
`docs/how-things-work/modex.rst`.

### Connect and group take the same log, collapsed

`pmix_server_build_proc_info()` builds a process's contribution to a
connect or group operation from the same `modex_log` a fence reads, as
the process's data **as it now stands**: every live entry, its value
read from the datastore as a fence's is, skipping the tombstones. The peers being joined by a connect or a group have seen none
of the log and are not applying increments, so a deleted key is simply
left out - passing its tombstone on would not do, since the receiving
parsers (`pmix_server_process_grpinfo()` and the client's
`store_endpts()`) store what they are given and would store it as a
value. Because the log keeps only each key's newest entry, this is one
pass. It used to scan every later entry for each entry, quadratic in a
log that only grew.

A connect has one such entry for each rank, however many calls the rank
makes before it completes. A later call replaces the entry
(`find_proc_info()`), because the rank may have committed more since, or
been lost and started again. Once the host has the operation the entry
stays as it is.

The two paths differ in one element and deliberately so: a group array
leads with `PMIX_PROCID` **and** `PMIX_DATA_SCOPE`, which is the shape
`store_endpts()` and the `PMIX_GROUP_ENDPT_DATA` handler in
`pmix_server_setup.c` parse; connect's leads with the procID alone. Hence
the `include_scope` argument rather than one shape for both.

Because the log is the source, **only committed data is exchanged** - a
value put and not committed has not been made public. The man pages for
`PMIx_Connect` and `PMIx_Group_construct` say so.

An older client still sends its own puts as a `PMIX_PROC_INFO_ARRAY`;
both handlers discard it and use the log, so a rank contributes once and
never contributes data it did not commit. Connect's optional tail is
therefore routed **by key rather than by position** - it used to read
endpoint-then-job-level positionally, which breaks the moment a client
sends one and not the other.

**The endpoint keys are filled by the server, not by the caller's
directives.** The host is handed the tracker's info as one array - the
first contributor's directives, then every endpoint entry - and it
registers whatever it finds under `PMIX_PROC_INFO_ARRAY` or
`PMIX_JOB_INFO_ARRAY` against the namespace the entry's first element
names, on every node hosting a participant. A directive under either key
was indistinguishable from an endpoint entry, and was neither built nor
shape-checked here. `pmix_server_connect()` therefore strips both keys from
the directives, next to `pmix_server_strip_collective_keys()`.

**The job-level entry is built here too.** A client that provides its
namespace's job data sends it as a `PMIX_JOB_INFO_ARRAY` in the tail. The
host registers the entry as an update on every server of the operation, and
a registration reads the job's owner, the owner's groups, the access lists
and the session's values out of such an array - so its contents have to be
the server's word. The client's entry is taken as a request and nothing
more: `build_job_info()` builds the one the host is given from what this
server holds of the job, once for each namespace, without the values
`registration_only()` names - those every server has from its own host's
registration. An entry that is not the shape the client library builds - a
data array of info whose first element is `PMIX_NSPACE` - or that names a
namespace other than the **sender's own** fails the connect: no client built
from this library sends one. Any other key in the tail is dropped.

**The async group paths run here too.** `PMIx_Group_invite` and
`PMIx_Group_join` send `PMIX_GROUP_INVITE_CMD` / `PMIX_GROUP_JOIN_CMD`,
and this server runs the invitation and builds every contribution from
the contributor's own log — see "Invitation tracking" above. They used to
assemble client-side and travel peer-to-peer by event, which could not be
correct: a client does not know what it has committed.

### A deletion has to survive the collection, not just reach it

The modex is additive, so a contribution that merely stops carrying a
key removes nothing at the far end — a deletion has to be *stated*, as
an entry whose value is `PMIX_UNDEF`. That is the tombstone
`pmix_server_commit` puts on the rank's modex log, and it reaches a
participant set exactly as a value does: whenever the set's mark is
behind it.

**The trap is that the rank with a deletion to announce is exactly the
rank a collection built from the datastore would skip.** A `PMIX_REMOTE`
fetch for the rank answers `PMIX_ERR_NOT_FOUND` once the last remote key
it published has been deleted — indistinguishable from a rank that never
published anything. A collection that built a rank's blob only on a
successful fetch therefore dropped the deletion, and dropped it
permanently: nothing re-announced it, and every other server went on
serving the key for the life of the job. Reading the log rather than the
datastore is what closes that - a tombstone is an entry like any other,
and `pmix_server_collect_data` packs every entry above the mark whether
or not the rank has any data left. Covered by `test/unit/server_fence.c`.

### Telling the clients a key is gone

`pmix_server_notify_deleted()` is how a removal reaches the copies this
server has already handed out. A client caches what it reads about other
processes and holds the job-level data it was given at init, so removing
a key here corrects only our own store.

These things about it are deliberate:

- **Its own PTL tag** (`PMIX_PTL_TAG_DATA_DELETE`). A peer too old to
  know the tag never posted a receive for it, so it simply never gets
  one - the same reasoning IOF flow control uses for its tag. `PMIx_Put`
  refuses a delete against such a server up front, which is where the
  caller learns about it.
- **Every local client and tool that may read the key's job from this
  server, except the requester**, which applied the removal to its own
  store before sending. The rule is `pmix_server_peer_may_use_copy()` on
  the job's namespace - the one a read of what we hold is held to. For a
  job the host registered with us: the job's own processes, root, the
  server's user, the owner, and the users and groups the job's access
  lists name. For one we only hold a copy of (`access.registered`
  false): the job's own processes, root, the server's user, and the
  identities its holder approved. Not `pmix_server_peer_may_access()`,
  which admits everyone to a job not registered here: for a request that
  means "ask the holder, who checks", but a notice has no later check. A
  job we hold no namespace for is told to everyone, as
  `pmix_server_peer_may_use_copy_nspace()` allows such a name. Not
  restricted to the job's own processes: a process may have cached data
  of any job it was allowed to read, and one that never held the key
  removes nothing. A process that may not read the job here now is not
  told, and keeps any copy it read before the job's access changed.
- **One notice per peer per process, listing the keys.** The notice is
  the process, a count, then each key's scope and name. A commit
  (`pmix_server_commit()`, the client's own deletes and the published
  values a re-put withdraws) and a modex (`pmix_gds_base_store_modex()`)
  gather their deletions between `pmix_server_deleted_begin()` and
  `pmix_server_deleted_end()`, so one commit of many deletes sends one
  message to each peer rather than one per key. A key of another process
  sends what was gathered first, and so does reaching 1 MiB of key names
  (`PMIX_DELETED_NOTICE_BYTES`): one notice as large as the commit would
  be held whole for every peer, past the bound on a peer's send queue,
  since a message to a peer with nothing queued is always taken. The
  client's
  `client_data_delete_handler()` refuses a count larger than the bytes
  left in the message. The notice is queued inline
  (`PMIX_PTL_SEND_ONEWAY_INLINE`), so a reply queued after it - the fence
  reply after a modex - cannot overtake it. `test/unit/delete_notice.c`
  covers who is told and how many notices it takes.
- **"Client" here means every peer in the array, tools included.** The
  version test is a proxy for "this peer posted the receive", and it is
  sound only because every role that can appear in
  `pmix_server_globals.clients` posts it. That was not true at first:
  `PMIx_tool_init` posted the IOF receives and no others, so an attached
  tool was sent a notice it could not hear, went on answering with the
  key it had cached, and - if it was a launcher or scheduler, and so had
  a wildcard recv of its own - fed the message to its own switchyard,
  which answered on the reserved tag and started an unbounded error
  ping-pong with the server. Both halves of that are fixed:
  `pmix_client_post_data_recvs()` is now called by client and tool alike,
  and `pmix_server_message_handler` drops the whole reserved tag range
  rather than answering on it. `test/unit/tool_delete.c` is the
  regression test. The same reasoning covers
  `pmix_server_notify_gds_update()`, whose namespace filter does not help
  - both callers that matter pass `NULL`.
- **`_deregister_resources` calls it too**, through
  `retract_from_namespaces()`, which is what finally makes that call take
  information back from a running job. Note what that helper deliberately
  does *not* cover: the arm that prunes elements out of an entry rather
  than removing it. There the host asked for part of a value to go, so a
  deletion would take more than was asked; the right propagation is the
  pruned value, and there is no update push.

### Data collection

`pmix_server_collect_data` bundles the modex: for `PMIX_COLLECT_YES` it
takes each local proc's entries above its mark for the participant set
from the proc's modex log (see "A contribution can be a delta"), packs
per-rank blobs, prepends a collect-type byte (so a receiver can detect a mismatched
`PMIX_COLLECT` flag across participants — see the `collection-mismatch`
help message), optionally compresses, and packs the whole thing as one
byte object. `pmix_server_commit` is the reverse ingest and then wakes
any pending `remote_pnd` and `local_reqs` direct-modex requests.

**A pack status that a loop overwrites is a short blob reported as a
whole one.** The `remote_pnd` wake-up in `pmix_server_commit` packs the
committing rank's remote kvs one at a time, and the status of each pack
landed in the variable the next iteration wrote and the callback finally
read. An element the peer's module could not pack was therefore dropped
from the blob, and any later element that packed cleanly reported the
whole thing a success - so the requesting server was handed a modex it
had no way to tell from a complete one, and the key went missing at the
far end with no error anywhere. Its sibling in `pmix_server_dmodex.c` is
the same six lines written correctly (it checks inside the loop and
bails); when two copies of one loop exist, diff them.

**A tombstone that is not recorded is never announced, and nothing
re-announces it.** The `PMIX_DEL_REMOTE`/`PMIX_DEL_GLOBAL` arm of
`pmix_server_commit` puts a tombstone on the rank's modex log
(`modex_log_append(..., true)`) so remote servers are *told* the key is
gone - the exchange is additive, so a contribution that merely stops
naming a key removes nothing at the far end. Two arms there used to fall
out silently on an allocation failure, and the append's own failure is
returned for the same reason. That is not a degraded commit: the key is already gone from this
server's own store, so no later contribution mentions it, and every
server on another node serves the stale value for the rest of the job.
Fail the commit instead - the client is told, and the switchyard packs
the status into its reply.

## Direct modex (`pmix_server_get.c`)

`pmix_server_get` runs on the progress thread and decides, in order,
whether it can satisfy a `PMIx_Get` locally or must defer/fetch:
PSET_NAMES special-case → unknown-nspace (ask host unless `localonly`) →
WILDCARD (job-level data) → `!all_registered` (park until registration
completes) → local-vs-remote determination → key-availability probe →
`_satisfy_request` (final local attempt) → `request:` (defer). Deferred
requests are parked on two list types:

- `pmix_dmdx_local_t` — one per target `{nspace, rank}`, on
  `pmix_server_globals.local_reqs`; owns its `info` array and a
  `loc_reqs` list.
- `pmix_dmdx_request_t` — one per interested local requester, on the
  lcd's `loc_reqs`; holds a **PMIX_RETAIN on its lcd** and caches the
  requester's `cbfunc`/`cbdata` (the `cd`).

**Both local attempts read through `pmix_gds_base_fetch_committed()`.**
The check that the key is already here (in `pmix_server_get`) and
`_satisfy_request` read `mypeer`'s `gds/hash`, then the target
namespace's own module (`nptr->compat.gds`). For a job served by
`gds/shmem3`, a fence moves the target's `PMIX_LOCAL` and `PMIX_GLOBAL`
values out of `gds/hash` and into the node's local chain. A read of
`gds/hash` alone misses them and parks the request for a commit that
already happened. `pmix_server_dmodex_answer` (`pmix_server_dmodex.c`)
and the `PMIX_GET_REFRESH_CACHE` answer (`pmix_server_control.c`) read
the same way. `test/unit/server_get` covers the get path and the refresh.

**That retain is why an lcd cannot be discarded by releasing it.** Each
parked request holds a reference, so `pmix_list_remove_item` +
`PMIX_RELEASE` on the lcd drops only the creation reference and leaves
the object alive and now unreachable — off `local_reqs`, so no later
`pmix_pending_resolve` can ever drain or free it, and with every request
still holding the `pmix_server_caddy_t` the switchyard is about to free.
Use `discard_local_tracker`, which drains `loc_reqs` first. It does not
invoke the requests' callbacks, and that is deliberate: the only
requester on a freshly created lcd is the caller whose error return makes
the switchyard answer it, so calling the callback would answer that
caller twice. If you ever discard an lcd that could have *other*
requesters, they do need their callbacks — follow
`pmix_pending_nspace_requests`, which drains with callbacks.

**A tracker handed to the host carries a reference of its own.** Both
sites that call `pmix_host_server.direct_modex` pass the `lcd` as
`cbdata`, and the host holds that pointer until it calls `dmdx_cbfunc` -
which may be long after we have decided the tracker is finished with. A
namespace deregistration for the target retires *every* tracker naming
it (see below), so the bare pointer the host was holding was a dangling
one. Each up-call therefore takes a `PMIX_RETAIN` on the lcd and gives
it back on exactly one of three arms: the host declines the call,
`dmdx_cbfunc` finds the progress thread stopped, or `_process_dmdx_reply`
finishes. The reply handler then has to look at `tracked` for whether
the tracker is still on `local_reqs` before touching it - our reference
keeps the object alive, it does not put it back on the list, and
resolving an unlinked tracker would `pmix_list_remove_item` it a second
time.

The same reasoning governs the *directives*: the host keeps every input
valid until it calls back, and the `pmix_server_caddy_t` does not live
that long, so what goes up is `lcd->info` - the tracker's own copy, which
`pmix_server_get` augments in place with `PMIX_REQUIRED_KEY` - and never
`cd->info`. `pmix_pending_nspace_requests` always did it this way.

**A get is answered with only what the requester may see.** Every
datastore fetch that answers a client's get - the probe in
`pmix_server_get`, the two in `_satisfy_request`, and the cache refresh in
`pmix_server_refresh_cache()` (`pmix_server_control.c`) - sets
`pmix_cb_t.get_visibility`, so the module returns a same-node target's
`PMIX_LOCAL`/`PMIX_GLOBAL` data and never its `PMIX_REMOTE` data (see
"What a `PMIx_Get` may see" in [`../mca/gds/AGENTS.md`](../mca/gds/AGENTS.md)).
That matters beyond the one reply. The client caches the whole reply with no
scope, so anything extra sent here is what later unscoped gets return. The
refresh is the case that proved it: it fetched at `PMIX_REMOTE` whatever the
target's location, so `PMIX_GET_REFRESH_CACHE` of a same-node peer brought
back that peer's `PMIX_REMOTE` copy and never its new `PMIX_LOCAL` value.

Three rules keep the answer the requester's own:

- **Only the requester's scope reaches the datastore.** The fetch carries
  the `PMIX_DATA_SCOPE` the client gave, or `PMIX_SCOPE_UNDEF`, never a
  scope this server picked from what it knows. The datastore works out
  where the target is itself. A scope that contradicts that comes back
  `PMIX_ERR_EXISTS_OUTSIDE_SCOPE`, which `pmix_server_get` answers
  `PMIX_ERR_NOT_FOUND` at once, before parking or asking the host.
- **A parked request is answered with its own scope.**
  `pmix_dmdx_request_t.scope` records what each requester asked with, and
  `check_req` uses it. It used to use the scope the waking data arrived at
  (`PMIX_LOCAL` from a commit, `PMIX_REMOTE` from a direct-modex reply),
  which says nothing about what was asked. `pmix_pending_resolve()` no
  longer takes a scope at all.
- **The scope is not forwarded to the host.** `create_local_tracker`
  copies every directive but `PMIX_DATA_SCOPE` onto the tracker that goes
  up as the direct-modex request. A reader that needs a direct modex is on
  another node by definition, so the scope means nothing at the far end,
  and the tracker is shared by requesters who may have asked with
  different scopes. Forwarding it hung the request: PRRTE checks for the
  key with its own `PMIx_Get` using these directives, and `PMIX_REMOTE`
  there never finds a key the target posted only at `PMIX_LOCAL`, so it
  polled until the reader timed out. `test/unit/server_dmodex_access.c`
  checks what the up-call carries.
- **The host's own `PMIx_Get` is not a requester's.** The client code
  sets the flag only when this process is not a server (see
  `get_applies_visibility()` in `src/client/pmix_client_get.c`). A host
  reads a job's data as stored, and PRRTE's direct-modex check depends on
  that: it runs on the target's node and looks for the data the target
  posted for other nodes.

`pmix_server_dmodex.c` does **not** set the flag, because it answers
another node and owes it the target's `PMIX_REMOTE` data. Both of its
answering paths go through `pmix_server_dmodex_answer()`, which honors a
`PMIX_REQUIRED_KEY` in the request (`pmix_server_get` adds one for a keyed
get): the request waits until that key is there at `PMIX_REMOTE` or
`PMIX_GLOBAL`, not merely until the target's first commit, and a key the
target posted only at `PMIX_LOCAL` is answered
`PMIX_ERR_EXISTS_OUTSIDE_SCOPE`. The requesting server's `check_req` turns
that into `PMIX_ERR_NOT_FOUND` for its clients. The commit wake-up in
`pmix_server_fence.c` uses the same function, so a request that is still
waiting for its key stays parked for the next commit.
`test/unit/server_dmodex.c` holds the get rule, the host's reads and the
direct-modex answer apart.

**`_satisfy_request` reports whether it *answered*, not whether it
succeeded.** Once it has data to hand back it invokes `cbfunc`, and that
hands the server caddy to the reply path, which queues the client's
answer and releases it. So every arm past that point must return
`PMIX_SUCCESS` even when the status it passed was an error - both callers
read a non-SUCCESS return as "nobody has answered this requester yet",
and `pmix_server_get` responds by parking the caddy on a fresh dmodex
tracker while `check_req` responds by calling the requester's `cbfunc` a
second time. A failed assemble or a failed pack after the fetch had
already succeeded therefore produced a double reply on a freed caddy.

**A tracker on `local_reqs` whose target has departed must fail its
waiters, not just disappear.** `pmix_server_purge_events` runs when a peer
finalizes or a namespace is deregistered, and any direct-modex tracker
naming that peer is never going to be answered. Use
`pmix_server_fail_local_reqs`, which calls each parked requester's
callback with a status before discarding the tracker: those requesters are
*other* local procs, and nobody else is going to answer them. This is the
same reference-counting trap as the one below - the difference is only
whether the waiters deserve to be told.

The same is owed to a remote server's request that arrives *after* its
target has gone. `_dmodex_req` parks a request on `remote_pnd` only if a
process is still there to post the data: `pmix_server_rank_is_done` says
whether the rank was lost, or has finalized and not initialized again.

A tracker for job, node or application data names `PMIX_RANK_WILDCARD`, and
one proc departing is *not* its target departing: only the whole namespace
going ends it. `PMIX_CHECK_NAMES` and `PMIX_CHECK_PROCID` take a wildcard on
either side for a match, so `target_departed` compares the ranks instead.
With the macros, any local proc finalizing told every other local proc
waiting on such data that it did not exist, while the host was still
fetching it. Covered by `test_departures` in `test/unit/server_get.c`.

**And that includes finalize, where a `PMIX_LIST_DESTRUCT` of
`local_reqs` does nothing at all.** Destructing the list drops only each
tracker's *creation* reference, and every request parked on it holds one
of its own - so the tracker, its info array, each request, the server
caddy each request carries and the peer that caddy retains all survive,
now unreachable. Both roles that own the list (`PMIx_server_finalize` and
`PMIx_tool_finalize`) therefore drain it with
`pmix_server_fail_local_reqs` first, above the point where the peers are
released. `PMIx_Progress_thread_stop` has already run by then, so
`pmix_server_get_cbfunc` takes its `progress_thread_stopped` arm and
simply releases the caddy rather than trying to reply to a client on a
listener that is down. This is why `dmrqdes` does not release
`req->cbdata` itself and carries a comment saying so: the single
reference on that caddy travels with the request only until the request
is answered, and the two paths that discard one unanswered
(`discard_local_tracker`, which leaves it to the switchyard, and
`pmix_server_fail_local_reqs`) own it explicitly. Covered by the last
case in `test/unit/server_get.c`.

**`remote_pnd` is the same trap pointing the other way.** It holds the
*host's* `PMIx_server_dmodex_request` calls (`pmix_server_dmodex.c`),
parked when the local client they name has not committed its data yet -
and `pmix_server_commit` unlinking one is the only thing that ever took a
request back off the list. So a target that departs without ever
committing (it aborted, it never called `PMIx_Put`, its namespace was
deregistered) left the host holding a request it would never hear about
again, and the remote server that asked - along with the client blocked
in `PMIx_Get` behind it - waited forever. `pmix_server_purge_events` now
calls `pmix_server_fail_remote_pnd`, the mirror of
`pmix_server_fail_local_reqs`: answer the host with a status, then
discard.

**And, exactly as for `local_reqs`, that includes finalize.** The trap
there is a different one and is easy to miss for that reason: a bare
`PMIX_LIST_DESTRUCT` of `remote_pnd` really does free everything on it -
`dmdes` releases the `pmix_setup_caddy_t` each entry carries - so it
leaks nothing and looks correct. What it drops is the
`pmix_dmodex_response_fn_t` the host supplied, which is the only thing
that will ever tell the host what became of its request. So the outcome
is a hang rather than a leak, on the far side of the machine: the remote
server that asked for the data, and the client blocked in `PMIx_Get`
behind it, wait forever - and the host process outlives our finalize, so
nothing later corrects it. Both roles that own the list drain it with
`pmix_server_drain_remote_pnd` first, and both do so after
`PMIx_Progress_thread_stop` has run, which is what makes touching the
list from the finalizing thread safe. Covered by the last two cases in
`test/unit/server_dmodex.c`. Note the response function's contract while you are there - the
public header says **"The PMIx server will free the data blob upon return
from the response fn"**, which is why `_dmodex_req` frees `data`
immediately after calling it.

**Do not read a `PMIX_LIST_FOREACH` variable after the loop.** A loop
that runs to completion leaves it pointing at the list's sentinel, which
is a bare `pmix_list_item_t`; reading any later field of the element type
out of it is undefined and returns whatever the enclosing object happens
to hold there. `pmix_server_get` did this with `iptr->peerid` on the
"target rank is not one of my local ranks" path — the common case for
every remote get — and used the garbage as an index into the `clients`
array. Note what this class of bug does *not* do: the read stays inside
the enclosing `pmix_namespace_t`, so no sanitizer flags it, and the value
is usually out of range and accidentally produces the right answer. Track
a `found` flag and gate on it.

**Exactly one of the two up-call sites gets to ask for any given
tracker.** `pmix_server_get` up-calls immediately when it cannot place the
target — the unknown-namespace path and the remote `refresh_cache` path
both land there — while `pmix_pending_nspace_requests` up-calls the
trackers that were parked *before* the local picture was complete. Those
two populations overlap: a request for a namespace we had never heard of
is up-called at once, and is still sitting on `local_reqs` when that
namespace finally registers, at which point the registration sweep finds
its target is not one of the new locals and asks the host a second time.
The refcounting survives that (each up-call takes its own reference, and
the second reply finds the tracker retired and simply gives it back), so
the symptom is only a wasted round trip and a host asked twice for one
proc — but a host that de-duplicates by target cannot tell the second
request from the first. `lcd->requested` records that the target is
already with the host; the sweep skips those.

**An invalid namespace off the wire is not inert — it is a wildcard.**
`PMIX_CHECK_NSPACE` short-circuits to `true` when *either* name is
invalid, and an empty string is invalid, so a `PMIx_Get` naming one
would match every tracker it is compared against: `create_local_tracker`
would join it to whatever tracker carried the same rank, and every later
request for that rank in a real namespace would join its tracker in
turn. `pmix_server_get` therefore screens the unpacked namespace with
`PMIx_Nspace_invalid` before anything compares against it.
The same reasoning applies to any handler that takes a namespace off the
wire and then uses `PMIX_CHECK_NSPACE` on it.

When data arrives the host calls `dmdx_cbfunc` (off-thread) →
thread-shift → `_process_dmdx_reply` stores the returned data into GDS
then calls `pmix_pending_resolve` to drain every parked requester. Two
public re-entry points feed this engine from the registration flow:
`pmix_pending_nspace_requests` (fires deferred `direct_modex` once all
locals are known) and `pmix_pending_resolve` (drains trackers when data
lands or on commit). `get_timeout` fails a single waiting requester with
`PMIX_ERR_TIMEOUT`.

**A get goes with its requester.** `pmix_server_purge_events` calls
`pmix_server_drop_gets()`, which answers every request of the peer or job
that is leaving - the callback is also what releases its caddy - and takes a
tracker nobody waits on any longer off `local_reqs`. A request that times
out does the same. The exception, for one that timed out and one whose
requester disconnected alike (`keep_for_host()`), is a tracker the host has
been asked about (`requested`): it stays until the host answers, so that
asking again joins it instead of asking the host again, and stays counted
for that process, through `holder`. So a process that comes back finds its
count as it left it. It goes earlier only if the host deregisters the process
or its job, or the target of the get departs; the host's own reference then
keeps the object until its answer. Covered by `test_waiting` in
`test/unit/server_get.c`.

**`PMIX_LOAD_BUFFER` consumes the pointer it is handed**, NULLing the
source and zeroing its length — that is what distinguishes it from
`PMIX_LOAD_BUFFER_NON_DESTRUCT`. `_process_dmdx_reply` walks the returned
blob once per *unique requester namespace*, so the destructive form meant
the first pass consumed `caddy->data` and every later pass saw NULL and
fell into the neighbouring arm — the one that assumes the data arrived
through `register_nspace` — quietly transferring job-level data instead
of storing the modex the host had just handed us. Nothing failed: the
missing store is masked by `_satisfy_request`'s fall-back to the target
namespace's own gds module, which finds the copy the first pass did
write. Use the non-destructive form in any loop that re-reads one
payload, and disown the buffer (`pbkt.base_ptr = NULL`) before
destructing it, since it still points at memory the release function
owns.

**The OOM early-outs in `_process_dmdx_reply` must fail the waiters, not
just let go.** The reply is the only thing that was ever going to free
the clients parked on that tracker, so a path that cannot reach
`pmix_pending_resolve` — failing to create the landing-zone namespace, or
to name it — has to drain the tracker with `pmix_server_fail_local_reqs`
first. Releasing our reference and returning leaves the tracker on
`local_reqs` with every requester still blocked in `PMIx_Get`. The one
early-out that must *not* do this is the `tracker_is_pending` arm: those
waiters have already been told.

Note the recurring byte-object idiom: `PMIX_UNLOAD_BUFFER(&buf, bo.bytes,
bo.size)` transfers the buffer's memory into `bo.bytes`; packing that
`bo` as a `PMIX_BYTE_OBJECT` **copies** the bytes into the reply, so
`bo.bytes` must then be freed (`PMIX_BYTE_OBJECT_DESTRUCT(&bo)` — see
`_satisfy_request`, which does this correctly). Forgetting the destruct
leaks on every fetch.

## Group collectives (`pmix_server_group.c`)

Groups use a **two-level** engine distinct from the fence tracker. A
`grp_block_t` (one per group id, on `pmix_server_globals.grp_collectives`)
owns a list `mbrs` of `grp_trk_t` (one per participating
`pmix_server_group()` call); each `grp_trk_t` owns a `local_cbs` list of
participant caddies and a non-owning `blk` back-pointer (deliberately not
retained to avoid a refcount cycle — see `gtdes`). `blk->departed`
records members lost before contributing. Completion runs through
`grpcbfunc` → thread-shift → `_grpcbfunc`, which stores any group info
(tagged with the context id assigned by the *host*, not here), replies to
every participant caddy, optionally synthesizes `PMIX_GROUP_MEMBER_FAILED`
events for departed members - for the leader alone, when one of our own
participants declared itself that in a construct (`local_leaders`) - then
unlinks and releases the block. The
fault paths `pmix_server_grp_peer_lost` (connection dropped) and
`pmix_server_grp_member_left` (voluntary `PMIx_Group_leave`) both funnel
to `account_departed`.

**A block does not outlive its callers.** A client picks a group's ID and
names its participants, so a block can wait on members that never call.
`pmix_server_grp_peer_closed`, called by both paths that close a client's
connection (`lost_connection` and `remove_client`) once `peer->closed` is
set and any loss is accounted for, releases a block still collecting when
none of its callers is connected. It leaves a block with `host_called`
alone: the host or a posted `_grpcbfunc` holds that one. A lost caller's
call stands while another caller is connected. `grp_member_joined` drops
the calls a rank made on connections that have closed when it calls again,
and corrects `nduplicate` for them. `pmix_server_group` refuses a peer
with `PMIX_SERVER_MAX_GROUP_CALLS` calls on `grp_collectives`
(`PMIX_ERR_OUT_OF_RESOURCE`). Covered by `test_callers_gone` in
`test/unit/server_group.c`. The participants a caller names other than
itself are not checked: that is the host's to decide
(`docs/hosts/authorization.rst`).

**Clients may not raise the group events only servers raise.** A client
joins, accepts or declines through the group commands, and its server
raises the event for it; an invitation's outcome is raised by the
leader's server. So `pmix_server_event_recvd_from_client` refuses, with
`PMIX_ERR_NO_PERMISSIONS` and before the host is told,
`PMIX_GROUP_INVITED`, `_INVITE_ACCEPTED`, `_INVITE_DECLINED`,
`_INVITE_FAILED`, `_MEMBERSHIP_UPDATE`, `_CONSTRUCT_ABORT`,
`_CONSTRUCT_COMPLETE`, `_LEADER_FAILED` and `_MEMBER_FAILED` from any
client (`server_only_group_event()`). Clients built before the server ran
invitations raised some of these themselves, so such a client can no
longer take part in an invite/join construct; that was accepted. What a
client may still raise is `PMIX_GROUP_LEFT` (below) and
`PMIX_GROUP_LEADER_SELECTED`, which the application raises and the library
does not act on. Covered in `test/unit/server_events.c`.

**The leader's server counts an answer only for the invitation it
answers.** `invite_observer()` takes an acceptance or decline only if it
names the invitation's group (`pmix_server_group_join` puts
`PMIX_GROUP_ID` on every answer it raises) and comes from a member,
matched exactly. It keeps an acceptance's `PMIX_PROC_INFO_ARRAY`
contribution only if the contribution names the accepting member - every
member stores it under the name it carries. A `PMIX_PROC_TERMINATED`
counts only if its source is the lost process (as a host raises it) or
this server. The events are raised as the process they are raised for:
`invite_raise()` stamps the leader's identity and
`pmix_server_group_join()` the answering client's, so whom each may reach
is decided by that user, here and at every server the host relays it to.
The observer counts an answer whoever raised it: it is this server's own
handler, and that check applies only to peers. Without the group check, the event cache replayed one
invitation's answers into the next one registered. Covered by
`test/unit/server_invite.c`.

**The server holds each group's membership for its clients (v7.0 on),**
in `pmix_server_grpmbr.c`, and a v7.0 client connected to it keeps none
(see `pmix_client_server_has_groups()` in `src/client`).
- Recorded by `_grpcbfunc` when a synchronous construct succeeds, in the
  host's order - a group rank counts across the order
  `PMIX_GROUP_MEMBERSHIP` reports - with the failure policy
  (`PMIX_GROUP_NOTIFY_TERMINATION`) it was built with; by
  `invite_broadcast` on the leader's server; and, on any other server,
  by `pmix_server_grp_host_event` from `pmix_internal_notify_event` when
  the host delivers the `PMIX_GROUP_CONSTRUCT_COMPLETE` and one of the
  members is our client. Invited groups are sorted, as clients have
  always held them. Clients cannot raise that event (above), so the host
  path is the only other way in.
- **An ID is one group's until it is destructed.**
  `pmix_server_grp_record` takes the same membership again - in any
  order: the leader's server hears its own announcement back, and a host
  may answer each bootstrap up-call apart - as a no-op success (adopting a
  context ID the first report lacked), and refuses another with
  `PMIX_ERR_EXISTS` and the `group-id-in-use` message, keeping the record.
  Its callers act on the refusal: the construct reply answers the local
  participants `PMIX_ERR_EXISTS`, `invite_broadcast` aborts the invitation
  instead of announcing, and the host-event path only logs. Construct and
  invite requests are refused with `PMIX_ERR_EXISTS` before the host sees
  them when the ID is recorded here - followers and add-members constructs
  excepted, as they join one another participant started. A construct of
  any kind, followers' and add-members ones included, and an invitation
  are refused with `PMIX_ERR_EXISTS` too when the ID names a job this
  server knows (`pmix_server_grp_id_is_nspace`): its own namespace, one
  the host registered, or one with clients or tools here - not one known
  only from a dmodex reply's data. Uniqueness across nodes, and against
  namespaces this server does not know, is the host's (N07).
- **A destruct of a held group runs over the record.** Whatever procs the
  client named, `pmix_server_group` replaces them with the recorded
  membership, and the requester must be among it - even when it names
  procs, as a client before v7.0 does, and whatever directives came with
  it. So a client cannot end a group it is not in by naming itself, nor a
  subset end it for the rest; every member's server holds the same record,
  so all hand the host the same list. With no record, the named procs are
  used as before, and a destruct naming none is `PMIX_ERR_NOT_FOUND`.
- A `PMIX_GROUP_LEFT` removes the member - both where it is raised and
  where the host delivers it. A destruct drops the group whatever it
  reports, and `pmix_server_grp_sweep` drops any group none of whose
  members is still ours - once per job, when it is deregistered, not as
  each client goes: a host deregisters every client as it exits, and a
  sweep walks every group's membership.
- `pmix_server_grp_expand_procs` replaces a group reference - the ID
  with `PMIX_RANK_WILDCARD`, or with a group rank - by the members, in
  fence, connect, disconnect and group construct/destruct, before the
  tracker is built, so the host always sees expanded lists. Add-members
  and bootstrap constructs, and followers, list only some participants
  and are not expanded. `pmix_server_get` resolves a group rank to the
  member; a wildcard there is `PMIX_ERR_BAD_PARAM`.
- Those collectives then require the requester to be a participant
  (`pmix_server_grp_is_participant`, answering `PMIX_ERR_NOT_A_MEMBER`),
  with the same covering ranks the client library accepts. The client no
  longer checks when its server holds the groups, so this is the check,
  and it applies to clients of every version - do not exempt older
  peers. Users asked for the error because a process taking part in a
  collective it does not belong to is otherwise very hard to track down,
  and an older client should get it too. (A pre-v7.0 client that names a
  group it belongs to by ID, which it did not expand, is expanded here
  when this server holds the group.) Namespaces are compared exactly:
  `PMIX_CHECK_NSPACE` reads an empty name as a wildcard.
- **The rule covers a bootstrap or add-members leader as well**
  (openpmix#3850): its `procs` lists only some of the participants, but
  it does include the caller. A bootstrap leader names its own ID, and an
  add-members leader names the leaders. Only a follower, which names
  nobody, is exempt. An add-members leader's `procs` are expanded first,
  as the collective method's are, so a group named among the leaders
  stands for its members in the check, in the comparison of leaders and
  at the host. A bootstrap leader's go to the host unexpanded, so for it
  the check runs on the array as given and, only if the caller is not
  named there, on a `pmix_server_grp_expand` copy. Without this, a
  bootstrap leader could pass another process's ID and reach the host
  as that process.
- **An add-members construct's ID is in use while it is collecting.**
  `get_tracker` records the first add-members call's (expanded) leaders
  as `blk->listed`, and another add-members leader joins only by naming
  the same set (`grp_lists_match`). Any other construct of the ID - other
  leaders, the collective method, a bootstrap call
  (`grp_addmembers_collecting`) - is `PMIX_ERR_EXISTS`. The server cannot
  tell which first caller is the right one: a process that calls first
  under an ID it knows makes the leaders' calls fail, but is not joined
  by them.
  The library has no way to judge the rest of such a construct: whether
  the followers who call are the members the leaders announced, or
  whether all of them called. That is the host's decision, made from the
  `PMIX_LOCAL_PARTICIPANTS` on each call. Covered by `server_group.c`.
- A destruct naming no procs - how a v7.0 client sends it - is given the
  members and the failure policy from the record, and is
  `PMIX_ERR_NOT_FOUND` for a group we do not hold. A `PMIX_GROUP_LEFT`
  naming no range is aimed at the rest of the group from the record.
- A client before v7.0, or one connected to an older server, expands and
  checks for itself and sends the members; the server expands anything
  left unexpanded. Covered by `test/unit/server_group_members.c` and,
  end to end, `test/unit/run_grpref.pl`.

A `PMIX_GROUP_LEFT` notification reaches `pmix_server_grp_member_left`
only for its sender. `pmix_server_event_recvd_from_client` takes the
departing proc from `PMIX_EVENT_AFFECTED_PROC`, or from the sender when
none is named, and refuses one that names anyone but the sender with
`PMIX_ERR_NO_PERMISSIONS` - before the host is told, since PRRTE updates
its own group registry from the same field. The comparison is exact
(`strncmp` and `==`): `PMIX_CHECK_PROCID` would let a wildcard name
anyone. Covered in `test/unit/server_events.c`.

Releasing a block destructs its `grp_trk_t`s and their `local_cbs`,
which is why the fence-family instinct — detach the current `cd`, then
release — reads as correct here. **It is not, once the local phase is
complete.** By the time the block is handed to the host, every local
participant has contributed and its caddy is on the block; detaching
only the caller's and releasing answers that one client and silently
frees the other N-1 replies, hanging those clients. Every such path —
the host refusing the up-call, `aggregate_info` failing, and the two
mirrors of both inside `account_departed` — instead hands the whole
block to `grpcbfunc` with the error, which replies to every participant
and then tears the block down. The caller then returns `PMIX_SUCCESS`,
because `grpcbfunc` has taken ownership of its caddy too. The one place
the detach-and-release shape is still right is the follower/bootstrap
arm, whose block is created for a single caller and holds exactly one
caddy.

For the same reason `_grpcbfunc` must never return early on a block whose
participants have not been answered. Its block has
`host_called` set, so nothing else in the tree will ever complete it —
returning on a missing context ID or a `pmix_server_process_grpinfo`
failure left the block on `grp_collectives` for the life of the server
with its participants waiting forever. Record the failure in
`scd->status` and fall through to the reply loop.

Read that reply loop's `break`s carefully: each one abandons the reply
for the participant being served, and they are all directly inside the
`local_cbs` loop except the group-info pack, which sits one level
deeper. A bare `break` there escaped only the info loop and fell through
to `PMIX_SERVER_QUEUE_REPLY` on the buffer it had just released.

**A group id off the wire can be NULL, and everything here treats it as a
string.** The string unpacker spells "zero length" as a NULL pointer and
reports success, so `PMIx_Group_construct("")` arrives here with a NULL
id - and `get_tracker` `strcmp`s the id against every block on
`grp_collectives` and then `strdup`s it into a new one. The client
library screens a NULL pointer, which an empty string is not, and the
value is unpacked here, so the screen belongs here. All three handlers
that take a group id off the wire - `pmix_server_group`,
`pmix_server_group_invite` and `pmix_server_group_join` - reject a NULL
id before anything else looks at it; the invite handler otherwise
`strcmp`s it in `find_invite` and `strdup`s it into the invitation
(covered by `test/unit/server_invite.c`). Same class as the
invalid-namespace screen in `pmix_server_get.c`.

**Driving a completion claims the block, and `host_called` is what says
so.** The name is now narrower than the meaning: the flag marks the local
phase frozen, whether it was frozen by handing the block to the host or
by driving `grpcbfunc` ourselves. It has to cover both, because
`_grpcbfunc` runs a thread-shift later — and until it does, the block is
still on `grp_collectives` looking complete and unclaimed. The internal
drives (the two `PMIX_OPERATION_SUCCEEDED` arms and the two
`aggregate_info` failures) did not set it, so a participant call landing
in that window found the block, appended its caddy, judged the local
phase complete and handed the *same block* to the host a second time —
which then completed on memory `_grpcbfunc` had freed. It is set in
`grpcbfunc` itself, one choke point rather than six call sites, and only
once the thread-shift is certain: the `PMIX_NEW` failure above it leaves
the block unclaimed and rescuable. This is the group family's spelling of
the fence family's `completion_fired`.

**A block handed to the host is owed exactly one completion, and the
sweep that answers its siblings must not free it before that arrives.**
A bootstrap or follower participant gets a block of its *own* (see
`get_tracker`, which jumps straight to `newblock` for both), so several
blocks carrying the same group id can sit on `grp_collectives` at once,
each handed to the host separately. `_grpcbfunc` therefore answers every
block matching the id rather than only `scd->blk` — it has to, because a
host that treats them as one operation calls back only once, and the
participants on the other blocks are waiting on a reply nothing else will
send. PRRTE is such a host: `get_tracker` in its `grpcomm_group.c` keys on
`{groupID, op}` and each up-call overwrote `coll->cbfunc`/`cbdata`, so
only the last one was ever discharged. That has been fixed on the PRRTE
side — its tracker now carries a list of pending completions — but the
behavior here does not depend on it and must not: a server cannot ask a
host which of the two it does, supports hosts other than PRRTE, and has
to interoperate back to v3.2.

But the tri-state contract says the opposite for a host that honors it —
`pmix_server_grp_fn_t` promises one callback per call, and
`test/simple/simptest.c`'s `grp_fn` delivers exactly that. Freeing the
siblings therefore did two things at once: it handed the host's `cbdata`
back as a dangling pointer (`grpcbfunc` writes `blk->host_called` through
it and `_grpcbfunc` `strdup`s `blk->id`), and it freed the `procs` and
`directives` arrays the host is entitled to read until it calls back.
`awaiting_host` records the debt and `answered` records that the
participants have already been served: a swept block still owed a
completion comes off the list but stays alive, and its own completion
takes the early return at the top of `_grpcbfunc` and releases it. Against
a coalescing host that completion never comes and the shell is stranded —
which is the trade that had to be made, because the participants being
answered is the part that cannot be given up. **This is the one early
return `_grpcbfunc` is allowed** (see the rule below); every other one
hangs the block's participants.

**The sweep answers only siblings the host holds, and a solo block is
never joined.** Three things went wrong once several blocks could share
an id:

- `get_tracker` found a block by id alone, so an ordinary construct
  joined a follower's or bootstrap participant's block - which lists
  nobody, so there was no participant check, and which was already with
  the host, so the construct stopped there and never went up. Its
  participants were answered with whatever the host made of the other
  call. `grp_block_t::solo` marks
  such a block, and the join loop passes over it.
- The sweep answered every block with the id, including one still
  collecting its local participants - a block the host had never seen -
  and released it with another call's result. It now takes a sibling
  only when it is `awaiting_host` and of the same operation. That also
  keeps it off a block this library completed itself (an
  `OPERATION_SUCCEEDED` or error drive), whose own `_grpcbfunc` is still
  queued and would run on the block the sweep released.
- A call joining a block already `host_called` armed its `PMIX_TIMEOUT`
  timer, and when it fired `abort_construct` sent the host a cancel and
  completed the block - freeing it while the host still held it.
  `PMIX_TIMEOUT` bounds the local phase, so it is armed only before the
  block goes up, and `group_timeout` ignores a block the host holds.

What is still the host's is two blocks of one id and operation that it
holds at once: the sweep answers both on the first completion, because a
coalescing host answers only one. Keeping concurrent constructs of one id
apart is the host's, as is uniqueness of ids across servers. Covered by
`test/unit/server_group.c`.

**`check_definition_complete` counts the membership, and the membership
is the first tracker's array.** The walk used to be over all of
`blk->mbrs`, and every non-bootstrap participant hands us the same
membership — so the moment more than one tracker was on the block when
the definition first became computable, each of them re-counted every
expected local proc and `nlocal` came out as (real count x participants).
`grp_blk_locally_complete` then compares that against
`len(mbrs) + len(departed)`, a target its own participants can never
reach, and the block sat on `grp_collectives` for the life of the server
with all of them blocked in `PMIx_Group_construct`.

It only bites when the *first* participant could not settle the
definition — an unregistered participant namespace, a namespace whose
`nlocalprocs` is still `SIZE_MAX`, or one whose clients are not all
registered — which is exactly the state `pmix_server_grp_check_pending`
exists to resolve, and by then two or more trackers are on the block.
That is why a single-participant test cannot see it.

**Read the first tracker, not a de-duplicated union of all of them.**
That is the same array `forward_to_host()` and `pmix_server_group()` hand
to `pmix_host_server.group` as the group's membership, so any other
choice has this predicate and the host disagreeing about who is in the
group. It is also the only affordable one: a pairwise dedup across
trackers is quadratic in (participants x membership), which for a group
over a large job is not a constant factor but an unusable one. The fence
family's twin of this guard is the `prev_nlocal == SIZE_MAX` test in
`_register_nspace`; it needs nothing of the kind because a fence has one
tracker per signature, not one per call.

**`check_definition_complete` gives up on an unknown namespace, so
something has to call it again.** It returns the moment it meets a
participant namespace this server has not been told about, and for a long
time the *only* thing that ever called it again was the arrival of
another local participant. So a group naming a namespace that registers
late — or one that places no procs here at all, and is therefore
registered only when the job it belongs to is set up — was never marked
definition-complete once its last local participant had already
contributed. The block sat on `grp_collectives` for the life of the
server with every one of those participants blocked in
`PMIx_Group_construct`. `pmix_server_grp_check_pending()` is the group
family's counterpart to the collective walk `_register_nspace` and
`_register_client` already do for the fence family, and it is called from
the same two places. The completion tail it shares with
`account_departed` lives in `forward_to_host()`; **a third path that
discovers a block is locally complete must call that, not copy it.**

**A namespace that has ended is not one that is still to come.** Neither
is on `pmix_globals.nspaces`, and `check_definition_complete` waited for
both, so a group call naming a job that was already over waited for a
registration that was not coming, and the host was never asked.
`_deregister_nspace` and `pmix_server_tool_departed` now put the name on
`pmix_server_globals.ended_nspaces` and call
`pmix_server_grp_check_pending()`; `pmix_server_nspace_has_ended()` reads
it. Three things to keep:

- **The live list is asked first.** A name may be used again, and its old
  entry stays on the list while the new job runs.
- **A call from a process of the ended job is counted in.** The count of
  local members comes from the live namespaces, so it leaves that process
  out while its call is still on `mbrs`. This is the "lost before count"
  rule again, for a whole job.
- **A name taken back from a self-started tool has not ended.** The host is
  registering it at that moment, which is why the name is recorded by the
  two callers and not in `release_nspace()`.

The list keeps the last `PMIX_SERVER_MAX_ENDED` (256) names. A call naming
an older one waits, as one naming a job never registered does. The fence
family does not use the list: it takes any namespace it does not know to
have no local procs, and counts it later if one of its procs contributes.
Covered by the "ended job" cases in `test/unit/server_group.c`.

**The invitation engine's host callback has to thread-shift like every
other one.** `invite_ctxid_cb` receives the host's answer to the
`PMIX_GROUP_ASSIGN_CONTEXT_ID` request it made through
`pmix_host_server.job_control`, and everything it goes on to do is
progress-thread state: `invite_broadcast` walks and unlinks
`pmix_server_invites`, deletes the invitation's timer off the progress
thread's event base, and releases the invitation. It used to do all of
that on whatever thread the host called it from. It now reads the context
id out of the array — which does not outlive the call — and shifts, and
`invite_complete` holds a reference across the excursion, giving it back
on the two arms where no callback is coming
(`PMIX_OPERATION_SUCCEEDED` and an error). `grpcbfunc` right above it is
the shape to copy.

**The invitation list is not one of the `pmix_server_globals` lists, so
finalize has to be told about it.** `pmix_server_invites` is a file-scope
static behind `invites_initialized`, and `PMIx_server_finalize` destructs
`grp_collectives` and nothing else — so an invitation still in flight
leaked and, worse, carried into the next `PMIx_server_init` in the same
process, where `find_invite()` answered `PMIX_ERR_EXISTS` for a group id
belonging to a server generation that no longer exists.
`pmix_server_grp_finalize()` is the counterpart, called beside that
destruct.

**`pmix_server_group_invite`'s `done:` label assumes the invitation never
reached the list, and two paths reach it after it did.** Once
`pmix_list_append(&pmix_server_invites, ...)` has run and the observer is
registered, the plain `PMIX_RELEASE(inv)` there drops the reference the
list owns while leaving the entry on it: the invitation answers nobody,
its invitees are never told, and — with no `PMIX_TIMEOUT` armed, since the
timer is the only other thing that could retire it — the group id is
refused for the life of the server. Anything failing below the append
must call `invite_done(inv)` and NULL the pointer, as the
register-observer arm already did.

Two things here are safe and look as though they should not be. A block
handed to the host survives the call without any reference of its own —
unlike the dmodex tracker above — because `host_called` is set before
the up-call and `account_departed` skips any block carrying it, so
`_grpcbfunc` is the only code that frees a block (`awaiting_host` above
is what keeps that true when several blocks share an id). And
`notify_local_members_of_loss` hands a stack `pmix_info_t` array to
`pmix_server_notify_client_of_event` and destructs it on the next line:
that entry point deep-copies the array into its own caddy *before*
thread-shifting, so nothing is borrowed across the shift.

### Finding and expanding a group

Every proc that a fence, connect or get names is looked up as a group ID,
since any of them might be one, so `pmix_server_grpmbr.c` keeps its groups
in a hash table as well as on the list. `grp_add()` and `grp_remove()` are
the only places that change either. `pmix_server_grp_expand()` deals with
each entry of the list once, counts through a group once for all the group
ranks the list names, and holds the result in a `pmix_proc_set_t` to keep
each proc in it once.

## `pmix_server_resolve.c` is a twin of `src/client/pmix_client_resolve.c`

`pmix_server_locally_resolve_peers()` / `..._node()` here and
`resolve_peers()` / `resolve_nodes()` in
[`src/client/pmix_client_resolve.c`](../client/AGENTS.md) are the same
computation over the same datastore, written twice — the server answers
for a client that round-tripped, the client answers for itself when it
cannot reach a server. **Every defect found in one has so far been
present in the other, in both directions.** Read the twin before you stop
changing either.

The recurring one is that `PMIx_Argv_split()` returns **NULL** for a
string with no tokens rather than an empty array, and every list these
functions read out of the datastore can legitimately be the empty string:
a namespace's map can name a node it placed nothing on, and `store_map()`
records that node's `PMIX_LOCAL_PEERS` as `strdup("")`. The `NULL ==
string` guards throughout both files do not cover that state. Related,
and reachable from the same input: `PMIX_PROC_CREATE(0)` hands back the
same NULL an allocation failure does, so a zero peer count reported as
`PMIX_ERR_NOMEM` where the empty answer was correct.

The one that went the other way is worth keeping: the aggregate walk here
resets `proc.rank` to `PMIX_RANK_UNDEF` per namespace, with a comment
saying why, and the client's `try_fetch()` did not — so its answer
depended on the order the namespaces sat in the list. See the ninth-sweep
entry in the client's `AGENTS.md` for why that was benign against today's
`hash` module, before deciding the reset is unnecessary.

**The query object the entry point builds is the local handler's only
source of arguments**, so an allocation failure there cannot be carried
past the entry point in any form. `pmix_server_resolve_peers` and
`_resolve_node` dereference `cd->query` on the line after
`PMIX_QUERY_CREATE`, hand the host a `keys` array that
`PMIX_ARGV_APPEND` may have left NULL, and index an `iptr` that
`PMIX_INFO_CREATE` may have failed to produce. All three now fail the
call instead: the switchyard releases the caddy — and with it
`cd->query`, which `cddes` frees — and answers the requestor itself.

**An entry dropped by a failed `argv` append is a wrong answer, not a
shorter one.** Both aggregate walks in each file build a result list one
namespace at a time and then hand the caller the join of it. The peers
walk had already accumulated that namespace's *peer count* by the time it
appended, so a silent failure reported `PMIX_SUCCESS` for a list missing
a whole namespace's procs; the nodes walk would drop a node the caller is
entitled to see, and a `PMIx_Argv_join` that returned NULL would report
"no nodes assigned", which is a different answer rather than a failed
one. All four sites — two in each twin — now fail the request. Same rule
as `_cnct` in `pmix_server_op_replies.c`.

**A fetch that reports success and hands back nothing is an anomaly, and
all four halves now say so.** The documented "nothing assigned" answer
arrives as `PMIX_ERR_NOT_FOUND` or as a NULL string, and each is handled
on its own arm. An empty `cb.kvs` under a `PMIX_SUCCESS` fetch is neither.
Both peers halves always reported it as `PMIX_ERR_INVALID_VAL`; both
nodes halves fell through with `ret` still `PMIX_SUCCESS`, so the caller
was told the call succeeded and handed a NULL node list it is entitled to
parse.

**The two aggregate branches deliberately disagree about "found
nothing", and that is not an asymmetry to remove.** A peers walk that
collected no list at all answers `PMIX_ERR_DATA_VALUE_NOT_FOUND`, which
is the status `docs/how-things-work/resolve.rst` assigns to "the host
failed to provide `PMIX_LOCAL_PEERS`" — exactly what that outcome means.
A nodes walk has no equivalent status to report, and the same document
requires `PMIX_SUCCESS` with a NULL list when no nodes were found, so it
answers that.

**`strtoul` into a `pmix_rank_t` was examined and left alone.** Both files
parse each rank out of a comma-delimited `PMIX_LOCAL_PEERS` string with a
bare `strtoul`, so an unparseable field silently becomes rank 0 and a
value above `UINT32_MAX` truncates. That string is written by the host
through `register_nspace` and read back out of our own datastore — it is
not read off the wire — and both twins behave identically, so a screen added
to one would be an asymmetry rather than a fix. Add all four sites or
none.

Regression coverage for the shared defects lives on the client side, in
`test/unit/resolve_api.c`; it drives the public APIs in a server process
whose stub host module has no `query`, which is exactly the configuration
that reaches these local computations. The paths fixed above are all
out-of-memory or datastore-anomaly arms, which neither that suite nor
`test/unit/server_resolve.c` can reach without a fault injector.

## Peer lifecycle, tombstones, and event purging

`pmix_server_peer_finalized` (`pmix_server_registration.c`) and its helper
`remove_client` implement the **tombstone** model documented in the
header comment (`pmix_server_ops.h:387`): a cleanly-finalized local
client whose socket dropped is left in place as an inert finalized peer
at its `clients` slot (its `info->peerid` unchanged, slot not nulled),
to be reclaimed at the next reconnect for that rank or at namespace
deregistration. Only a *stranded* peer that a newer connection has
already displaced is freed immediately. This deferral keeps concurrent
spawn/connect/disconnect collectives and direct-modex gets — which
resolve ranks through `info->peerid` — from racing peer teardown. Do not
"simplify" this by freeing peers eagerly. A tool may also close before
its host answers `client_finalized` - its own wait is bounded by
`pmix_finalize_timeout` - and the answer then retires it
(`_opcbfunc`, `pmix_server_switchyard.c`; `test/unit/finalize_paths.c`).
A **self-started tool** is the
exception: nothing resolves it through `info->peerid`, and the host may
never learn it left, so `pmix_server_tool_departed` retires its peer at
once and removes its rank entry and namespace when no connected process
holds them. `release_nspace` is the teardown it shares with
`_deregister_nspace` and with `_register_nspace`'s take-back of a name a
self-started tool holds. See "Who may join a namespace" in
[`../mca/ptl/base/AGENTS.md`](../mca/ptl/base/AGENTS.md). `pmix_server_purge_events`
scrubs a departing peer from the event-registration store and pending
notifications.

**A tool's finalize is upcalled too** (`PMIX_CAP_TOOL_FINALIZED`). The
`PMIX_FINALIZE_CMD` arm of the switchyard calls
`pmix_host_server.client_finalized` for a peer that is a client *or* a
tool, because for a tool this is the host's only notice that it has
gone: a tool is nobody's child, so no waitpid reaches the host, and the
connection drop that follows raises no `PMIX_ERR_LOST_CONNECTION` —
`lost_connection()` in `ptl_base_sendrecv.c` suppresses that for a peer already marked
finalized, and `op_cbfunc2` marks it. A host that skipped the call would
carry the tool's state, and anything it had been granted, for the rest of
its own lifetime; PRRTE stranded the nodes of every command-line elastic
grow that way. `peer->info` is set for a tool peer exactly as for a
client, so the `pname` read is safe; `server_object` is simply NULL for a
peer the host never registered as a client, which hosts already handle
(and is what lets PRRTE tell the two apart).

**`pmix_server_purge_events` walks a list that is not all ours to purge.**
`pmix_globals.iof_requests` holds two kinds of entry (see the IOF section
of [`../common/AGENTS.md`](../common/AGENTS.md)): a pull a *peer*
registered with us, whose `requestor` is that peer, and a pull **this
process** registered through `PMIx_IOF_pull` and forwarded to its own
upstream server, whose `requestor` is NULL. Only the first kind belongs
to a departing peer. The walk here used to treat a NULL requestor as a
corrupt entry and free it, so a launcher — a process that is a server for
its own peers *and* a client of a server above it, which is exactly the
configuration that produces the second kind — lost its own IOF
registration the first time any local client or tool finalized, and the
output it had asked for simply stopped. The refid it had already handed
back to its caller then named an empty slot. Skip such an entry, as
`pmix_iof_process_iof` does. Nothing here needs to reap one: the request
holds a `PMIX_RETAIN` on its requestor, so a non-NULL one is never
dangling, and `pmix_rte_finalize` drains the whole array.

**The notification purge is deliberately asymmetric.** A cached
notification whose target list still names a departed proc is left alone
unless that proc was its *only* target, or unless a whole namespace is
being deregistered and the target is that namespace's wildcard. Removing
a wildcard target for one departing rank would be wrong — the other ranks
are still there — and a stale specific-rank target costs nothing: the
delivery attempt fails harmlessly and the room ages out of the hotel.

## The event registration store

`pmix_server_globals.events` is a list of `pmix_regevents_info_t`, one
per event code (plus one keyed `PMIX_MAX_ERR_CONSTANT` for default
handlers), each owning a `peers` list of `pmix_peer_events_info_t` — one
entry per registration message that named the code. Three invariants are
easy to get wrong.

**A peer legitimately holds more than one entry for the same code, so a
deregistration has to clear them all.** The client library packs a
handler's *whole* code list whenever any code in that list is new to this
server, so a client that registers one handler for `{A}` and a second for
`{A, B}` sends both lists and we record `A` twice — each entry carrying
that handler's own `PMIX_EVENT_AFFECTED_PROC` filter. **That filter does
not gate delivery**, and must not: a handler registered later for an
already-active code sends no message at all, so the entries we hold do
not describe every handler the peer has. `_notify_client_event` forwards
on the code alone and the receiver filters per handler — see the fan-out
section of [`src/event/AGENTS.md`](../event/AGENTS.md). What still reads
the recorded filter is `_check_cached_events`, replaying against the
registration that is in front of it.
It then sends exactly one deregistration for `A`, when its last handler
for `A` goes away. `pmix_server_deregister_events` stopped at the first
match and left the rest behind for the life of the connection: the server
kept forwarding the code to a peer with no handler for it, and `peers`
never emptied, so `pmix_server_prune_reginfo` never fired and the host was
never told to stop either.

**`reginfo->active` is a promise to every future registrant, so a host
that refuses must have it given back — on both arms.** `mark_activations`
sets it for the codes a request is about to ask the host about, sorting
them to the front of the array so the host is handed just that subset;
`undo_activations` is its inverse, and the only thing that reads the flag
is the next registration deciding whether to ask again. The synchronous
refusal always called `undo_activations`; the asynchronous one did not, so
a host that accepted a registration for processing and then failed it left
the code marked active forever — and every later registrant for it was
told it succeeded and then never saw the event. `pmix_setup_caddy_t`
carries `nactive` for exactly this. The undo runs on the progress thread
(`_failed_registration`), *not* in the host callback, because the store is
progress-thread state — `regevopcbfunc` may be called on the host's own
thread and does nothing but thread-shift.

**A refused registration also takes back the store entries it added.**
Each `PMIX_REGEVENTS_CMD` gives the `pmix_peer_events_info_t` entries it
adds a `regid` unique to that message, and the caddy carries it to the
host's callback. When the host refuses - synchronously, through the
`cleanup` exit of `pmix_server_register_events`, or in its callback,
through `_failed_registration` - `remove_registration()` removes exactly
the entries carrying that `regid` and prunes any code's
`pmix_regevents_info_t` with nobody left on it, so the store holds what
it held before the request. Matching on the peer would not do: a peer
may hold several entries for one code, one per registration message that
named it, and only the refused message's entries are to go. The
activations are undone first, so the prune does not ask the host to stop
forwarding a code it never agreed to forward. Before this, the entries
stayed until the peer deregistered or departed, and the server forwarded
the code to a peer whose client had recorded no handler for it. Covered
by `test/unit/server_events.c`. Note also that
`pmix_peer_events_info_t::enviro_events` is written and never read
anywhere in the tree — the same shape as `pmix_iof_req_t::flags`.

**The cached-event replay answers with the registration's status, not its
own.** `_check_cached_events` runs after a successful registration to hand
a late registrant anything already in the notification hotel that matches
its codes, its affected-proc filter and the event's range. It used to
report whatever the replay ran into, so failing to pack or queue one stale
event told the client its handler was not registered — while the server
had in fact registered it, leaving an entry the client would never
deregister. Note that all three arms have to attach that filter to the
caddy (`scd->procs`) and the host-completes-asynchronously arm did not, so
it replayed events the registrant had said it did not want; attach it
*before* the up-call, since the host may complete on another thread the
moment it has the caddy.

**The replay runs once per registration *message*, not once per peer, so
delivery has to be idempotent per peer.** The same fact that makes a peer
hold several entries for one code — the client sends another
`PMIX_REGEVENTS_CMD` for every handler naming a code new to us or
carrying a directive — means the same peer walks the whole notification
hotel several times, and the live dispatch may have delivered an event to
it before any of that. Nothing recorded what a peer had already been
sent: each replay re-sent the event, so the client's handler fired again,
and each replay decremented the event's `nleft` again, so an event
targeted at several procs was evicted from the cache before the rest of
them ever saw it. `pmix_notify_caddy_t` now carries a `notified` list and
`pmix_notify_mark_notified()` (in `src/event/pmix_event_notification.c`)
both queries and extends it. **Any path that hands a local peer a
notification on behalf of one caddy must go through it** — there are
three, and they live in three different subsystems: the live dispatch in
`_notify_client_event`, this replay, and the one a newly-connected tool
triggers in `src/mca/ptl/base/ptl_base_connection_hdlr.c`. The `trk`
namelist in the live dispatch dedups only within a single dispatch and is
not a substitute. The `nleft` decrement is also guarded on `0 < nleft`
now: it is a `size_t`, so the unguarded form wrapped to `SIZE_MAX` and
pinned the event in the hotel rather than evicting it. Covered by
`test/unit/server_events.c`, whose replay cases fail an unfixed library.

**The range is the last field of a `PMIX_NOTIFY_CMD` and both cache
replays used to omit it.** The live dispatch has always appended it; the
two replays stopped after the info array. A client ignores the trailer,
but a tool reads it to decide whether the event has to go on to its own
host and **defaults a missing one to `PMIX_RANGE_LOCAL`** — so every
event a tool picked up from the cache silently lost its range. All three
producers now agree. Appending a field at the end is the only wire change
the interop rules allow, and it costs an older reader nothing; see
[Wire format and interoperability](#wire-format-and-interoperability).

**The acknowledgement is queued before the replay, and it takes two
events to arrange that.** A client must have its registration's
completion callback — and with it the handler's reference index, which
is what an application keys per-handler state on and what it needs to
deregister a one-shot from inside itself — before any event the replay
digs out of the cache. The two arms that complete locally get it for
free: they return `PMIX_OPERATION_SUCCEEDED`, so the switchyard's caller
packs and queues the reply inline before the shifted
`_check_cached_events` can run at all. The host-async arm does not: there
the reply *is* `scd->opcbfunc`, and that callback
(`pmix_server_events_cbfunc`) thread-shifts once more before it queues
anything, so sent from inside the replay it landed behind every relay.

So `_check_cached_events` now does nothing but answer the requestor and
post `_replay_cached_events` as a second event. Both activations happen
on the progress thread, which is the only thread that drains the event
base and drains activations in the order they were made — the single
progress thread is a design invariant of the library, not an incidental
property of libevent, so this ordering is as solid as the "a shifted
event runs after we return" argument used everywhere else here.

Two consequences for anyone editing this. **The replay is one event-loop
turn later than it used to be** on all three arms, which is why
`test/unit/server_events.c` needs `settle()` (two barriers) rather than
one wherever it waits for a replay — a single barrier passes or fails on
timing. And **the reply must stay in `_check_cached_events`, not move
into the replay**: putting it back at the end of the replay is exactly
the defect, and the ordering case in that test fails when it does.

## IOF forwarding

Standard-I/O forwarding is buffered through `pmix_server_globals.iof`
(cache of `pmix_iof_cache_t`) with bounds on its entries (`max_iof_cache`)
and its memory (`max_iof_cache_bytes`), and an
`iof_residuals` list for partial (pre-newline) bytes. `PMIx_server_IOF_deliver`
is the public push; `pmix_server_iofreg` / `iofdereg` / `iofstdin` are
the client-driven pull/registration commands. Note `pmix_server_process_iof`
drains the cache into a newly registered request so a late subscriber
still sees recently produced output.

**A spawned job inherits its parent's forwarding, and the reason it has
to is worth understanding before touching `pmix_server_spawn_parser`.**
That parser used to default the output channels on only for a **tool**,
so a spawn issued by an ordinary client subscribed to nothing and the
child's output matched no request, was cached, and aged out unseen
([openpmix#4120][i4120]). The fix is *not* to forward the child's output
to the spawning client: a client has nowhere to put it — every place
that would arm local writing is deliberately tool-only, and
`pmix_globals.iof_flags.local_output` is false for a non-singleton
client — so that merely moves the drop one hop later.

What the child gets instead is whatever the *parent job* has.
"The parent's settings" are not stored anywhere as settings; what exists
is the set of live subscriptions covering the spawning process's job,
which is the same thing seen from the other end — **whoever receives the
parent's output should receive the child's**. `inherit_parent_iof()`
clones each such request onto the child's namespace, keeping the
requestor, channels, formatting *and `remote_id`*, so the child's output
lands at the requestor under the handler id the parent's already uses.

The ordering is: the channels named on the spawn decide, else the parent's
subscriptions on every channel. For a process of a job, the channels it
names true are themselves inherited — cloned from the parent's
subscriptions on those channels only — and are never forwarded to the
process. **There is deliberately no third level.** If nothing is
watching the parent there is nowhere for the child's output to go, and
falling back to forwarding it to the spawner would be a loopback rather
than a fallback — output is never forwarded to an application process,
which would only emit it again on its own stdout for the runtime to
collect and forward a second time. (An `iof_spawn_default` MCA parameter
was written for that slot and removed before merge for this reason;
PRRTE's existing `prte_rmaps_default_inherit` is the place to control
inheritance from, and layering a second one would only confuse users.)
`pmix_server_spawn_parser` reports the first of those through its
`inherit` out-parameter — **naming any one
output channel settles all of them**: what is not named true is not
forwarded, and naming one `false` is how a spawn asks for silence from a
job whose parent is being watched. A tool is not a member of a job, so it has no
parent and keeps its own "forward everything to me" default; `prun`
depends on that.

**Both of those defaults are what the parser exists to apply, so it has
to run even when the spawn carried no directives at all.**
`PMIx_Spawn(NULL, 0, apps, napps, ...)` is a legal request and reaches
the server with a wire `ninfo` of zero; `pmix_server_spawn` used to skip
the parse in that case, leaving `cd->channels` and `cd->inherit_iof` at
the values `scadcon` gave them — forward nothing, inherit nothing — so
`pmix_server_process_iof()` returned having registered nothing. A client
spawning that way was rescued by the delivery-time half above; a tool
spawning that way was not, because ancestry cloning looks for
subscriptions covering the *parent*, and nobody forwards a tool's own
output. "Named no channel" and "sent no directives" are the same input
to this decision, which is why both call sites in `PMIx_Spawn_nb` parse
unconditionally and the server now does too.

Two things fall out that are easy to get wrong:

- **`drain_cache()` is driven by namespace, not by request.** A job can
  inherit more than one watcher, and a cache entry is consumed the moment
  it is forwarded — so draining per-request would hand the cached head of
  the stream to whichever watcher was cloned first and the rest of the
  stream to all of them.
- **The clone is subject to the same screens `pmix_iof_process_iof`
  applies before forwarding** (non-NULL requestor, non-NULL
  `requestor->info`, not finalized). A request it would refuse is not
  worth inheriting, and the `info` read is load-bearing rather than
  defensive because the verbose line dereferences it.

**Inheritance is decided in two places, and the second is the one that
works on a multi-node DVM.** `pmix_server_process_iof()` runs on the
server that *processed the spawn* — the one hosting the spawning
process. The watching tool's subscription lives on the server the *tool*
attached to. On a single-node DVM or under `prterun` those are the same
server and the spawn-time clone is the whole story; on a multi-node DVM
they are not, and the clone gets built where the output never arrives.

So `_iofdeliver` carries the other half: when a chunk of output matches
no subscription — the point at which it would otherwise go into the
cache to age out — `inherit_from_ancestry()` walks the source
namespace's `PMIX_PARENT_ID` chain and clones the subscriptions covering
the first ancestor anybody here is watching. That decision is taken on
the server the output *reaches*, which for every PRRTE launcher is the
HNP: every prted forwards to the HNP, and the HNP hands everything it
receives to its own PMIx server, where a `prun`/`prterun` tool's
subscription is. Six things about it are load-bearing:

- **It clones rather than delivering the one chunk.** Every later chunk
  from that namespace then takes the ordinary walk above, so the
  datastore is consulted once per namespace instead of once per line of
  a watched job's output. The clone is made by the same
  `clone_iof_reqs()` the spawn-time path uses and has the same lifetime,
  so this adds no lifetime question that was not already there.
- **`PMIX_PARENT_ID` is per-process job data**, which is why the lookup
  works on a server that had nothing to do with the spawn: PRRTE adds it
  in `prte_pmix_server_register_nspace()` for every daemon that
  registers the namespace. `pmix_pfexec` records it for the job as a
  whole instead, so `get_parent_id()` tries the specific rank and then
  the wildcard.
- **The walk is transitive and bounded** (`PMIX_IOF_MAX_ANCESTRY`, in
  `src/common/pmix_iof.h`, shared with the tool's walk for formatting). A
  grandchild of a watched job is watched; the chain is host-supplied
  data, so the bound is what stops a malformed or circular one from
  spinning the progress thread.
- **A clone remembers whose it was** (`inherited_from`, `inherited`), and
  the first chunk sent through it names that ancestor to the requestor as
  `PMIX_PARENT_ID` inside `PMIX_IOF_JOB_DIRECTIVES`, so the requestor can
  format the job the way it formats the ancestor. See the
  `PMIX_IOF_JOB_DIRECTIVES` entry in `src/common/AGENTS.md`.
- **A clone goes when its original does.** It keeps the original's
  requestor and `remote_id`, and so does a clone of a clone.
  `pmix_server_iofdereg()` removes every inherited request carrying both
  along with the one it was asked to remove, and the host's stop request
  names their jobs and channels as well as the original's.
  `test/unit/iof_output.c` covers a child and a grandchild.
- **The two halves are independent.** Neither needs the other to have
  run, and where both apply the second finds the subscription the first
  created and does nothing.

**The host gets the final say through `PMIX_IOF_INHERIT`, and where it is
read follows from the two halves being on different daemons.** The
attribute is a boolean the host places in the *job-level information of
the spawned namespace*; absent means "inherit", so a host sends it only
to say no. Nothing about it is read by the spawned processes — it is
server-side state that happens to be keyed by their namespace, read out
of the local datastore by `iof_inherit_allowed()` exactly as
`PMIX_PARENT_ID` is. That channel is what makes it reach the server the
output arrives at, which may have had nothing to do with the spawn; a
directive carried with the spawn request, or a server-wide default at
`PMIx_server_init`, would reach one of the two sites and not the other
(and the latter cannot express a per-job answer at all, while PRRTE's
`inherit` is per-job).

**A spawn that named its output channels reaches the other servers the
same way.** `pmix_server_state_channels()` replaces whatever the request
named with all three of `PMIX_FWD_STDOUT`/`STDERR`/`STDDIAG`, as the parser
resolved them, before the directives go to the host or to pfexec; the host
registers them with the job (PRRTE does with any directive it does not act
on). `pmix_iof_check_flags()` puts them on the namespace as
`iof_flags.fwd`/`fwd_given`, and two things read them: `inherit_mask()`
limits the delivery-time clones to the channels named true (the host's
`PMIX_IOF_INHERIT` is not consulted for such a job), and `_iofdeliver()`
writes a channel the job did not name true to its output files only
(`pmix_iof_write_output_files()`), never to our own stdout/stderr. Without
this, `prterun` printed a job's output whatever its spawn said, and the
delivery-time half cloned the parent's subscriptions onto a job that had
turned them off ([openpmix#4407][i4407]). Because a clone can now carry
fewer channels than the output arriving for the job, `clone_iof_reqs()`
skips a subscription it has already cloned onto the job and counts it as
covering it, so the walk stops there as before.

**Two exceptions to the mask, both for output files.** The writer of a job's
files (`PMIX_IOF_FILE_WRITER`) is cloned every channel, whatever the job
named - `has_file_writer()` - and told which are for the files alone. And a
server that writes the output itself has no subscription to clone: at
registration `pmix_server_iof_inherit()` gives the job its parent's
formatting, under its own directives, and its parent's files if it names none.

**A refused clone is reported to the job.** `clone_iof_reqs()` marks the job
(`iof_refused`) when its permissions keep a watcher out, and
`iof_files_refused` when the writer of its files is not its owner.
`tell_refused()` raises `PMIX_ERR_IOF_FAILURE` when output arrives that nobody
is sent, or whose files nobody writes: once per job, to its processes, and
marked `PMIX_EVENT_NON_DEFAULT` so that a default handler does not end a
process over it.

**At the spawn-time site, "the host said nothing" and "we cannot ask yet"
must not be conflated** — it is the one place they are distinguishable.
That site runs from the spawn *completion*, and whether the child's
namespace has been registered with this server by then is the host's
business: a daemon hosting none of the child's processes may never
register it. A fetch that found nothing would read as "inherit", which is
the wrong way to be wrong — it would clone against the host's wishes and
nothing takes a clone back. So `inherit_parent_iof()` looks the namespace
up in `pmix_globals.nspaces` first and returns without cloning when it is
absent, leaving the decision to the delivery-time half, which cannot run
before the namespace exists. Deferring is never behaviorally wrong; it
only postpones. That is also why `test/unit/iof_inherit.c` registers its
child namespace before driving the spawn-time cases — without that they
exercise the deferral rather than the inheritance.

What is still PRRTE's is a tool attached to a **non-HNP** daemon, and a
tool that attaches to a running DVM and `PMIx_IOF_pull`s a job's output:
the first never receives another node's output at all (the HNP relays
elsewhere only by `jdata->originator`), and the second is not recorded
against the job anywhere. Both need PRRTE to keep a *set* of interested
daemons; see `src/mca/iof/AGENTS.md` in PRRTE for the relay path, and
[`docs/how-things-work/iof_inheritance.rst`](../../docs/how-things-work/iof_inheritance.rst)
for the whole design.

Coverage: [`test/unit/iof_inherit.c`](../../test/unit/iof_inherit.c) for
both halves — note its delivery cases deliberately use a channel the
watcher did not subscribe to, so `pmix_iof_process_iof()` returns at its
channel test and the identity-only peer stubs never reach a pack. The
multi-daemon half is
[`contrib/dockerswarm/run-spawn-iof.sh`](../../contrib/dockerswarm/run-spawn-iof.sh),
whose case 3 puts the tool, the spawning rank and the child job on three
different daemons — the geometry in which nothing about the answer can
be local.

[i4120]: https://github.com/openpmix/openpmix/issues/4120
[i4407]: https://github.com/openpmix/openpmix/issues/4407

**The three client-driven commands own the arrays they unpack, and the
`pmix_setup_caddy_t` will not believe it without being told.** They are
the mirror image of the two public push APIs, which park the *caller's*
proc array and byte object on the same members and must detach them
before releasing (see the caddy-zoo section). Here the arrays are ours,
so the caddy needs `copied` set for `info` and a non-zero `nbo` for the
byte object — and both were missing. Note the two halves fail
differently: `pmix_server_iofreg` and `iofstdin` leaked only on their
error returns, because their completions (`_iofreg`, `stdcbfunc`) free
the array explicitly, while `pmix_server_iofdereg` leaked on *every*
deregistration, since `_iofdereg` has no such free. And `nbo` left at
zero frees the byte object's container while leaking its payload —
`PMIx_Byte_object_free` runs its destruct loop `n` times and then frees
the array, so zero means "free the box, keep the contents."

**A two-caddy handler's completion owes the switchyard caddy its
release.** `pmix_server_iofreg` and `iofdereg` park the switchyard's
`pmix_server_caddy_t` on `cd->cbdata` of their own `pmix_setup_caddy_t`
and then return `PMIX_SUCCESS`, so the switchyard lets go of it — and
`scaddes` does not reach `cbdata`, so releasing the setup caddy releases
nothing else. `_iofdreg` gets this right with three explicit releases;
`_iofreg` released only the setup caddy, so the server caddy and the
`PMIX_RETAIN` it holds on the requesting peer leaked on **every** IOF
pull registration — pinning that peer, and everything hanging off it, for
the life of the server. Both halves of the pair owe it: the outer
callback's `progress_thread_stopped` arm had the same hole, and so did
`pmix_server_spcbfunc`, the spawn completion, which nests the same way.
Whenever a handler nests one caddy inside another, write down which one
releases which; the destructors will not do it for you.

**A registration the host refuses has to come back out of
`pmix_globals.iof_requests`.** `pmix_server_iofreg` adds the
`pmix_iof_req_t` — which takes a `PMIX_RETAIN` on the requestor — before
the up-call, because the refid has to be in hand to report. `_iofreg`
removes it again when the host fails the request *asynchronously*; the
synchronous refusal did not, leaving an entry that pinned the peer for
the life of the server and went on matching output for a pull that was
never granted. Deregistration is deliberately not symmetric: it drops
the local entry *before* the up-call and does not restore it if the host
refuses, because the client asked to stop and the refid it would be
handed back could not be the same one.

**A deregistration has to tell the host *what* to stop.**
`pmix_server_iof_fn_t` is documented in
[`include/pmix_server.h`](../../include/pmix_server.h) as removing this
server from the distribution list "for the specified channel/proc
combination" when `PMIX_IOF_STOP` is among the directives — and the
deregistration wire message carries neither a proc array nor a channel
mask (see the `PMIX_IOF_DEREG_CMD` packer in
[`../common/pmix_iof.c`](../common/pmix_iof.c): it is `{ndirs,
directives, remote_id}` and nothing else). `pmix_server_iofdereg` handed
the host a freshly allocated `pmix_setup_caddy_t` with `procs`, `nprocs`
and `channels` all still empty, so the host was asked to stop forwarding
nothing and went on relaying that job's output to a server with no
registration left to match it — where every chunk fell through the
delivery walk into `pmix_server_globals.iof` and evicted a real entry.
The request being torn down is the only place those values exist, so
copy them off it before it is released (`scaddes` frees `cd->procs`
unconditionally, and `req` goes on the next line). Covered by
`test/unit/iof_output.c`, whose host stub records what it was told to
stop.

**The delivery walk serves every registration, so the status it reports
must not be the last one's.** `_iofdeliver` loops over
`pmix_globals.iof_requests` calling `pmix_iof_process_iof`, which answers
`PMIX_OPERATION_SUCCEEDED` when it forwarded, `PMIX_SUCCESS` when the
request simply does not cover this source or channel, and an error when
it could not pack or send. Assigning the loop variable straight into the
completion status therefore reported whatever the *last array slot*
happened to return: a pack failure on request N was erased by request
N+1 declining, and a delivery that reached every subscriber was reported
failed whenever the last slot was the one that broke. Keep the first real
failure in a variable of its own and carry on serving — the same shape
`_register_resources` uses for the job-info walk.

**`max_iof_cache` of zero used to mean "cache without limit".** The
eviction test was `==` against the list length, so at a bound of zero the
list was empty, the eviction found nothing to remove, and the append ran
anyway — after which the two were never equal again. Zero now means what
it says (the bytes are dropped), and the test is `>=` so a bound of one
behaves too.

**Any one job may hold a quarter of the cache's memory.** `cache_output()`
drops the job's own oldest output to stay within that, and the oldest of all
to stay within the whole. What each job holds is in a `pmix_iof_job_t`,
which exists while the job has output in the cache. The destructor of an
entry takes it out of that account (`pmix_server_iof_uncache()`), so an
entry is removed by taking it off the list and releasing it, as ever. Once
the host deregisters the job, `pmix_server_iof_job_ended()` starts a timer,
and what nobody asked for in `iof_ended_hold` seconds (120) goes. An account
made after that, for output that came late, gets its timer when it is made.
A new job of the same name has an account of its own. Covered by
`test/unit/iof_pull_approval.c`.

**The cache copy is the one place in this file where an unchecked
allocation is not covered by the "the unpack screens a NULL destination"
rule.** What follows each of the three allocations there is a `memcpy` or
a `PMIX_INFO_XFER`, not an unpack, so out of memory took the progress
thread down. Dropping the bytes is the honest answer: they were headed
for a cache nobody has yet asked to read.

**`pmix_pointer_array_add` is what makes an IOF request reachable, and
its failure has to be checked at all three sites** (`pmix_server_iofreg`,
`pmix_server_process_iof`, `clone_iof_reqs`). The index it returns *is*
the refid handed back to the client, so a failed add reported a garbage
handler id — and left the request orphaned along with the `PMIX_RETAIN`
it holds on the requestor, since the array was the only thing that would
ever have found it again.

**`PMIx_server_IOF_deliver`'s `source` and `bo` are not optional the way
`info` is.** Both are dereferenced on the progress thread, the source by
a verbose line whose arguments are evaluated whether or not the channel
is open. Same rule as the process-set entry points above; the entry point
is the only place they get screened.

**Every count these handlers read off the wire needs the count
check**, for the reasons set out under "What *does* need screening"
below. `pmix_server_iofdereg` is the `+ 1` shape: it sizes its array as
`ninfo + 1` so it can seed `PMIX_IOF_STOP` in the last slot itself, so
the count is screened before that sum is formed. `pmix_server_iof_handler`,
`iofreg` and `iofstdin` are the plainer shape, but `iofreg` also copies
its proc array again afterwards walking the `size_t` rather than the
`int32_t` the unpack consumed. Covered by `test/unit/iof_output.c`, whose
wrap case aborts rather than fails if the screen is removed.

## Inventory collection

`pmix_server_inventory.c` is short and reads as though several things in
it could be wrong. They are not, and the reasons are worth knowing
before you "fix" one:

- **An inventory sweep on a server with no `pnet`/`pgpu` components is a
  success, not a failure.** Both entry points in the `pmix_pnet` /
  `pmix_pgpu` API tables are always non-NULL (they are the `_base_`
  functions, wired up statically in each framework's `*_base_frame.c`),
  and each walks its `actives` list and returns `PMIX_SUCCESS` when that
  list is empty. So the `goto report` arms mean a component really
  failed. What that reasoning assumes is that the framework was
  *opened* - see the next entry, which is the one thing here that really
  was wrong.
- **"The library is initialized" is not the question these entry points
  have to ask; "the *server* library is initialized" is.** Both of them
  fan out to `pmix_pnet` and `pmix_pgpu`, and those frameworks are opened
  in exactly one place in the tree: `PMIx_server_init`. Until then
  `pmix_pnet_globals.actives` and its `pgpu` twin are only
  `PMIX_LIST_STATIC_INIT`, whose sentinel `next` is NULL - so the
  `PMIX_LIST_FOREACH` in each base fan-out dereferences NULL rather than
  finding the list empty — so a tool that called either API was answered
  `PMIX_SUCCESS` and then took a SIGSEGV on the progress thread. A second
  initialization flag was tried as the screen and has since been removed:
  the fix belongs in the macro, which now points a static sentinel at
  itself so the walk finds nothing instead of dereferencing NULL. **Note
  for anyone tempted to screen on the process type instead**:
  `PMIX_PROC_LAUNCHER` is `PMIX_PROC_TOOL | PMIX_PROC_SERVER |
  PMIX_PROC_LAUNCHER_ACT`, so a launcher that came up through
  `PMIx_tool_init` reads as a server. Covered by
  `test/unit/server_inventory.c`, whose
  cases run in a forked child because against an unfixed library the
  crash lands after the call has already returned.

  **Every other public `PMIx_server_*` entry point screens the same wrong
  flag**, and `pmix_server_globals` has the same static-initialization
  problem its lists do. The remaining entry points are listed in
  `docs/todo.rst`; each one needs checking against its real callers
  before the screen is added, because some of them (the `preg` and hwloc
  helpers in `pmix_server_setup.c`, for instance) work perfectly well in
  a client and must keep doing so.
- **The inventory is an opaque `PMIx_Info_list` handle, not a list of
  your own.** `clct` used to construct a bare `pmix_list_t` on the stack,
  hand its address to the `pnet`/`pgpu` `collect_inventory` fan-outs — whose
  hooks took a `pmix_list_t *`, which is what invited it — and cast it into
  `PMIx_Info_list_convert()`. That worked only for as long as the handle's
  concrete class stayed `pmix_list_t`, and it said nothing at all about
  what the entries on it had to be: `pnet/tcp` appended a `pmix_kval_t`,
  while the converter reads entries as `pmix_infolist_t`. A `pmix_kval_t`
  is `{super; char *key; pmix_value_t *value;}` and a `pmix_infolist_t` is
  `{super; pmix_info_t info;}`, so the converter read the `char *` key
  **pointer's bytes** as the head of a `pmix_info_t`'s key array and a
  `pmix_value_t` out of memory well past the end of a forty-byte
  allocation. It does not reliably fault; what it produces is an entry
  with a garbage key and `PMIX_UNDEF` for a type, handed to the host under
  `PMIX_SUCCESS`, with the blob the collector just assembled gone. It now
  starts a real list, the hooks take `void *`, and collectors add with
  `PMIx_Info_list_add()`. `test/unit/server_inventory.c` asserts the shape
  of a collected entry, though only a build configured `--with-tcp` and run
  with `PMIX_MCA_pnet=tcp` reaches that arm.
- **`PMIx_Info_list_convert` copies.** It `PMIx_Info_xfer`s every element
  into a freshly created array, so `clct` owns what it hands back *and*
  still owes the list a `PMIx_Info_list_release()`. Doing both is not a
  double free. `PMIX_ERR_EMPTY` from it means "nothing collected" and is
  mapped to success with a NULL array — but a list carrying a recorded
  failure reports that instead, ahead of `PMIX_ERR_EMPTY`.
- **`cirelease` is handed to the *host*, so it can run on the host's
  thread.** That is safe only because it touches nothing global — it
  frees the converted array and releases the caddy. Do not grow it into
  something that walks `pmix_server_globals`; thread-shift instead.
- The blocking arm of `PMIx_server_deliver_inventory` returning
  `PMIX_OPERATION_SUCCEEDED` rather than `PMIX_SUCCESS` is the
  convention every blocking `PMIx_server_*` form here follows (see
  `pmix_server_setup.c` and `pmix_server_registration.c`), not a slip.

## Resolving peers and nodes

`pmix_server_resolve.c` answers the two "convenience" queries. Both entry
points have the same shape: unpack the request, build a one-element
`pmix_query_t` on `cd->query` describing it, offer it to
`pmix_host_server.query` because the host has the more global view, and
only if that comes back with anything other than `PMIX_SUCCESS`
thread-shift to a local handler that answers out of our own GDS. The two
local handlers are also the fall-back target of the *reply* path: the
error arms of `pmix_server_respeers_cbfunc` / `_resnodes_cbfunc` shift the
same caddy to them when the host accepted the query and then failed it.
So the local handlers may be entered from two places, and both rely on
`cd->query->qualifiers` still carrying what the entry point put there —
two elements for peers (nspace, hostname), one for node (nspace).

**`docs/how-things-work/resolve.rst` is the contract, and it is not the
one you would guess.** Read it before changing any status these handlers
return; several answers that look like unreported failures are what the
document requires:

- A namespace that is known but currently has no nodes assigned answers
  `PMIX_SUCCESS` with a **NULL** node list. That is a successfully
  executed request, not a miss, and `PMIx_Resolve_nodes` says exactly the
  same thing when it resolves out of the client's own store — so a server
  that handed the raw fetch status back made one server answer one
  question two different ways depending on which side computed it, and
  cost the caller a documented success. Only `PMIX_ERR_NOT_FOUND` gets
  this treatment; `PMIX_ERR_INVALID_NAMESPACE` (we have never heard of
  it) and `PMIX_ERR_DATA_VALUE_NOT_FOUND` (the host never supplied the
  data) are real answers and go back as they are.
- The peers side is asymmetric on purpose. A node that is not on the
  namespace's list is `PMIX_SUCCESS` with zero procs, but a node that
  *is* on the list with no `PMIX_LOCAL_PEERS` recorded against it is
  `PMIX_ERR_DATA_VALUE_NOT_FOUND` — the document spells out both. Do not
  "make these consistent."

**The tri-state does not apply to the `query` up-call here.** Both entry
points treat anything other than `PMIX_SUCCESS` — including
`PMIX_OPERATION_SUCCEEDED` — as "the host is not answering this one" and
fall through to the local handler. That is right rather than a missed
arm: the whole product of this up-call is an info array delivered through
the callback, so there is no coherent "done now, no callback" result to
receive, and the host having declared itself done means it will not call
back and cannot double-answer the client. Same reasoning as the
`direct_modex` up-call in `pmix_server_get.c`.

**The aggregate peer walk counts in one pass and fills in another, and
the two have to agree.** A request naming no namespace walks
`pmix_globals.nspaces`, builds one `"<nspace>:<peerlist>"` string per
namespace with `pmix_asprintf`, and accumulates the peer count as it
goes; it then sizes a `pmix_proc_t` array from that count and walks the
strings *again*, splitting each back apart to fill it. The split used
`strchr`, i.e. the **first** colon — but a namespace is an arbitrary
string the host assigned and nothing forbids a colon in it, so a
namespace such as `"res:ut,x"` yielded three comma-separated fields on
the way back where two peers had been counted on the way out, and the
third was written past the end of the array. Split from the right
(`strrchr`): the delimiter we inserted is the last colon, because the
peer list is a comma-delimited list of ranks. And bound the fill by the
allocated count anyway — a peer list is host-supplied data and the two
passes agreeing is not something this function can prove. Note also that
the array must be freed with the count that was *allocated*, not the
count that was filled, on every path out.

The whole file is covered by
[`test/unit/server_resolve.c`](../../test/unit/server_resolve.c), which
registers a colon-bearing namespace precisely to hold the two passes
against each other.

## Wire format and interoperability

Everything crossing the socket obeys the top-level Version
Interoperability rules: append-only message layouts, tolerate short
buffers from older peers, never reorder. Concrete patterns you must
preserve:

- **The oldest client served is v2.1.** v1.x and v2.0 peers are refused
  at connection (see "Version floors" in
  [`src/mca/ptl/base/AGENTS.md`](../mca/ptl/base/AGENTS.md)), so there is
  no longer any reply shaped for them - do not reintroduce a
  `PMIX_PEER_IS_V1`/`V20` branch.
- **Version-gated fields** are unpacked defensively — e.g. `log`
  version-gates its timestamp unpack on `PMIX_PEER_IS_EARLIER(peer,3,0,0)`,
  which is live: a v2.1 client sends none.
- **The command enum `pmix_cmd_t` is a wire value** (in
  `src/include/pmix_globals.h`). New commands append at the end; the
  switchyard grows a new `if (PMIX_NEW_CMD == cmd)` block; never
  renumber. `PMIX_GDS_FALLBACK_CMD` is the reference for how a command
  was added.
- A GET/collect byte-object payload is packed as an opaque
  `PMIX_BYTE_OBJECT` precisely so peers that don't understand its
  interior can still relay it.

Prefer a new attribute over a new command or API (top-level "Role of
Attributes"): most server-side extension is a new `PMIX_*` directive
parsed inside an existing handler, not a new switchyard case.

## Building

`src/server` compiles straight into `libpmix` via
[`Makefile.include`](Makefile.include), which appends the twenty `.c`
files to the top-level `sources` list and `pmix_server_ops.h` to
`headers`. Nothing here is conditionally compiled, so a change takes
effect with a plain top-level `make` on an already-configured tree; you
need `autogen.pl` + `configure` only when adding or removing a source
file. `help-pmix-server.txt` is a `show_help` file — if you add, remove,
or edit any message in it, a plain `make` in a git clone regenerates
the compiled `show_help` content (see the top-level guide for a
tarball).

## Testing what a single node cannot reach

Most of this directory is only half-exercised by `make check`. The
local-vs-remote decision in `pmix_server_get` has one arm on one node:
every rank is local, every key is already in the local datastore, and the
whole direct-modex engine — `local_reqs`, `remote_pnd`, `dmdx_cbfunc` →
`_process_dmdx_reply` → `pmix_pending_resolve` — never runs. That is
where the deferred-request lifetime bugs live.

Two suites cover the halves:

- [`test/unit/server_get.c`](../../test/unit/server_get.c) drives
  `pmix_server_get` directly against a registered nspace whose job size
  exceeds its local size, and asserts the classification and that nothing
  is left parked on `local_reqs`. It also drives the handler from a
  hand-packed buffer whose info count does not match its contents - one
  that wraps the allocation size and one that merely truncates - and
  those cases abort rather than fail if the screen is removed. Read its
  header for what it
  pins down and what it deliberately cannot reproduce.
- [`test/unit/server_dmodex.c`](../../test/unit/server_dmodex.c) covers
  `PMIx_Store_internal` and the `remote_pnd` deferral above, including
  the departure drain. It orders itself off `PMIx_Store_internal` rather
  than a sleep: that call blocks on the progress thread, so anything
  queued ahead of it has run by the time it returns.
- [`test/unit/server_control.c`](../../test/unit/server_control.c) drives
  `pmix_server_log` and `pmix_server_job_ctrl` from hand-packed wire
  buffers — the malformed-count screens, the appended `PMIX_LOG_SOURCE` /
  `PMIX_LOG_TIMESTAMP` directives (and the requester's own copies of
  them dropped), the `PMIX_REQUESTOR` a gateway hands `plog`, a cleanup-only request answered here whatever the
  requester's stamp holds, and the RFC precedence rule that a
  repeated cleanup directory upgrades the entry already on the epilog.
  The bad-directive-count case aborts rather than fails if the screen is
  removed, the same bargain `test/unit/iof_output.c` makes. It
  also drives `pmix_server_query` with mistyped query qualifiers — the
  server unpacks those off the wire, so it cannot rely on the screening
  `PMIx_Query_info_nb` does in the *requestor's* process, and
  `pmix_parse_localquery` checks each qualifier's type itself (a
  mistyped `PMIX_NSPACE` is one of the cases). Its `get_credential` case
  is the one place in the suite that reads a *reply* back:
  `PMIX_SERVER_QUEUE_REPLY` never arms
  the send event for a peer whose `sd` is negative, so the message comes
  to rest on `peer->send_msg` and a single process can unpack what the
  server actually packed. That peer must be a stand-in, not
  `pmix_globals.mypeer` — a reply to our own peer is looped back to us
  (see `src/mca/ptl/base/AGENTS.md`). Use that idiom rather than a host stub's
  arguments when what you need to pin down is what crossed the wire.
- [`test/unit/server_group.c`](../../test/unit/server_group.c) drives
  `pmix_server_group` from hand-packed wire buffers against a host stub
  that declines every request — declining is what makes each case leave
  `grp_collectives` empty, since the refusal arm answers every
  participant and tears the block down. Its empty-group-id case ends in
  SIGSEGV rather than a FAIL line if the screen is removed, and its
  late-registration pair is the only thing in the suite that reaches
  `pmix_server_grp_check_pending`: the block parks, the namespace
  registers, and the block must then go up to the host. Its driver
  thread-shifts, because the handler touches
  `pmix_server_globals.grp_collectives` and must not be called from
  `main()`.
- [`test/unit/server_fence.c`](../../test/unit/server_fence.c) drives
  `pmix_server_fence` from hand-packed wire buffers: the two malformed
  counts above, and a well-formed request whose seeded info slots must
  reach the host in the order the completion arms read them back. Its
  helper thread-shifts, because the handler touches
  `pmix_server_globals.collectives` and must not be called from `main()`.
  The info-count case aborts rather than fails if the screen is removed.
  Its host stub *declines* the fence on purpose — accepting
  would leave the completion to the test, and queueing a reply to a peer
  with no socket is not something a single-process program can do.
  A further case builds three trackers in a known list order and drives
  a `PMIx_server_register_nspace` across them, pinning both halves of the
  tracker-update walk above: that a registration adds to a hybrid
  tracker's local count rather than replacing it, and that a tracker
  naming an unregistered namespace does not mark the trackers behind it
  incomplete.
  A separate case drives the *completion*, `pmix_server_modex_cbfunc`,
  over a hand-built two-participant tracker with a failing status and
  reads back what was queued for each — the shape that catches both a
  reply loop that abandons participants and a status the loop clobbers.
  It reads the replies off `send_msg`/`send_queue`, per the
  `test/unit/server_control.c` idiom below. Its host stub can also
  *accept* the operation, which is the only way to reach the state where
  the host owns a tracker that is still on the `collectives` list - a
  declining stub tears the tracker down on the spot - and that is what
  the second-contribution case needs.
  `test/unit/tracker_match.c` and `test/unit/trk_complete.c` cover the
  tracker-identity and completion-predicate halves of the same file, and
  [`test/unit/collect_job_info.c`](../../test/unit/collect_job_info.c)
  covers `PMIx_server_collect_job_info`, including the case where one
  named namespace cannot be answered for and must not discard the job
  info collected for the others - and the other end of that rule, where
  *none* of them could be answered. Skipping a namespace is right;
  skipping all of them and still reporting `PMIX_SUCCESS` hands the
  caller an empty buffer it cannot tell from a collected one, and a host
  ships that onward as the job info it asked for. The man page had
  documented `PMIX_ERR_NOT_FOUND` for this all along.
- [`test/unit/server_fabric.c`](../../test/unit/server_fabric.c) drives
  `pmix_server_device_dists` from a hand-packed buffer that carries no
  topology — the "use your own" path — and asserts that a locally
  computed distance array is handed over with a release function rather
  than freed on the spot. Note it reports SKIP rather than PASS on a host
  whose hwloc finds no OS devices (a bare macOS one), because there is
  then no answer to hold the contract against; the leak half of it only
  shows under valgrind.
- [`test/unit/server_setup.c`](../../test/unit/server_setup.c) covers the
  job-preparation calls above, driving every one of them through its
  public entry point in the blocking form — which makes the ordering
  deterministic without a single sleep, since a blocking
  `PMIx_server_*` call does not return until its handler has run. It
  builds its `PMIX_GROUP_JOB_INFO` blob with
  `PMIx_server_collect_job_info`, which is what produces that format in
  the first place, and then asserts both halves of the borrow rule: that
  the call reports success rather than end-of-buffer, and that the
  caller's byte object still has its bytes afterwards. It pairs every
  mistyped array with a well-formed one, so the screens are held to
  accepting what they should. Three groups of case there — the argument
  screens and both mistyped arrays — take an unfixed library down rather
  than failing it; that was checked by reverting each screen in turn, and
  a regression therefore looks like an empty log and exit 139, not a FAIL
  line. The four entry-point refusals are the exception to the
  "everything through the blocking form" rule: they run in a forked
  child, before this process becomes a server, and use the *non-blocking*
  form deliberately — the blocking one would have an unfixed library hang
  the child on a lock the dead progress thread can no longer wake, and a
  hang is a worse failure report than a signal.
- [`test/unit/server_resolve.c`](../../test/unit/server_resolve.c) drives
  `pmix_server_resolve_peers` / `pmix_server_resolve_node` from
  hand-packed wire buffers against a host module with no `query` entry
  point, so every request takes the local handler. It registers three
  namespaces — a plain one, one whose *name* carries the `:` delimiter
  the aggregate walk inserts, and one with no node map at all — and reads
  the replies back off `send_msg`, per the `test/unit/server_control.c`
  idiom. The colon-bearing namespace is what holds the aggregate walk's
  counting pass and its filling pass against each other; with the
  `strrchr` split or the fill bound removed, that case reports the wrong
  peer count or aborts. The bare namespace pins
  the "known namespace, no nodes assigned" answer that
  `docs/how-things-work/resolve.rst` requires to be a success.
- [`test/unit/event_chain.c`](../../test/unit/event_chain.c) drives
  `pmix_server_register_events` / `pmix_server_deregister_events` from
  hand-packed wire buffers alongside its client-side event-chain cases —
  the default-handler entry that registration has to create, and the
  duplicate `(peer, code)` entries a deregistration has to clear in full.
  Its `client_evreq()` helper thread-shifts, because both of those touch
  `pmix_server_globals` and must not be called from `main()`.
- [`contrib/dockerswarm/run-server-tests.sh`](../../contrib/dockerswarm/run-server-tests.sh)
  is the multi-node half: direct modex, spawn-plus-connect across
  namespaces, group blocks spanning nodes, IOF pull/dereg against a
  persistent DVM, and a valgrind pass on the daemon — the only leak check
  anywhere that runs against the *server* library, since every other
  suite valgrinds a client. **Its stages put one rank per node
  deliberately**; with two ranks on a node a peer's data is answered out
  of local storage and the run can be green with the remote path broken.

After building, smoke-test per the top-level guide: `make check` in
`test/`, then `./simptest` in `test/simple/`. The server paths are
exercised by essentially every `test/simple` program — `simptest`
(fence/get), the connect/disconnect and group tests, the tool/debugger
tests (`simpdmodex`, `gwtest`, the pub/lookup tests), and the IOF tests.
Several server behaviors also have dedicated unit tests under
`test/unit` wired into `make check` (e.g. `collective_status.c` shares
`pmix_server_set_collective_status`). Prefer extending those over manual
checks. Do **not** diagnose functional failures against an
`--enable-test-build` tree (the shimmed components make functional tests
misbehave by design).

## When modifying code here

- **Trace the reply-ownership contract on every path.** For each command
  handler and its callbacks, confirm three things on every early-return
  and completion branch: the server caddy is released **exactly once**
  (by the switchyard on a non-SUCCESS return, or by the terminating
  callback on SUCCESS — never both, never neither); the client's reply is
  queued exactly once; and any locally allocated inner caddy / buffer /
  proc array / info array is freed on the paths that don't hand it off.
  Success-path leaks and error-path double-frees are the two dominant bug
  classes in this directory.
- **Respect the tracker lifecycle:** cancel timer → unlink from
  `collectives`/`grp_collectives` → release, exactly once; and detach the
  current `cd` from `local_cbs` before releasing a tracker/block on a
  host-error return.
- **Free every unloaded byte object** after packing it (`PMIX_UNLOAD_BUFFER`
  + pack `PMIX_BYTE_OBJECT` copies, so the unload allocation is yours to
  free).
- **Handle all three host up-call return codes** (`PMIX_SUCCESS`,
  `PMIX_OPERATION_SUCCEEDED`, error) at every `pmix_host_server.*` site.
- **Every framework `PMIx_server_init` opens, `PMIx_server_finalize` must
  close.** `pmix_rte_finalize` closes the frameworks `pmix_rte_init`
  opened and no others, so the four this file opens — `pmdl`, `psensor`,
  `pnet`, `pgpu` — are ours to give back. `pmdl` was missing for as long
  as it has existed, and the shape of the damage is worth knowing because
  a static build hides all of it: the framework's reference count never
  reaches zero, so its close function never runs, so
  `pmix_pmdl_globals.actives` keeps the modules it selected *and*
  `selected` stays true. A second `PMIx_server_init` then finds the
  framework already open, rebuilds nothing and re-selects nothing, and
  walks a list of modules that live inside component DSOs the repository
  unloaded during the first finalize. Under `--enable-mca-dso` that is a
  segfault on the first `parse_file_envars`; statically linked it is
  merely a leak, which is why it survived. Covered by
  `test/unit/runtime_init.c`'s second cycle, but **only** in the CI
  `mca-dso` job — check a new open/close pair by hand against
  `grep -c framework_open` / `_close`.
- **Never touch `pmix_server_globals` off the progress thread** — thread-
  shift first; re-thread-shift host callbacks that may arrive on the
  host's thread.
- **Match the nearest sibling handler exactly.** With ~20 near-identical
  `cmd → handler → *_cbfunc → _*cbfunc` quadruples, the safest way to add
  or change one is to diff it against a working neighbor and mirror its
  ownership discipline line for line.
- **Preserve wire compatibility:** version gating, append-only layouts,
  tolerate-short-buffer unpacks.
- **A kval built to carry a *borrowed* payload must give it up before
  release.** The recurring shape here is `PMIX_KVAL_NEW(kptr, KEY)` →
  point `kptr->value` at something → `PMIX_GDS_STORE_KV` →
  `PMIX_RELEASE(kptr)`. That release runs `kvdes`, which runs
  `value_destruct`, which frees the value's payload *outright* — a
  `PMIX_DATA_ARRAY` through `data_array_free`, a `PMIX_STRING` through
  `free`. And the store does not take the payload: `pmix_hash_store`
  deep-copies it. So a value pointed at memory that is not ours hands
  that memory back to the heap while its real owner still holds it.
  Most sites are safe because they build a payload they own
  (`PMIX_PROC_CREATE`, `pmix_asprintf`); `PMIX_ALLOC_MAU` in
  `PMIx_server_init` borrowed the *host's* `pmix_data_array_t` straight
  out of the caller's `info[]`, so init freed it and the host's own free
  of it was a double free. Either copy into the value, or NULL the
  borrowed member before releasing. Covered by
  `test/unit/singleton_register`.
- **The server's own `mypeer->nptr` never reaches `pmix_globals.nspaces`,
  and nothing depends on it.** `pmix_rte_init` creates it, and
  `PMIx_server_init` only fills it in. This looks like it should break the
  `PMIX_LAUNCHER_RNDZ_URI` path, where `job_data` stores our parent's
  reply under our own nspace and `hash_store_job_info` looks that nspace
  up on `pmix_globals.nspaces` before storing anything. It does not:
  `pmix_gds_hash_get_tracker(nspace, true)`, called immediately above
  that lookup, creates and appends the namespace itself. Verified by
  instrumenting both sites. Do not add it to the list on the theory that
  the lookup can fail.
- **An unchecked `PMIX_*_CREATE` result followed straight by an unpack
  needs no NULL check.** `pmix_bfrops_base_unpack` screens `NULL == dst`
  and returns `PMIX_ERR_BAD_PARAM`, so the near-universal shape here —
  `if (0 < n) { PMIX_INFO_CREATE(array, n); cnt = n; unpack into array;
  }` — fails cleanly when the allocation fails. Do not sprinkle NULL
  checks through these handlers.
- **Every wire count that sizes an allocation goes through
  `pmix_bfrop_count_fits(buf, n, TYPE)` first**, where `TYPE` is the
  element type about to be unpacked. It is true only if `n` fits the
  `int32_t` that `PMIX_BFROPS_UNPACK` takes *and* the unread part of
  `buf` can hold `n` elements of `TYPE` at their smallest packed size
  (the per-type minimums are in `pmix_bfrop_min_packed_size()` in
  `src/mca/bfrops/base/bfrop_base_fns.c`). A failed check returns
  `PMIX_ERR_BAD_PARAM` before anything is allocated. The NULL check
  above is not a substitute: an allocation that succeeds is constructed
  element by element before the unpack reads a byte, so a count must be
  related to the bytes that actually arrived before it reaches the
  `_CREATE`. Covered by `test/unit/server_control.c` and
  `test/unit/bfrops_helpers.c`.
- **The `int32_t` half of that check matters on its own wherever a count
  is used before, or without, the unpack.** A `size_t` count consumed
  through the `int32_t` unpack count can truncate to zero or to a
  negative number. Two handlers here are not the plain shape. `pmix_server_log` sizes the
  directive array to hold its own `PMIX_LOG_SOURCE` and
  `PMIX_LOG_TIMESTAMP` behind what it unpacks, and hands `(info, ninfo)`
  to `plog` even when the unpack was skipped; it drops any source or
  timestamp among the requester's directives and closes up the array
  before appending its own. A `PMIX_REQUESTOR` is dropped with them,
  unless `pmix_server_peer_may_relay()` the peer, whose first is kept; a
  gateway, which logs the message itself, adds the peer's own when there
  is none (the host is told by the up-call's `proc`); `pmix_server_register_events` walks its code array
  `ncodes` times while only `cnt` entries were unpacked into it, and that
  array comes from a bare `malloc`, so the tail is uninitialized rather
  than constructed (an info array needs no such care precisely because
  `PMIX_INFO_CREATE` constructs every element). Both reject a count that
  does not pass the check. Apply the same test to any new handler that
  reads a count before it reads the array, or that walks the `size_t`
  rather than the `int32_t` afterwards.

  Know *why* an oversized count needs the screen and not merely a NULL
  check: `PMIx_Info_create` computes `n * sizeof(pmix_info_t)` with no
  overflow guard and then **constructs every one of the `n` elements**,
  inside the allocation call. So the count has to be bounded before the
  create; the "the unpack screens a NULL destination" reasoning applies
  only once the allocation has returned. `PMIX_PROC_CREATE` and the other
  `_CREATE` macros are built the same way. That is why the count
  check belongs on every count read off the wire, not only on the ones
  with a visible `+ 2`. `pmix_server_get` carries it for exactly this
  reason, and its wire count is covered by `test/unit/server_get.c`.

  **The collective handlers are the third case.** Fence and connect both
  size their info array as `ninf + 2` and then seed two slots at
  `info[ninf]` and `info[ninf+1]` — *before* anything is unpacked into
  it. So the `+ 2` must not wrap, and there is no unpack in front of the
  seeds to catch it if it did. The proc count in the same message is the
  mirror image: it is multiplied by `sizeof(pmix_proc_t)` to size the
  proc array, and it is the `size_t` — not the `int32_t` the unpack
  consumed — that the `qsort` and the `PMIX_PROC_FREE` afterwards walk.
  Fence, connect and disconnect all screen both counts with the same
  count check. Covered by `test/unit/server_fence.c` and
  `test/unit/server_connect.c`, whose info-count cases abort rather than
  fail if the screen is removed. **Any new collective handler that seeds
  slots past the unpacked ones owes the same screen**. The group handler
  is the fourth: it builds its array as `ninfo = ninf + 1` and seeds
  `PMIX_LOCAL_COLLECTIVE_STATUS` at `info[ninf]` before the unpack, and
  its proc count has the same shape as the others. Both carry the
  count check.

  **The two event handlers are two more.** `pmix_server_register_events`
  screens its code count and its info count, and
  `pmix_server_event_recvd_from_client` screens its info count, which has
  the `+ 1` shape: it sizes its array as `ninfo + 1` so the
  `PMIX_SERVER_INTERNAL_NOTIFY` marker can be seeded in the last slot.
  The product can wrap to exactly zero, and `malloc(0)` returns a live
  pointer, so a NULL check on the result does not catch it.
  `test/unit/server_events.c` covers both counts and fails if either
  screen is removed.

  **The two fabric handlers are another.** `pmix_server_fabric_register`
  sizes the query caddy's info array from the wire count, and
  `pmix_server_device_dists` sizes the *server* caddy's - and `qdes` and
  `cddes` both walk that `size_t` when they free. Both screen the count
  and check what `PMIX_INFO_CREATE` handed back. Covered by
  `test/unit/server_fabric.c`, whose two count cases fail if either check
  is removed.

  **The classic commands in `pmix_server_ops.c` carry it too.** Publish,
  lookup and unpublish all size their array as
  `ninfo + 2` so they can seed `PMIX_USERID` and `PMIX_GRPID` in the last
  two slots, and spawn sizes an info array and an app array straight from
  the wire — `PMIx_App_create` multiplies and constructs exactly as
  `PMIx_Info_create` does, and `scaddes` then walks the `size_t` when it
  frees. `pmix_server_abort` is the sixth: its
  proc count sizes a `PMIX_PROC_CREATE`, and `PMIx_Proc_create` has the
  same unguarded `n * sizeof(pmix_proc_t)` followed by a construct loop
  over all `n`, with `scaddes` walking the same `size_t` at
  `PMIX_PROC_FREE`. All six counts carry the screen. The key counts
  in lookup and unpublish deliberately do **not**: each key is unpacked
  one at a time inside the loop, so an oversized `nkeys` simply runs the
  buffer dry and fails on the first short read — it never reaches an
  allocator. A key that arrives as a NULL string does not need a screen
  either: `PMIx_Argv_append_nosize` refuses a `NULL` arg with
  `PMIX_ERR_BAD_PARAM` rather than reaching `strdup`.

  **A short array cannot leave a default-constructed tail.** The unpack
  refuses an array shorter than the count it was asked for (see "A
  successful unpack has filled every element it was asked for" above),
  so no handler reads `cnt` back. That matters most where an element
  outlives the request: `pmix_server_job_ctrl` *creates* a
  `pmix_namespace_t` for any target namespace it does not recognize, and
  an empty one would sit on `pmix_globals.nspaces` matching every
  `PMIX_CHECK_NSPACE` for the life of the server.
  `test/unit/server_control.c` and `test/unit/server_ops.c` hold the
  refusal.

  **Ask the unpack for exactly the wire count.** Handing it a `cnt`
  larger than the array on the wire is a short count, and fails. Size
  the storage with whatever extra slots you need (`ninfo + 2` for the
  seeded identity), but pass the wire count to the unpack and gate the
  unpack on it, not on the array size.

  While you are there, note the layout those two seeds establish: for the
  fence and disconnect families `PMIX_LOCAL_COLLECTIVE_STATUS` is the
  **last** element, with `PMIX_SORTED_PROC_ARRAY` just ahead of it, and
  `pmix_server_set_participants` inserts the participant list ahead of
  both so they keep those places. Nothing reads the status by position
  any longer - the completion arms use
  `pmix_server_get_collective_status`, which finds it by key - and
  nothing should: connect appends past the slot. Keep the layout anyway;
  `test/unit/server_fence.c` checks it.
- **`PMIX_LIST_DESTRUCT` is not idempotent.** It drains the list and then
  calls `PMIX_DESTRUCT`, which under `--enable-debug` zeroes the object's
  magic id and asserts on it — so a second destruct of the same list
  aborts the server, and nothing restores the id in between.
  `pmix_server_job_ctrl` destructed its four cleanup lists mid-function
  *and* again at its exit label, under a comment asserting the practice
  was harmless. Destruct each local list exactly once, on the way out.
- **Every up-call made for a peer tells the host who is asking.** The
  host is the one that authorizes a request, so it is given the
  requester's `pmix_proc_t` as the up-call's process argument, and the
  requester's identity in the up-call's info or directives array.
  `pmix_server_add_requester_id()` (in `pmix_server_ops.c`) does the
  second half: exactly one `PMIX_USERID` and one `PMIX_GRPID` - the ones
  in `peer->info`, unless the request is relayed (below) - and
  `PMIX_REQUESTOR_PID` when
  `pmix_server_verified_pid()` says the pid on record is the kernel's
  (`pmix_rank_info_t::pid_from_kernel`: on the local transport where the
  kernel reports one, and over TCP for a peer of an earlier release whose
  process the server found holding the connection - never a pid the
  peer's library sent).
  Whatever the requester said about itself is dropped, except the group it
  asks to have the work charged to - many sites charge work to a group,
  and a user may ask for a request to be charged to one other than the one
  it started with. That goes up as `PMIX_REQUESTED_GRPID`, named as that
  and only as that, for the host to judge. `PMIX_GRPID` is identity and
  never a request: earlier releases turned a supplied one into a requested
  group, and that read is gone.
  **A relayed identity is kept by uid, nothing else.** A relaying host
  passes on the `PMIX_USERID`/`PMIX_GRPID` (and pid, requested group,
  requestor type) its own up-call carried, unchanged.
  `pmix_server_peer_may_relay` keeps them only from a peer whose
  connection-established uid is root or this server's own, whatever its
  type; from any other peer the connection's ids are stamped in their
  place. `pmix_server_request_relayed` says whether a given array is
  relayed (that peer, and both ids present); judge it before stamping,
  since stamping replaces the array - the spawn handler does, and passes
  the answer to `pmix_server_add_requester_type`, so the requester type is
  relayed only with the identity. Relayed ids must be numbers (a name
  would be an NSS lookup on the progress thread) and a relayed pid above
  zero. No mark, flag or peer type the peer sends
  makes the library believe it: a check made on the sending side enforces
  nothing, since a user can link their own build or write the bytes
  themselves, and any tool can make itself a server. A relayed uid
  is kept only with its gid; given either alone, the peer is stamped as
  itself rather than paired with a guess. A request
  carrying any identity key more than once is refused, so the host and
  any check cannot read different copies. It replaces the array, so
  call it on an array the caddy owns, and make sure the caddy's "owns it"
  flag is set afterwards even when the requester sent no array at all.
  An up-call with no array to carry them cannot tell the host, which is
  why `abort` was replaced by `abort2`: `pmix_server_abort` builds the
  array itself, from nothing, and uses `abort` only for a host that
  provides no `abort2`.

  **Who may access a job is decided by user and group, not namespace** -
  see `docs/hosts/access-control.rst`. Each `pmix_namespace_t` carries a
  `pmix_access_t`: the owner uid/gid, where the owner came from
  (`pmix_owner_source_t`), and the extra users and groups allowed.
  - Recorded by `pmix_server_access_prepare()` and
    `pmix_server_access_apply()` from the host's
    `register_nspace` info (`PMIX_USERID`, `PMIX_GRPID`,
    `PMIX_ACCESS_PERMISSIONS` or its `PMIX_ACCESS_USERIDS` /
    `PMIX_ACCESS_GRPIDS`, top level or in a `PMIX_JOB_INFO_ARRAY`). A
    malformed entry fails the registration; a registration that does
    not name a list keeps the one already held.
  - **The owner is never read inside `PMIX_ACCESS_PERMISSIONS`.** That
    array is the access list a spawn asked for, and a host registers it
    with the job as given - PRRTE does, after its own owner keys. Inside
    it `set_from` reads only the two list keys, and does not follow an
    array nested in it. The spawn handler also refuses
    (`screen_nested_identity`) an identity key inside an access list or
    a job-info array, and an access list nested in another, before the
    host sees the request. `stamp_requester` replaces identity keys at
    the top level only, so code that reads a nested array of a
    requester's directives checks it itself. Covered by
    `test/unit/server_access.c` and `test/unit/server_ops.c`.
  - With no owner registered, `_register_client` makes the first
    client's user the owner, and a tool's namespace belongs to the user
    it connected as (`pmix_server_access_set_owner()`: only a stronger
    source replaces the user, and the group is taken from the first
    source that gives one - `nptr->owner_gid_known`). With no owner at
    all, the server's own user stands in.
  - **A job is one user's and one group's.** `_register_client` refuses,
    `PMIX_ERR_BAD_PARAM` with the `job-owner-mismatch` help, a client
    whose uid or gid is not the owner's as far as it is known
    (`pmix_server_access_owner_fits()`), before anything about the rank
    changes. `_register_nspace` refuses the same way an owner
    (`PMIX_USERID`, `PMIX_GRPID`) that is not the uid and gid of every
    rank the namespace already holds (a host may register clients
    first), through `pmix_server_access_prepare()`'s `misfit`. Nothing
    changes on either refusal. gds/shmem3 shares a session copy among the
    jobs of one user by this owner, and a job's data is shared among its
    processes. `test/unit/server_access.c` covers both refusals.
  - **`_register_nspace` checks the owner and access attributes before
    it changes anything.** The update checks (a namespace not
    registered, `PMIX_ERR_NOT_FOUND`; job data without the job's size)
    come first. Then `pmix_server_access_prepare()` reads and checks the
    owner and access lists into a `pmix_access_change_t`, changing
    nothing, and `owner_groups()` parses `PMIX_USER_GRPIDS` for a job
    that will have an owner. Only then is a self-started tool's
    namespace taken back or a new one created, and
    `pmix_server_access_apply()`, which cannot fail, records the change.
    A registration refused for any of these leaves an existing job's
    owner, and a tool holding the name, as they were. What is checked
    later - the job data itself, by `update_job_data` and the gds
    modules - can still fail after the change is applied, and is not
    undone.
  - The one rule is `pmix_server_access_check(user, access)`: root, the
    server's own user, the owner, a listed user, or a member of a listed
    group. `pmix_server_access_permitted(uid, gid, nptr)` applies it to a
    namespace with the server's record for the user, or with `gid` - the
    group the request is made under - alone when there is no record, and
    `pmix_server_peer_permitted()` to a connected peer. Never write a
    second version of the rule at a call site.
  - A process on the local socket is judged by **its own groups**, which
    the kernel reports when it connects (`pmix_ptl_base_read_groups()`
    records them in `peer->kgroups`; `pmix_server_peer_permitted()` uses
    them through `pmix_server_process_groups()`). Only where the kernel
    gives no list does the host's list for the uid apply, and then the
    kernel's effective gid alone. Everything below is about the host's
    lists, which also judge TCP peers and relayed requests.
  - A user's groups (`pmix_user_t`) are **only what the host gives**:
    `PMIX_USER_GRPIDS` for a job's owner in `register_nspace`
    (`owner_groups()`, then `pmix_server_user_register()`), or with `PMIX_USERID` in
    `register_resources` (a single `PMIX_GRPID` there is that group
    alone; an array is refused). `pmix_server_user_register()` keeps them.
    **The library never looks a user's groups up** - no NSS call for
    groups on the progress thread, at registration or on a failed check
    (that was M5's group half, and it let a host's list be replaced by
    NSS's on the first miss: N23). A user with no record is judged by the
    one gid its request is made under - the peer's connection gid, or the
    `PMIX_GRPID` a relayed request carries. `pmix_server_user_refresh()`
    stays for hosts, which call it on their own threads; its lookup keeps
    the old groups on an error and retries `ERANGE`.
  - The server's user records (`pmix_server_user_find()`) live until the
    host deregisters the user (`PMIx_server_deregister_resources` with
    `PMIX_USERID`) or the server finalizes - never on a refcount, because
    nothing pairs up the ways a user arrives (a registration, a tool, a
    remote requester). A namespace holds its owner's uid, never a pointer
    to a record.
  - A host applies the same rule by keeping its OWN copies - a
    `pmix_access_t` per job (`pmix_server_access_load()` from its
    registration info) and a `pmix_user_t` per requester - and calling
    `pmix_server_access_check()` from its own thread. Those functions touch
    nothing but their arguments; keep them that way. The server's records
    belong to the progress thread and are never handed to a host.
    `PMIX_CAP_ACCESS_CHECK` advertises them. Never use an up-call's
    `PMIX_REQUESTED_GRPID` as an identity: it is the group the requester
    chose to charge the work to, and is not verified.
  - The host is never subject to it - only requests from clients and
    tools are. A request with no connected client or tool behind it
    (`pmix_server_access_find_peer()` finds none) is the host's. So is a
    request the server makes of itself: its `peer->info->pname` is
    `pmix_globals.myid`.
  - Pick the right one of the three at a call site:
    `pmix_server_peer_permitted()` to *act* on a job (cleanup, monitoring,
    IOF inheritance); `pmix_server_peer_may_access()` / `_nspace()` to
    *answer* with a job's data (GET, refresh, query, resolve). The second
    lets through a namespace the host never registered here
    (`access.registered` false) - a GET or dmodex for a remote job creates
    one to hold what arrives, it has no permissions to judge by, and the
    server holding the data does the checking. Using `_permitted` there
    refuses every remote-data request made by an ordinary user.
  - Both allow a job's own processes and the server's own namespace
    before applying the rule.
  - A GET parked on a namespace that is not yet registered was let
    through; `check_req` checks each parked requester again when the
    registration lands. A new place that parks a request owes the same.
  - Monitoring resolves its requester with
    `pmix_server_access_requester()` and judges each job with
    `pmix_server_access_requester_may()`; `pmix_pstat_base_targets()`
    refuses a request naming a job it may not access and leaves such jobs
    out of "every process". A requester that is not connected here is the
    host - unless the directives carry a `PMIX_USERID`: a host relaying a
    monitor request from another node (`PMIX_MONITOR_PROXY`) passes on
    the directives the requester's own server stamped, and the rule is
    applied to that user. A `PMIX_MONITOR_PROXY` request with no
    `PMIX_USERID` is refused rather than run as the host's own.
  - **An event reaches only the jobs its raiser may access.**
    `pmix_server_event_may_reach()` decides each recipient, one way: the
    raiser must be allowed into the recipient's job, and a recipient in
    the source's job always passes. The raiser is the event's
    `PMIX_USERID` - stamped from the connection for a local client or
    tool, carried by a relayed event, and stamped with the server's own
    user by `notify_event` (src/event) for one the host or this server
    raised. An event with none is refused. A local raiser is judged by the groups
    its process connected with, copied onto the cached event
    (`raiser_gids`); a relayed one as `pmix_server_access_permitted`
    judges it. The live fan-out, the registration replay in
    `pmix_server_events.c` and the tool-connect replay all call it, and
    count a refused recipient as served. `PMIX_DEBUGGER_RELEASE` keeps its
    whole-event refusal (`release_permitted()`). See "An event reaches only
    the jobs its raiser may access" in
    [`../event/AGENTS.md`](../event/AGENTS.md) and
    `docs/how-things-work/event_notification.rst`.
  - **Data held on another node is decided by the server holding it.**
    A dmodex tracker (`pmix_dmdx_local_t`) belongs to one requester
    identity - uid, gid and requester namespace - and `create_local_tracker`
    shares it only within that identity. Its `info` is stamped by
    `pmix_server_access_identify()` with the connection's uid and gid and
    the requester's proc, replacing any the client sent: the holder judges
    group membership, so a group the requester merely names must not count
    (other up-calls pass the requester's chosen accounting gid instead).
    The holder applies `pmix_server_access_check_remote()` in `_dmodex_req`
    and again when a parked request is answered from the commit path in
    `pmix_server_fence.c` - a request with no identity (the host asking for
    itself, or `PMIx_server_dmodex_request`) is answered as before.
  - **A copy of another server's job data answers only whom that server
    approved.** `_process_dmdx_reply` records the tracker's identity on a
    namespace the host never registered (`pmix_server_access_approve()`);
    `pmix_server_peer_may_use_copy()` admits those, the job's own
    processes, root, our own user, and anyone reading the server's own
    namespace. Any other GET for it is sent to `request` as though we held
    nothing, a refresh or resolve answers `PMIX_ERR_NOT_FOUND`, and a query
    goes to the host. A new place that answers from a namespace's data
    owes the same: `_may_use_copy` applies `pmix_server_peer_permitted` to
    a registered job and the approvals to a copy, but what to do when it
    says no - refuse, fetch, or ask the host - is the caller's.

  **A user or group may be given by name, and is resolved to its number
  where it enters the library** - after that, only the number is used,
  internally and with the host. The entry points: requests from peers
  (`pmix_server_add_requester_id`, which resolves a named requested group
  and refuses one that does not resolve), and the host's own
  `PMIx_server_register_nspace` and `PMIx_server_setup_application`
  (`pmix_server_normalize_ids`, which works from a resolved copy of the
  host's array, following nested info arrays, and hands the host its own
  array back before releasing the caddy). `src/util/pmix_idname.c` does the
  lookups (`getpwnam_r`/`getgrnam_r`). Code past those points - the gds
  components, `pmdl` - reads a plain number. A new entry point that
  accepts either attribute owes the same conversion.

  **The host, not the library, decides whether a requester may use a group
  it names.** Only the host knows the site's accounting rules and which
  directory is authoritative for membership. So the library never acts on
  a named group itself: everything it does for a request - epilog cleanup
  (its identity comes from the handshake), a host-less spawn (run as the
  server's own user, and only for a requester of that user), IOF, local
  monitoring - uses the connection's identity. Follow-on work after the
  host completes a request runs only on the host's success. A new
  library-side action that wants to act as a group has to check
  membership itself, or refuse.

  It is called by publish, lookup, unpublish, spawn (host path only),
  register_events, query (on every query's qualifiers), both resolve
  handlers (on the query they build), log (host path only), alloc,
  job_control, monitor, get/validate credential, iofreg, iofdereg, stdin,
  session_control, resource_block, both fabric handlers, and every event a
  client raises (`pmix_server_event_recvd_from_client`, before the
  internal-notify marker is added - the host's `notify_event` judges a
  debugger release beyond this server's jobs by it).

  The collectives are the other way round: fence, connect, disconnect and
  group are made for all of their participants, so their up-calls name
  no requester, and any identity a participant sent is removed - as is a
  `PMIX_LOCAL_COLLECTIVE_STATUS`, which is this server's to seed
  (`pmix_server_is_collective_key()`). Fence, connect and disconnect use
  `pmix_server_strip_collective_keys()`, which keeps the seeded slots
  closing the array (fence reads its status slot by position); group
  drops them in the loop that already compacts its array. Two up-calls have no process
  argument - `iof_pull` (registration and the `PMIX_IOF_STOP` deregistration)
  and `register_events` - so they also get `pmix_server_add_requester_proc()`,
  which names the requester with `PMIX_REQUESTOR`, replacing any it sent.
  The tool-connection up-call gets its
  pair from the handshake in `ptl_base_connection_hdlr.c`, overwriting any
  the tool sent - that up-call records who the tool *is*, so a chosen group
  does not apply to it. A new handler that makes an up-call for a peer owes
  the same call; the list of up-calls the Standard requires it for is in
  `docs/man/man5/pmix_server_module_t.5.rst`.

  Two placement rules. Add the pair *before* anything that must not fail
  afterwards - job_control adds it before staging cleanup directives, and
  counts what it added when it decides whether a request carried nothing
  but cleanup: every entry under a `pmix_server_is_stamped_key()` key is
  the stamp's once it has run, two to four of them depending on the
  transport and on a requested group. And a query is answered for
  the requester: `pmix_server_query` records it in the query caddy's
  `requestor`, `request_help` passes it as `proct`, and
  `pmix_parse_localquery` defaults a query that names no namespace to the
  requester's job rather than the server's. Other jobs' data is not
  refused - a debugger legitimately asks about the job it is attached to;
  deciding who may see what is the host's job.

  `peer->info` is the right source because the connection handshake
  requires the uid and gid a peer presents to match the ones the host
  registered it with (`src/mca/ptl/base/ptl_base_connection_hdlr.c`).
  `PMIX_PUBLISHNB_CMD`, `PMIX_LOOKUPNB_CMD` and `PMIX_UNPUBLISHNB_CMD`
  still carry an effective user id on the wire, and it is still unpacked -
  the message layout is frozen, and there is no version number that would
  let a reader tell a peer built before its removal from one built after -
  but its value is discarded.
- **Screen the shape of anything the host hands you before indexing it.**
  A `pmix_info_t` carrying a `PMIX_DATA_ARRAY` is a host-supplied
  structure, and several sites here read `array[0]` and `array[1]`
  positionally on the strength of a comment. Check the array is non-NULL
  and long enough first: `_register_nspace` and `_register_resources` both
  did not, and a host is free to get this wrong.

  **The same applies to anything a *client* handed you.** An info array a
  handler unpacked off the wire carries the type tag its sender packed,
  so check that tag before reading the union.
  `pmix_server_register_events` checks it on `PMIX_EVENT_AFFECTED_PROC`
  and `PMIX_EVENT_AFFECTED_PROCS` before reading a `pmix_proc_t` or a
  `pmix_data_array_t` out of them, and the group branch of
  `pmix_server_event_recvd_from_client` checks `PMIX_GROUP_ID` before its
  `strcmp`. Confirm the value's type - and, for a data array, its
  *element* type, since a correctly-tagged array of some other type has a
  different element size. This is the client-side twin of the
  `pmix_parse_localquery` screen.

  **The same rule covers a field that is missing rather than mistyped.**
  `pmix_server_query` hands its unpacked queries to `pmix_parse_localquery`,
  which walks each one's `keys` array to a NULL terminator — and the
  `PMIX_QUERY` unpacker leaves `keys` at the NULL its constructor set
  whenever the sender declared zero of them, reporting success. So a
  query naming no keys at all arrives with a NULL `keys`.
  `PMIx_Query_info_nb` screens that too, but its check runs in the
  *requestor's* process, so the server keeps its own: the screen sits in
  `pmix_parse_localquery`, beside the qualifier one and for the same
  reason — put it where every reader passes, not at one entry point.
- **The registration entry points build global state, so a failed
  allocation must not be left on a global list.** `_register_nspace` and
  `_register_client` both `strdup` the namespace name straight into a
  freshly created `pmix_namespace_t` and appended it unchecked - and every
  lookup in this directory `strcmp`s that member, so a transient failure
  became a permanent segfault of the progress thread. `_register_client`
  also trusted the "called only once per rank" contract in its own
  comment: the "have we got everyone" test is an exact equality against
  the length of `nptr->ranks`, so a second entry for a rank pushes that
  list permanently past `nlocalprocs`, `all_registered` is never set, and
  every collective involving the namespace hangs with nothing reporting
  why. A rank registered again is now updated in place - its
  `server_object` replaced - and `PMIX_UPDATED` returned; a host
  re-registers a process it restarts. Its uid and gid must be the job's
  owner's (`pmix_server_access_owner_fits`), so they do not change. The
  `PMIX_ERR_EXISTS` refusal of a rank held by a live connection of another
  uid or gid is kept as a guard - the entry is shared with that connection
  - but the owner check refuses such a registration first: every job a
  rank can be registered in has an owner once it holds a rank (the host's,
  the first client's, the singleton's or a pfexec child's).
- **An update is said by `PMIX_NSPACE_UPDATE`, and a negative
  `nlocalprocs` still says it too.** The attribute set `true` makes the
  call an update whatever the count; a negative count with no attribute is
  the older form, deprecated but kept for hosts written against it, and the
  attribute set `false` with a negative count is refused
  (`register-nspace-update-conflict`). `_register_nspace` decides this once,
  into `update`, and nothing below it looks at the sign of the count. The
  attribute is a directive, so the handler works from a shallow view of
  the array without it (`filtered`, freed and the host's array restored at
  `release:`), and it is never stored as job data.
- **Who may read a session is kept here, not in a datastore.** Both
  `gds/hash` and `gds/shmem3` can hold a session's values, so its owner
  and access list are on a `pmix_server_session_t`
  (`pmix_server_globals.sessions`, `pmix_server_access.c`), made by
  `PMIx_server_register_session` and removed by the deregistration. A
  session known only from a job's registration has no entry.
  `pmix_server_get()` calls `pmix_server_peer_may_read_session()` for each
  `PMIX_SESSION_ID` a get carries, before any datastore is asked: a
  datastore answers from the session named, whatever session the target
  job is in, so the check on the target job does not cover it. A job
  registered here in the session (`nptr->sessionid`) that the requester
  may access also allows it. The access change is prepared before the
  values are stored and applied after, so a refused registration changes
  neither. `test/unit/server_access_checks.c` covers all of this.
- **An update's session values go to the job's session, through
  `PMIX_GDS_ADD_SESSION`.** `pmix_server_job_update_is_elsewhere()` keeps
  session-realm keys out of the job-level fan-out, because no datastore's
  "has this changed?" test can find them in the job's table. So
  `update_job_data` gathers them separately (`collect_session_update`:
  lone session keys and the values of a `PMIX_SESSION_INFO_ARRAY`), keeps
  only those that differ from what a fetch through the namespace answers,
  and applies them to `nptr->sessionid` as `PMIx_server_register_session`
  would - which also tells the running clients of every job in that
  session. `nptr->sessionid` is recorded by `record_session()` when a
  job's data is first cached (full registration, or the first data of a
  `PMIX_REGISTER_NODATA` namespace), because nothing here can ask the
  datastores which session a job is bound to. Two refusals, both made
  before anything is applied: a `PMIX_SESSION_ID` naming another session
  (`register-nspace-update-session`), and a changed value for a job whose
  registration named no session (`register-nspace-update-no-session`).
  `PMIX_SESSION_ID` is required at registration (Standard v4.0 on), and
  `UINT32_MAX` is not a session but the absence of one: both datastores
  give such a job a session object of its own, which no id reaches, so
  there is nothing `PMIX_GDS_ADD_SESSION` could apply the value to. Do
  not "fill" this by applying to `UINT32_MAX`. `test/unit/nspace_grow`'s universe phase
  covers both refusals and both ways of sending the value.
- **An update's count is the namespace's local count, and a rank is
  counted once whichever way it arrives.** A non-negative `nlocalprocs`
  with `PMIX_NSPACE_UPDATE` is the job's number of processes on this node
  after the update (a restart can map processes on or off the node); a
  negative one leaves it. `set_local_count()` applies it as room
  (`grow_room`) for the ranks not yet registered, and never below the
  ranks still registered - each of those leaves through
  `pmix_server_rank_lost()` when the host deregisters it, and lowering
  the count for it here too would take it out twice. Room is filled, not
  added to, by every path a rank can arrive on: `pmix_server_rank_added()`
  for a new rank, and `count_back_in()` for one coming back (the
  `departed` arm of `_register_client`, and `pmix_server_rank_returned()`
  for a re-registration on the old entry or a reconnect). Before, both
  of the latter did `++nlocalprocs`, so a restart the count already
  named was counted twice and a whole-job fence waited for a rank that
  did not exist.

  `count_back_in()` also tells the collectives in flight, exactly as an
  added rank does (`pmix_server_trk_rank_added`,
  `pmix_server_grp_rank_added`). A collective counted while the rank was
  deregistered has it neither in its count nor on its `excluded` list,
  so the returning process's call used to fill the slot of a participant
  that had not called, and the collective completed short. Both
  `rank_added` functions skip a collective holding the rank on
  `departed`, or holding its contribution (it called before it was lost,
  which keeps it off `departed`): each counts the rank from there, and an
  `excluded` entry as well would count a repeat call as another
  participant. `test/unit/rank_lost`'s "second call from a returned rank"
  case is the one that catches the second.

  **Room is kept by the growth that made it, so a drop can be charged.**
  `nptr->room` holds one `pmix_grow_room_t` per growth - the
  `grow_epoch` it was made at and how many of its procs have not
  arrived - and `grow_room` is their total. A slot is filled oldest
  growth first and dropped newest first; either order keeps the books,
  because each slot carries its growth wherever it comes from. The procs
  the registration itself counted are not room: they are what is left of
  `nlocalprocs` after the live ranks and `grow_room`, every collective
  that counted the namespace counted them, and `pmix_server_rank_added()`
  fills them **before** any growth's room. Filling a growth's slot
  instead gives the rank that growth's number, so a collective counted
  before the growth lists it as excluded although it counted it - and
  then waits for the growth's rank, which it never counted.
  `count_back_in()` never takes the registration's slots: a returning
  rank was taken out of `nlocalprocs` when it was lost, so they were
  never its.

  A count below what is outstanding drops slots (`room_drop()`), and each
  is taken out of every collective that counted it:
  `pmix_server_trk_room_dropped()` and `pmix_server_grp_room_dropped()`
  lower the count of a collective that counted the namespace at or after
  the slot's growth (any, for the registration's slots), and send it on
  when that leaves it complete. Only a collective naming the whole
  namespace is touched: one naming ranks is counted once they are all
  registered, which outstanding room does not allow. Without this, a
  whole-job collective counted with the dropped slot waited for a rank
  that was not coming, bounded only by `PMIX_TIMEOUT`.

  Two orderings follow. The update arm applies the count **after**
  `update_job_data()` succeeds, because a drop can send a collective to
  the host, which a later failure could not take back - so that arm has
  nothing to restore. And `pmix_server_execute_collective()` drops a
  tracker already `host_called` or `completion_fired`: the drop and the
  registration sweeps both queue it, and a contribution arriving before
  it runs finds it complete and hands it on first.

  Covered by the "dropped room" cases in `test/unit/rank_lost` (fence)
  and `test/unit/server_group` (group), and by the "room an update adds"
  phase of `test/unit/nspace_grow` (fill order). `nspace_grow`'s
  restart, grow and count phases cover the rest, and its collectives
  phase the returning-rank cases.
- **The update arm of `_register_nspace` has its own rules.** It stores each directive through the gds
  module by hand rather than going through `PMIX_GDS_ADD_NSPACE`. Three
  things there are easy to get wrong: a `PMIX_VALUE_XFER` whose status is
  discarded hands the datastore a value that was never populated (and the
  store's own status then overwrites the transfer's); the
  `job_info_recvd` guard only works if something sets the flag - only the
  full-registration path did, so a second update carrying
  `PMIX_JOB_INFO_ARRAY` re-cached the whole array; and the
  `PMIX_PROC_INFO_ARRAY` arm has to work out *which* proc the array
  describes the way the rest of the tree does. It read
  `iptr[0].value.data.rank` outright, on the strength of a comment saying
  the rank comes first - but the array may identify its proc with a
  `PMIX_RANK` **or** a `PMIX_PROCID`, in **any** position, which is what
  `pmix_gds_base_proc_array_id()` exists to decide and what both
  `gds/hash` readers of the key use. A host that identified the proc any
  other way had its data stored against whatever the first element's
  union happened to hold, and its identifier entry stored as data. The
  same arm also read `value.data.darray` on the strength of the key
  alone; check `PMIX_DATA_ARRAY == value.type` first, as the neighbouring
  `gds/hash` reader's own comment demands of every path taking this key.

  The scope it stores at (`PMIX_REMOTE` for proc data, `PMIX_GLOBAL` for
  the group context id) looks inconsistent with the full path, which puts
  proc data in the *internal* table - but `gds/hash`'s fetch cascades
  internal → local → remote for an unqualified scope, so both a local
  `PMIx_Get` and a remote server's direct modex find it. Left alone.

  `gds->store` being NULL is likewise unreachable rather than guarded
  against: `PMIx_server_init` hard-codes `"hash"` for
  `pmix_globals.mypeer`, and only a server reaches this handler at all.
- **`PMIX_REGISTER_NODATA` suppresses the *data* half of the call and
  nothing else.** It pre-registers a namespace whose job data will follow
  later - but it still carries `nlocalprocs`, and that count is exactly
  what a pending collective, a parked direct-modex request or a blocked
  group definition is waiting on. Returning early on the directive
  skipped the sweep at the foot of `_register_nspace`, and those two
  sweeps (`pmix_pending_nspace_requests` and
  `pmix_server_grp_check_pending`) have **no other callers in the tree**
  than the two registration handlers - so nothing later re-drove them. A
  host that registered its clients first and then pre-registered the
  namespace set `all_registered` and told nobody: every tracker naming it
  stayed incomplete for the life of the server.
- **A registration that carries a job's data must give its size.**
  `_register_nspace` refuses one without `PMIX_JOB_SIZE` (top level or
  inside `PMIX_JOB_INFO_ARRAY`, `carries_job_size()`) with
  `PMIX_ERR_BAD_PARAM` and the `register-nspace-no-job-size` topic, before
  anything is changed - ahead of the take-back of a self-started tool's
  name, so a refused registration leaves that tool alone. A
  `PMIX_REGISTER_NODATA` registration is exempt; the update that brings
  such a namespace its first `PMIX_JOB_INFO_ARRAY` (`!job_info_recvd`) is
  held to the same rule. The library relies on the size (a group's wildcard
  is matched against a rank list by it), so it is required rather than
  assumed. Every unit-test registration gives it.
- **A registration the host is told failed must not leave the library
  behaving as though it succeeded.** `nlocalprocs` is the one thing
  `_register_nspace` publishes before any of the work below it can fail,
  and it is what the rest of the directory reads to decide a namespace is
  fully known. Left set after a failed `PMIX_GDS_ADD_NSPACE`,
  `PMIX_GDS_CACHE_JOB_INFO` or `pmix_pmdl.register_nspace`, the next
  `register_client` saw the count satisfied, set `all_registered`, swept
  the pending collectives and handed them to the host - for a namespace
  whose job data was never stored. Those three arms exit through
  `restore:`, which puts the count and the flag derived from it back.
- **An empty namespace is a wildcard, so the entry points screen it and
  the handlers compare exactly.** `PMIX_CHECK_NSPACE` answers true
  whenever *either* name is NULL or empty (see the same trap in
  `pmix_server_get.c` and `pmix_server_group.c`), and
  `_deregister_nspace` was the one lookup in this file using it: an empty
  name matched whichever namespace sat first on `pmix_globals.nspaces`
  and tore *that* one down, releasing its clients and closing their
  sockets, while `pmix_server_purge_events` - reached with
  `proc.rank == PMIX_RANK_WILDCARD` - matched every peer in the process.
  All four public entry points now refuse a NULL or empty name (and a
  NULL `proc`, which the verbose line dereferences) with
  `PMIX_ERR_BAD_PARAM`, and the handler compares with `strcmp` as every
  other lookup here does. The four man pages say so.
- **All four registration entry points screen `pmix_globals.initialized`
  and nothing else.** A second flag was tried here and removed. The
  crash it was reaching for was the macro's: `_register_nspace` and
  `_register_client` walk `pmix_server_globals.collectives`, and
  `_deregister_nspace` fans out to `pnet`, `pgpu` and `pmdl`, none of
  which exists in a client — and `PMIX_LIST_STATIC_INIT` used to leave a
  NULL sentinel, which made every one of those walks a dereference
  rather than an empty loop. It no longer does.
- **`PMIX_SETUP_COLLECTIVE` tolerates a failed allocation.** It used to
  write `(c)->trk` unconditionally, so an OOM was a NULL dereference on
  the progress thread at both of its call sites. It now leaves `(c)` NULL
  and takes no reference; `PMIX_EXECUTE_COLLECTIVE` skips the activation.
  The collective is then not driven, which is a hang rather than a crash
  - a caller in a position to do better should test `(c)`.
- **`pmix_server_globals.system_tmpdir` is read by the directory-removal
  guard, so finalize must not free it early.** Only the string is freed
  here; the directory is removed by `pmix_ptl_close()` (inside
  `pmix_rte_finalize()`) and only if that code created it - through
  `pmix_os_dirpath_destroy_at()`, which reads no guard. But the guard in
  `pmix_os_dirpath_destroy()`, which a host's own call can still reach
  during finalize, decides by comparing its path against this string, and treats NULL as "the caller has no system
  tmpdir of its own" - the ordinary case for a client or tool, which
  takes the *unconditional* `rmdir` arm. Free it above any
  session-directory cleanup and that guard becomes an `rmdir` of a
  system-defined directory. It sits below `pmix_rte_finalize()` for that
  reason and there is a comment at the site saying so.
- **The status `pmix_server_refresh_cache` packs is discarded by the
  client, on purpose.** `refcb` in `pmix_client_get.c` unpacks that
  status, then drains kvals until the buffer runs out and overwrites the
  status with `PMIX_SUCCESS`. That is not an oversight to repair from
  this side: `refresh_cache()` is called for its side effect, and its
  return value aborts the whole `PMIx_Get` — so propagating a
  "nothing to refresh" `PMIX_ERR_NOT_FOUND` would fail gets that
  currently succeed. Pack the honest status (it is the right thing on the
  wire), but do not build anything here on the client acting on it.

  What the client *does* report is a failure to **store** what arrived,
  which is a different thing and is not a legitimate outcome the way a
  not-found answer is. Do not read the two as one rule.
- **`pmix_server_job_ctrl` creating a namespace for an unknown target is
  deliberate.** A job-control request may name a job this server has not
  been told about yet, and the epilog directives need somewhere to hang;
  `_register_nspace` looks the namespace up by name and reuses the entry
  when registration eventually arrives. It is not a leak — for a target
  the request actually carried. An entry the message did not fill would
  carry the empty name `""`, which `PMIX_CHECK_NSPACE` treats as a
  wildcard; the unpack refuses a target array shorter than its count, so
  there is no such entry (see "A short array cannot leave a
  default-constructed tail" above).
- **An epilog list's duplicate scan must read the list it appends to.**
  `pmix_server_job_ctrl` applies three of them per target — ignores,
  cleanup directories, cleanup files — and they are near-copies of one
  another. The ignores loop was cloned from the files loop and kept its
  scan list, so it asked whether the path was already registered for
  *cleanup* and then appended to `ignores` regardless of the answer.
  Both halves of that were wrong, and neither is visible from the call
  site: a repeat of the same `PMIX_CLEANUP_IGNORE` was never recognized,
  so every job-control request carrying one appended another copy to a
  list that lives as long as the namespace or peer and that
  `dirpath_destroy_at` walks once per file; and an ignore naming a path
  already registered for cleanup was dropped, so the epilog deleted a
  file the client had asked it to leave alone.

  Recording the ignore was only half of that, and the other half was in
  `pmix_execute_epilog` (`src/include/pmix_globals.c`). `ignores` was
  consulted *only* by `dirpath_destroy_at`, for the directory it is
  descending and for each file inside it; the `cleanup_files` loop
  unlinked every path on its list without asking. So the ignore that now
  gets recorded still had no effect on the case it was written for, and
  the file was deleted anyway. Both readers go through
  `epilog_ignored()` now. Which list wins is settled by the handler
  refusing the opposite order with
  `PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES`: the two lists are meant to
  be exclusive, an ignore arriving second is the one way a path reaches
  both, and the ignore is what the client asked for last.
- **A comma-delimited path list is expanded at registration, and must
  not be expanded anywhere else.** `PMIX_REGISTER_CLEANUP`,
  `PMIX_REGISTER_CLEANUP_DIR` and `PMIX_CLEANUP_IGNORE` are all
  documented as comma-delimited lists, and the expansion used to happen
  only in `pmix_execute_epilog` — so every comparison in between was
  made against the unexpanded string, and three separate things silently
  stopped working for a list of more than one path. `dirpath_destroy_at`
  strcmp's an ignore against a filename it has just constructed, so an
  ignore of `"/a,/b"` protected neither; it decides
  `PMIX_CLEANUP_LEAVE_TOPDIR` by comparing the directory it is
  descending against `cd->path`, which a list never equals, so the flag
  was dropped; and neither the duplicate scan nor the conflict scan in
  `pmix_server_job_ctrl` could see the paths inside one. A value naming
  no path at all — `","` — was worse than any of them: `PMIx_Argv_split`
  returns **NULL** rather than an empty array for a string with no
  tokens, and the epilog indexed it, so such a value has to be refused
  when it arrives rather than met at job termination. `epi_cache_paths`
  expands at registration and refuses a value that names nothing; `pmix_server_job_ctrl` is the only thing in the tree that
  builds an epilog entry, so after that no entry carries a comma and the
  epilog has nothing left to split.
- **`PMIX_CLEANUP_RECURSIVE` and `PMIX_CLEANUP_EMPTY` are mutually
  exclusive, and both descend.** Recursive removes every file and then
  the directories that held them; empty removes only the directories
  that are empty and leaves every file alone. A request naming both has
  not said what it wants, and is refused with
  `PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES`. `dirpath_destroy_at`
  (`src/include/pmix_globals.c`) descends under *either* flag — the
  empty mode has to, because the empty directories it is looking for may
  be at any depth, and because a directory holding nothing but empty
  ones becomes empty itself once they are gone, which is what makes the
  walk bottom-up. What stops that mode from emptying a directory and
  then removing it is simply that it never unlinks: a directory is
  removed (`unlinkat(AT_REMOVEDIR)`, or `rmdir` for the top) only once it
  is already empty. Given neither
  flag, a subdirectory is left where it is.

  `PMIX_CLEANUP_EMPTY` was defined, documented and advertised by
  `src/common/pmix_attributes.c` without being read anywhere, and it was
  not inert: `pmix_server_job_ctrl` decides whether a request is one it
  can answer itself by counting the cleanup directives against the
  total, and an uncounted cleanup key sent a request carrying nothing
  else up to the host as well, to be registered a second time. **A new
  directive in this family owes that `++cnt`.** Where the two modes meet
  across *separate* requests — a duplicate directory directive widening
  an entry already registered — the existing more-permissive-wins rule
  decides it: recursive removes everything empty would have and the
  files besides, so recursive dominates and clears the empty flag.
- **The epilog removes each entry *as the peer that asked for it*.**
  Every `pmix_cleanup_file_t` and `pmix_cleanup_dir_t` records the
  authenticated uid and gid of its requester (`peer->info`), set when
  `pmix_server_job_ctrl` stages it, and `pmix_execute_epilog` makes one
  walk per distinct identity over that identity's entries only. One
  epilog can hold several identities - a job's takes requests from
  anyone permitted to act on the job - and each must be held to its own
  rights. That hands the decision to the kernel and so gets symlinks and
  `..` right without a check of ours racing the filesystem. Two routes,
  per identity:

  - **We are already that user** — the ordinary per-user server — so
    walk in place. This compares our own process credentials, not
    anything on disk, so nothing can change between the check and the
    walk: only another thread calling `seteuid()` could invalidate it and
    nothing here does.
  - **We are not**, so `fork()` and switch identity in the child
    (`setgroups()` with the user's groups - see `pmix_util_runas_groups()`
    in `src/util/pmix_runas.h` - then `setgid`, then `setuid` — group before
    user, because changing the uid first gives up the ability to change
    the gid, and `setuid()` does not touch the supplementary groups on
    its own; on Linux the child then clears any capability it still
    holds, which `setuid()` leaves in place when the uid it leaves is
    not 0). Only a server permitted to change its identity can switch
    to somebody else, which is exactly the server this is for; any other
    fails the switch and the child exits having done nothing, which is
    right, because the kernel would have refused those unlinks anyway.

  **A child rather than `seteuid()` on the spot**, because credentials
  are per-process: glibc implements the POSIX semantics with a broadcast
  to every thread, so switching here would run the whole server as the
  client for the length of the walk. The epilog runs at job termination
  and never on a hot path, so the fork is affordable and the window
  simply does not exist. Every path out of the child is `_exit()`, never
  `exit()` — this is a forked child of a threaded process and the
  parent's atexit handlers would tear down a library that is still very
  much alive in the parent.

  **The parent waits per-pid and treats `ECHILD` as "already gone".**
  PMIx installs no `SIGCHLD` handler — `child_poll()` in
  `src/common/pmix_pfexec.c` polls per-pid for exactly this reason — but
  the host process we are embedded in may sweep with `waitpid(-1)` or
  set `SIGCHLD` to `SIG_IGN`, and then our child is reaped out from
  under us.

  **An entry with no recorded identity is never acted on.** Both entry
  constructors set uid and gid to `(uid_t) -1`, and the walk skips that.
  The epilog used to carry one identity for everything on it, defaulted
  to `geteuid()` - so cleanup on a job no client had connected from ran
  as the server, root on a root server, whoever had asked. `PMIX_NEW` and
  `PMIX_CONSTRUCT` zero an object, but uid 0 is a real identity, so the
  zeroing is not a usable default here. **A member no constructor
  assigns is zero, and here zero names a user** — do not read the
  zeroing as a default that spares you writing one.

  **Nothing waits for the walk on the progress thread.** Each walk goes to
  the thread of its user (`src/common/pmix_user_worker.h`) and is not limited
  in time. What must come after it is held by a gate, for at most
  `runas_timeout`: the callbacks of the two deregistration calls, and, when a
  peer finalizes, telling the host and answering the peer
  (`finalize_client()` in `pmix_server_switchyard.c`). The peer is answered
  last because the process may create the same files again once
  `PMIx_Finalize` returns, and the host is told only then because a host
  that deregisters the client at once closes the socket the answer goes
  out on. `peer->deregistered` says the host did so while the walk was
  running, and it is then not called. If the peer closes its connection
  meanwhile, the host is told at once (`peer->fin_gate`): there is nobody to
  answer, and a self-started tool's name is about to be free. A second
  finalize from a peer whose first is not answered yet is refused.

  A walk may also have been started earlier, when the peer finalized or its
  connection closed. The two deregistration calls wait for that one too, by
  flushing the user's thread. The loss of a client is reported after its
  walk, since a host may start the process again when it hears of it
  (`lost_connection()` in `src/mca/ptl/base/ptl_base_sendrecv.c`); that of a
  self-started tool is not held up. `pmix_server_purge_events` does not
  run the epilog; whoever retires a peer does both. `release_nspace()`
  closes the job's output files before it runs the job's epilog, so the
  files are complete before the cleanup and before the callback.
  `test/unit/user_work.c` covers all of this.
- **Another peer's entry is a different entry.** Duplicate detection and
  the more-permissive-wins widening match a registered entry only when
  path *and* identity match, so
  one user can neither stand in for another's entry nor turn it
  recursive. Ignores are matched by path alone: an ignore only spares
  data, whoever registered it. Each path is looked up in a table, not by
  walking the list: `epi_index()` makes one of each of the epilog's lists
  for the request, holding only the entries of this identity, and each
  addition goes into it. The tables are keyed by a seeded hash
  (`path_key()`), so the cost does not depend on which paths are given. The
  targets are sorted and their repeats taken
  out first (`find_epilogs()`), on a copy - the host is given them as they
  came.
- **Job control never invents a namespace.** A target naming a job we do
  not know used to get a `pmix_namespace_t` created and listed - for
  every job-control request, cleanup or not - with no owner, for anyone
  to fill. Now the request goes to the host unchanged, and cleanup aimed
  at an unknown job is refused with `PMIX_ERR_NOT_FOUND`.
- **A job-control cleanup request is staged and then committed, and it
  has to stay that way.** The three epilog lists outlive the request —
  they live as long as the namespace or the peer — and nothing gives a
  client a way to take an entry back off one. So a request refused with
  `PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES` used to leave behind its own
  ignores (registered first, which is what the conflict is detected
  against), every directory accepted ahead of the conflicting one, and
  any flag widening it had applied to already-registered entries — with
  the client told the whole request had failed. The widening is the
  sharpest of the three and the least obviously destructive: a duplicate
  `PMIX_REGISTER_CLEANUP_DIR` carrying `PMIX_CLEANUP_RECURSIVE` turns an
  existing non-recursive entry recursive, so a directory the client
  believes untouched takes its whole subtree with it at termination. The
  handler now builds every addition on per-epilog staging lists hanging
  off `pmix_srvr_epi_caddy_t`, records pending widenings on a list of
  `pmix_srvr_epi_upgrade_t`, and commits with `pmix_list_join` only once
  nothing can fail — which covers the allocation arms too. **Do not put
  an allocation or a fallible call below the commit comment**; that is
  the whole basis of the guarantee. Note the one rule the staging pass
  had to preserve exactly: a directory that duplicates an entry already
  on the epilog is *never* conflict-checked, because the question of
  whether that path may be registered for cleanup was answered when it
  was registered.
- **Two things in `pmix_server_get.c` look like defects and are not.**
  `get_job_data` returns `PMIX_SUCCESS` with an empty buffer when the
  fetch finds nothing, and its callers pass that empty payload to the
  client as a success. That is safe and should be left alone:
  `_getnb_cbfunc` in `pmix_client_get.c` initializes its reported status
  to `PMIX_ERR_NOT_FOUND` and only overwrites it if a value actually
  turns up, so an empty success degrades to not-found at the requester -
  the same bargain as the `refresh_cache` status above.
- **`PMIX_OPERATION_SUCCEEDED` is not a permitted return from `spawn`,
  `lookup`, `direct_modex`, `get_credential` or `validate_credential`,
  and all five now say so.** The tri-state's third arm means
  "done now, no callback — you invoke the completion yourself", which
  works only where the operation's whole result is a status. These five
  produce a result the return code cannot carry — the namespace of the
  job that was launched, the published data that was asked for, the
  requested data blob, and the credential or its validation — and the
  callback is its only channel. `lookup` is the one whose symptom is not
  a silent empty success: `wait_lookup_cbfunc` in
  `src/client/pmix_client_pub.c` reads the value count out of the bytes
  following a successful status, so the synthesized status-only reply
  reached the client as an unpack error on a lookup its host had just
  reported as complete. The two
  credential up-calls are the sharpest case of it, because
  `pmix_credential_cbfunc_t` and `pmix_validation_cbfunc_t` carry no
  `(relfn, relcbdata)` pair either, so there is no second channel even in
  principle; left alone, the third arm fell into the error return and the
  client read the synthesized status-only reply as a success carrying no
  credential. Both `direct_modex` sites here already treated
  the status as a refusal; they now emit the
  `atomic-completion-unsupported` diagnostic naming the operation, as
  `pmix_server_spawn` and `PMIx_Spawn_nb` do, so a host learns why its
  request was failed rather than having it silently degrade. **The
  library always supplies a non-NULL `cbfunc` to both**, so a host that
  finished the work immediately invokes the callback — it may do so
  before returning — and returns `PMIX_SUCCESS`. Every other up-call in
  this directory can express its result in the status, and takes the
  third arm normally. This is documented for hosts on the
  [`pmix_server_module_t(5)`](../../docs/man/man5/pmix_server_module_t.5.rst)
  man page.
- **A public API's non-blocking form still has to clean up when the
  caller passes no callback.** `PMIx_server_setup_application` and
  `PMIx_server_collect_inventory` take a callback and have no blocking
  variant, so a NULL one is legal and simply means "do it and tell me
  nothing". Both assembled a result caddy and then leaked it, because the
  only thing that would have released it was the release function handed
  to a callback that was never called.

## A note on `PMIx_Notify_event` from inside the library

The top-level rule is that back-end code must not call a public `PMIx_*`
API that thread-shifts. Several sites here do call `PMIx_Notify_event`
from the progress thread - `pdiedfn`, `psetdef`, `psetdel` - and they are
correct, which is worth knowing before "fixing" them. That entry point
blocks **only when its callback argument is NULL**; with a callback it
thread-shifts and returns, and queuing an event onto the thread you are
already running on is fine. All three pass a callback.

`pmix_server_group.c` deliberately uses the internal
`pmix_server_notify_client_of_event` instead, and its comment says the
public one "cannot be called from the progress thread". Read that as
shorthand for the blocking form. What all of these *do* owe is the return
value: a refused notification never reaches the release function, so the
payload has to be handed back by hand - `pdiedfn` always did this, and the
two pset handlers now do.
