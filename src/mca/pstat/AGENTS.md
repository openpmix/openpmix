<!--
  Copyright (c) 2026      Nanook Consulting  All rights reserved.

  $COPYRIGHT$

  Additional copyrights may follow

  $HEADER$
-->

# AGENTS.md: The PSTAT Framework

This document orients AI agents and human contributors working in the
`pstat` (**P**rocess **Stat**istics) framework. It assumes you have
already read the top-level [`AGENTS.md`](../../../AGENTS.md) — the golden
rules, prefix conventions, thread-safety model, and MCA concepts
described there all apply here and are not repeated. This file covers what
is specific to `pstat`: what the framework is for, how a monitoring
request flows through it, the shared data structures and base helpers
every component leans on, and the contract a component must honor. Each
component subdirectory (`plinux/`, `pmacos/`, `pfreebsd/`, `test/`) carries its own
`AGENTS.md` with component-specific detail.

For a wider, API-oriented tour of how this framework implements the
`PMIx_Process_monitor` family of calls, see
[`docs/how-things-work/pstat.rst`](../../../docs/how-things-work/pstat.rst).

## What PSTAT does

`pstat` is the back end that samples **resource-utilization statistics**
from the local operating system and returns them as `pmix_info_t` data.
It answers four broad questions about the local node:

- **Per-process** usage — CPU time, %CPU, priority, thread count, virtual
  size, RSS, PSS, process state, etc. (for processes on the local node -
  see "Which processes a monitor samples" below).
- **Node** usage — load averages and the various memory/swap totals.
- **Disk** usage — read/write counters from the block devices.
- **Network** usage — per-interface byte/packet/error counters.

It is the engine underneath the `PMIx_Process_monitor` /
`PMIx_Process_monitor_nb` public APIs (see
[`src/common/pmix_monitor.c`](../../common/pmix_monitor.c)). It only ever
runs **inside a PMIx server** — clients and tools relay their monitor
requests to their server, which is the process that actually reads the
OS. The framework was originally written to feed the old `ompi-top`
utility (see the header comment in [`pstat.h`](pstat.h)); today it services
any caller of the monitor API.

`pstat` is a **single-select** framework: exactly one component is active
per process. On a Linux node with a readable `/proc`, that is `plinux`
(priority 80); on macOS (Darwin) it is `pmacos` (priority 80), which reads
the same categories through the mach/libproc/sysctl/IOKit interfaces; and
on FreeBSD it is `pfreebsd` (priority 80), which reads them from the
kernel's sysctl records. Only one of these ever builds on a given host,
so their equal priorities never collide. The `test` component (priority 20) returns deterministic
canned values and exists so the monitor code path can be exercised on
platforms without a native reader and in CI. If no component can run, the base
installs an "unsupported" module whose every entry point returns
`PMIX_ERR_NOT_SUPPORTED` — so the monitor API degrades cleanly rather
than crashing.

## Directory layout

```
src/mca/pstat/
├── pstat.h                 Framework public API: module & component types
├── base/                   Framework infrastructure
│   ├── base.h              Internal base API: globals, op object, stat-spec
│   │                       structs, the parse helpers, and the op macros
│   ├── pstat_base_frame.c  open/close/register, framework decl, op class
│   ├── pstat_base_select.c single-component selection + init
│   └── pstat_base_fns.c    the four "parse the request" helpers
├── plinux/                 Linux /proc reader (the real component)
├── pmacos/                 macOS reader (mach/libproc/sysctl/IOKit)
├── pfreebsd/               FreeBSD reader (sysctl records, getifaddrs)
└── test/                   canned-data component for CI / unsupported hosts
```

## Core data structures (`pstat.h`)

`pstat.h` is the framework's public header — the contract every component
compiles against. It is deliberately tiny:

- **`pmix_pstat_base_module_t`** — the runtime instance. Three function
  pointers:
  - `init` (`pmix_pstat_base_module_init_fn_t`) — one-time setup; returns
    `PMIX_SUCCESS`.
  - `query` (`pmix_pstat_base_module_query_fn_t`) — **the workhorse**.
    It parses the request and says what is to be collected. Signature:
    ```c
    pmix_status_t (*query)(pmix_proc_t *requestor,
                           const pmix_info_t *monitor, pmix_status_t error,
                           const pmix_info_t directives[], size_t ndirs,
                           pmix_pstat_base_cbfunc_t cbfunc, void *cbdata);
    ```
  - `finalize` (`pmix_pstat_base_module_fini_fn_t`) — teardown.

- **`pmix_pstat_base_component_t`** — just a typedef of the standard
  `pmix_mca_base_component_t`. `pstat` components carry no extra
  configuration state, so neither component wraps it in a larger struct;
  each provides only a `pmix_mca_query_component` that hands back its
  module and a priority.

- The three **`PMIX_MCA_pstat_*_VERSION`** macros — the framework's
  interface version, which `PMIX_MCA_BASE_VERSION(pstat)` stamps into
  every component struct.

- The global **`pmix_pstat`** — the selected module, the single symbol
  the rest of the library calls through (`pmix_pstat.query(...)`).

### The `query` contract

`query` **runs on the progress thread and collects nothing itself**. It
returns `PMIX_SUCCESS` when a sample has been asked for, and the answer
then comes to `cbfunc`, on the progress thread, never before `query` has
returned; the results belong to the callback. `PMIX_OPERATION_SUCCEEDED`
means done with nothing to report (a cancel), and an error means nothing
was started; `cbfunc` is not called for either. The caller
(`pmix_monitor_processing` in `pmix_monitor.c`) keeps the directives until
the answer comes. It has already determined that the request involves the
local node, so a component may assume "this is for us."

The `monitor` argument's **key** names *what kind* of statistics are
wanted; its **value** (a `PMIX_DATA_ARRAY` of `pmix_info_t`) names the
specific fields. The recognized monitor keys are:

| Monitor key | Meaning |
|-------------|---------|
| `PMIX_MONITOR_PROC_RESOURCE_USAGE` | per-process stats |
| `PMIX_MONITOR_NODE_RESOURCE_USAGE` | node load/memory (may nest net + disk) |
| `PMIX_MONITOR_DISK_RESOURCE_USAGE` | disk counters |
| `PMIX_MONITOR_NET_RESOURCE_USAGE`  | network counters |
| `PMIX_MONITOR_CANCEL` | stop a previously-started periodic monitor |

The `directives` array qualifies the request. The keys `pstat` components
act on directly:

| Directive | Effect |
|-----------|--------|
| `PMIX_MONITOR_ID` | caller-supplied string handle for this monitor, needed later to cancel it |
| `PMIX_MONITOR_RESOURCE_RATE` | sample **periodically** every N seconds (uint32) rather than once |
| `PMIX_MONITOR_TARGET_PROCS` | array of `pmix_proc_t` restricting which processes to sample |
| `PMIX_MONITOR_TARGET_PIDS` | array of `pmix_node_pid_t` (node+pid) restricting the sample |
| `PMIX_MONITOR_PROXY` / `PMIX_USERID` | a request the host relays from another node, and the user it is for |

(Other monitor directives — `PMIX_MONITOR_LOCAL_ONLY`,
`PMIX_MONITOR_TARGET_NODES`, `PMIX_SEND_HEARTBEAT`, heartbeat handling —
are interpreted *above* the framework in `pmix_monitor.c`.
`PMIX_MONITOR_PROXY` is read there too, to route the request, and again
here, to decide whom it is for.)

## How a monitoring request flows

1. **Public API.** A process calls `PMIx_Process_monitor` (blocking) or
   `PMIx_Process_monitor_nb` (in
   [`src/common/pmix_monitor.c`](../../common/pmix_monitor.c)). A client
   or tool packs the request and sends it to its server
   (`PMIX_MONITOR_CMD`); a server handles it locally. Either way it lands
   in `pmix_monitor_processing()` on the server's progress thread (the
   server-side unpack is `pmix_server_monitor()` in
   `src/server/pmix_server_control.c`).

2. **Scope resolution.** `pmix_monitor_processing()` inspects the target
   directives to decide whether the request involves **local** processes,
   **remote** nodes, or both. Remote participation is handed to the host
   RM via `pmix_host_server.monitor`; there is nothing `pstat` can do off
   the local node. A cancel names no targets, so it always goes to both:
   only the host knows which nodes the monitor reached.

3. **Local sampling.** For any local participation, the monitor code calls
   `pmix_pstat.query(...)` — i.e. the selected component's `query`. This
   is the boundary into the framework.

4. **Result delivery.** The first sample comes back through the callback,
   and the monitor code returns it to the caller, after the host has added
   what other nodes found if they have a part in the request. For a
   periodic monitor the base keeps an *op* alive that samples again on a
   timer and pushes each update out as a PMIx **event**
   (`PMIx_Notify_event`) targeted at the requestor.

That last point is the framework's most important structural idea, so it
gets its own section.

## One-shot vs. periodic monitoring: the `pmix_pstat_op_t` object

A single request can be either a **one-shot** query (return the numbers
now) or a **periodic** monitor (`PMIX_MONITOR_RESOURCE_RATE` given: keep
sampling every N seconds and deliver each sample as an event until
cancelled). Both paths are driven by the same per-request state object,
`pmix_pstat_op_t`, defined in [`base/base.h`](base/base.h):

| Field | Purpose |
|-------|---------|
| `super` | `pmix_list_item_t` — lets a periodic op live on `pmix_pstat_base.ops` |
| `requestor` | the `pmix_proc_t` to target event notifications at |
| `id` | the caller's `PMIX_MONITOR_ID` string — the cancel handle |
| `ev` / `tv` | libevent timer + interval for periodic re-sampling |
| `active` | true once the periodic timer is armed |
| `rate` | seconds between samples (0 ⇒ one-shot) |
| `eventcode` | the status code to raise on each periodic update |
| `targets` | `pmix_pstat_target_t` list of the processes to sample (see below) |
| `disks` / `nets` | argv of specific disk / network IDs to report (NULL ⇒ all) |
| `pstats` / `dkstats` / `netstats` / `ndstats` | which individual fields to collect |
| `uid` | the requester's user: on whose thread it is sampled |
| `collect` / `readers` | the base's collector, and the component's readers that it calls |
| `hostname` / `nodeid` | copies, for the collector |
| `procs` / `node` | whether targets come from the directives, and whether the answer is a node's |
| `sampling` / `ended` | a sample is outstanding; it was cancelled or its requester left |

The op's constructor/destructor live in `pstat_base_frame.c`
(`PMIX_CLASS_INSTANCE(pmix_pstat_op_t, ...)`); the destructor deletes an
armed timer and frees the id/disks/nets/targets, so releasing an op is
the clean way to tear a monitor down.

### Which processes a monitor samples

A process is known by its **pid**, and read from the kernel. Nothing a
process said about itself - in particular the pid a client puts in its
connect-ack - is used to find it. `pmix_pstat_base_targets()` builds the
op's target list from the directives, and is the only place that decides
who may see what:

| Request | Processes | Who may ask |
|---------|-----------|-------------|
| `PMIX_MONITOR_TARGET_PROCS` | each named PMIx process of this node, at the pid its host recorded with `PMIx_Store_internal(PMIX_PROC_PID)`; a wildcard rank is every local rank; a process with no recorded pid is skipped | the job access rule, per named job; naming one the requester may not access refuses the request |
| `PMIX_MONITOR_TARGET_PIDS` | each pid on this node | the requester must own it (as the kernel reports it); one it does not own is left out, answered exactly as a pid with no process is; a pid of `-1` is every process with the requester's uid, looked up afresh at each sample |
| neither | every PMIx process of this node with a recorded pid | only jobs the requester may access; others are left out |

The requester is resolved by `pmix_server_access_requester()`: one of our
clients or tools; or the user a relayed request names in `PMIX_USERID`;
or, for a request from neither, the host itself, which is not restricted.
A request marked `PMIX_MONITOR_PROXY` that names no `PMIX_USERID` is
refused - it would otherwise pass as the host's own.

Each target also carries the **owner** its process must have when it is
read: the uid the host registered the process as
(`PMIx_server_register_client`) for a named process, the requester for a
pid. A
recorded pid outlives its process and is reused, so the components check
it on every sample - `plinux` opens `/proc/<pid>` as a directory, checks
its owner, and reads the rest relative to that descriptor; `pmacos`
checks `pbi_uid` and compares the start time again after sampling;
`pfreebsd` reads the owner and the statistics in the one `kinfo_proc`
record, so the two cannot belong to different processes. A
process that is gone, or no longer the owner's, is `PMIX_ERR_NOT_FOUND`
and skipped. The loop over targets is the base's
`pmix_pstat_base_sample_targets()`; a component supplies only the
per-process sampler.

Targets hold no server objects, so a client disconnecting cannot leave
an op pointing at freed memory. What does end with a client is the
periodic monitors it asked for: the connection teardown calls
`pmix_pstat_base_peer_lost()`, which releases them once no other live
connection under the requester's name remains. A request looked at only
after that is refused with `PMIX_ERR_LOST_CONNECTION` (`requester_left()`),
since nothing would end its monitor.

### `query` — request dispatch

`pmix_pstat_base_query()` is the body of every component's `query`. Its
shape:

1. **Cancel fast-path.** If the monitor key is `PMIX_MONITOR_CANCEL`,
   find the op by its `PMIX_MONITOR_ID` string in `pmix_pstat_base.ops`,
   remove and release it, and return (unknown id ⇒ success). A `NULL`
   string ends every op the requestor started.
2. **Build an op.** `PMIX_NEW(pmix_pstat_op_t)`, copy in the `requestor`
   and `eventcode`, and scan `directives` for `PMIX_MONITOR_ID` and
   `PMIX_MONITOR_RESOURCE_RATE`.
3. **Branch on the monitor key** — one arm each for
   `PMIX_MONITOR_PROC_RESOURCE_USAGE`, `..._NODE_...`, `..._DISK_...`,
   `..._NET_...`. Each arm:
   - parses its requested fields out of `monitor->value` (a data array)
     with the corresponding base helper;
   - for processes, builds the **targets** with
     `pmix_pstat_base_targets()` (see "Which processes a monitor
     samples"). `plinux`'s reader opens
     `/proc/<pid>` as a directory, refuses it unless its owner is the
     target's, and reads `stat`, `status` and `smaps` relative to that
     descriptor, so a process that exits and a pid that is reused both
     fail the read rather than reaching another process;
   - hands the op to `pmix_pstat_base_start()`, which has `collect()` run on
     the requester's thread.

The **node** arm is the interesting one: `PMIX_MONITOR_NODE_RESOURCE_USAGE`
parses node, net, *and* disk specs from the same array, so a single node
request can nest network and disk sub-arrays inside the returned
`PMIX_NODE_RESOURCE_USAGE` data array. The base seeds such an answer with the
hostname and nodeID (`op->node`), and returns success with no results if
nothing was added to them.

An empty sample is not an error. An empty first sample still arms a monitor
given a rate: the request answers with no results, and each later tick
reports whatever it finds.

**Everything `query` reads out of `monitor` and `directives` is
type-checked first.** For a client request both arrays came off the wire and
nothing between `pmix_server_monitor()`'s unpack and here inspects them.
`PMIx_Check_key` compares only the key, so the *type* has to be checked
before the union is read: `monitor_fields()` is the one place that
unwraps `monitor->value` into the field array (`PMIX_UNDEF` means "every
field in this category", `PMIX_DATA_ARRAY` is the real list, anything
else is `PMIX_ERR_BAD_PARAM`), and `PMIX_MONITOR_ID` is checked for both
type and a `NULL` string before it is `strdup`ed. "Check a value's declared
type before reading it", below, is the same rule applied one level down.

### `collect` — the collection engine

`collect()` runs on the thread of the requester's user, for the first sample
and for each later one alike. See the framework guide for what it may touch;
the Linux specifics:

- It uses a zeroed spec struct + `memcmp` to decide whether each category
  was requested before doing any file I/O.
- A reader that returns `PMIX_ERR_NOT_FOUND` is reporting an absence, not
  a failure — no `/proc/diskstats` on this kernel, no `/proc/net/dev`
  inside this container, a client that exited between being selected and
  being sampled. `collect()` skips that category (or, for a process, that
  peer) and keeps the rest of the sample. Only a genuine error abandons
  it.
- The node path collects node stats into a sub-list and, when net/disk
  were *also* requested as part of a node request, folds them into that
  same sub-list (tracked by `nettaken` / `dktaken` so the standalone
  net/disk blocks below don't double-collect).
- Each reader converts its own sub-list with `PMIx_Info_list_convert()`
  and then `PMIx_Info_list_add()`s the result as a `PMIX_DATA_ARRAY`.
  That add **copies**, so every one of them destructs its array
  afterwards; skipping it leaks a full sample per proc/disk/interface on
  every tick.
- `smaps` is read only for `PMIX_PROC_PSS`: the kernel walks the process's
  page tables to produce it. Only the lines whose key is exactly `Pss` count;
  `Pss_Anon`, `Pss_Dirty` and the like are parts of the same number.

### Where a sample is taken

Reading statistics can be slow: a user may have many processes, and the
kernel takes long to produce the memory map of a large one. So the progress
thread never does it. A component's `query` is one call of
`pmix_pstat_base_query()`, with the four functions that read this platform's
statistics (`pmix_pstat_base_readers_t`): for a process, the node, the
networks and the disks. The base does the rest: it parses the request into an
op, or cancels an earlier one, and `pmix_pstat_base_start()` has it sampled
([`base/pstat_base_fns.c`](base/pstat_base_fns.c)):

1. The sample (`pmix_pstat_sample_t`) goes on the list of the requester's
   user (`pmix_pstat_user_t`). Each user has one sample under way at a time;
   what waits is limited to `PMIX_COUNT_LIMIT` requests.
2. When its turn comes, the progress thread looks up the processes the
   request covers. It is done then, not when the request arrives, so that
   what waits takes little memory.
3. `take_sample()` runs `collect` on the user's thread
   (`PMIX_USER_WORKER_SAMPLES`, see
   [`src/common/pmix_user_worker.h`](../../common/pmix_user_worker.h)).
   This is not the thread that does the user's file work.
4. Back on the progress thread, `deliver()` answers the request and arms the
   timer if there is a rate, or raises the event of a periodic monitor.

A timer that fires while its op's last sample is outstanding does nothing.

**`collect`, and so a reader, may use the op's description of the request
and nothing else of
the library's** - no `pmix_globals`, no peers or namespaces, not the op's
timer. The progress thread does not change those members once the first
sample has been asked for. Several users' samples can run at once, so a
reader keeps no static state.

**An op ends through `pmix_pstat_base_end()`**, which stops the timer and
drops the list's reference. A sample under way has a reference of its own,
is let finish, and is not reported.

**Every request is answered once, however it ends.** When its requester
leaves, one still waiting for its turn is answered with
`PMIX_ERR_LOST_CONNECTION` and dropped (`pmix_pstat_base_peer_lost()`), and
one whose sample is under way when that is over. At finalize, all that are
left are answered with `PMIX_ERR_NOT_AVAILABLE` (`pmix_pstat_base_stop()`),
including one whose thread was given up on: `user->running` is the sample
that thread has, with a reference of its own.

**A thread may still be in `collect` when the library is finalized**:
`pmix_user_worker_finalize()` waits only so long. The component is code that
thread is running, so `pmix_pstat_base_close()` then has the component
repository keep it loaded, and the classes of the objects in use are not
torn down (`pmix_user_worker_left()`).

`collect` appends to the list it is given and never releases it, whatever it
returns. `PMIx_Info_list_add()` with `PMIX_DATA_ARRAY` **deep-copies** the
array into the list (it goes through `PMIx_Info_load` →
`pmix_bfrops_base_copy_darray`), so the `pmix_data_array_t` a reader just
built with `PMIx_Info_list_convert()` is still the reader's to
`PMIX_DATA_ARRAY_DESTRUCT`. Forgetting that leaks a whole sample on every
tick of a periodic monitor.

One sample reports at most `pmix_pstat_base.max_procs` processes
(`PMIX_COUNT_LIMIT`). `pmix_pstat_base_sample_targets()` stops there and
returns `PMIX_ERR_PARTIAL_SUCCESS`, which `collect` passes on after adding
what else was asked for, and which the requester gets with the results.

### "Not found" is not a failure

The category readers return `PMIX_ERR_NOT_FOUND` when the thing they
read is simply absent — no `/proc/diskstats`, no `/proc/net/dev`, a
process that exited between being selected and being sampled. That is
ordinary on a live node, and `collect()` treats it as "no data in this
category" rather than aborting the whole sample. Reserve real error
codes for real failures.

### The timer

`PMIX_PSTAT_OP_START` arms an **`EV_PERSIST`** timer on
`pmix_globals.evbase`, which libevent re-arms before it enters the callback.
A callback must never re-arm its own op's timer: ending an op from another
thread waits for a callback under way, but a re-arm at the end of that
callback would come after the event had been removed.
`test/unit/pstat_frame`'s `op_timer_lifetime` covers it. A persistent timer
also keeps the interval that was asked for, whatever a sample takes.

`pmix_event_del()` is `pmix_event_del_checked()`, which deletes nothing while
`pmix_globals.evbase` is `NULL`; a unit test that stops at
`pmix_init_util()` has to stand up a progress thread.

### Cancellation

A `PMIX_MONITOR_CANCEL` request carries the `PMIX_MONITOR_ID` string in
its value. `query` walks `pmix_pstat_base.ops`, matches the id, and ends
the op with `pmix_pstat_base_end()`.
Cancelling an unknown id is deliberately **not** an error. A `NULL` string
ends every op the requestor started, as it does for the `psensor` monitors.
Only the requestor's own ops are ever ended.

Two things about the id are worth knowing before you compare against it.
The cancel value arrives off the wire, so its declared type has to be
checked and its string can be `NULL`. And an op's own `id` can be `NULL`
too: `PMIX_MONITOR_RESOURCE_RATE` is accepted without a
`PMIX_MONITOR_ID`, so a periodic op with no id can sit on the list. Such
an op has no cancel handle — it runs until its requester cancels everything or
leaves — and a cancel by id must skip it rather than handing `strcmp` a
`NULL`.

## The shared stat-spec structs and parse helpers (`base/`)

To keep components from re-parsing the request, the base defines four
small all-`bool` "which fields do you want" structs and one
argv-collector per category, plus a helper that fills each from the
caller's `pmix_info_t` array. These are the reusable heart of the
framework.

### The four spec structs (`base.h`)

- **`pmix_procstats_t`** — per-process flags: `cmdline`, `pctcpu`,
  `state`, `time`, `pri`, `nthreads`, `cpu`, `vsize`, `pkvsize`, `rss`,
  `pss`.
- **`pmix_dkstats_t`** — disk flags: read/write completed/merged/sectors/
  millisec, plus `ioprog`, `ioms`, `ioweight`.
- **`pmix_netstats_t`** — network flags: received/sent bytes/packets/errors.
- **`pmix_ndstats_t`** — node flags: load averages (`la`, `la5`, `la15`)
  and memory/swap totals.

Each has `PMIX_*_INIT(a)` (zero it — collect nothing) and `PMIX_*_ALL(a)`
(set all — collect everything) convenience macros built on `memset`.
Because these are plain `bool` structs, a component tests "did the caller
ask for *anything* in this category?" cheaply with a single `memcmp`
against a zeroed instance — that idiom appears throughout `collect()`.

**Keep these structs all-`bool`, and keep them flat.** Three separate
things depend on it and none of them will complain if you break it:
`PMIX_*_ALL` is a `memset` to `1`, which only produces a valid `true` in
every member if every member is a one-byte `bool`; the `memcmp`-against-
zero idiom only gives the right answer if the struct has no padding for
the memcmp to trip over; and neither would fail loudly — you would just
get fields silently collected, or silently not. Adding an `int` or a
pointer member breaks all three at once. If a category ever needs a
non-boolean qualifier, put it beside the spec struct rather than in it.

### The four parse helpers (`pstat_base_fns.c`)

These translate the caller's requested-fields info array into the spec
structs. **Key convention:** if the incoming `info` pointer is `NULL`
they select *everything* (`PMIX_*_ALL`); otherwise they start from
"nothing" and flip on exactly the fields whose attribute keys appear.

| Helper | Fills | Also collects |
|--------|-------|---------------|
| `pmix_pstat_parse_procstats` | `pmix_procstats_t` | — |
| `pmix_pstat_parse_dkstats` | `pmix_dkstats_t` | `PMIX_DISK_ID` values into a `disks` argv |
| `pmix_pstat_parse_netstats` | `pmix_netstats_t` | `PMIX_NETWORK_ID` values into a `nets` argv |
| `pmix_pstat_parse_ndstats` | `pmix_ndstats_t` | — |

The disk/net helpers do double duty: an ID key (`PMIX_DISK_ID` /
`PMIX_NETWORK_ID`) names a *specific device to report*, while every other
key turns on a *field to report for the chosen devices*. An empty
`disks`/`nets` argv (`NULL`) means "all devices." The ID list is a **set**
— it is built with `PMIx_Argv_append_unique_nosize`, so a caller that
names the same device twice gets it reported once, the same way
`pmix_pstat_base_targets()` dedups the op's process targets by pid.

Note the asymmetry between the two "nothing was specified" cases, which
is deliberate but easy to get backwards: a **NULL** `info` pointer means
*collect everything*, while a **non-NULL but zero-length** array means
*collect nothing* (the loop simply never flips a flag on). A component
that hands these helpers `darray->array` / `darray->size` therefore turns
an empty data array into an empty result, not a full one.

Field-key matching uses `PMIx_Check_key`. Despite the name, that is not
an alias-aware lookup — it is a `strncmp` bounded at `PMIX_MAX_KEYLEN`
that returns false if either side is `NULL`. So a field is recognized
only under its canonical `PMIX_*` string; there is no registered-alias
resolution anywhere on this path.

**Check a value's declared type before reading it.** For a request that
came from a client the info array is the data array unpacked off the
wire, and nothing between the unpack and these helpers validates it.
`PMIx_Check_key` only compares the key — it says nothing about
`value.type`. Any helper that *reads* a value (as the disk/net helpers do
for the ID keys) must check the declared type first, and read
`value.data.string` only from a value typed as a string. The ID collection in
`pstat_base_fns.c` does this check; a component that reads a value out of
this array directly must do the same.

### The op macros (`base.h`)

- **`PMIX_PSTAT_OP_START(p, s, cb)`** — arm the periodic timer: bind
  `cb` (the base's `tick`) to `p->ev` on the framework event base, set
  the interval to `s` seconds, mark the op active, and add the timer. Note
  the `PMIX_POST_OBJECT(p)` memory barrier before the op is handed to the
  event engine.

## Base infrastructure in detail

### Globals and lifecycle (`pstat_base_frame.c`)

- **`pmix_pstat_base`** (`pmix_pstat_base_t`): holds the event base the
  timers are on (`evbase`, the library's own), the `ops` list of live
  periodic monitors, and the `users` with samples outstanding.
- **`pmix_pstat`** — the active module. Initialized to the three
  `unsupported` stubs; `pmix_pstat_base_select()` overwrites it with the
  winning component's module (or leaves the stubs in place if none runs).
- **`pmix_pstat_base_component`** — back-pointer to the selected component.

**Open (`pmix_pstat_base_open`)** constructs the lists and opens all
components. If opening the components fails, `open` undoes that itself: when
a framework's open fails the base never sets the OPEN flag, and so never
calls the framework's close function.

**Close (`pmix_pstat_base_close`)** runs after the progress thread has
stopped and `pmix_user_worker_finalize()` has been called.
`pmix_pstat_base_stop()` ends every op and answers the requests still waiting
with `PMIX_ERR_NOT_AVAILABLE`.

Close also puts the `unsupported` stubs back into `pmix_pstat` and clears
`pmix_pstat_base_component`. The module it was holding belongs to a
component `components_close` is about to release, which under
`--enable-mca-dso` means an unloaded plugin; `select` only overwrites
`pmix_pstat` when it *finds* a component, so a second init cycle that
found none would otherwise still be pointing into that plugin.

**Register (`pmix_pstat_register`)** registers
`pstat_base_max_monitors_per_peer`, and `pstat_base_use_separate_thread`,
which is accepted and has no effect: it used to put the timers, and with them
the samples, on a thread of the framework's.

The framework itself is declared with
`PMIX_MCA_BASE_FRAMEWORK_DECLARE(pmix, pstat, "process statistics", ...)`.
It is opened and selected during **server** startup in
`src/server/pmix_server.c` (search for `pmix_pstat_base_framework`), *after*
`pgpu` and before the listener starts.

### Selection (`pstat_base_select.c`)

`pmix_pstat_base_select()` is a textbook single-select: call
`pmix_mca_base_select("pstat", ...)` to pick the highest-priority runnable
component, call its `init`, and — only if that succeeds — cache it in
`pmix_pstat`/`pmix_pstat_base_component`. The order matters: installing
the module first would leave a module whose `init` failed sitting there
as the active one, and the framework would keep dispatching queries to it
rather than falling back. Nothing is lost by initializing first, since no
component's `init` reads these globals.

Two failure modes, and they are **not** treated alike:

- **No component is runnable** — benign. `select` returns `PMIX_SUCCESS`
  with the `unsupported` stubs still in place, so `pmix_pstat.query`
  returns `PMIX_ERR_NOT_SUPPORTED` and the monitor API reports the
  capability as absent.
- **A component was found but its `init` failed** — `select` returns that
  error, and `pmix_server.c` propagates it, so **`PMIx_server_init`
  fails and the server does not come up**. That is a heavier consequence
  than the framework's own "degrade to unsupported" design suggests, and
  it is worth deciding deliberately rather than inheriting it: the
  alternative is to log and fall back to the stubs, as the no-component
  case does. All four current components' `init` is an unconditional
  `return PMIX_SUCCESS`, so nothing reaches it today.

## Threading

`query`, and everything in the base but `take_sample()`, runs on the progress
thread. `query` is reached only through the thread-shift already performed by
the monitor API (`PMIX_THREADSHIFT(cb, pmix_monitor_processing)`), so do
**not** call `pmix_pstat.query` from another thread. `collect`, and the component's
readers it calls, run on the thread of the requester's user - see
"Where a sample is taken".

The modules build their result arrays with the public `PMIx_Info_list_*`
helpers, which touch nothing but the list they are given.

## Building

The framework core (`base/`) is always built into `libpmix`. Each
component builds as a standard MCA component (DSO
`pmix_mca_pstat_<name>.la` or static `libpmix_mca_pstat_<name>.la`). Every
real component ships a `configure.m4`: `plinux` enables **only** on Linux
with a readable `/proc/cpuinfo` and a defined `HZ` (from `<sys/param.h>`),
`pmacos` enables **only** on Apple/Darwin (`oac_found_apple`), where
it also pulls in the IOKit and CoreFoundation frameworks for its per-disk
statistics, and `pfreebsd` enables **only** on FreeBSD 12 and later
(`oac_found_freebsd`, and a compile check for the records it reads). On a
host matching none of them, only `test` remains and the
framework falls back to it (or to `unsupported`). Adding a component means
creating `src/mca/pstat/<name>/` with the usual `Makefile.am`, a component
struct, and a module; the framework picks it up through the generated
`base/static-components.h` — no core code changes are needed.

Remember the top-level golden rules that bite here:

- Editing a `Makefile.am` only needs a plain `make`; adding/removing a
  *component directory* or touching `configure.m4` changes the build
  wiring resolved by `configure`, so re-run
  `./autogen.pl && ./configure ... && make`.
- The framework is only meaningfully exercised inside a server. To test a
  real change, drive it through `PMIx_Process_monitor` (see the `test`
  component's `AGENTS.md` for how the canned component makes this possible
  without `/proc`).

## When adding or modifying a component

- Open the component struct with `PMIX_MCA_BASE_VERSION(pstat)` and set
  `pmix_mca_component_name` to your component's directory name.
- Provide a `pmix_mca_query_component` that hands back your
  `pmix_pstat_base_module_t` and a priority. Return no module / a failure
  when the component cannot run in this environment.
- Write the four readers, and a `query` that passes them to
  `pmix_pstat_base_query()`. The per-process reader checks each target's
  owner. Request handling - keys, directives, the cancel - belongs in the
  base, not in a component.
- Return each result value under the correct published attribute
  (`PMIX_PROC_RESOURCE_USAGE`, `PMIX_NODE_RESOURCE_USAGE`,
  `PMIX_DISK_RESOURCE_USAGE`, `PMIX_NETWORK_RESOURCE_USAGE`, each a
  `PMIX_DATA_ARRAY` of the per-item info), so callers can parse them
  uniformly regardless of which component produced them.
- Document any new statistic attribute keys in
  [`include/pmix_common.h.in`](../../../include/pmix_common.h.in) and the
  user docs, per the attribute rules in the top-level guide, and teach the
  matching base parse helper to recognize them.
