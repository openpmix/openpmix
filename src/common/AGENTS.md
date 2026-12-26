<!--
  Copyright (c) 2026      Nanook Consulting  All rights reserved.

  $COPYRIGHT$

  Additional copyrights may follow

  $HEADER$
-->

# AGENTS.md: The `src/common` Role-Shared API Layer

This document orients AI agents and human contributors working in
`src/common`. It assumes you have already read the top-level
[`AGENTS.md`](../../AGENTS.md) — the golden rules (prefix conventions,
`pmix_config.h`-first include order, constant-on-the-left comparisons,
brace-everything, `#if` not `#ifdef` for logical macros, warning-free
under `--enable-devel-check`), the copyright-header requirement, and
especially the **Thread Safety and the Progress Thread** section
(caddies, `PMIX_THREADSHIFT`, blocking vs. non-blocking paths). All of
that applies here and is not repeated. This file covers what is specific
to `src/common`: what lives here, the caddy/thread-shift idiom as it is
actually written in these files, and the recurring pitfalls that this
directory gets wrong often enough to be worth calling out by name.

## What this directory is

`src/common` is **not** an MCA framework. There is no framework header,
no components, no selection logic — just a set of `.c`/`.h` files
compiled straight into `libpmix` via
[`Makefile.include`](Makefile.include) (the `sources +=` / `headers +=`
lists). It holds the implementations of public `PMIx_*` API calls that
are shared by all three roles — **client, server, and tool** — rather
than belonging to any one of them (`src/client`, `src/server`,
`src/tool`). A file lands here when the same entry point must work
whether the caller is an application process, an RM-hosted server, or a
debugger/launcher tool, with the code branching internally on peer role.

Because these are the public API entry points, almost everything here
follows the same shape: a thin public `PMIx_*` function that validates
state, packs the request into a **caddy**, and thread-shifts it onto the
progress thread, plus the handlers that run there and the PTL receive
callbacks that fire when the server replies. Read
[`src/server/pmix_server_registration.c`](../server/pmix_server_registration.c)
(the canonical reference named in the top-level guide) and `pmix_session.c` in this
directory (the smallest complete example) before writing or changing an
entry point.

## The files

| File | Public API | Notes |
|------|-----------|-------|
| `pmix_query.c` | `PMIx_Query_info[_nb]` | Query info from the local library / server / RM; resolves locally-answerable keys (ABI version, attribute support) before forwarding. A process with a host module asks its host first, except a scheduler: its own queries go to its controller (`request_help()`), since its host serves its clients and cannot answer for the system. The answers are one flat list - no `PMIX_QUERY_RESULTS` - because neither a host nor a server says which query an answer is to. So a key that several queries of one request ask for with different qualifiers is asked apart (`find_apart()`, `ask_split()`): one request at a time, in the process that called the API, its answers returned as `PMIX_QUALIFIED_VALUE`. The rest is asked together, as before. |
| `pmix_data.c` | `PMIx_Data_pack`/`unpack`/`copy`/`print`/`load`/`unload`/`embed`/`compress` | Mostly synchronous `bfrops` wrappers; moves buffer ownership via `PMIX_EMBED_DATA_BUFFER`/`PMIX_EXTRACT_DATA_BUFFER`. |
| `pmix_attributes.c/.h` | `PMIx_Register_attributes` | Attribute registration + `pmix_info` introspection tables. **The `*_fns[]` tables are stale vs. the Standard** — see the top-level guidance; treat the Standard as authoritative. |
| `pmix_alloc.c` | `PMIx_Allocation_request[_nb]`, `PMIx_Resource_block[_nb]` | RM/scheduler allocation + resource-block requests; caches returned info into GDS. |
| `pmix_control.c` | `PMIx_Job_control[_nb]` | Job-control directives. `query_cbfunc` here is the **reference** lost-connection handler — copy it. |
| `pmix_monitor.c/.h` | `PMIx_Process_monitor[_nb]`, `PMIx_Heartbeat` | The most complex of the request files: offers to `psensor`, then resolves local vs. remote targets and merges `pstat` + host results. The `pstat` part is asynchronous: `local_results()` gets it, then asks the host if it has a part. |
| `pmix_log.c` | `PMIx_Log[_nb]` | Log/alert delivery; falls back to local `plog` when the server returns `PMIX_ERR_NOT_AVAILABLE`. |
| `pmix_security.c` | `PMIx_Get_credential[_nb]`, `PMIx_Validate_credential[_nb]` | psec credential handshake; self-serves when not connected. |
| `pmix_session.c` | `PMIx_Session_control` | Smallest complete threadshift+PTL example. Good template. |
| `pmix_iof.c/.h` | `PMIx_IOF_pull`/`deregister`/`push`, `PMIx_IOF_channel_string` | I/O forwarding: routes stdout/stderr/stddiag/stdin between procs, servers, and tools. By far the largest file. |
| `pmix_iof_writer.c/.h` | (internal) `pmix_iof_writer_*` | Opens and writes a job's output files, on the thread of the job's owner. |
| `pmix_user_worker.c/.h` | (internal) `pmix_user_worker_*`, `pmix_user_gate_*` | The per-user threads, and how something waits for them without blocking. See "One user's work" below. |
| `pmix_pfexec.c/.h` | (internal) `pmix_pfexec_base_*` | Local fork/exec: when PMIx itself launches processes (singleton, tool spawning children). Collapsed from the former `src/mca/pfexec` framework. |
| `pmix_idenv.c/.h` | (internal) `pmix_idenv_take`, `pmix_idenv_get` | The variables that say who a client or tool is and how it reaches its server. `PMIx_Init` and `PMIx_tool_init` call `pmix_idenv_take` first: each variable leaves `environ` (the token's value is overwritten in place first) and is kept, with the pid it was kept for. Every library reader of them goes through `pmix_idenv_get`, which answers from the kept copy for that pid, else `getenv` - a server takes nothing out. A forked process's own take drops what its parent kept; a later init of the same process finds them. A new reader of one of these variables must use `pmix_idenv_get`, or it reads nothing after the first init. `pmix_idenv_is_identity` names an entry as one of them: `pmix_pfexec` leaves them out when it passes the process's environment to a child it starts, whatever role the process has, and then sets the child's own. |
| `pmix_deprecated.c` | `PMIx_{Proc,Disk,Net,Node}_stats_*`; `pmix_value_*`, `pmix_argv_*`, `pmix_info_list_*`, `pmix_setenv` | Symbols kept only so binaries built against earlier releases still load. Two kinds. Deprecated APIs with nothing left behind them, each the least that keeps the symbol - `NULL` from a `*_create`, `PMIX_ERR_NOT_SUPPORTED` from anything returning a status, nothing from a `void` function - declared in `include/pmix_deprecated.h`, which says what replaced each. And the seventeen lowercase functions the macros of v4.0.0 - v4.1.2 call, each a wrapper over its `PMIx_*` equivalent: they are not API, so they are declared in the `.c` file, not a public header, and nine of their names are source-compatibility macros in `pmix_deprecated.h` that the file `#undef`s before defining them. Keep their v4.1.2 signatures. `test/unit/abi_v4_symbols` fails to link if one is lost, and needs a build with symbol visibility on to mean anything (`--disable-visibility` exports everything). A deprecated API that still has an implementation stays where that implementation is. |
| `pmix_strings.c` | `PMIx_*_string` converters | Pure enum→string helpers, no threadshifting. Must stay in sync with the enums in `include/pmix_common.h.in`. |

### stdin flow control lives here (`pmix_iof.c`)

`pmix_iof_flow_control()` is the single place an XON/XOFF is applied, no
matter which of the three things asked for it: the host through
`PMIx_server_IOF_flow_control`, a `push_stdin` upcall completed with
`PMIX_ERR_IOF_XOFF`, or an upstream server through the
`PMIX_PTL_TAG_IOF_CONTROL` recv. It suspends/resumes `stdinev_global`
and relays to every peer flagged `stdin_producer`; a launcher is both a
server and a tool, so a chain of them carries the request back to
whoever holds the actual input stream.

Forwarded output (`PMIX_PTL_TAG_IOF`) and flow control
(`PMIX_PTL_TAG_IOF_CONTROL`) only travel down, from a server to a process
it serves. Every receive handler for either tag — in `pmix_iof.c`,
`pmix_server_iof.c`, `pmix_client.c` and `pmix_tool.c` — first calls
`pmix_iof_sender_is_upstream()`, which accepts a message only from a
peer this process connected to (`peer->upstream`, set in
`pmix_ptl_base_complete_connection()`) or from itself (a server's
delivery to itself loops back through the posted recvs). A process that
is also a server receives on the same tags from the peers that connected
to it, so the posted recv alone does not say who sent the message.
`test/unit/iof_sender.c` covers both directions.

Three rules that are load-bearing here:

- **Nothing is buffered on behalf of a suspended stream.** A suspension
  is just a read event left un-armed — the bytes stay in the producer's
  input stream and the OS applies the back-pressure. If you ever find
  yourself queueing to "help", you have moved the unbounded growth
  rather than removed it.
- **The read is re-armed by the acknowledgement, not by the read
  handler.** Both stdin paths in `pmix_iof_read_local_handler` return
  without re-arming; `opcbfn` (host upcall) and `iof_stdin_cbfunc` (relay
  to our server) do it when the far end answers. That ack is the only
  thing that paces the producer — restoring the old unconditional
  `goto reactivate` silently removes flow control, which is why
  `test/unit/iof_flow.c` asserts it.
- **`PMIX_ERR_IOF_XOFF` is not a failure.** It means "I took the data,
  now stop"; no data was lost and no stream was closed, so it must not
  raise `PMIX_ERR_IOF_FAILURE` or tear the read event down. Only an XON
  clears it — there is no status that means "resume".

Note the vestigial remnants that are *not* the mechanism:
`pmix_iof_sink_t.xoff` and `PMIX_IOF_MAX_INPUT_BUFFERS` in
`pmix_iof.h` are both dead (written once, never read; defined, never
used) and were inherited from ORTE. Don't reason about flow control from
them.

Four more things about the stdin side that are easy to get wrong:

- **There is exactly one read event on our stdin, and
  `pmix_iof_setup_stdin_read()` is the only thing that builds it.** Both
  roles that forward their own stdin go through it — `PMIx_IOF_push` with
  `PMIX_IOF_PUSH_STDIN`, and a tool given `PMIX_FWD_STDIN` at init — and
  a second call once the stream is running is a no-op. That is not tidying:
  `src/tool/pmix_tool.c` used to keep a read event of its own, so a tool
  told to forward stdin at init and then handed a `PMIX_IOF_PUSH_STDIN`
  ended up with two read events on fd 0 stealing bytes from each other,
  and `pmix_iof_flow_control` — which only knows `stdinev_global` — could
  not suspend a tool's stdin at all.
- **Do not trap a signal to notice the terminal changing hands — poll
  for it.** PMIx is a library, and the signal dispositions of a process
  belong to whoever wrote its `main()`. This file used to arm a `SIGCONT`
  event to learn when a backgrounded process had been foregrounded again
  and could resume reading its stdin, and that cost the host two things.
  First, libevent keeps a *single process-wide* record of which event
  base owns signals (`evsig_base` in its `signal.c`), re-claimed both by
  adding a signal event and by entering `event_base_loop`; the OS handler
  writes the signal number into whichever base holds it at that instant,
  and a base with no event for that signal **drops it**. So our SIGCONT
  event did not merely draw libevent's "Only one can have signals at a
  time" warning — it swallowed the host's signals, and only when stdin
  was a tty, which is what made it so hard to see. In PRRTE the casualty
  was `SIGCHLD`: `prterun -n 1 head -1` typed at a terminal never
  returned, because the reap notice for the application arrived at us and
  we had no use for it (prrte issue #2709). Second, a host that does not
  use libevent at all has its own disposition for that signal replaced
  from under it by a library it merely linked. `stdin_resume_arm()` is
  the replacement — an evtimer on `evbase` — and **the two rules that
  bound its cost are the price of doing this at all, so do not relax
  them**: it exists only when a host has asked us to forward its stdin
  (`pmix_iof_setup_stdin_read()` is the sole thing that can arm it), and
  only while that stdin is suspended for being in the *background*. A run
  that forwards no stdin, or that has its terminal, sets no timer at all,
  and an XOFF suspension is deliberately not polled either — that one ends
  with an XON that calls `pmix_iof_stdin_cb` back. The delay then doubles
  from `pmix_iof_stdin_resume_interval` (100 ms) to
  `pmix_iof_stdin_resume_max_interval` (2 s), so an `fg` a moment later is
  answered promptly while a process left in the background all day settles
  to the ceiling instead of holding a fixed rate forever;
  `stdin_resume_cancel()` puts it back to the floor. Polling gives up
  nothing — the terminal buffers what is typed while we are not reading,
  so the interval bounds latency and not data — and it is strictly more
  reliable than the signal was, because nothing guarantees a SIGCONT
  accompanies every change of the terminal's foreground process group
  while `tcgetpgrp()` answers the actual question every time.
- **`stdinev_global` and `stdinsig_ev` are process-wide, not per
  request**, so nothing in the request machinery ever gives them back.
  `pmix_iof_finalize()` does, and `pmix_rte_finalize` calls it **while
  the event base is still standing** — after `pmix_progress_thread_stop`
  the delete would be the use-after-free it exists to prevent. Note the
  second-init hazard this closes: a stale `stdinev_global` names an event
  registered on a base the previous cycle tore down.
- **The foreground check asks about the read event's own descriptor.**
  `pmix_iof_setup_stdin_read()` takes the descriptor as a parameter, and
  goes to the trouble of not setting `O_NONBLOCK` when it is fd 0, so a
  caller is entitled to forward something else. `pmix_iof_stdin_cb()`
  used to call `pmix_iof_stdin_check(0)` regardless, which for any other
  descriptor is an answer about the wrong terminal. Both in-tree callers
  pass `fileno(stdin)`, so this is a contract kept rather than a bug
  fixed — but the parameter has to mean something or it should not be
  there.
- **stdin is the application's descriptor, not ours.** The read-event
  destructor closes only fds above 2, exactly as the write-event
  destructor does. A read event on a pfexec child's pipe is ours to
  close; fd 0 is not, and closing it at finalize takes the caller's stdin
  away. `test/unit/tool_cycle.c` puts a pipe on fd 0, cycles a tool with
  `PMIX_FWD_STDIN`, and fails on the first cycle if the descriptor is
  closed or is no longer the same pipe.

### Output delivery and the end of a stream (`pmix_iof.c`)

Output arrives at `pmix_iof_write_output()` one `pmix_byte_object_t` at a
time and leaves through a `pmix_iof_write_event_t` ("the channel"). Three
invariants govern that path, and all three have been broken in ways that
lose the user's output *silently*.

- **A zero-byte delivery is an end-of-stream marker, and what it means
  depends on the sink.** A sink this library opened for one source
  (`pmix_iof_setup`, fd > 2) records the channel that ended. Once every
  one of stdout and stderr that the sink carries has ended - both, for a
  sink that `PMIX_IOF_MERGE_STDERR_STDOUT` makes for the two together -
  `write_output_line` passes the marker on, and the write handler closes
  the descriptor and stops, leaving `wev.pending` set so nothing re-arms
  the event on a descriptor that is gone. A marker for one channel of a
  merged sink goes no further, and output for a sink whose descriptor is
  closed (or was never opened) is not queued: nothing would write it.
  `test/unit/iof_output.c` covers the merged file. The **shared**
  `pmix_client_globals.iof_stdout` / `iof_stderr` sinks (fd 1 and 2) are
  fed by *every* source, so one source closing must not stop them — skip
  the marker and keep draining. Getting this wrong is invisible in
  testing and total in effect: `wev.pending` stays set with the event
  un-armed, `write_output_line` only arms the event when `pending` is
  clear, and every later chunk from every other source sits in the queue
  until finalize.
- **`pending` is the arm/disarm interlock, not a status bit.** Any path
  that returns from `pmix_iof_write_handler` without clearing it is
  asserting "this channel is done forever".
- **A write event may have no *armed* libevent record, and `evset` is
  what says so.** `wev.ev` is held by value, as `pmix_iof_read_event_t`
  holds its own; it used to be a pointer the constructor `malloc`ed,
  which put an allocation that can fail where a `void` constructor
  cannot report it. Constructing a write event does not arm the record —
  `PMIX_IOF_SINK_DEFINE` does, and only when it is given a non-negative
  descriptor — and a statically initialized sink
  (`PMIX_IOF_SINK_STATIC_INIT`) has run no constructor at all. So both
  sink macros screen `evset` rather than hand libevent a zeroed record,
  which it answers with a warning and an error return. Output queued on
  such a sink is never written. **Never copy or move a write event once
  it is armed**: libevent records the address with its base, so the
  struct has to stay where it was set — which is why sinks live in lists
  and globals and are reached by pointer.
- **A stream's last, unterminated line is written when the stream
  closes.** Non-raw output is split on `'\n'` and the tail is parked on
  `pmix_server_globals.iof_residuals` until the rest of the line arrives.
  The zero-byte marker is the last chance to write it, so
  `pmix_iof_write_output` flushes the matching residual before passing
  the marker along. Do not rely on the sweeps for this: a server's
  `pmix_iof_flush_residuals()` at `PMIx_server_finalize` prints it late
  and out of order, and a client or tool never sweeps that list at all
  (`iof_sink_destruct` gates `flush_sink_residuals` on being a server).

### Output a tool cannot format yet is held, not guessed at

A tool receives forwarded output for the jobs it spawns, and a rank that
writes and exits immediately can get its first chunk here *before* the
spawn reply names the namespace it came from. Nothing in scope at that
moment says which of the tool's in-flight spawns produced it — the only
things `pmix_iof_write_output()` has are that unknown namespace and the
stream — and nothing can until the reply arrives.

So it is not formatted at that moment. `hold_for_spawn_reply()` parks the
bytes on `pmix_globals.iof_pending`, and the spawn reply — which knows
both the namespace and the directives that spawn was issued with —
releases them through `pmix_iof_release_pending()`. Five things about
that arrangement are load-bearing:

- **The gate is "is a spawn of ours unanswered", not "is this namespace
  unknown".** `pmix_globals.spawns_in_flight` is bumped by
  `pmix_iof_spawn_begin()` before the request goes out and dropped by
  `pmix_iof_spawn_end()` when the reply (or a synthesized
  lost-connection reply) lands. With nothing in flight there is no reply
  coming that could name a namespace, so output for an unknown one — a
  `PMIx_IOF_pull` against a job we did not spawn — must go straight
  through rather than wait for something that never happens.
- **Declining to hold is always safe, which is what makes the bound and
  the allocation failures harmless.** The caller then does exactly what
  it did before this cache existed: `spawn_or_global_flags()`, the
  process-wide stand-in. That stand-in is now *only* the overflow answer;
  `pmix_globals.iof_pending_limit` (MCA `pmix_iof_pending_limit`) is
  where it starts being used again.
- **`release_pending()` writes with `may_hold = false`.** Without it, a
  spawn whose directives leave `iof_flags.set` false would find the
  namespace record still saying nothing, hand the chunk straight back to
  `hold_for_spawn_reply()`, and spin. That is the whole reason
  `pmix_iof_write_output()` is a wrapper around a static `write_output()`
  carrying the flag. The same static also carries `terminal`, false only
  through `pmix_iof_write_output_files()`: the job's files are written and
  our own stdout/stderr is not, for a channel a job's spawn did not ask for
  (see `_iofdeliver()` in `src/server/pmix_server_iof.c`).
- **A zero-size chunk is held too.** It is the end-of-stream marker, and
  letting it past would put it ahead of the output it ends.
- **`pmix_iof_spawn_end()` drops the count and, at zero, flushes
  everything left.** Output nobody's reply ever named belongs to no spawn
  of ours, so it goes out with the process-wide flags rather than sitting
  there. Every path that ends a spawn owes this call, the failed
  `PMIX_PTL_SEND_RECV` included — `spawn_iof_tracked()` in
  `src/client/pmix_client_spawn.c` is the single predicate both the begin
  and the end ask, precisely so they cannot disagree. A spawn counted in
  and never counted out holds output until the limit and then forever.

Everything but `pmix_iof_spawn_begin()` is progress-thread only.
`begin()` runs on the caller's thread, and the count is atomic for that
reason; it is published by being stored ahead of the send, since nothing
can be forwarded to us before the request has left — the same bargain
`stash_spawn_iof_flags()` makes.

Coverage is [`test/unit/iof_pending.c`](../../test/unit/iof_pending.c),
which comes up as a tool and drives the entry points directly.

Two related facts worth knowing before you touch that code:

- `pmix_server_globals.iof_residuals` is **statically initialized**
  (`PMIX_LIST_STATIC_INIT` in `pmix_server.c`), which is why every role
  may append to it without a server ever having been initialized.
- A residual grows without bound for a source that never emits a newline,
  and each new chunk copies the whole accumulation. That is inherent to
  "buffer until the line completes"; it is not currently capped.
- `PMIX_IOF_TAG_DETAILED_OUTPUT` costs **two GDS fetches per line of
  output** — `pmix_iof_prep_output` looks the source's `PMIX_HOSTNAME`
  and `PMIX_PROC_PID` up every time it formats one. Both are immutable
  per source, so this is the obvious thing to cache if detailed tagging
  ever shows up in a profile.

### An IOF request a process registers on *itself* has no delivery path

`pmix_globals.iof_requests` holds two kinds of entry that look alike and
are delivered in completely different ways. Knowing which is which is the
whole of understanding this code:

- **Registered by a remote peer**, in `pmix_server_iof.c`'s
  `PMIX_IOF_PULL_CMD` handler. `req->requestor` is that peer, and
  delivery means packing a message and sending it —
  `pmix_iof_process_iof()` is the only thing that does this.
- **Registered by this process**, through its own `PMIx_IOF_pull`.
  Delivery means invoking `req->cbfunc`. Its handle is `req->local_id`:
  the non-blocking form hands it to `regcbfunc`, and the **blocking form
  returns it** - a non-negative return is the id, a negative one an
  error, as for `PMIx_Register_event_handler`. That is what `pmix_tool.h`
  always documented; the code used to answer `PMIX_OPERATION_SUCCEEDED`,
  so a blocking registration could never be deregistered.
  `test/unit/iof_output.c` holds it.

The second kind only works when the registration was **forwarded
upstream**. `req->cbfunc` is invoked from exactly three places — the
`PMIX_PTL_TAG_IOF` receive handlers in `pmix_server_iof.c`, `pmix_client.c`
and `pmix_tool.c` — and every one of them fires only when a message
arrives on a socket. A client or tool with a server above it gets that:
`myreg()` sees a NULL `requestor`, sends `PMIX_IOF_PULL_CMD` upstream, and
the server later sends matching output back down.

**A process that is its own server does not.** `PMIx_IOF_pull` sets
`req->requestor = pmix_globals.mypeer` in that case, and from there:
`pmix_iof_process_iof()` refuses it at its "never forward to myself" test,
so the live path skips it; and there is no upstream, so no message ever
arrives and `req->cbfunc` is never called. The registration is inert. The
output still reaches the terminal, because `_iofdeliver` calls
`pmix_iof_write_output()` before it walks the request array — but nothing
is ever handed to the callback the caller registered.

This is a gap, not a regression: it looks like a feature that was started
and not finished. `requestor` is still load-bearing on that path, though —
it is what tells `myreg()` not to send a registration upstream to itself.

**`pmix_iof_process_iof()`'s return value is a routing decision, not just
a status.** `PMIX_OPERATION_SUCCEEDED` means *a registrant took these
bytes*, and all three callers read it as permission to stop caring about
the chunk: two of them (`pmix_server_process_iof`, and the ancestry retry
beside it) set `found` and skip caching it, and the third (`_iofreg`)
deletes the copy already in `pmix_server_globals.iof`. So a
`PMIX_PTL_SEND_ONEWAY` that failed must **not** answer it — the bytes
went nowhere, and reporting delivery both loses them and tells the host
the push succeeded. Return the send's own error and let the caller cache
the chunk for a registrant that can still be reached.

**None of this affects a peer that registers with us**, which is the case
that actually matters and which works. Cached output in
`pmix_server_globals.iof` is delivered to a newly-registered *remote*
requestor from two places, both through `pmix_iof_process_iof()`:

- `pmix_server_process_iof()` (`src/server/pmix_server_iof.c`) — the
  spawn-time, per-namespace registration.
- `_iofreg()` (`src/server/pmix_server_op_replies.c`) — the completion of a tool's
  `PMIx_IOF_pull` arriving over the wire. Note *where* it scans: after
  `PMIX_SERVER_QUEUE_REPLY` has sent the refid back, so the tool cannot
  be handed IO for a handler id it has not been told yet. Ordering, not a
  timer, is what solves that.

A third copy of this used to live here as `process_cache()`, reached only
from `myreg()` and a one-second `delayed_process_cache` timer that the
blocking `PMIx_IOF_pull` armed. Both only ever carry requests *this*
process registered, so its own "never forward to myself" test rejected
every entry and it had never once run. Being unreachable is also how it
drifted out of step with its twin: it packed `req->local_id` where the
identical message for the identical receiver needs `req->remote_id` — the
id *the requestor* knows the request by, not our index into our own
array. It and the timer are gone. If local delivery is ever wanted, it
needs a design decision first — what invokes the callback, and whether
the cache entry is consumed when it does — not a revival of that
function, whose message-packing shape is wrong for a request that needs a
callback rather than a socket write.

### Output-file naming lives here (`pmix_iof.c`)

`pmix_iof_setup()` is what opens the per-process output sinks, and it is
the only place that knows the namespace and rank at the moment a file is
created — which is why the naming, and the `PMIX_IOF_FILE_PATTERN`
expansion, are PMIx's job and not the launcher's.

Two rules to keep when touching it:

- **Default naming annotates; `PMIX_IOF_FILE_PATTERN` does not.** Without
  the flag the name given in `PMIX_IOF_OUTPUT_TO_FILE` is a stem, written
  as `<file>.<nspace>.<rank>.out`. With it, the name is the caller's own
  and its `%` conversions (`%n`, `%r`, `%R`, `%h`, `%%` — see the contract
  on `pmix_iof_check_pattern()` in `pmix_iof.h`) are expanded instead. The
  stream suffix (`.out`/`.err`) is appended either way, so stdout and
  stderr can never collide.
- **Create the directory from the FINAL name, not the one you were
  handed.** A pattern may put conversions in the directory part
  (`%h/rank-%R`); taking `pmix_dirname()` of the raw pattern creates a
  directory literally named `%h` and then fails to open the file in the
  one the pattern actually named.
- **The pad width comes from the last rank, not from the count.** Ranks
  run `0..nprocs-1`, so `pmix_iof_rank_digits()` measures `nprocs - 1`.
  Measuring `nprocs` was right everywhere except at an exact power of
  ten, where it padded one digit too wide — a 10-rank job wrote
  `rank.00` through `rank.09` against the "`%R` … zero-padded to the
  width of the job's largest rank" contract in `pmix_iof.h`. The width
  feeds both `%R` and the default `<file>.<nspace>.<rank>.out` naming, so
  the two can never disagree. Pinned in
  [`test/unit/iof_pattern.c`](../../test/unit/iof_pattern.c) on both
  sides of each power of ten.

**An output file is made by the job's owner, never for it.**
`output_perms()` decides once per job from `nptr->access`: the owner and
its gid, the group to give read access to (the first one the access list
names, else the owner's), and the directory mode (`0700`, `0750` with a
listed group). `output_as_owner()` then runs `open_output()` through
`pmix_util_run_as_child()` (`src/util/pmix_runas.c`): in a child that has
dropped to the owner with the groups from the host's record
(`pmix_server_user_groups()`), or, when we are the owner, in a child that
simply is us - always a child, so the open is bounded by the timeout
below whoever the job is. The child passes the descriptor back with
`SCM_RIGHTS`. `open_output()` creates the
directories, opens the file without `O_TRUNC`, checks it is a regular
file with one link **owned by the owner**, and only then empties it and
sets its group and mode. The parent checks the descriptor again and
changes nothing on it. So under a root server the kernel judges every
path the user named as that user; there is no fallback that loosens a
mode when the file cannot be given away. The child may not finish - a
path on a filesystem that does not respond, say - so
`pmix_util_run_as_child()` waits for it only `runas_timeout` seconds,
kills it, and answers `-1` with `ETIMEDOUT`. The job's
`pmix_iof_jobfiles_t` is then marked, and every later file of the job is
declined without forking. `test_stalled()` in
`test/unit/iof_file_perms.c` covers it through
`pmix_util_runas_test_stall` - `test_stalled()` as root for another
user's job, `test_stalled_self()` without root for our own.

The child starts by setting every signal the host handles back to its
default action (`default_handlers()`), with all signals blocked from
before the fork until that is done: a handler is the host's code, and is
not run in the child. A signal the host ignores stays ignored.

`pmix_util_run_as_child()` is the same call without the in-place case:
`fn` always runs in a forked child, and when we already are the user the
child simply does not drop anything (an unprivileged process could not
call `setgroups()` to do so). It exists for a host whose work for a user
must be bounded even when that user is itself - PRRTE reads a hostfile a
job named, and writes its proctable, this way, since a path on a
filesystem that does not answer stalls an open made as ourselves exactly
as surely as one made as the user. `test/unit/runas_bound.c` covers it
without root.

**No output file is touched from the progress thread.** A regular file
ignores `O_NONBLOCK`, so opening one, writing it, and even the `fstat()`
that checks it can block. All of that is done on the owner's thread:
`output_as_owner()` hands `open_output()` and its arguments - one block of
plain memory, since the thread can outlast the job - to
`pmix_iof_writer_open()` ([`pmix_iof_writer.c`](pmix_iof_writer.c)) and
gets a `pmix_iof_file_t` back at once. The sink's `wev.file` is that, and
its `wev.fd` stays -1; `write_output_line()` passes each chunk to
`pmix_iof_writer_put()` rather than queue it on the sink, and the
end-of-stream marker, or the sink's destructor, to
`pmix_iof_writer_close()`. Put never waits: past `pmix_iof_writer_limit()`
chunks it drops, and `iof-file-backlog` is shown once per sink. The limit is
`iof_writer_backlog` for another user's file and `iof_output_limit` - by
default none - for our own user's, whose output was never dropped.
`test_writer_stall()` in `test/unit/iof_file_perms.c` holds one user's
files with `pmix_iof_writer_test_stall`.

**That a file did not open is learned later**, by `output_not_opened()` on
the progress thread. The sink stays, marked `unopened`, so the next chunk
for that rank and stream finds it and writes only the copy to our own
stdout. A sink that was dropped would have the next chunk open the file
again, which is a fork per chunk. It is per stream, not per job: one
rank's file failing (another user's file in the way, say) says nothing of
the rest. `test_unopened_once()` covers it. A short job can be over before
its file fails to open, so the callback is handed names, not the namespace,
and "said once per job" is kept in the `pmix_iof_jobfiles_t` that the job
and its files share.

`open_output()` runs in a forked
child of a threaded process: it logs nothing (`pmix_output` and
`pmix_show_help` are no-ops there - `pmix_util_runas_child`), and any new
step in it must keep to the rules for that child in
`src/util/pmix_runas.h`: no lock the child cannot get back (the
library's own, stdio, NSS), `PMIX_RUNAS_STRERROR()` rather than
`strerror()`. Allocating is allowed. A new place that opens an
output file goes through `output_as_owner()`.

**An output file that cannot be opened as the owner is an expected
outcome, not an error.** A path the owner cannot write is the usual
case. `output_not_opened()` notes every such failure at verbose level and
shows `iof-file-not-opened` (`help-pmix-server.txt`) once per job, naming
the first file. The notice is delivered with `pmix_show_help_norender()`
under the job's namespace, so the duplicate suppression in
`src/util/pmix_show_help.c` counts it per job. `write_output()` returns
success and writes only the copy to our own stdout the job asked for beside
its files, as it does for files that are not ours. Do not put a
`PMIX_ERROR_LOG` on this path. A failure of our own (no memory, a bad
pattern) still returns `PMIX_ERR_IOF_FAILURE`. Covered by `test_unopened()`
in [`test/unit/iof_file_perms.c`](../../test/unit/iof_file_perms.c).

## One user's work: `pmix_user_worker.c`

Work a server does for one user that may take long goes to a thread of that
user's: `pmix_user_worker_submit(uid, kind, work, done, release, arg)`.
There is one thread per user and kind: `PMIX_USER_WORKER_FILES` for output
files, cleanup and the user's own files, and `PMIX_USER_WORKER_SAMPLES` for
resource usage, so that a sample does not wait for a file system. It is
started by the first work given to it, does what it is given in order, and
ends after a few idle seconds.

- **`work` runs on that thread and touches no library state.** It can be
  held by a file system for longer than the library stays initialized, so
  `arg` is plain memory with copies of what it needs - no PMIx object, no
  pointer into a namespace or peer - and `work` is a function in `libpmix`,
  not in a component, which may be unloaded meanwhile. The samples are the
  exception: they run a `pstat` component on objects of the framework's.
  `pmix_user_worker_left()` says after the finalize whether a thread is still
  held, and then the component stays loaded and the class system stays up.
- **`done` runs on the progress thread**, and is where library state may be
  touched. It is not called for work `pmix_user_worker_finalize()` gave up
  on; `release` always is, on either thread.
- **Waiting is done with a gate, never by blocking.** Whoever has something
  to do afterwards - fire a deregistration callback, tell the host that a
  client finalized - opens a `pmix_user_gate_t` with that as its function,
  passes it to what starts the work, and closes it. The function runs when
  all the work is over or `runas_timeout` has passed, and at once if there
  was none.
- `pmix_user_worker_flush()` holds a gate until all that a user's thread has
  been given so far is over, which includes work that is done and whose
  `done` has yet to run. `release_nspace()` uses it for the job's output
  files, and both deregistration calls for a cleanup started before them.
- `pmix_user_gate_let_go()` runs a gate's function early, once there is a
  reason not to wait. The work goes on, and the function is not run again.
- `pmix_user_worker_finalize()` waits `runas_timeout` once for everybody. The
  server and tool teardowns call it after the last cleanup has been handed
  out and before `show_help` goes, because a file that could not be opened is
  reported from there.

Covered by [`test/unit/user_work.c`](../../test/unit/user_work.c), which holds
a user's thread with a piece of work of its own. A test that looks at a
file right after delivering output, or running an epilog, has to call
`pmix_test_user_work_wait()` (`test/unit/user_work.h`) first.

**Several processes can have one file.** With `PMIX_IOF_FILE_PATTERN` the
name may hold nothing that tells processes apart, and a child job joins its
parent's file. `pmix_iof_names_t` is the table of names a job has used, with
the open file of each: `pmix_iof_names_share()` finds one that is open and
counts another user of it, `pmix_iof_writer_close()` closes for the last, and
a name used before is opened again for appending, never emptied. Jobs whose
files are inherited hold the same table as the job they come from. Everything
in it is touched on the progress thread only. An unrelated job starts a table
of its own, and so empties the file, as it always did.

**The files a tool names for its own spawn never leave it.**
`keep_output_files()` (`src/client/pmix_client_spawn.c`) strips them from the
request, turns every channel on, and records in `flags.quiet` the ones the
caller had turned off; `wait_cbfunc()` moves the names to the job. `quiet` is
what `write_output()` keeps off the terminal. Since the output is lost if it is
not kept, `file_spawns_in_flight` also exempts what arrives ahead of the spawn
reply from `iof_pending_limit`. For the same reason a tool writes out a last
line that has no newline when it hears of the job's end
(`pmix_iof_job_ended()`), and at finalize.

**There can be more files than descriptors**, as one process writes the files
of every rank. `pmix_iof_writer.c` keeps at most half as many open as
`RLIMIT_NOFILE` allows, and fewer when the rest of the process leaves less than
a quarter of them free, as in a launcher with many local processes. It closes the one written least recently to make room, and
opens it again to add to it. Only the thread of the file's user closes it, so
nothing is writing to it then. `pmix_iof_writer_max_open` lowers the limit for
`test_many()` in `test/unit/iof_files.c`.

**A job that names no files has its nearest ancestor's**:
`inherit_forwarded_files()` in a tool, `pmix_iof_inherit_files()` in a server
that writes the files itself, which requires the same owner. `%h` needs the
host of the *process*: `source_hostname()` looks in the datastore and then at
what `add_source_host()` on the server sent. `test/unit/iof_files.c` covers
all of this for a tool.

**Who writes a job's files: `PMIX_IOF_FILE_WRITER`.** A tool that spawns a
job adds itself as the writer (`PMIx_Spawn_nb`, tool only, a caller's
own value dropped) - for a job with no files too, so the jobs it spawns
can inherit it. `screen_file_writer()` in
`src/server/pmix_server_ops.c` keeps it only from the tool it names, and adds
the parent job's writer to a child job with files of its own, whatever
channels that child names. It refuses the spawn if the writer is connected
here and is another user: the job chooses the names and the writer creates the
files as itself, so an access list that lets the writer have the output is not
enough. `pmix_iof_writer_is_owner()` asks the same where the output is sent.
The host carries it into every daemon's registration, where
`pmix_iof_check_flags()` sets `writer`/`writer_given`. Then:

- `files_are_ours()` in `write_output()` is false on every server that is
  not the writer, so none opens a sink; only the copy to our own stdout
  the job would have had beside its files is written. The same helper
  refuses (once per job, `files_refused`, `iof-files-not-owner`) when a
  non-root server is not the owner - the case the writer exists for. The
  notice goes through `pmix_show_help_norender()` under the job's
  namespace, as `iof-file-not-opened` does, so duplicate suppression
  counts it per job: under the server's own namespace only the first
  job a server refused was told. `_register_nspace` asks the same
  question as soon as it has a job's directives
  (`pmix_iof_check_job_files()`), so the notice goes out before the job
  runs. Raised only on the first output, it travelled through the host
  and back while the job's end reached the launcher by a shorter path,
  and a launcher that left on the job's end never saw it.
- `pmix_iof_process_iof()` appends the job's file directives to the first
  chunk it sends to the writer (`add_writer_directives()`, then
  `writer_told`), after asking `pmix_iof_writer_is_owner()`, with the
  three `PMIX_FWD_*` values that say which channels are for the files alone.
- The tool records them (`pmix_iof_record_forwarded_files()`, from
  `pmix_tool.c`) in `nptr->fwd_files`, and they reach `nptr->iof_flags`
  through `pmix_iof_apply_forwarded_files()` - at once when the job's
  flags are known, on the spawn reply (which used to clear the files),
  or in `write_output()` from the stand-in flags for a job the tool did
  not spawn. Keep those three in step: the spawn reply's `memcpy` would
  otherwise drop files the tool was already sent.

**How a job a tool did not spawn is formatted: `PMIX_IOF_JOB_DIRECTIVES`.**
A launcher is sent the output of jobs its job spawns (they inherit its
subscription) without ever seeing their spawn requests. So
`pmix_iof_process_iof()` appends, to the first chunk of a job's output for
each request (`add_job_directives()`, recorded in `req->jobdirs_sent`
only after the send succeeds), the formatting directives the host
registered for the job - fetched from the GDS under the keys in
`jobdir_keys[]`, deprecated names sent as current ones - and, for a clone
(`req->inherited`), `PMIX_PARENT_ID` = `req->inherited_from`. The tool
records it (`pmix_iof_record_job_directives()`, from `pmix_tool.c`,
before the file directives) in `nptr->fwd_dirs`/`fwd_parent`, and
`write_output()` resolves it, after the hold check, only for a job whose
`iof_flags` are not set: stand-in flags, then `forwarded_format()` - the
nearest known ancestor's formatting (`take_format()`), walked up to
`PMIX_IOF_MAX_ANCESTRY`, then the job's own directives through
`pmix_iof_check_flags()`, which sets only the keys it is given. Keep the
two key lists (`jobdir_keys[]`, `take_format()`) the same set: what is
sent is what is inherited. The host requirement this rests on is stated
in `PMIx_server_register_nspace(3)`.

**Sinks are closed at finalize before the residual list goes.** A sink
flushes its partial line from `pmix_server_globals.iof_residuals` into its
file when it is destructed, and the namespaces holding the sinks are
released only in `rte_finalize` - after `PMIx_server_finalize` and
`PMIx_tool_finalize` destruct that list. Both call
`pmix_iof_close_sinks()` first; without it every server that had written
a job's output to a file crashed on its way out
(`test/unit/iof_finalize_sinks.c`).

`pmix_iof_check_pattern()` exists so a launcher can reject a bad pattern
while the user is still looking at their command line. It shares its
walker with the expander on purpose: a pattern the check accepts must
never be one the expansion rejects, or expand differently.

### There is no separate `pfexec_linux.c`

Historical note: a `pfexec_linux.c` used to live here — a stale leftover
from the pfexec-framework collapse (commit `59da6ad6`) that was moved
into `src/common/` but never wired into `Makefile.include` and still
`#include`d headers deleted in that same commit. It was dead (never
compiled, would not have compiled) and has since been removed. All local
fork/exec logic lives in `pmix_pfexec.c`. If you see references to it in
old commits, they are obsolete.

## The caddy / thread-shift idiom as written here

Every request-style entry point in this directory follows the blocking /
non-blocking split described in the top-level guide. The concrete shape,
using `pmix_session.c` as the model:

1. **Public `PMIx_*` function** checks `pmix_globals.initialized` and
   `progress_thread_stopped` (atomics), allocates a caddy with
   `PMIX_NEW`, and **assigns pointers** to the caller's inputs (no
   copying — the caller guarantees they stay live until the callback).
2. If the caller passed a **NULL cbfunc** (blocking), the function
   constructs a stack `pmix_lock_t` (or a stack `pmix_cb_t`), substitutes
   an internal callback that stores status and wakes the lock,
   `PMIX_THREADSHIFT`s, then `PMIX_WAIT_THREAD`s on the lock.
3. If the caller passed a **cbfunc** (non-blocking), the function
   `PMIX_THREADSHIFT`s and returns `PMIX_SUCCESS` immediately.
4. The **threadshift handler** (`_session_control` etc.) runs on the
   progress thread, packs a `pmix_buffer_t`, and calls
   `PMIX_PTL_SEND_RECV(rc, myserver, msg, <recv_cbfunc>, cd)`.
5. The **PTL receive callback** (`ssnctrlcbfunc` etc.) unpacks the reply
   and delivers it to the caller's cbfunc, then releases the caddy.

The caddy types you will see: `pmix_shift_caddy_t` (the general-purpose
one), `pmix_query_caddy_t` (query/info replies), `pmix_cb_t` (blocking
waiters and GDS fetches), plus a few file-local types
(`pmix_alloc_caddy_t`, `pmix_rb_caddy_t`, the pfexec caddies). All carry
the mandatory `pmix_event_t ev` and a `pmix_lock_t`.

### Ownership rules that bite

- **`->proc` is not freed by the caddy destructor.** `pmix_log.c` and
  `pmix_monitor.c` `PMIX_PROC_CREATE` a `source`/`proc` and hand it to
  `cd->proc`, but `scdes`/`cbdes` do **not** free it. Every success *and*
  error path must `PMIX_PROC_FREE(cd->proc, 1)` explicitly.
- **The `infocopy` flag governs `cb->info` ownership** in
  `pmix_monitor.c`: it starts aliasing the caller's `monitor` array
  (`infocopy = false`) and is only flipped when a copy is made. **Never
  `PMIX_INFO_FREE(cb->info, ...)` without first checking `cb->infocopy`**
  — freeing it while false is a free of caller-owned memory.
- **The results object is released only through the release-fn.** Handlers
  that build a second `results` caddy and pass it as the `release_cbdata`
  of the caller's cbfunc leak it whenever `cbfunc == NULL` (or when the
  substituted blocking cbfunc ignores the release-fn). Handle the NULL
  case explicitly.
- **A credential goes *out* of `pmix_security.c` owned and comes *in*
  borrowed — and what is owned is the payload, not the box.**
  `pmix_credential_cbfunc_t` transfers the credential itself: the bytes
  the `pmix_byte_object_t` points at, and their size. The object carrying
  them stays the library's and may be a stack frame, so the receiver
  reads the pointer out of it and never destructs it. That makes the rule
  here a negative one: where the library hands a credential to its caller
  — the callback given to `PMIx_Get_credential_nb` — the frame that holds
  the object must **not** `PMIX_BYTE_OBJECT_DESTRUCT` it afterwards,
  because the payload is no longer ours. `getcbfunc()` did exactly that
  and left the caller reading freed memory, or double-freeing if it
  followed the documented contract. The destruct belongs only on the arm
  where there was no `cbfunc` to hand the payload to, which is why every
  such site here is an if/else rather than an unconditional cleanup.
  Where a *host* hands a credential up to a server through the same
  signature it is only borrowed — the host may reclaim it as soon as the
  call returns — so `cred_relay()` interposes on that path and copies the
  payload before the caller sees it, rather than passing the host's
  memory through and making the caller answer to two contracts at once.
  The accompanying info array is owned by the library in *both*
  directions and is released here once the callback returns.

## Recurring pitfalls specific to this directory

These are mistakes the files here make repeatedly; check them whenever you
add or edit an entry point:

1. **Wakeup macro confusion.** A terminal callback that wakes a blocking
   waiter must use **`PMIX_WAKEUP_THREAD`** (which locks the mutex,
   signals, unlocks). **`PMIX_RELEASE_THREAD` is not interchangeable** —
   it is the release half of an `ACQUIRE/RELEASE` pair and unlocks a
   mutex it assumes you already hold; calling it from an arbitrary
   completion context is undefined behavior and races the waiter into a
   lost wakeup. And a progress-thread handler must never call
   `PMIX_WAIT_THREAD` on its own caddy's lock — that hangs the progress
   thread (the blocking caller is already waiting on it).
2. **Lost-connection handling.** Every PTL receive callback must treat a
   zero-byte buffer (`PMIX_BUFFER_IS_EMPTY(buf)`) as a lost connection:
   invoke the caller's cbfunc with `PMIX_ERR_COMM_FAILURE` **and**
   `PMIX_RELEASE` the caddy. A bare `return` there both leaks the caddy
   and hangs a blocking caller forever. `pmix_control.c`'s `query_cbfunc`
   is the reference implementation.
3. **Send-failure handling.** When `PMIX_PTL_SEND_RECV` returns non-
   success the recv callback will never fire, so the send-failure branch
   must report the error to the caller and release the caddy (the
   `goto errorrpt` pattern) — releasing only the `msg` buffer strands the
   caller.
4. **Status not propagated on unpack failure.** Caddies default their
   `status` field to `PMIX_SUCCESS`. If the status unpack fails on a
   non-empty buffer, set `results->status = rc` before completing, or the
   caller is told the operation succeeded with no data.
5. **NULL cbfunc.** The `_nb` entry points do not reject a NULL cbfunc.
   Handlers must still release any `results`/info they built when
   `cbfunc == NULL`, rather than relying on a release-fn that only runs
   when the cbfunc is non-NULL.
6. **String converters must track the enums.** `pmix_strings.c` switches
   go stale silently as constants are added to `include/pmix_common.h.in`
   (a missing case returns "UNKNOWN"/"UNSPECIFIED", not a compile error).
   Several bit-mask types (`pmix_device_type_t`) are additionally
   ill-served by an exact-match `switch`. When you add a constant to the
   header, add its case here in the same change.
7. **Copy-paste headers and log labels.** These files were cloned from
   one another, so a new file often starts life with a sibling's `@file`
   banner, `#endif` guard comment, or `pmix_output_verbose` label still
   attached. Check that the banner, include-guard comment, and log
   strings actually name *this* file before you commit.
8. **Never read a `pmix_value_t` union without checking `.type` first.**
   This is the single most common defect in the directory. The value in a
   caller-supplied `pmix_info_t` is whatever the application put there, so
   `directives[n].value.data.proc`, `.data.string` and `.data.darray` are
   all wild pointers until the type has been confirmed. The August 2026
   sweep found this in `PMIx_Log` (`PMIX_LOG_SOURCE`), `PMIx_Query_info`
   (the `PMIX_PROCID`/`PMIX_NSPACE`/`PMIX_RANK` qualifiers),
   `PMIx_Process_monitor` (all four `PMIX_MONITOR_TARGET_*` directives),
   `pmix_iof_check_flags` (`PMIX_IOF_OUTPUT_TO_FILE`/`_TO_DIRECTORY`) and
   `pmix_pfexec` (`PMIX_FORKEXEC_AGENT`) — every one of them a segfault on
   an ordinary application mistake. For a data array, confirm
   `PMIX_DATA_ARRAY == value.type` **and** the array's own element type
   before walking it; `target_array()` in `pmix_monitor.c` is the pattern.

   **Screen at the reader, not at the entry point.** That sweep put the
   query check in `PMIx_Query_info_nb` and missed `pmix_parse_localquery`,
   which reads the same three qualifiers — and which is *also* reached
   from `pmix_server_query`, i.e. from qualifiers a client packed and this
   process unpacked off the wire. A check that runs in the requestor's
   process does not run in the server, so the server's reader needs its
   own: `pmix_parse_localquery` now checks the type of `PMIX_NSPACE` and
   the other qualifiers itself. When you harden one of these, find every
   reader of the value and put the check at the one they share.

   The same applies to a field that is simply **absent**.
   `pmix_parse_localquery` walks each query's `keys` array to its NULL
   terminator, and the `PMIX_QUERY` unpacker leaves `keys` NULL for a
   query that declared zero of them. `PMIx_Query_info_nb` screened that
   and `pmix_parse_localquery` did not; it now checks for a NULL `keys`
   before walking it, which covers a keyless query unpacked in the
   server. Screening a value's type and screening that it exists at all
   are the same obligation.
9. **A completion must happen exactly once, on every path.** The two
   failure modes are symmetric and both appear here. *Never* — a request
   that returns without invoking the callback hangs the blocking wrapper
   forever (`PMIx_Process_monitor` with `PMIX_SEND_HEARTBEAT` did exactly
   that). *Twice* — an upcall that reports completion itself **and**
   returns `PMIX_SUCCESS` to say the host will call back delivers two
   completions, and the second wakes a stack lock the caller has already
   destructed (`_rbreq` in `pmix_alloc.c` did exactly that). When you hand
   a request to `pmix_host_server.*`, the return value decides who
   completes it: `PMIX_SUCCESS` means the host will, anything else
   (including `PMIX_OPERATION_SUCCEEDED`) means you must.
10. **Nothing in here may enter the blocking form of a public API.**
   This is the top-level "back-end code must never call a `PMIx_*` that
   thread-shifts" rule, and it has two distinct faces in this directory.
   *Inside the library*: `PMIx_Notify_event` with a **NULL cbfunc** is
   its blocking form — it posts a caddy to the progress thread and then
   `PMIX_WAIT_THREAD`s on it. Every recv callback and every threadshift
   handler here already runs on that thread, so the caddy can never fire
   and the progress thread is dead for the life of the process. Pass a
   do-nothing completion instead; `pmix_pfexec.c` and `psensor/file` are
   the reference. *At the entry points*: a **host** can call a blocking
   `PMIx_*` from inside a PMIx callback, which is the same deadlock from
   the other side. Guard every blocking path with
   `pmix_progress_thread_check_blocking("<api name>")` and return
   `PMIX_ERR_WOULD_BLOCK` — a tool that deregisters from inside its own
   IOF delivery callback is doing exactly this, and the guard turns a
   permanent hang into a diagnostic.
11. **A caddy field you did not set is zero, and zero is rarely the
   answer you wanted.** `PMIX_NEW` and `PMIX_CONSTRUCT` both zero the
   object before the constructors run, so a skipped field is at least
   *repeatably* wrong rather than whatever the heap last held — but a
   `status` of zero is `PMIX_SUCCESS`, which is the most expensive
   possible default for a field nobody assigned. `scon()`/`qcon()` did not
   initialize `status`, and `chcon()` in `pmix_pfexec.c` did not
   initialize `exitcode`; all three are fixed, but the rule is general —
   when you add a field to one of these structs, add it to the constructor
   in the same change. `test/unit/check_ctor_coverage.py` enforces it in
   `make check`.

## pfexec-specific hazards

`pmix_pfexec.c` is different in kind from the other files — it forks and
execs — and carries hazards the request files do not:

- **A started job's namespace is this process's and a number, and must be
  its alone.** `pmix_pfexec_base_spawn_proc()` passes over a number whose
  name is in `pmix_globals.nspaces` or is that of a tool waiting on the
  host (`pmix_ptl_base_nspace_waiting()`), and fails the spawn with
  `PMIX_ERR_BAD_PARAM` where the name is longer than `PMIX_MAX_NSLEN`:
  cut short, it could be another job's
  ([`test/unit/pfexec_params.c`](../../test/unit/pfexec_params.c)).

- **`pmix_pfexec_globals` is not `pmix_pfexec_base_open()`'s to clear.**
  The MCA parameters live in that struct, and they are registered from
  `pmix_register_params()` — i.e. inside `pmix_rte_init()`, long before
  any role opens this framework. Registering them from `base_open()`
  instead left them with no registrar at all (only a launcher opens
  pfexec), which is why they moved; but `base_open()` went on running a
  `memset` over the whole struct, so every value the registration had
  just supplied was thrown away a few hundred microseconds later.
  Nothing about it was visible in a return code:

  - `timeout_before_sigkill` went to 0, so the kill sequence lost the
    grace period it exists to give and a child that would have exited on
    the SIGTERM was SIGKILLed on the next turn of the event loop;
  - `poll_interval` / `poll_max_interval` went to 0, which
    `pfexec_poll_arm()`'s floor guard then repaired to the compile-time
    default — so the reaping poll ran at a fixed 50 ms with no backoff,
    and both parameters were inert in every build.

  `base_open()` now initializes only the fields it owns (the three
  poll-state fields, `selected`, the `children` list, `nextid`,
  `initialized`). **Add a field to `pmix_pfexec_globals_t` and you have
  to decide which of the two owns it.**
  [`test/unit/pfexec_params.c`](../../test/unit/pfexec_params.c) sets all
  three parameters to values that are neither zero nor the defaults,
  comes up as a LAUNCHER, and reads them back.
- **Post-`fork()` / pre-`execve()` code must be async-signal-safe.** In a
  multithreaded process the child may only call async-signal-safe
  functions before exec. Be very wary of adding `malloc`-backed calls
  (`opendir`/`readdir`, `pmix_show_help`, `pmix_output*`, `fprintf`) into
  that window — they can deadlock on a lock another thread held at fork.
- **Reaping is a poll of our own pids, not a SIGCHLD handler, and not a
  `waitpid(-1)` sweep.** Both halves of what this used to be were wrong
  for a library. The SIGCHLD event took the signal away from the host —
  libevent keeps one process-wide record of which base owns signals, so a
  second base carrying signals swallows the first's — and the handler's
  `waitpid(-1)` took the host's *children*, reaping procs it had forked
  and discarding their status, because a pid we do not recognize is
  silently dropped. PRRTE's own SIGCHLD handler does exactly the same
  sweep, so in one process the two stole from each other and whichever
  lost never heard that its child had died (prrte issue #2709 reached
  this way as well as through the stdin SIGCONT above).

  `child_poll()` asks `waitpid(pid, WNOHANG)` about each of our own
  children instead, and the three answers are complete: `0` alive, the
  pid dead-with-status, `ECHILD` dead-with-status-lost to whoever reaped
  first (a host sweeping, or one that set `SIGCHLD` to `SIG_IGN`). Per-pid
  cannot stop a host from taking our children, but we always learn of the
  death — which the sweep could not do, since its loser got nothing at
  all. Say so rather than reporting a zero we did not observe.

  It runs on `evbase`, which is also where the `children` list lives, so
  there is nothing to thread-shift any more. **The two rules that bound
  the timer's cost are the same as the stdin poll's, and matter as much:**
  it exists only while we hold a child the host asked us to fork, and the
  delay backs off from `pfexec_base_poll_interval` (50 ms) to
  `pfexec_base_poll_max_interval` (1 s). The common case rarely waits for
  it at all — `pmix_iof.c`'s read handler calls `pmix_pfexec_reap_check()`
  when a child's last output pipe hits EOF, which for a child that
  forwards its output is normally the moment it died.

  One trap when touching `pfexec_poll_arm()`: `pmix_event_evtimer_set` is
  `event_assign`, which libevent forbids on an event that is still
  pending. Arming therefore takes the timer down first rather than
  trusting `poll_active`. Getting that wrong does not fail loudly — it
  corrupts the base's timer heap, and `make check` hangs.
- **The spawn path `chdir()`s the whole process, from the progress
  thread.** `pmix_pfexec_base_spawn_proc()` runs as an event;
  `setup_path()` moves the process to each app's working directory so the
  executable can be resolved relative to it, and the `complete:` label
  puts it back to the directory the spawn started in. In between, the
  host application's `getcwd()` — on any thread — sees the app's
  directory rather than its own. Nothing here can fix that locally: the
  cure is to stop chdir'ing at all and resolve the app against a
  directory descriptor, which is a redesign of `pmix_context_fns.c` as
  well. Do not *add* to the window, and do not assume the process cwd is
  stable anywhere below `pmix_pfexec_base_spawn_proc`.
- **Do not block the progress thread.** Handlers run as events, so a
  `sleep()` inside one freezes all event processing. The kill sequence
  (SIGCONT → pause → SIGTERM → pause → SIGKILL) is therefore an
  evtimer-driven state machine (`kill_proc` → `kill_stage2` →
  `kill_stage3`), not a pair of `sleep()`s — keep it that way.
- **`child_poll` waits only on pids we forked** — never `waitpid(-1)`,
  which is what it used to do and which reaps whatever the host forked
  too. Keep it that way if you add another `waitpid` consumer: in a
  process that has more than one, `-1` is theft.
- **A `pmix_pfexec_child_t` has more than one owner, and the
  `children` list is only one of them.** The list holds a reference; so
  does every caddy that carries the child across an event boundary —
  `pmix_pfexec_cmpl_caddy_t` (retained by `PMIX_PFEXEC_CHK_COMPLETE`) and
  `pmix_pfexec_signal_caddy_t` (retained by `kill_proc`, which then holds
  the child for the *seconds* its SIGCONT/SIGTERM/SIGKILL timers take).
  Two independent paths take a child off the list — the completion path
  and the kill sequence — both are posted to the event base, and either
  can be dispatched first. So **never assume you are the one doing the
  removal**: go through `child_delist()`, which drops the list's
  reference exactly once and is a no-op the second time. It keys off the
  child's `onlist` flag rather than `pmix_list_remove_item`'s return,
  because that function only reports a missing item under
  `PMIX_ENABLE_DEBUG` — in a release build it splices the list using the
  item's stale pointers and decrements the length again, which silently
  corrupts the list `child_poll()` walks.
  Getting this wrong is not a leak, it is a double free plus a kill
  sequence reading `->pid` out of freed memory to decide what to signal.

## What the August 2026 sweep changed

A five-round review of this directory landed twenty-odd defects' worth of
fixes. Three are worth knowing about because they change behavior rather
than just hardening it:

- **The pfexec kill sequence now always escalates to SIGKILL.** It used to
  escalate only when the `SIGTERM` had failed to be *delivered*, which is
  backwards: the case the sequence exists for is a child that receives
  `SIGTERM` and ignores it, and such a child was left running — and,
  having already been taken off the `children` list by the kill, never
  reaped either. Every kill now costs one `timeout_before_sigkill` pause
  (default 1s, MCA-tunable) before it completes.
- **A malformed directive is now `PMIX_ERR_BAD_PARAM`, not a crash.** See
  pitfall 8. Callers that were getting away with a mis-typed
  `PMIX_LOG_SOURCE` or `PMIX_MONITOR_TARGET_*` now get an error.
- **`pmix_iof_process_iof` and `process_cache` skip a request with no
  requestor peer.** `pmix_globals.iof_requests` holds both server-side
  requests (which have a peer to forward to) and requests a client — or a
  launcher with an upstream server of its own — registered through
  `PMIx_IOF_pull`, which do not. The server's push handler walks the whole
  array, so it used to read through a NULL peer.

### Known, deliberate, not a defect

`plog/smtp` still saves, ignores and restores `SIGPIPE` around its
`smtp_start_session()` call — the one place in the library that touches a
process-wide signal disposition. That is libESMTP's requirement, not
ours: it writes to a socket the remote server may drop at any moment, it
sets neither `MSG_NOSIGNAL` nor `SO_NOSIGPIPE` on the sockets it owns,
and it documents that the *application* must ignore `SIGPIPE`. The
thread-safe form is `pthread_sigmask` — `SIGPIPE` from `write()` is
raised synchronously to the writing thread, so blocking it there never
reaches the host — but that needs a drain (`sigtimedwait` with a zero
timeout) or a `SIGPIPE` raised while blocked stays pending on the thread
and kills the process the moment the mask is restored, and `sigtimedwait`
does not exist on macOS. It is left as it is because the component only
builds with `--with-smtp`, the change is scoped to one call, and it
restores what it changed. Do it the `pthread_sigmask` way if this ever
moves onto a path that runs by default.

## Building and testing

Everything here compiles into `libpmix` with a plain top-level
`make` from an already-configured tree (see the top-level guide's
"Test-building your changes"). You do **not** need
`autogen.pl`/`configure` unless you add or remove a source file in
[`Makefile.include`](Makefile.include) (adding a file only needs a plain
`make`, which regenerates the `Makefile`). The headers listed in
`Makefile.include`'s `headers` are installed and thus part of the
internal consumable surface — keep them clean. After a change, prefer
`make check` plus `test/simple/simptest`, and valgrind for the
caddy/ownership paths — the leaks and use-after-frees this code is prone
to are exactly the class of bug valgrind catches and a smoke test does
not. **Do not** run the functional suite against an `--enable-test-build`
tree (see the top-level guide).

Two suites cover this directory specifically, and they split the same way
`src/client`'s do:

- [`test/unit/common_api.c`](../../test/unit/common_api.c) — the
  singleton half. Everything a client can decide or reject without a
  server: the malformed-directive cases, the locally-resolved queries
  (repeated 200x so a caddy leak shows up), `PMIx_Data_copy_payload`,
  the IOF flag parser and XML escaper, and `PMIx_Register_attributes`.
  Several of its cases segfault against an unfixed library rather than
  merely failing — which is the point.
- [`test/unit/iof_output.c`](../../test/unit/iof_output.c) — the IOF
  output path, driven by standing a pipe up in place of stdout and
  stderr and handing the library output through
  `PMIx_server_IOF_deliver`. It covers the end-of-stream invariants
  above: that a zero-byte marker from one source does not silence the
  shared channel for every other source, and that a last line with no
  newline is written when the stream closes. Both failures are silent
  against an unfixed library — the output simply never appears — so the
  test asserts on bytes read back out of the pipe, not on return codes.
- [`test/unit/iof_flow.c`](../../test/unit/iof_flow.c) — the stdin half:
  XOFF stops the reading, XON restarts it, nothing is lost across a
  suspension. See the flow-control rules above.
- [`test/unit/iof_pattern.c`](../../test/unit/iof_pattern.c) — the
  output-file pattern walker, plus the rank pad width.
- [`test/unit/pfexec_params.c`](../../test/unit/pfexec_params.c) — that
  pfexec's MCA parameters are still there once the framework has been
  opened. It reads `pmix_pfexec_globals` directly, because there is no
  return code in which any of this shows up.
- [`contrib/dockerswarm/run-common-tests.sh`](../../contrib/dockerswarm/run-common-tests.sh)
  — the connected half. Query/log/job-control/allocation/monitor/IOF with
  the ranks behind *different* PMIx servers. The monitor cases are the
  reason it is multi-node at all: `pmix_monitor_processing`'s remote and
  mixed branches cannot be entered on one node. See README §13 there.

Do not try to grow `common_api.c` into the second list — a test that needs
a server belongs in the swarm suite or in a `run_*.pl` against
`test/simple`.

## When adding or modifying code here

- **Match an existing file's structure exactly.** These entry points are
  deliberately uniform; a new API should read like `pmix_session.c`.
  Every public API must accept a `pmix_info_t info[], size_t ninfo` pair
  (see the top-level guide's attributes section) and must not change the
  signature of any released API.
- **Assign, don't copy, caller inputs into caddies** — the no-copy rule
  from the top-level guide is load-bearing here.
- **Walk every exit path** for the ownership rules above (`->proc`,
  `infocopy`, `results`, lost-connection, send-failure, NULL cbfunc). The
  bugs in this directory cluster on error and edge paths, not the happy
  path.
- **Keep it warning-free and portable** under `-Werror`; use the
  `__pmix_attribute_*__` wrappers and `PMIX_HIDE_UNUSED_PARAMS` rather
  than bare GCC attributes.
