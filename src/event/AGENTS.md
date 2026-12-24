# AGENTS.md: The PMIx Event Subsystem

This document orients AI agents and human contributors working in
`src/event`, the core of the PMIx event-notification system. It assumes
you have already read the top-level [`AGENTS.md`](../../AGENTS.md) — the
golden rules (prefix conventions, `pmix_config.h`-first include order,
constant-on-the-left comparisons, brace-everything, warning-free under
`--enable-devel-check`), the **thread-safety / progress-thread model and
the caddy pattern**, the backward-compatibility and wire-format rules,
and the copyright-header requirement all apply here and are not
repeated. This file covers what is specific to `src/event`: the handler
taxonomy and precedence model, the event-chain state machine, the
registration and notification control flows, the two caching mechanisms,
and the invariants that are easy to break.

Like `src/client`, **`src/event` is not an MCA framework.** There is no
component structure — just two `.c` files and one header compiled
straight into `libpmix` via `Makefile.include` (see
[Building](#building)). The code is *role-shared*: the same functions
run inside clients, servers, tools, and launchers, with behavior
branched on `PMIX_PEER_IS_SERVER` / `PMIX_PEER_IS_TOOL` /
`PMIX_PEER_IS_LAUNCHER`. Expect every path you touch to be exercised in
all roles.

## What this directory is

PMIx events are asynchronous, status-code-tagged notifications
(process failures, job state changes, group operations, system events)
that flow between applications, PMIx servers, and the host RM. This
directory owns:

- **Handler registration** (`pmix_event_registration.c`) —
  `PMIx_Register_event_handler` / `PMIx_Deregister_event_handler`, the
  ordering/placement logic, and the bookkeeping that tells the server
  (or host RM) which status codes this process wants to hear about.
- **Notification generation and delivery** (`pmix_event_notification.c`)
  — `PMIx_Notify_event`, the server-side fan-out to registered clients
  (`pmix_server_notify_client_of_event`), the client-side relay to the
  server (`pmix_notify_server_of_event`), and the local
  **event chain** that walks registered handlers in precedence order.
- **The shared structures** (`pmix_event.h`) — `pmix_event_hdlr_t`,
  `pmix_events_t`, `pmix_event_chain_t`, `pmix_rshift_caddy_t`,
  `pmix_active_code_t`, and the `PMIX_REPORT_EVENT` macro.

How an event flows end to end - registration, raising, the server's
screens and delivery, the host relay, the receiving process's chain and
the cache - is described for readers outside the code in
[`docs/how-things-work/event_notification.rst`](../../docs/how-things-work/event_notification.rst).
Keep that page in step when you change any of it.

The state it operates on lives in `pmix_globals`
(`src/include/pmix_globals.h`), not here: `pmix_globals.events` (the
`pmix_events_t` registration lists), `pmix_globals.notifications` (the
cached-notification hotel) with `max_events` / `event_eviction_time`,
and `pmix_globals.cached_events` + `event_window` (the aggregation
timer used by `PMIX_REPORT_EVENT`). Related code you will often touch
in the same change: the server-side registration store
(`pmix_server_globals.events`, filled in `src/server/pmix_server_events.c`
when clients send `PMIX_REGEVENTS_CMD`), and the notification receive
paths in `src/client/pmix_client.c` (`pmix_client_notify_recv`) and
`src/tool/pmix_tool.c` (`pmix_tool_notify_recv`), which construct
chains from incoming messages and feed them to
`pmix_invoke_local_event_hdlr`.

## Handler taxonomy and precedence

Registered handlers are partitioned by *what codes they subscribe to*,
and each partition is a separate list in `pmix_globals.events`:

| Bucket | Field | Meaning |
|--------|-------|---------|
| first overall | `events.first` | single handler invoked before everything (registered with `PMIX_EVENT_HDLR_FIRST`) |
| single-code | `events.single_events` | handlers registered for exactly one status code |
| multi-code | `events.multi_events` | handlers registered for an array of codes |
| default | `events.default_events` | handlers registered with no codes — see every event |
| last overall | `events.last` | single handler invoked after everything (`PMIX_EVENT_HDLR_LAST`) |

An incoming event walks these in the order shown: first → single →
multi → default → last. A sixth list, `events.observers`, is **not** part
of that walk — see [Internal observers](#internal-observers) below.
Within a list, position is controlled at
registration time by `PMIX_EVENT_HDLR_PREPEND`/`APPEND`,
`FIRST_IN_CATEGORY`/`LAST_IN_CATEGORY`, or `BEFORE`/`AFTER` a *named*
handler; the resolved position is recorded in `pmix_event_hdlr_t.precedence`
as a `PMIX_EVENT_ORDER_*` value. Default handlers are skipped when the
event was marked `PMIX_EVENT_NON_DEFAULT` (tracked as
`chain->nondefault`).

Three per-handler filters gate invocation, and all three must pass:

1. **code match** — the chain's status is in the handler's `codes`
   array (vacuously true for default handlers);
2. **source range** (`pmix_notify_check_range`) — the handler's
   registration-time `rng` (a `pmix_range_trkr_t`: range constant plus
   optional proc array from `PMIX_EVENT_CUSTOM_RANGE`) admits the
   event's *source* proc;
3. **affected overlap** (`pmix_notify_check_affected`) — the handler's
   `PMIX_EVENT_AFFECTED_PROC(S)` interest list intersects the event's
   affected-procs list (vacuously true if either side is absent).

Keep the direction of each straight: **`rng`/targets are about who
receives, `affected` is about whom the event concerns, and the range
check filters on the event's *source*.**

`pmix_events_t.nhdlrs` is a monotonically increasing counter used to
mint the `index` (the "event handler reference") returned to callers
and used for deregistration. Indices are never reused; deregistration
does not decrement the counter. The `actives` list
(`pmix_active_code_t`) reference-counts, per status code, how many
local registrations exist so the process only tells its server about
the *first* registration for a code and only sends a deregistration
when the *last* one goes away.

## The event chain state machine

Local delivery is asynchronous and re-entrant: each handler is invoked
with a completion callback, and the walk resumes only when the handler
calls it. The walk's entire state lives in one heap object, the
`pmix_event_chain_t`.

```
pmix_invoke_local_event_hdlr(chain)          [progress thread]
    → picks the first matching handler, invokes it with
      progress_local_event_hdlr as the completion cbfunc
handler runs (possibly in the host's thread), eventually calls
progress_local_event_hdlr(status, results, ...)
    → stores interim results on the chain, PMIX_THREADSHIFT → cycle_events
cycle_events                                  [progress thread]
    → aggregates results (RFC0018), resumes the list walk from
      chain->evhdlr, invokes the next match … repeat …
    → when exhausted (or PMIX_EVENT_ACTION_COMPLETE, or endchain, or
      the "last" handler ran): fire chain->final_cbfunc, else RELEASE
```

Invariants that keep this machine alive:

- **The two reserved info slots.** Every chain's `info` array is
  allocated with `nallocated = ninfo + 2`; the two trailing slots are
  (re)loaded before *each* handler invocation with
  `PMIX_EVENT_HDLR_NAME` and `PMIX_EVENT_RETURN_OBJECT`, and `ninfo` is
  reset to `nallocated - 2` between handlers. Every code path that
  constructs a chain — including the receive paths in
  `src/client/pmix_client.c` and `src/tool/pmix_tool.c` — must honor
  this. `pmix_prep_event_chain()` assumes the caller already created
  `info`/`nallocated`; the chain destructor frees `info` with
  `nallocated`, not `ninfo`.
- **Result aggregation.** `cycle_events` rebuilds `chain->results` on
  every step: prior results whose key was not NULL'd by the handler,
  plus one `PMIX_STATUS` entry recording the just-completed handler's
  returned status (keyed by handler name), plus the handler's interim
  results. Handlers see the accumulated log of everything before them.
- **Termination.** A handler returning `PMIX_EVENT_ACTION_COMPLETE`
  ends the chain; `chain->endchain` forces single-shot processing (set
  when replaying cached events and when the "last" handler is entered);
  a `oneshot` handler is deregistered when the chain takes it
  (`chain_take_hdlr`), wherever it sits in the chain - through
  `pmix_deregister_event_hdlr_and_tell`, so a connected client's server
  drops the code too when this was its last handler. It once passed no
  buffer, and every fired oneshot left the server a record that counted
  against `pmix_server_max_event_regs_per_peer`.
- **The chain holds a reference on `chain->evhdlr`.** Every assignment
  goes through `chain_take_hdlr`, which retains the new handler and
  releases the previous one; the walk's end and the chain destructor
  release the last. Handlers leave their list through
  `pmix_event_hdlr_unlink`, which marks them `removed` and retains their
  `successor`, so `cycle_events` (`resume_point`) can resume after a
  handler deregistered while the chain was in it.
- **A registration waiting for an answer holds one too.** The handler goes
  on its list before our server or host has accepted it, so it can be
  given an event, and be deregistered, before the answer comes. The caddy
  `_add_hdlr` makes keeps a reference until `release_request`, and
  `registration_failed` takes back only what a deregistration has not
  (`hdlr->removed`).
- **Completion contract.** If `final_cbfunc` is set, it owns the chain
  (every setter passes the chain itself as `final_cbdata` and releases
  it there); if not, the chain is released when the walk ends. Set one
  or the other, never both semantics.
- **`pmix_invoke_local_event_hdlr` tolerates `chain->info == NULL`**
  (it short-circuits to `complete`), but nothing downstream does —
  don't invoke handlers on a chain without the reserved slots.

One side effect piggybacks on delivery in `pmix_invoke_local_event_hdlr`:
`PMIX_GROUP_LEFT` removes the departing member from
`pmix_client_globals.groups` — keep it in sync with the group code in
`src/client/pmix_client_group.c` and `src/common/pmix_pgroup.c`.
`PMIX_GROUP_CONSTRUCT_COMPLETE` is **not** recorded here any more: any
process could raise one, so the group is added by the construct watch of
the invite or join waiting for it, once the event is known to name that
group and come from its leader or our server (`record_group()` in
`pmix_client_group.c`). The
departing member is always the event's source: `PMIx_Group_leave` names
itself, and its server refuses a departure naming anyone else. So the
`PMIX_GROUP_LEFT` side effect removes the source (when
`PMIX_EVENT_AFFECTED_PROC` is absent, or names the source exactly) and
leaves the membership alone for an event naming anyone else.
`test/unit/event_chain.c` covers both.

**Everything those two read came off the wire, so the key does not
establish the type.** They read a `pmix_value_t` union, and they used
to do it on the key alone. Each field is now screened before it is used:
`PMIX_GROUP_MEMBERSHIP` must be a `PMIX_DATA_ARRAY` of procs with a
non-NULL `darray` (a NULL `darray` is a legal value for a `pmix_value_t`
tagged `PMIX_DATA_ARRAY`), and `PMIX_GROUP_ID` and
`PMIX_EVENT_AFFECTED_PROC` must carry the string and proc types that
`strcmp()` and `PMIX_CHECK_PROCID` expect. This is the same screening
`src/client/pmix_client_group.c` does on the same fields on the
handlers' side. It is that directory's signature defect (see its fourth
and fifth sweeps) and it applies here for exactly the same reason: the
event was generated by another process.

**The proc-valued event directives are type-checked the same way.**
`PMIX_EVENT_AFFECTED_PROC(S)` and `PMIX_EVENT_CUSTOM_RANGE` are read
through `PMIX_EVENT_VALUE_IS_PROC()` / `PMIX_EVENT_VALUE_IS_PROC_ARRAY()`
in [`pmix_event.h`](pmix_event.h). A notification is checked where it
enters the library - `screen_proc_directives()` in
`pmix_notify_server_of_event()` and `pmix_server_notify_event_proxy()` -
and again in `pmix_prep_event_chain()`, `check_cached_events()` and the
registration path. `pmix_prep_event_chain()` returns
`PMIX_ERR_BAD_PARAM` for an unexpected datatype, and its callers must
act on it: the client and tool receive paths drop the event.
`test_malformed_procs` in
[`test/unit/event_chain.c`](../../test/unit/event_chain.c) covers each
case.

## Internal observers

**When PMIx itself needs to see an event, it registers an observer, not
an event handler.** This is not a style preference: an event handler —
including one the library registers — can be silently suppressed by an
ordinary application handler that returns `PMIX_EVENT_ACTION_COMPLETE`,
which is the documented way for an application to say "I handled this".
That cost the group code an unbounded hang in `PMIx_Group_invite` and a
safety net that never fired; the whole story, the reproducers, and the
options weighed is [openpmix#4059][i4059].

An observer is a registration on `pmix_globals.events.observers` with a
`pmix_event_observer_fn_t` callback. The list is **not** a sixth chain
bucket. `sweep_observers()` runs every matching observer inline, in
registration order, from `pmix_invoke_local_event_hdlr` *before*
`events.first` is consulted — the same pre-chain position the group
bookkeeping above already occupies, and for the same reason: nothing
reached from there can be pre-empted.

The guarantee lives in the signature. An observer returns `void` and is
given no completion callback, so it has nowhere to express "end the
chain", nowhere to defer, and nothing to contribute to
`chain->results`. Four rules follow from running inline on the progress
thread ahead of the chain, and they are repeated on the typedef in
`pmix_event.h`:

1. **Never block.** Bookkeeping, waking a lock, firing a caller's
   callback, posting a `PMIX_THREADSHIFT`, or a *non-blocking*
   `PMIx_Notify_event` are all fine. `PMIX_WAIT_THREAD` and the blocking
   public APIs are not.
2. **Never synchronously drive another chain** — that re-enters the
   sweep.
3. **Be idempotent.** `check_cached_events()` hands a new observer
   every matching cached notification as it registers, including one
   the process has already acted on, so an observer can legitimately
   see an event it has seen before.
4. **Self-deregistration is legal.** `pmix_event_deregister_observer`
   threadshifts, so the removal lands after the sweep is done with the
   list; the sweep also walks SAFE so that is not load-bearing.

Registration and deregistration deliberately reuse the ordinary
pipeline (`pmix_internal_reg_event_hdlr` / `pmix_deregister_event_hdlr`,
diverted by a non-NULL `cd->obsfn`), because **a local registration is
not enough**: the server only forwards a code to a process that asked
for it, and that per-code refcounting lives in `events.actives` /
`_add_hdlr`. An observer holds exactly the same interest a handler does
and gives it back the same way. Two differences from a handler
registration: an observer passes no info array at all — its name and
return object ride on the caddy, since there is no caller to keep an
array alive across the threadshift — and it takes no ordering
directives, so it never reaches the placement logic or the
`first`/`last` slots.

An observer must name at least one code; there is no default observer.
If it supplies a `relfn`, the registry owns its `cbobject` from a
successful `pmix_event_register_observer()` onward and releases it
exactly once from `sevdes()` — on deregistration, on a failed
registration, and at finalize when the list is destructed. That
ownership is what lets a subsystem drop the private "survivor list" it
would otherwise need to reclaim watches that outlive their event.

Coverage is in `test/unit/event_chain.c` (`test_observer`): the
suppression regression itself, the pre-chain ordering, the active-code
bookkeeping across register/deregister, self-deregistration, and the
release callback.

Note that `sweep_observers()` applies the same source-range and
affected-proc filters as the chain, but no registration path populates
either field on an observer today, so both currently pass vacuously.
They are wired up so that an observer that ever needs them gets the
same semantics a handler has, rather than silently getting none.

[i4059]: https://github.com/openpmix/openpmix/issues/4059

## Registration flow

`PMIx_Register_event_handler` thread-shifts a `pmix_rshift_caddy_t`
("rshift" = registration-shift; note this directory also uses the
generic `pmix_shift_caddy_t` for other paths) to
`pmix_internal_reg_event_hdlr`, which:

1. parses the directive infos (ordering, name, range, custom range,
   affected procs, oneshot, return object) — everything it does not
   consume is transferred to a side list and forwarded to the server;
2. flags `enviro` if any code is a system event
   (`PMIX_SYSTEM_EVENT()` range — these need host-RM involvement);
3. creates the `pmix_event_hdlr_t`, assigns its index, and inserts it
   into the right list at the right position (this is where the
   BEFORE/AFTER locator search lives);
4. calls `_add_hdlr`, which updates the `actives` refcounts and decides
   whether the registration must leave the process:
   - **client/tool/launcher, connected**: pack a
     `PMIX_REGEVENTS_CMD` and `PMIX_PTL_SEND_RECV` it
     (`_send_to_server`); `_add_hdlr` returns `PMIX_ERR_WOULD_BLOCK`
     and the caller's callback fires later from `regevents_cbfunc`;
   - **server with `enviro` codes and a host `register_events`**:
     up-call the host. If the host accepts the request
     (`PMIX_SUCCESS`), `_add_hdlr` likewise returns
     `PMIX_ERR_WOULD_BLOCK` and the ack arrives via the host's
     callback through `reg_cbfunc` → (threadshift) → `_regcbfunc`; if
     the host completes it atomically (`PMIX_OPERATION_SUCCEEDED`),
     the ack is immediate. Either way the requestor must be acked
     **exactly once** — a host callback after an immediate ack would
     double-invoke the caller;
   - otherwise: purely local, ack immediately.
5. on every successful ack path — immediate (`ack:`), server response
   (`regevents_cbfunc`), or host response (`_regcbfunc`) — matching
   cached notifications are replayed (`check_cached_events`) *before*
   the registration callback fires, so late registrants still see
   recently generated events. The replay goes to the handler or
   observer this registration made and to no other
   (`pmix_invoke_one_event_hdlr`, single-shot, no observer sweep or
   group bookkeeping), and only where that handler's range admits the
   event's source and its affected procs overlap the event's.

`PMIX_RANGE_PROC_LOCAL` registrations never leave the process at all.

Failure handling is "undo": if the server/host rejects the
registration, the callback path removes the handler from its list (or
clears `events.first`/`events.last`) and reports
`PMIX_ERR_SERVER_FAILED_REQUEST` with index `SIZE_MAX`. A registration
refused in `pmix_internal_reg_event_hdlr` itself (a mistyped directive,
a taken first/last slot, `BEFORE`/`AFTER` a handler that does not exist)
is acked at `ack:` with index `SIZE_MAX` too, and replays nothing: its
handler, if one was made, is already released, and `cd->hdlr` is
cleared. `xfer` is destructed at `ack:` and on the deferred return, so
every exit gives it back. When you touch
these paths, walk both the immediate-failure and deferred-failure
branches — the caddy juggling (`rb` wraps `cd`, `rb->cd` retains it,
the `rsdes` destructor releases it) is the most error-prone spot in the
file.

Deregistration (`pmix_deregister_event_hdlr`) mirrors this: find the
handler by index in first/last/one-of-three-lists, decrement the
`actives` refcounts, and pack into the caller-supplied buffer the codes
whose last local registration just disappeared (the caller then sends
that buffer as a `PMIX_DEREGEVENTS_CMD`). `release_default()` does the
same for a default handler, whose entry has the code
`PMIX_MAX_ERR_CONSTANT`: when no default handler remains - in the list,
or as the first or last overall - the entry goes and that wildcard is
packed. The two must go together: an entry left behind says the server
still has our registration, and the next default handler is then never
sent to it. `test/unit/event_default.c` covers it.
`pmix_deregister_event_hdlr_and_tell` is that caller for every removal
on the progress thread - the public deregistration and a fired oneshot
alike: it builds the buffer in a connected client or tool and sends it
only if a code was packed. Call it, not `pmix_deregister_event_hdlr`
with a `NULL` buffer, unless the server is known not to hold the codes.

**Both halves of the pipeline are reachable without the public entry
points, and that is deliberate.** `pmix_internal_reg_event_hdlr` and
`pmix_internal_dereg_event_hdlr` are the threadshift targets
`PMIx_Register_event_handler` / `PMIx_Deregister_event_handler` post to,
and they are exported because the public calls gate on
`pmix_globals.initialized` — so code that runs *before* a role finishes
initializing cannot use them. `PMIx_Init`'s debugger-wait handler is the
case that needs both: it registers one, and on the notify-failure return
it has to take it back while `initialized` is still unset. Post a
`pmix_shift_caddy_t` whose `ref` is the handler index; the handler
invokes `cbfunc.opcbfn` and then releases the caddy itself.

## Notification flow

`PMIx_Notify_event` thread-shifts to `pmix_internal_notify_event`, then
splits by role:

**Server role** → `pmix_server_notify_client_of_event` (also the entry
point the host RM calls, and re-entered by a tool for an event a server
sent it, which goes to its own handlers and the tools attached to it).
This *copies* the info array into a `pmix_notify_caddy_t` (an explicit,
justified exception to the no-copy caddy rule: the event outlives the
call because it may be cached) and thread-shifts to
`_notify_client_event`, which:

1. caches the notification in the hotel (unless
   `PMIX_EVENT_DO_NOT_CACHE`) so procs that register later can be
   handed it by `check_cached_events`;
2. builds a chain for the server's *own* handlers via
   `pmix_prep_event_chain`;
3. unless the range is `PMIX_RANGE_RM` or `PMIX_RANGE_PROC_LOCAL`,
   walks `pmix_server_globals.events` and sends a `PMIX_NOTIFY_CMD`
   message to every peer registered for the **code** — deduplicated via
   a `pmix_namelist_t` tracker, never echoing to the event's source or
   to itself, and still subject to the event's own custom-target range.
   A peer that passes all of that is sent the event only if
   `pmix_server_event_may_reach()` admits it (see "The fan-out filter"
   below). A server that is also a tool (a launcher, say) applies that range to
   its clients as any server does, and also sends the event to every tool
   attached to it, named or not; its own handlers see the event without
   the targets. With custom targets it counts down `nleft` for each
   target it notifies and evicts the cached entry once every target has
   been notified;
4. if this server is itself the event's source (and the event is not
   `PMIX_RANGE_LOCAL` / `PMIX_EVENT_STAYS_LOCAL`), up-calls
   `pmix_host_server.notify_event` so the host can broadcast beyond
   this node — the caddy is held until the host's callback;
5. runs the local chain.

**Client/tool role** → `pmix_notify_server_of_event`: pack
status/range/info as a `PMIX_NOTIFY_CMD` to the server (the server
does *not* echo it back; note the source is deliberately **not**
packed — the server identifies the sender from the connection, one of
the wire-format details you must not "fix"), cache it locally if
`PMIX_RANGE_PROC_LOCAL`, and run the local chain (`dolocal=true`). A
tool does not pass an event it received to any other server; one that
wants it passed on raises it itself. Lost-connection events and self-served peers
(`mypeer == myserver`) skip the send.

The wire format of both message families (`PMIX_REGEVENTS_CMD`,
`PMIX_DEREGEVENTS_CMD`, `PMIX_NOTIFY_CMD`) is ABI across versions —
append-only, per the top-level Version Interoperability rules. The
receive side must tolerate `PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER`
for fields newer than the peer (see the range unpack in
`pmix_tool_notify_recv`).

## The two caches

Do not confuse them:

- **The notification hotel** (`pmix_globals.notifications`, a
  `pmix_hotel_t` of `pmix_notify_caddy_t`, capacity `max_events`,
  eviction after `event_eviction_time`). Purpose: hold *delivered or
  generated* events so a proc that registers *afterwards* still
  receives them (`check_cached_events` replays matches to each new
  registration, with `endchain` set). `pmix_notify_event_cache` evicts
  the oldest occupant when full. In a server, each source namespace
  other than the server's own (and other than a source of `UNDEF`)
  may hold at most `pmix_max_events_per_source` entries - a quarter of
  `pmix_max_events` by default - and an event from a source at that
  limit replaces the source's own oldest entry, whether or not the
  cache is full. Their memory is limited too (`make_room()`): 16 MB in
  all, and in a server a quarter of that for the events raised by any one
  user, whatever jobs they came from. An event larger than that is
  delivered but not cached, and so is one whose size cannot be told
  (`event_size()`). Entries are checked out (and
  released) when all custom targets have been notified, on eviction,
  when the self-started tool that generated them leaves (`from_tool`,
  below), and - outside a server only - when replayed to a new local
  registration. A server keeps a replayed entry: its cache also holds
  the events it keeps for its local clients, and a handler the server
  registers for itself must not take an event from them.

  `cd->from_tool` marks an event raised by or for a self-started tool
  connected here; `notify_event` sets it. `pmix_server_tool_departed()`
  drops those entries, matched by the source's exact name, once no
  connection of that name is left. `_notify_client_event` does not cache
  one whose tool has gone while it was queued. A
  `PMIX_GROUP_CONSTRUCT_COMPLETE` or `_ABORT` raised for a tool is not
  marked: it is the invitation's outcome, which the members wait on, and
  an abort may be raised because the tool left. Covered by
  `test/unit/tool_events.c`.

  Three places check an event in, and knowing which is which saves
  re-deriving it: `_notify_client_event` parks **every** event a server
  role fans out (a tool included — that call is how a tool delivers a
  forwarded event to itself); `pmix_notify_server_of_event` parks a
  `PMIX_RANGE_PROC_LOCAL` one it did not send; and
  `pmix_event_notify_complete` parks a *forwarded* event that the
  receiving process's own handlers all declined.

  **Three places take one *out* on behalf of a local peer, and they do
  not know about each other, so the caddy has to remember for them.**
  `_notify_client_event` (the live fan-out here), the registration
  replay in `src/server/pmix_server_events.c`, and the newly-connected
  tool replay in `src/mca/ptl/base/ptl_base_connection_hdlr.c`. A peer
  reaches the second of those *once per registration message* — the
  client sends another `PMIX_REGEVENTS_CMD` for every handler naming a
  code new to its server or carrying a directive — so without a record
  the same peer was sent the same cached event several times and
  `nleft` was decremented several times for it, evicting the event
  before the other targets had seen it. `pmix_notify_mark_notified()`
  is that record; every path that delivers a caddy's event to a local
  peer must call it, and must neither send nor decrement when it
  answers true. The `trk` namelist in `_notify_client_event` dedups
  only within one dispatch and does not cover this.
- **The `PMIX_REPORT_EVENT` aggregation window**
  (`pmix_globals.cached_events` + the `event_window` timer +
  `pmix_event_timeout_cb`). Purpose: coalesce *internally generated*
  events — in practice `PMIX_ERR_LOST_CONNECTION` / `PMIX_ERROR` raised
  by the PTL when peers die (see `src/mca/ptl/base/ptl_base_sendrecv.c`,
  the only users of the macro) — so a burst of failures within the
  window becomes one chain whose info array is *prepended* with one
  `PMIX_PROCID` per additional source (the two reserved trailing slots
  must stay at the end; that is why the macro prepends). Each source that
  joins starts the window again, up to `PMIX_EVENT_MAX_WINDOWS` (5) times
  the window after the chain was opened (`pmix_event_hold_chain()`), so a
  steady run of losses is still reported. When the timer
  fires, the chain is pushed through the server fan-out (server role)
  or the local chain (everyone else).

## The fan-out filter is a fast path, not the authority

**`_notify_client_event` matches a peer on the event code and nothing
else about that peer's registrations.** This is the single most important
thing to get right when touching the fan-out, and it was wrong until
August 2026: the loop also required the event's affected procs to
intersect the affected-proc list carried by one registration *message*.

That cannot work, because a peer's handlers do not agree on it and the
server is not told when they disagree. `_add_hdlr` sends a registration
message only when a code is new to this server **or** the handler carries
directives — so a handler registered afterwards for an already-active
code with no restrictions sends nothing at all, and the server's one
record still says what some earlier handler asked for. The result was a
silently dropped event: register a handler restricted to process P and
then a general handler for the same code, and the general one stops
seeing the code. Nor can the record be repaired by bookkeeping —
`pmix_server_deregister_events` clears *every* entry a peer holds for a
code, because nothing in a deregistration says which handler it belongs
to.

So the division of labor is:

- **the server filters on the code** (plus the event's own
  `PMIX_EVENT_CUSTOM_RANGE` targets and the default-handler/nondefault
  rule, both of which are properties of the *event*, not of a
  registration), **and on who raised it** - see below;
- **the receiving process filters per handler**, on the source range and
  the affected procs, in `pmix_invoke_local_event_hdlr` — the only place
  that knows what each handler asked for;
- **anything the receiver then declined is parked**
  (`pmix_event_notify_complete`), because a handler registering a moment
  later may want it.

A corollary worth remembering when reading the fan-out: **a handler's
source range never leaves its own process.**
`pmix_internal_reg_event_hdlr` consumes `PMIX_RANGE` and
`PMIX_EVENT_CUSTOM_RANGE` and does not put either on the `xfer` list, and
`pmix_peer_events_info_t` has no range member. An event forwarded to a
process whose only handler for that code registered a range is therefore
routine, and arriving-and-matching-nothing is an ordinary outcome rather
than a corner case. The registration's affected-proc list is not kept in
`pmix_peer_events_info_t` either: only `_check_cached_events` goes by it,
and it has the list on its caddy.

Covered by [`test/unit/event_forward.c`](../../test/unit/event_forward.c),
whose two cases drive a real client behind a real socket; each fails
against the unfixed library.

## An event reaches only the jobs its raiser may access

The server sends an event to a peer only if
`pmix_server_event_may_reach()` (`src/server/pmix_server_access.c`)
says the user who raised it may access the peer's job. The rule is the
access rule in [`docs/hosts/access-control.rst`](../../docs/hosts/access-control.rst),
applied one way: the raiser must be allowed into the recipient's job,
never the reverse. A peer in the event's source job always passes. The
design is in
[`docs/how-things-work/event_notification.rst`](../../docs/how-things-work/event_notification.rst).

Things that are easy to get wrong here:

- **The raiser is the event's `PMIX_USERID`, and every event the server
  delivers has one.** `pmix_server_event_recvd_from_client` stamps a
  client's or tool's event with the connection's identity, replacing
  whatever it sent, before the event reaches
  `pmix_server_notify_event_from_peer()`. An event the server raises for a peer - a monitor's alert, a group
  invitation, its outcome, or the answer to one - is stamped with
  `pmix_server_add_requester_id()` by the code that raises it, which then
  calls `pmix_server_notify_event_for_peer()`. A host relays that stamp to
  other servers. `notify_event` - the one place every server-side event
  enters - stamps any event that arrives without a `PMIX_USERID` with
  the server's own user, and its group if it names none: that is an
  event the host or this server raised. So `pmix_server_event_may_reach()`
  refuses an event with no raiser rather than guessing; a new way of
  putting an event in the cache for peers must stamp it the same way.
- **A local raiser's groups ride on the caddy.** The cached event may be
  replayed long after the raiser's connection is gone, so
  `notify_event` copies the groups its process had when it connected
  into `cd->raiser_gids` at the moment the event is raised. A relayed
  event has none, and is judged by the host's record for the user or the
  stamped `PMIX_GRPID`.
- **All three delivery points apply it**: the live fan-out here, the
  registration replay in `src/server/pmix_server_events.c`, and the
  tool-connect replay in `src/mca/ptl/base/ptl_base_connection_hdlr.c`.
  A fourth path that hands a cached event to a local peer must call it
  too.
- **A refused peer is served, not skipped.** Each path still calls
  `pmix_notify_mark_notified()` and counts a refused custom target off
  `nleft`, so an event aimed at named processes leaves the cache once
  each has been sent it or refused. A `continue` before that bookkeeping
  would strand the event in the cache until eviction.
- **A malformed stamp is refused at the door.** `notify_event` answers
  `PMIX_ERR_BAD_PARAM` to an event whose `PMIX_USERID` or `PMIX_GRPID`
  is not a number or appears twice; only the host can hand the server
  one, since a client's are replaced.

`PMIX_DEBUGGER_RELEASE` is checked earlier and harder, as a whole event,
in `pmix_server_event_recvd_from_client` (`release_permitted()`); that is
unchanged.

Covered by `test_event_access()` in
[`test/unit/server_events.c`](../../test/unit/server_events.c). Its
refusal cases fail when `pmix_server_event_may_reach()` is made to
always answer true, and its cache-eviction case fails when a refused
target is not counted off.

## Threading and ownership rules

- Everything here runs on the progress thread. The public entry points
  thread-shift immediately; `progress_local_event_hdlr` exists because
  handler completion callbacks may arrive on the *host's* thread and
  must be shifted back before touching the chain or the lists. Never
  walk `pmix_globals.events` or the hotel off the progress thread.
- Blocking-API emulation follows the standard caddy pattern
  (`mycbfn`/`myopcb` + `PMIX_WAIT_THREAD`); the blocking
  `PMIx_Register_event_handler` returns the handler index *as* the
  status on success — preserve that quirk.
- `pmix_notify_caddy_t` copies its info; `pmix_event_chain_t` copies
  (XFERs) into its own array; the registration caddies do **not** copy
  the caller's info (standard no-copy rule) but *do* copy the codes
  array, precisely so `check_cached_events` can run after the caller's
  callback has already freed its storage.
- Refcount hygiene: the hotel holds its own retain on a cached caddy;
  `_notify_client_event` holds another while the host up-call is
  pending (`holdcd`); `rb->cd` retains the registration caddy until the
  ack destructs it. When adding an early return, recount who holds
  what on that path — most historical bugs here are a missed release or
  a missed completion callback on an error branch.

  **`_notify_client_event` has exactly two references on its
  `pmix_notify_caddy_t`, and `holdcd` and `cached` are what keep them
  straight.** Write the two down before touching either flag, because
  the variable used to carry both meanings and every bug in this
  function has come from that:

  - The **working** reference is the one `PMIX_NEW` made in
    `pmix_server_notify_client_of_event` and thread-shifted in. This
    routine owns it and gives it back at the foot — unless `holdcd` says
    the host up-call accepted, in which case `local_cbfunc` gives it back
    when the host calls. `holdcd` starts out holding the *caching*
    decision and is reset to false before it takes on that second
    meaning; the `PMIX_RANGE_RM` arm has to reset it too, since it jumps
    over the reset, and not doing so leaked this reference and dropped
    the caller's completion for every cached RM event. Covered by
    `test_range_rm_completion` in `test/unit/event_chain.c`.
  - The **hotel's** reference is the `PMIX_RETAIN` taken beside the
    checkin. It comes back from exactly one of three places: the
    eviction callback (`_notification_eviction_cbfunc`,
    `src/runtime/pmix_init.c`), the replay checkout in
    `check_cached_events` (outside a server), or the "last custom target notified" checkout
    in this routine. `cached` — not `holdcd` — is what says the hotel
    holds it; the checkout arm here tested `holdcd` and was therefore
    provably dead.

  Both of those were fixed in July 2026 and both were still recorded as
  open in `docs/todo.rst` a month later. Re-verify a leak claim against
  the code before acting on it.
- Every path that accepts user info arrays must keep the
  targets/affected distinction intact and must preserve the reserved
  two info slots (see the chain invariants above).

## Building

`src/event` compiles straight into `libpmix` via `Makefile.include`
(which appends to the top-level `sources`/`headers` lists — there is no
`Makefile.am` here). Nothing is conditionally compiled, so a change
takes effect with a plain top-level `make` from an already-configured
tree; you need `autogen.pl`/`configure` only if you add or remove a
source file. After a build, smoke-test with `make check` in `test/` and
`./simptest` in `test/simple/` — the event paths are exercised by the
`test/simple` programs (e.g. `simpdyn`, the debugger/tool tests) and by
any spawn/group test. Do not diagnose functional failures against an
`--enable-test-build` tree (see the top-level guide).

The event system's dedicated regression suite is
[`test/unit/event_chain.c`](../../test/unit/event_chain.c), run as part
of `make check`. It drives registration placement, the full chain
progression order, caching/replay, and the completion protocols in a
single-process server, using the pattern established by
`test/unit/pmix_log.c`. When you change behavior here, extend that
suite — most of this directory is unit-testable without a launcher.

## When modifying code here

- **Trace the chain resume logic before touching `cycle_events`.** The
  resume point after each handler (which list, which element, the
  first-overall special cases) is the most delicate code in this
  directory; a wrong `item` seed silently skips whole handler
  categories rather than crashing.
- **Walk every early-return path** in the notification/registration
  flows and confirm three things on each: the caddy/chain is released
  exactly once, the caller's completion callback fires exactly once,
  and any packed buffer is released if the send never happened.
  Dropped completions hang blocking callers; doubled ones corrupt
  caller state.
- **Match the surrounding pattern exactly** — pick the nearest sibling
  branch (client vs. server vs. tool) that already does what you need
  and mirror its ownership discipline.
- **If the library needs to see an event, use an observer** — see
  [Internal observers](#internal-observers). Registering an ordinary
  handler for internal purposes is the defect in
  [openpmix#4059][i4059], not a shortcut around it.
- **Prefer a new attribute over a new API** (top-level "Role of
  Attributes") — event behavior is extended by adding
  `PMIX_EVENT_*` directives parsed in
  `pmix_internal_reg_event_hdlr`/`pmix_prep_event_chain`, not by new
  entry points. Document new attributes in
  `include/pmix_common.h.in` and keep both parsers in agreement.
- **Respect the wire format** of the three command messages: append
  only, tolerate short buffers from older peers, never reorder.
