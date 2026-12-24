<!--
  Copyright (c) 2026      Nanook Consulting  All rights reserved.

  $COPYRIGHT$

  Additional copyrights may follow

  $HEADER$
-->

# AGENTS.md: The GDS `shmem3` Component

`shmem3` is the **shared-memory** `gds` datastore. Instead of keeping job
data in per-process hash tables like [`hash`](../hash/AGENTS.md), the local
PMIx server builds the job's data structures *inside an mmap'd segment* and
lets every local client map that same segment at the same virtual address —
so N local clients share one physical copy of the job data and pay no
per-client unpack/store cost. Clients treat what they map as
**read-only**, and the data region is write-protected once attached; see
"Clients are read-only" under the Gotchas below. Read the framework
[`AGENTS.md`](../AGENTS.md) first; this file covers only what is specific to
`shmem3`.

## The number in the name is load-bearing — do not remove it

**The version suffix is the cross-version compatibility mechanism for this
component, and renaming it is a required step whenever the shared layout
changes.** This is not cosmetic, and it is the single most important thing
to understand before editing anything here.

A client selects its `gds` module **by name**. The server picks the module
and hands the name to each client it forks, in `PMIX_GDS_MODULE`. So a
client from an older release, seeing a name it recognizes, will select this
component and map the segment — whatever the segment now contains.

That matters because this component does not exchange a *wire format*; it
shares **memory layout**. The server builds `pmix_list_t`,
`pmix_hash_table_t` and the rest *inside* the segment, and a client reads
those structures in place. Every one of them derives from `pmix_object_t`.
So a change to the size or layout of `pmix_object_t`, or of anything
derived from it, silently repoints every field an older peer reads. The
observed failure is a segfault in the client, a long way from the change
that caused it.

This is why the component cannot be versioned the way `bfrops` is.
`bfrops` keeps `v21`/`v3`/`v4`/`v41` alive side by side because each
packs different *bytes* from the same in-memory types — several can be
linked in at once and chosen per peer. Supporting two generations of this
component simultaneously would instead require two live definitions of
`pmix_object_t`, hence of every class derived from it, cascading into
`bfrops` pack/unpack and the `gds` store/fetch paths. That is a parallel
type system, not a second component.

So the discipline is: **each generation replaces its predecessor.** When
the shared layout changes, bump the number. Older peers do not recognize
the new name, so `hash_assign_module()` — which never disqualifies itself,
returning `PMIX_SUCCESS` at priority 10 whatever was requested — wins for
them, and they fall back to `hash`. That fallback is the whole point, and
it is why the rename must land in the *same* change as the layout it
protects, never after it.

### ...and the name alone is not enough — the segment is stamped

Renaming guards *released* peers, which is all it can do: it works because
an old client does not recognize the new name. It cannot guard two builds
that both call themselves `shmem3` and still lay these structures out
differently. That is not hypothetical — the most common case needs no code
change at all:

**`--enable-debug` changes `pmix_object_t`.** It adds `obj_magic_id` at the
*front* and two fields at the back, so a debug build and a default build of
the very same commit disagree:

| | `--enable-debug` | default |
|---|---|---|
| `sizeof(pmix_object_t)` | 40 | 16 |
| `sizeof(pmix_list_t)` | 120 | 56 |
| `offsetof(pmix_list_t, pmix_list_length)` | 112 | 48 |

A debug server sharing a segment with a default-build client corrupts it
exactly as an old peer would. So does any struct here gaining a field
mid-series without a rename.

Every segment therefore carries `PMIX_GDS_SHMEM3_LAYOUT_ID` in its header,
and `pmix_shmem_segment_attach()` refuses a segment whose stamp differs,
returning `PMIX_ERR_NOT_SUPPORTED`. `shmem3_attach()` turns that into
`PMIX_ERR_TAKE_NEXT_OPTION` — the same fallback the fixed-address failure
already used — so the client quietly uses `hash` instead.

Two properties of that ID matter:

- **It is computed, not maintained.** It folds the `sizeof()` of every type
  that goes in the segment, with distinct prime multipliers so a growth in
  one cannot cancel a shrink in another. A hand-maintained version number is
  one somebody has to remember to bump, and the history of this component is
  that it does not get bumped — that is how the layout change got as far as
  CI. **Extend the list when a new type starts living in the segment**;
  types reached only through a pointer count too.
- **The header holding it must never move.** `pmix_shmem_header_t` is
  fixed-width and free of any class-derived type or `PMIX_ENABLE_DEBUG`
  conditional, on purpose: a stamp that can itself shift cannot detect a
  shift. Keep it that way.

The stamp and the rename cover different halves of the problem and neither
replaces the other: the rename reaches peers built before the stamp existed;
the stamp catches everything that calls itself `shmem3`.

The component has been renamed twice for exactly this reason:

- `shmem` → `shmem2` (Feb 2024), to stop v5.0.0/v5.0.1 attaching a revised
  segment.
- `shmem2` → `shmem3`, when `pmix_object_t` lost its embedded
  `pthread_mutex_t` and shrank from 168 bytes to 104 — which moved
  `pmix_list_length` from offset 368 to 240 and segfaulted every v4.2/v5.0
  peer that mapped the segment.

Note that neither rename kept a compatibility alias, and neither should:
an alias is a name an old client recognizes, which is precisely the thing
that must not happen.

## Files

| File | Contents |
|------|----------|
| `gds_shmem3.h` | Component struct, the job/session/app/nodeinfo trackers, the shared `sm*_data_t` structs that live *in* shared memory, status flags, and segment IDs. |
| `gds_shmem3_component.c` | Component struct + `component_query` (priority **20**) + the two MCA parameter registrations. |
| `gds_shmem3.c` | The module: the TMA shared-memory allocator, segment create/attach, `assign_module`, `register_job_info`/`store_job_info`, modex, and the seg-blob pack/unpack. |
| `gds_shmem3_store.c` | Writing job/modex data into a segment via the TMA (`pmix_gds_shmem3_store_local_job_data_in_shmem3`, `store_qualified`). |
| `gds_shmem3_fetch.c` | Read-side retrieval from the shared structures (`pmix_gds_shmem3_fetch`). |
| `gds_shmem3_utils.c` | Tracker lookup, per-segment handle/status helpers (`get_job_tracker`, `get_job_shmem3_by_id`, `set_status`/`has_status`, verbose dumpers). |

## When it is selected

Two gates must both pass:

1. **Build gate (`configure.m4`).** `shmem3` builds **only** on a 64-bit,
   non-Apple host with `memfd_create()` and the file seals
   (`PMIX_HAVE_MEMFD`, from `config/pmix.m4`) — it depends on a large
   virtual address space, the `/proc/self/maps`-based virtual-memory-hole
   finder (`pmix_vmem_find_hole`), and sealed memfds for its segments.
   On macOS, or a 32-bit target, the component is not compiled at all.
2. **Runtime gate (`component_query`, then `init`).** Even where built,
   it disqualifies itself (`*priority = 0`, returns an error) if
   `/proc/self/maps` is not accessible. Its `init` makes, maps and seals
   a one-page segment (`pmix_shmem_probe()`) and fails where it cannot -
   a kernel without the seals, a sandbox that blocks memfd or `/proc`.
   A module whose `init` fails is never made active, so it is neither
   used nor offered to a client, and job data goes to `hash`. There is
   deliberately no unsealed way to make a segment. Otherwise it bids
   priority **20**.

Because 20 > `hash`'s 10, `shmem3` is assigned to a peer in preference to
`hash` wherever it is available and the caller did not request a specific
module. `assign_module` bids 20 by default, **100** if the caller named
`PMIX_GDS_MODULE="shmem3"`, and disqualifies itself (**0**) if the caller
named some *other* module.

## The module

`shmem3` fills in most of `pmix_gds_base_module_t` but deliberately leaves
several slots **`NULL`**: `store`, `assemb_kvs_req`, `accept_kvs_resp`
(and, implicitly, `fetch_arrays`). This is intentional — the framework
macros (`PMIX_GDS_STORE_KV`, `PMIX_GDS_ASSEMB_KVS_REQ`,
`PMIX_GDS_ACCEPT_KVS_RESP`) detect the `NULL` slot on a non-`"hash"` module
and route those operations to the local server's own module. `shmem3` only
needs to own the *bulk job/modex data* path; individual `put`/`get` traffic
falls back. `cache_job_info` also returns `PMIX_ERR_NOT_SUPPORTED`: unlike
`hash`, `shmem3` does not pre-cache — it fetches the fully-assembled
job data lazily inside `register_job_info` when the first client connects.
Unlike `hash`, it is `is_tsafe = true`, which is why the next section
exists.

## `is_tsafe` is real: a fetch runs on the application's thread

`pmix_shmem3_module.is_tsafe` is `true`, and that is not decorative.
`try_local_fetch()` in [`src/client/pmix_client_get.c`](../../../client/pmix_client_get.c)
tests it on every keyed `PMIx_Get` — so on a client,
`pmix_gds_shmem3_fetch()` normally runs on whatever thread called
`PMIx_Get`, while the progress thread carries on underneath it.

To take that path away and send every `PMIx_Get` through the progress
thread, set `PMIX_GET_ON_PROGRESS_THREAD` in the environment (any value;
only its presence is read). It is read once in `pmix_rte_init()`, and it
is an environment variable rather than an MCA parameter on purpose: a
user has no reason to ask for a slower answer, so it is not offered in
`pmix_info`. Reach for it when a datastore is suspected of answering
differently depending on which thread asked, or to exercise the ordinary
path on a build where this module would short circuit past it.

**There is no lock on that path, and that is the design.** A lock here is
paid by every `PMIx_Get`, and a library pulling thousands of values
during its init pays it thousands of times — which is precisely what this
component exists to avoid. What makes it safe is that everything a read
walks is one of three things:

| what a read walks | why it needs nothing |
|---|---|
| the contents of a segment | written once, before any client can see it, and never again |
| the segment itself | not unmapped while a read that could reach it is in progress |
| the job directory, the modex and local generations | published whole: a node or array is complete before it is published and never rewritten |
| the tombstones | an index of prepend-only bucket chains: a record is complete before it is published onto a bucket head; the index is replaced whole and the old one retired |

Entering a chain is a single acquire-load paired with the release-store
that published its head; the `->prior` pointers are immutable, so the
rest of the walk is ordinary pointer chasing.

**Things are taken away, and the reads are not told.** A job is
deregistered, and a whole modex or local generation replaces the chain
behind it (see "Bounding the chains" below). The progress thread does
both by making the thing unreachable first - the job leaves the job
directory, the chain's head is exchanged for the new generation - and
handing it to the component's `retired` list instead of releasing it.
`pmix_gds_shmem3_reclaim()` gives it back once no read that could have
reached it is still running. That is an epoch scheme, in
`gds_shmem3_utils.c`:

- a read is `pmix_gds_shmem3_read_begin()` ... `read_end()`: it counts
  itself into the counter for the current epoch's parity and re-reads
  the epoch, backing out and retrying if it moved. That is an increment
  and a decrement, and a read never waits;
- a retired thing is stamped with the epoch at which it became
  unreachable, E, and the progress thread moves the epoch on only past a
  parity with no read counted in it. A thing stamped E is released once
  the epoch reaches E + 2.

Only the progress thread waits, and only in `reclaim_wait()` at
finalize. **Every read of shared state has to be inside a
`read_begin`/`read_end` pair**, and has to find its job through
`pmix_gds_shmem3_find_job_reading()`, which searches the immutable
`jobdir` array rather than the `jobs` list. A read outside a pair can
have its segments unmapped under it.

**A `joblock` mutex used to stand here** (2026-08 to 2026-12). Every
read took it to find the job on `jobs` and retain it, so that
`del_nspace()` could not release the job mid-read. It was the one lock
on the `PMIx_Get` path, and the epoch scheme replaced it when chains
started losing nodes. **A `job->datalock` stood here before that.** It
was needed because none of the three rows above were true: a retired
generation could be unmapped under a reader, the current generation was
moved between two fields in several stores, and the tombstone list was
an ordinary `pmix_list_t` being appended to. Each of those was fixed in
turn rather than locked around. If you add state that a read consults,
make it immutable and publish it whole, and retire what it replaces - do
not reach for a mutex.

## The shared-segment model

The core mechanism is a **bump allocator over shared memory**, the
`pmix_tma_t` ("temporary memory allocator") wired up in `gds_shmem3.c`:

- A job uses four kinds of segment, identified by
  `pmix_gds_shmem3_job_shmem3_id_t`: **`JOB`** (`smdata` — jobinfo,
  nodeinfo, appinfo lists + a local hash table), **`SESSION`**
  (`session->smdata`), **`MODEX`** (`smmodex` — the modex hash table)
  and **`LOCAL`** (`smlocal` — what the server's own clients committed
  at `PMIX_LOCAL` and `PMIX_GLOBAL`).
- **Server (writer).** Each build estimates its segment (data size ×
  empirical "fluff" × the `segment_size_multiplier` MCA param) and asks
  `segment_build_size()` what size to make it - see "How large a segment
  is". `shmem3_segment_create_and_attach` creates it as a memfd - see "Who may open a segment" - finds a free
  virtual-address hole with `pmix_vmem_find_hole`, and mmaps
  the segment there with `PMIX_SHMEM_MUST_MAP_AT_RADDR`. It retries on a
  lost hole (another thread, `dlopen`, the allocator, or ASan can steal the
  located address between find and map — up to `MAX_ATTACH_ATTEMPTS`
  times). All PMIx list/hash-table structures for the job are then
  allocated *inside* the segment through the TMA, so the pointers they
  contain are valid at the chosen base address. The TMA `free` is a no-op
  (it is a bump allocator). A segment that overflows is built again at
  twice the size, whatever its kind: see "A segment that outgrows its
  estimate" below.
- **A segment is in no directory.** Each is a memfd, so nothing a host
  removes - a job's directory when the job ends, say - can take one
  away. That matters most for a **session's** segment: it is built by
  whichever job first needs it, and every later job in the session is
  handed the same one, so it has to outlive the first job
  (`test/unit/session_segment_dir`). A segment's name
  (`get_shmem3_backing_path()`, held in `shmem->backing_path`) is only a
  label: the memfd's, and what a client tells one generation from the
  next by.
- **A session is copied per user.** A job's user is the server's record
  of its owner (`nptr->access.uid`: the host's `PMIX_USERID`, else the
  user its clients were registered as, all of whom must be that one -
  `_register_client`). `server_register_new_job_info()` takes it into
  `job->uid` when it first builds the job's data, which a client's
  connection asks for, so it is known by then; nothing before that
  chooses a session copy on the server. A session segment is handed only to
  the jobs of one user, but a session
  holds the jobs of any number of users - on a DVM serving several, all of
  them are in its default session. So `pmix_gds_shmem3_session_t` is keyed
  by session *and* user: the session's own record (`uid == (uid_t)-1`)
  holds the whole description and no segments, and each user's jobs share
  a copy built from it, with segments of its own.
  A description - from `PMIx_server_register_session` or a job's
  registration - is folded into the record and applied to every copy
  (`pmix_gds_shmem3_session_describe`). A user's copy, and its segments,
  goes with the last of that user's jobs in the session
  (`pmix_gds_shmem3_session_leave`); the record stays until the host
  deregisters the session.
- **Client (reader).** The server packs, per segment, a *seg blob*
  containing the segment's name, where its read-only descriptor sits in
  the message's descriptor list (`SHMEM3_SEG_FDIX_KEY`), its size, and the
  **header address** it was mapped at. These are bundled into
  `job->conni`, with the descriptors, and copied into the
  `register_job_info` reply - payload and descriptors both
  (`pmix_bfrops_base_buffer_copy_fds`). The descriptors are borrowed from
  each segment's holder (`pmix_shmem_segment_reader()`), so copying them
  takes references, not descriptors: a reply waiting to be sent holds
  none of its own. The reply must carry no
  descriptor ahead of them, since the blob's index counts from the start
  of the list. The client's
  `store_job_info` → `client_connect_to_shmem3_from_buffi` unpacks each seg
  blob and calls `shmem3_attach`, mapping the segment **at the same fixed
  address** the server used (`PMIX_SHMEM_MUST_MAP_AT_RADDR`). Because the
  address matches, every in-segment pointer resolves correctly with no
  fix-up. A client has no allocator — it only reads.

### A segment holds no address outside the job's segments

The pointers in a segment lead to other parts of the job's segments, and
nothing else in the server's address space means anything to a client.
So nothing else goes in:

- **The allocator is the server's own.** `pmix_gds_shmem3_alloc_ctx_t` -
  the `pmix_tma_t`, the next free address and the `exhausted` mark - is on
  the heap, held by the tracker beside the build slot it fills (`alloc`,
  `modex_alloc`, `local_alloc`, and a session's `alloc`). It lives from
  `alloc_ctx_new()`, which lays down the segment's root structure, until
  the segment is published (`alloc_ctx_finish()`) or given back
  (`release_*_build()`). A published segment has no allocator, so nothing
  can allocate in one; `seg->used` keeps how much of it was used, which
  `measure_chain()` sizes later generations from.
- **An object names its allocator by number** and records no class - see
  "TMA" in [`src/class/AGENTS.md`](../../../class/AGENTS.md). No
  destructor runs for it, so the classes that live only in segments (host
  alias, nodeinfo, app) have none.
- **A hash table names its key type by number.**
- **A `PMIX_POINTER` value is stored without its pointer**, and an array
  of them with no elements, as when one is packed. Whoever reads it back
  from this component gets NULL, the server included. An update that
  states one again, at any depth of an info, value or data array, counts
  as unchanged (`restates_value()`).
- **A process id is stored without what follows its namespace's
  terminator** (`pmix_bfrops_base_tma_procs_xfer()`): the rest of the
  fixed-size field is whatever the host's memory held.

`test/unit/shmem3_segment_words` builds a segment of each kind and looks
every word of it up in `/proc/self/maps`. A type or structure new to the
segments belongs in it. Do not add a pointer to a tracker, a function or
a string constant to anything that lives in a segment.

### The allocator keeps its bookkeeping in-band, and does not zero

Two properties of `tma_malloc`/`tma_calloc`/`tma_strdup` that are easy to
undo by accident:

- **Every block carries a 16-byte header** (`pmix_gds_shmem3_tma_alloc_t`:
  the extent plus a magic) immediately ahead of the address handed out.
  The *only* consumer is `tma_realloc()`, which needs the old size to know
  how much to copy — nothing else in the segment is reached by walking
  allocations, so this is not part of the shared layout and does **not**
  belong in `PMIX_GDS_SHMEM3_LAYOUT_ID`. Keep the header a multiple of 8:
  `addr_align()` keeps the bump pointer 8-byte aligned and the payload
  address is the header address plus its size, so an odd-sized header
  misaligns every object in the segment.

  This replaced a side hash table mapping address → extent, which the
  allocator kept on the process heap. It cost **two heap allocations and a
  ptr-keyed hash insert on every allocation**, grew monotonically (`free`
  is a no-op, so nothing was ever removed), and had to be walked entry by
  entry at teardown — all to answer a question `tma_realloc` is the sole
  asker of. Worth knowing *why* that was so expensive: `pmix_hash_store()`
  makes three to five allocations per key/value stored, so the tax landed
  on every byte of every modex. Do not reintroduce out-of-band
  bookkeeping here.

- **Nothing zeroes a block, and nothing needs to.** A bump allocator only
  ever hands out space no caller has touched, and
  `pmix_shmem_segment_create()` makes a new memfd and `ftruncate`s it from
  empty — so every page of a fresh segment reads as zero. `tma_calloc()`
  therefore returns zeroed storage without writing a byte, and so,
  incidentally, does `tma_malloc()`. The `memset` that used to be there
  only forced the whole segment resident up front instead of letting
  demand paging bring in what is actually used, and the segment is sized
  *far* larger than its contents (see `get_modex_sizing_data()`), so that
  was the largest avoidable cost in building one. A memfd is always new -
  its name is a label, not a path - so no earlier run's bytes can be
  under it. If that guarantee ever weakens, restore the `memset` in
  `tma_carve()` rather than at the call sites.

### Job-level data has one home, and `PMIX_RANK_UNDEF` has to reach it

Everything job-level lives in `job->smdata->local_hashtab` under
`PMIX_RANK_WILDCARD`. There used to be a `jobinfo` list on
`pmix_gds_shmem3_shared_job_data_t` beside it, mirrored from `gds/hash`,
which **nothing in this component ever wrote to** — it cost a pointer in
the segment's job metadata and two fetch loops that always found it
empty.

Removing it from that struct is safe across releases without further
ceremony, and the mechanism is worth knowing before you change any other
shared type: `PMIX_GDS_SHMEM3_LAYOUT_ID` sums `sizeof()` over every type
that lives in a segment, so a peer built before the change computes a
different id, declines the segment, and falls back to `hash`.

**The live half was the fetch.** A keyed request at `PMIX_RANK_UNDEF`
swept ranks `0..nprocs-1` and then reported `PMIX_ERR_NOT_FOUND` without
ever asking `local_hashtab` under `PMIX_RANK_WILDCARD` — so job-level
data was unreachable that way, and `PMIX_RANK_UNDEF` is what
`PMIx_Get(NULL, key, …)` resolves to. It worked only because
`get_data()` in [`pmix_client_get.c`](../../../client/pmix_client_get.c)
retried at `PMIX_RANK_WILDCARD` on the client's behalf; that retry is
gone, precisely because it hid this. Coverage is the client half of
`test/unit/get_api.c`, which asks with `PMIX_OPTIONAL` so the request
cannot leave the process.

The lookup is confined to the pass that reads the local table
(`!useremote`). The `doover` below returns here for the modex, where job
data never is, and repeating the fetch would collect the same value
twice — which the client's `process_values()` reads as an aggregate and
turns into a `PMIX_DATA_ARRAY` of duplicates. `gds/hash` shipped exactly
that bug for exactly that reason.

### These hash tables are keyed by rank, not by key

Both `job->smdata->local_hashtab` and `job->smmodex->hashtab` hold **one
element per rank**. `pmix_hash_store()` looks up a single
`pmix_proc_data_t` for the rank and hangs that rank's values off it in a
pointer array; the values are not table elements. Job-level keys all
share the one element belonging to `PMIX_RANK_WILDCARD`.

That makes *two* numbers matter when pre-sizing a segment, and they are
not interchangeable:

| quantity | sizes | where it comes from |
|---|---|---|
| **elements** | the table itself, and the per-rank structures its elements point at | the modex: `job->nspace->nprocs`. The job segment: one per `PMIX_PROC_INFO_ARRAY`, plus one if there is any plain job-level key |
| **key/value pairs** | the stored values, and the key index describing them | the modex: the values from the whole contribution (`job->modex_bytes`), the distinct keys from the first proc's blob. The job segment: the infos inside each proc array, plus each plain key |

Both estimates used to feed the *pair* count into the table, so a 32-rank
job built a table with tens of thousands of elements — each of which had
to be zeroed into a fresh mapping before a single value could be stored.
Keep the two apart when you touch `get_modex_sizing_data()` or
`get_local_job_data_info()`; collapsing them is the original bug.

Two smaller traps in the same arithmetic:

- **`pmix_hash_table_init()` takes an element count, not a capacity.** It
  applies the density ratio itself (`est_capacity = n * denom / numer`),
  so passing it `get_actual_hashtab_capacity(n)` — as both paths did —
  doubled the table a second time. Use the raw count for `init()` and
  `get_actual_hashtab_capacity()` only to turn a count into *bytes* for
  the segment estimate.
- **An element costs more than a `pmix_hash_element_t`.** Each one points
  at a `pmix_proc_data_t` with two pointer arrays of its own, and that
  storage is in the segment too. `pmix_hash_sizeof_proc_storage()` in
  `src/util/pmix_hash.c` reports it, because the type is private to that
  file; keep it in step with `pdcon()` there.

### Every segment carries its own key index — for the non-reserved keys

The hash tables in a segment store keys as **integers**, and an integer
in there crosses a process boundary: the server writes it, every local
client reads it. The two ends agree in two different ways, and only one
of them needs anything stored in the segment.

**Reserved attributes agree by construction.** Their ids come from the
generated dictionary, and those ids are pinned in
`contrib/dictionary_ids.txt` (see
[`src/include/AGENTS.md`](../../../include/AGENTS.md)) precisely so that
they are the same in every process and every release. Nothing has to be
carried, so nothing is — `lookup_key()` resolves any id below
`PMIX_INDEX_BOUNDARY` against the process-global index instead. That is
what removed the need for the old dictionary exchange, in which the
server shipped its whole key index in the job-info reply and the client
renumbered its own to match; **do not bring it back**, and see the
Gotchas below.

**Non-reserved keys do not.** A key the Standard does not define is
numbered on first encounter, in an order that depends on what arrived
and when, so no two processes can be assumed to agree. Those are what
the per-segment index holds.

So each segment carries `job->smdata->keyindex` and
`job->smmodex->keyindex`, allocated in the segment through its TMA and
holding the non-reserved keys only. The server mints against them when
it stores, and `pmix_gds_shmem3_fetch()` translates through them when it
reads. A private index numbers from `PMIX_INDEX_BOUNDARY` upward, which
is what makes the id itself say which half it came from.

The reserved half used to live here too. That meant the server allocated
several hundred entries out of the segment — a record and three copies
of the key string apiece — for every generation, to say what the
dictionary already said.

**Clients must reach these only through the non-registering lookups**
(`pmix_hash_find_key()` and `pmix_hash_lookup_key()` with a known
index). Registering would mean a reader writing into the segment.

**Ask the code that spends the memory how much it spends.** The estimate
is a shadow model of what storing will cost, and every time it has been
wrong it was because it restated something it should have asked for.
Four sizing entry points exist for exactly this, each living beside the
code it describes so the two cannot drift:

| ask | for | lives beside |
|---|---|---|
| `pmix_hash_table_sizeof_storage(n)` | the element array `init(ht, n)` allocates | `pmix_hash_table_init()` |
| `pmix_hash_sizeof_proc_storage()` | one rank's per-proc object and its arrays | `pdcon()` |
| `pmix_keyindex_sizeof_storage(nkeys)` | a key index sized for `nkeys` | `pmix_keyindex_init()` |

| `pmix_hash_sizeof_key_entry(len)` | one newly registered key | `lookup_key()` |

Do not open-code any of these here. The estimate previously reserved
`3 * (PMIX_MAX_KEYLEN + 1)` per assumed key/value pair — three copies of
a *511-byte* key — which came to roughly fifty times the payload and was
single-handedly the largest term in the calculation. Real keys run tens
of bytes, and their true bound is the data: every key that will be
registered arrived in the buffer being packed or unpacked, so the key
strings cannot total more than that buffer holds. Bound them by the
payload, never by the maximum.

**And whatever you put in a segment has to be in that segment's size
estimate before it is put there.** A keyindex used to be built at a
fixed capacity whatever it would hold — a 2048-entry lookup and a
1024-slot pointer array, ~169 KB for an index holding one key. It is
now sized by `pmix_keyindex_init(ki, nkeys)`, and **the `nkeys` passed
there has to be the one the estimate reserved for**: the allocator
cannot grow, so an index that rehashes runs off the end of the segment
(the build is then done again at twice the size).
That cut the floor to ~12 KB and fixed a latent overrun in the other
direction — past ~2055 distinct keys the old fixed lookup rehashed
inside the bump allocator, past what the estimate had covered. Three
copies of every key string are still charged on top. Adding one to the job segment without extending the
estimate in `prepare_shmem3_stores_for_local_job_data()` overran the
bump allocator, so the server aborted partway through
`register_job_info()` and every client waited forever for job data that
was never coming — which presents as a hang, not a crash, and not on
the process that actually failed. The fixed capacities are named
(`PMIX_KEYINDEX_LOOKUP_SIZE`, `PMIX_KEYINDEX_TABLE_SIZE` in
`src/include/pmix_globals.h`) precisely so the constructor and the two
estimates cannot drift apart; use them rather than repeating the
numbers.

The job segment did not always have one: its indices were minted against
the global keyindex on the server and the client was handed the server's
copy to merge into its own
(`client_update_global_keyindex_if_necessary()`). That worked, but it
made reads of shared data depend on a process-global structure — and the
merge itself does a `PMIX_DESTRUCT` and rebuild of it. **That machinery
is now redundant** and should be removed once someone confirms nothing
else leans on the client and server agreeing about global indices;
until then it runs harmlessly at `store_job_info` time, before an
application has threads.

### The `/proc/self/maps` scan is not the expensive part — measured

`pmix_vmem_find_hole()` reads and parses all of `/proc/self/maps` on
every segment creation, which looks like an obvious thing to cache: one
scan per job segment, per session segment, and per modex generation.
It is not worth caching, and this is recorded so nobody re-derives the
suspicion and pays for the fix.

Measured cost is about **0.17 µs per VMA**, essentially linear:

| VMAs | scan |
|---|---|
| 16 | 5 µs |
| 516 | 91 µs |
| 2016 | 345 µs |
| 8016 | 1.3 ms |

A PRRTE daemon in `contrib/dockerswarm` carries **72** VMAs, so the scan
costs it roughly 15 µs — under 1% of the per-segment cost. Caching a
hole would trade that for a stale-address failure mode on a path whose
whole correctness rests on client and server agreeing about an address.

Reconsider only where the VMA count is genuinely large — a DSO-heavy
build with several fabric providers and a GPU runtime could plausibly
reach the high hundreds, and the table above says what that would cost.
Measure the daemon before assuming it.

### The fixed-address attach failure and the switch to hash

A client may be unable to map the segment at the server's chosen address —
its own VM layout (ASLR, what is already mapped) differs. `shmem3_attach`
translates that specific failure into **`PMIX_ERR_TAKE_NEXT_OPTION`**,
which propagates up unchanged through `client_connect_to_shmem3_from_buffi`
to `fallback_to_hash()` in `src/client/pmix_client.c`: the client switches
to `hash` and reports it with `PMIX_GDS_FALLBACK_CMD`. A namespace has
one datastore, so the server switches the namespace to `hash` with it if
no client is using `shmem3` yet, and refuses the client otherwise - see
"One datastore per namespace" in [`../AGENTS.md`](../AGENTS.md). So a
failed attach is not fatal to `PMIx_Init` when every client of the node
fails alike, and is fatal to the job when only some do. The
`force_client_attach_failure` MCA parameter exists solely to exercise this
path in tests without depending on each process's VM layout — never set
it in production.

**That switch only exists at init.** It is reached because
`PMIx_Init` re-requests its job data, and the *server* can re-register
that data in another module's format. Nothing that arrives afterwards
can: `PMIX_GDS_RECV_MODEX_COMPLETE` resolves a single module and a
completed modex cannot be re-delivered in `hash` format without a new
wire command, while an update to job or session data arrives on a
one-way notification (`PMIX_PTL_TAG_GDS_UPDATE`) with no re-request
behind it at all.

**So which delivery a blob arrived on is carried, not inferred.** Each
of the three entry points names it —
`store_job_info()` says `PMIX_GDS_SHMEM3_ATTACH_INIT`,
`client_recv_modex_complete()` and `client_accept_update()` say
`PMIX_GDS_SHMEM3_ATTACH_UPDATE` — and it is threaded down through
`client_connect_to_shmem3_from_buffi()` to `shmem3_attach()`, whose
failure path is the only consumer:

| | INIT | UPDATE |
|---|---|---|
| the job tracker | dropped — nothing will read it again | **kept** |
| that segment's status | n/a | cleared, so a later one attaches cleanly |
| `PMIX_ERR_TAKE_NEXT_OPTION` | propagates, driving the fallback | swallowed |

That test used to be `PMIX_GDS_SHMEM3_MODEX_ID == shmem3_id`, which is
a *proxy* for this distinction covering only the case that had been
noticed. A session update that failed to map therefore took the job
tracker down with it — and with it the job and session segments the
client had been reading since `PMIx_Init`. `pmix_gds_shmem3_fetch()`
then answers every lookup for the client's OWN namespace with
`PMIX_ERR_INVALID_NAMESPACE`, there being no tracker to acquire. That is
openpmix#4156 exactly, reached by a different delivery.

Be precise about what the application sees, because the fallbacks hide
most of it: an ordinary `PMIx_Get` misses locally, goes up to the
server, and is answered correctly, so the cost is a round trip per
lookup for the rest of the run. `test/unit/update_attach_fail`
therefore asks with `PMIX_OPTIONAL`, which is what confines the question
to the client's own store - it fails there with `PMIX_ERR_NOT_FOUND`
before the fix and succeeds after it. Verified by reverting the one line
and re-running.

So the attach failures are genuinely different problems, and the next
section is about the remaining one.

### The address-space arena — why a fence-time attach must not need luck

A client attaches the **job** segment during `PMIx_Init`, when its
address space is nearly empty, and the **modex** segment at a *fence*,
by which time it has loaded an MPI stack, opened components, grown
arenas, and registered fabric memory. The server picks both addresses
from its own `/proc/self/maps`. The first attach therefore almost always
works and the second is a gamble — openpmix#4156 was that gamble lost,
about 1 run in 25 on a four-node job, taking every rank on a node at once.

The fix is to stop asking. At `register_job_info` time the server calls
`arena_reserve()`, which claims **one contiguous range** big enough for
the job segment plus a slot per modex generation that can be live at
once, using `pmix_vmem_reserve()` — an
inaccessible `PROT_NONE` mapping that commits no memory and costs one
VMA. The range travels to clients on every seg blob
(`SHMEM3_SEG_ARBS_KEY` / `SHMEM3_SEG_ARSZ_KEY`), and each client claims
the same range in `unpack_shmem3_seg_blob_and_attach_if_necessary()` —
inside `PMIx_Init`, the one moment it reliably can. Every later mapping,
including each modex generation, is then `MAP_FIXED` over ground the
process already holds (`PMIX_SHMEM_MAP_OVER_RESERVATION`), which cannot
lose a race for the address.

Four things about it are load-bearing:

- **Carve by the footprint, not the requested size.** A segment maps a
  page of header ahead of its data, so `pmix_shmem_utils_segment_footprint()`
  is what says where it ends. Carving to the requested size instead
  overlapped each segment with the next by one page, and the next
  `MAP_FIXED` silently replaced it — a prompt, spectacular segfault in
  the daemon.
- **Detach restores the reservation.** `pmix_shmem_segment_detach()`
  re-maps `PROT_NONE` over an in-arena range rather than unmapping it
  (`pmix_vmem_restore()`), or the first modex generation to be released
  would punch a hole in the arena for something else to take.
- **A modex generation holds its slot for as long as it is readable,
  which is not just until the next one arrives.** This started life as
  an alternation between two slots, on the assumption that only one
  generation was live at a time. That assumption died with openpmix#4087:
  a *delta* contribution repeats nothing, so every generation before it
  stays mapped and answerable on `job->modex_chain`, and reusing the
  slot from two generations ago would erase data nothing else holds.
  `arena_alloc_modex()` therefore reads occupancy off the live segments
  — the build slots, every published generation of both chains, and
  every retired generation not yet given back (a reader may still be
  in it) — and takes the lowest free slot. Deriving it rather than
  keeping a tally means no path that releases a generation can leave
  the accounting stale. It calls `pmix_gds_shmem3_reclaim()` first, so
  slots whose readers have finished are free again. A generation
  arriving when all slots are taken places itself outside the arena.
  With the chains bounded at `max_generations`, the default of one slot
  more than that holds a full chain plus the generation being built.
- **The session segment is deliberately outside the arena**, and
  `shmem3_segment_create_and_attach()` says so rather than leaving it to
  fall out. A session's segment is held by jobs other than the one that
  built it, while `job_destruct()` unmaps the arena wholesale, so a
  session placed inside it would go away under a live holder. That used
  to hold only because the static region is sized for exactly one
  segment and the job's own fills it, leaving nothing for the session's
  request - arithmetic, not a guarantee, and the teardown depends on the
  guarantee.

A modex or local generation whose estimate is larger than a slot is
still built in one first, when its data is likely to fit - see "How large
a segment is".

If the arena cannot be reserved, or a modex does not fit its slot, every
segment places itself independently exactly as before — degraded, never
broken.

### Placement: not the midpoint, and definitely not the edge

`pmix_vmem_find_hole(VMEM_HOLE_BIGGEST)` puts a segment at the
**midpoint of the biggest hole**, and hwloc and Open MPI — which share
this routine's ancestry — aim there too. That convergence is what makes
an address picked in one process likely to be taken in another, which is
the whole failure mode above. `VMEM_HOLE_BIGGEST_OFFSET` is the
alternative, selected by the `offset_placement` parameter (on by
default), and it lands a **quarter** of the way into the hole.

**Deterministic placement has a second edge, and it needs blunting.**
Being a pure function of the map is what lets a server and its clients
agree on an address without exchanging one — but it also makes two
things that have no reason to agree land on top of each other, and
concurrent jobs on a node are exactly that. So the address is displaced
within a window around the quarter point by a *scatter* value, which
`shmem3` derives by hashing the namespace (`nspace_scatter()`, FNV-1a):
identical for every process of one job, different between jobs. The
independent-placement path mixes in the segment id and the retry count
as well, since otherwise a job's three segments would all be aimed at
one address and a retry would keep naming the address it just lost.

Be careful about what evidence exists for this. Two jobs launched on a
node land far apart **whether or not anything scatters them**, because
ASLR has already moved each server's load base and the placement is
computed relative to it — the concurrent-jobs stage in
`run-gds-tests.sh` passes with the scatter compiled out, which was
confirmed by doing it. Where the scatter earns its place is where ASLR
does not do that job: systems with randomization disabled (not rare in
HPC, where it is turned off for reproducibility) and non-PIE
executables. Neither is reachable from the swarm, so the property is
pinned down in [`test/unit/util/util_vmem.c`](../../../../test/unit/util/util_vmem.c)
against the placement function directly, where it *is* decidable.

The quarter is not arbitrary, and the obvious alternative is worse:
placing at the **top** of the hole was tried first and failed
immediately in the swarm, because the top of that hole is the underside
of the executable's load address — the region where ASLR moves processes
around the most and where the heap grows. On aarch64, clients on a
second node could not reserve the range their own server had chosen. A
quarter of the way in is far from the crowded midpoint, far from the
populated region near the binary, and still deep inside tens of
terabytes of empty space.

## MCA parameters (registered in `gds_shmem3_component.c`)

| Parameter | Type | Meaning |
|-----------|------|---------|
| `gds_shmem3_segment_size_multiplier` | double (default `1.0`) | scales the estimate a segment is first built at, not what is published; a segment that overflows is rebuilt at twice the size, so raise it if that happens often. |
| `gds_shmem3_arena_slot_size` | size_t (default 1 GiB) | address space reserved per modex slot. `0` disables the arena and restores independent placement. Virtual address space only — nothing is committed. |
| `gds_shmem3_max_generations` | size_t (default `4`; `0` is taken as `1`) | the most generations a job's modex chain, and separately its local chain, holds. A generation built while the chain is at this length, or onto an empty one, is whole: it carries everything the chain answers and replaces it. See "Bounding the chains". |
| `gds_shmem3_arena_modex_slots` | size_t (default `max_generations + 1`) | how many generations of each of a job's modex and local data the arena can hold at once. This many are reserved for each of the two, and the total is capped at 32. `0` reserves no slots. Past the last slot a generation is placed outside the arena. |
| `gds_shmem3_arena_job_slots` | size_t (default `8`) | how many job segments the arena reserves room for. The job's own is the first; each addition a host makes to a registered job publishes another. A segment past the last slot is placed independently, and a client may then fail to map it at the address the server chose. |
| `gds_shmem3_offset_placement` | bool (default `true`) | place segments a quarter of the way into the biggest hole instead of at its midpoint. |
| `gds_shmem3_force_client_attach_failure` | bool (default `false`) | **testing only** — force *every* client attach to fail, so the init-time switch to `hash` can be exercised. |
| `gds_shmem3_force_modex_attach_failure` | bool (default `false`) | **testing only** — force only the *modex* attach to fail. This is the one `force_client_attach_failure` cannot reach: that one fails the init attach too, so the client leaves `PMIx_Init` on `hash` and never reaches a fence on `shmem3`. Drives `examples/modex_attach_fail.c`. |
| `gds_shmem3_force_update_attach_failure` | bool (default `false`) | **testing only** — force a *job or session* segment delivered AFTER `PMIx_Init` to fail. Neither parameter above reaches that: one fails the init attach too, the other is scoped to the modex. Drives `test/unit/update_attach_fail`. |

These are the *only* `gds` MCA parameters in the tree; the framework core
registers none.

## Modex

Modex data gets its own segment. `server_store_modex` delegates to the base
envelope walker (`pmix_gds_base_store_modex`) with a callback that writes
each proc's kvals into the modex hash table in shared memory;
`server_mark_modex_complete` packs the modex seg blob for local peers, and
the client's `recv_modex_complete` attaches that segment the same way it
attached the job segment.

**Each modex gets a *new* segment — one per generation.** A finished
segment has been advertised and local clients have it mapped, so it is
never written again. `server_store_modex_cb()` treats a blob arriving for
a modex already flagged `READY_FOR_USE` as the start of the next one:
it hands the current segment off, bumps `job->modex_generation`, and
creates a fresh segment named after the generation (the backing path is
built from the nspace, pid and name, so the name has to differ or they
collide).

Handing off is safe because a segment lives as long as anything holds
it: dropping the server's handle closes the server's descriptors, and a
client that still has the segment mapped keeps a valid mapping. A
descriptor in a message the client has not yet read holds it too, so a
client always gets to map a generation it was told about. (Before
segments went by descriptor, a client that had not yet opened the old
generation failed to, and fell back.)

**Our own ranks are not stored in the modex.** A fence result carries
our own clients' blobs too, flagged `PMIX_GDS_MODEX_OWN`;
`server_store_modex_cb()` returns at once for one, before a segment is
made, so a result of nothing but our own ranks builds no generation. The
server holds those ranks' data already - in `gds/hash` and the local
chain (see "The chain is the server's one copy" below) - and nothing read
the modex copy: same-node readers use the local chain, other nodes their
own server's modex. Do not write to `mypeer`'s hash copy for such a blob
either - it can be newer than the blob (see `src/server/AGENTS.md`).

### Same-node peers are answered from the local chain

The modex carries the `PMIX_REMOTE` and `PMIX_GLOBAL` data of processes
that are not our own clients, and nothing else, and a peer on the
reader's node must never be shown its `PMIX_REMOTE` data (see "What a `PMIx_Get` may see" in
[`../AGENTS.md`](../AGENTS.md)). So the modex cannot answer for a
same-node peer at all. Before this was fixed it did, and a key put at
both scopes came back as its `PMIX_REMOTE` copy (openmpi#14873).

Same-node data has a chain of its own, `job->local_chain`
(`PMIX_GDS_SHMEM3_LOCAL_ID`, segments named `localdata.<gen>`). It is the
modex machinery again - root `pmix_gds_shmem3_shared_modex_data_t`, slots
from the same arena pool, newest-first walk - holding what the server's
own clients put at `PMIX_LOCAL` and `PMIX_GLOBAL` scope. The design is in
"Local data" in `docs/how-things-work/shmem3.rst`; what is easy to break:

- **The build is driven from the fence, not the modex.**
  `PMIX_GDS_BUILD_LOCAL` runs in `_mdxcbfunc` (`pmix_server_op_replies.c`)
  on every fence path - collected, not collected, and the all-local fence
  the server completes itself - before the reply loop, because the reply
  (`server_mark_modex_complete()`) is what tells clients the generation
  exists. `server_build_local()` writes only the `"rank:key"` entries
  `server_local_committed()` recorded on `job->local_pending` (a hash
  table used as a set, so noting and looking up a key cost the same
  however many are pending) since the last build, re-read from the server's own `hash` store, so a fence with
  nothing new adds no generation. A whole build (see "Bounding the
  chains") also reads what the chain already holds for each rank
  (`pmix_gds_shmem3_local_held()`), since `hash` no longer does.
- **The chain is the server's one copy.** Once a generation is
  published, `local_drop_published()` takes each value it holds out of
  `mypeer`'s `hash` store (`PMIX_GDS_DROP_PUBLISHED`). What stays in
  `hash`: `PMIX_REMOTE` puts (never published), values committed since
  the last build. So no server code may read a client's posted data with a bare
  `PMIX_GDS_FETCH_KV` on `mypeer`: it goes through
  `pmix_gds_base_fetch_committed()` (see
  [`../base/AGENTS.md`](../base/AGENTS.md)), which reads this module's
  fetch after `hash`. For that read, a `PMIX_REMOTE` fetch reads the
  local chain's `globaltab` after the modex, since our own clients are
  not in the modex.
- **A local generation keeps scope.** `local_gather()` reads each rank's
  `hash` `local` and `global` tables exactly (`cb.scope_exact`), and
  `local_write()` stores them in the segment's `hashtab` and `globaltab`.
  Anything that walks a local generation - `local_fetch_tables()`,
  `pmix_gds_shmem3_local_held()`, `chain_rank_bound()`, the rank listing
  of a whole build in `local_gather()` - must visit both tables, or a rank or
  key that is only `PMIX_GLOBAL` goes missing. A modex generation leaves
  `globaltab` NULL. An exact fetch at `PMIX_LOCAL` or `PMIX_GLOBAL` reads
  only the matching table; that read is how the server tells a value it
  may send off the node from one it may not.
- **A commit over a published key restores it first.** The newest
  generation holding a key keeps answering until the next fence, and
  `hash` no longer holds the value, so `gds/hash`'s own scope rules -
  a `PMIX_LOCAL` put over a `PMIX_GLOBAL` value keeps the old value for
  other nodes, a `PMIX_DEL_REMOTE` keeps it for this one - would have
  nothing to act on. `server_local_committing()` runs from
  `pmix_server_commit` before the value is stored: it copies every
  published value of the key, from both tables, back into `hash` and
  marks it on `job->local_pending`. Then the commit proceeds as before.
  The copy reads that key only (`pmix_gds_shmem3_local_held_key()`, over
  `pmix_hash_fetch_every()`): every value of it, plain and qualified,
  and nothing else the rank holds. It used to copy everything the rank
  held and keep one key, so a re-put cost grew with all the rank had
  published.
  A put first looks for its own identity (the key with exactly its
  qualifiers) with `pmix_gds_shmem3_local_holds()`, a keyed lookup, and
  does nothing if the chain does not hold it: a put changes only that
  identity in `gds/hash`, so there is nothing to restore, and copying the
  rank's whole table for every committed value made a commit cost grow
  with everything the rank had published. A `PMIX_REMOTE` put looks only
  in `globaltab`; over a key held only at `PMIX_LOCAL` it changes nothing
  this node reads, and withdrawing it would send every local client back
  to the server for it. A delete takes every value of the key, so it
  always restores.
  For a put it also tombstones the key and sends every other local client
  the `PMIX_DEL_LOCAL` notice a delete sends (which also drops the key
  from their caches); a delete makes its own tombstone. The committing
  client is skipped: its own data is read from its own store (see below),
  and the notice would delete the value it just put there.
- **A tombstone is dated per chain.** `local_generation` is one past the
  number of the newest local generation held when it was made
  (`pmix_gds_shmem3_local_count()`) and shadows only those below it, so
  the next generation, which carries the new value, is not shadowed - and a tombstone made before any local
  generation shadows none. The modex keeps its own `generation`.
- **A client numbers local generations as the server does.** The seg blob
  carries the server's number (`SHMEM3_SEG_GEN_KEY`, now sent for the
  local chain too); the client adopts it, so a declined or missed
  generation cannot put its count behind the server's. The chain ships
  whole, oldest first, in every fence reply and in the cached job-info
  reply (ahead of the tombstones, which date against it), and a client
  declines one not newer than its head - harmless here, since a missed
  key misses and goes to the server. How a client keeps its copy of the
  chain bounded is in "Bounding the chains".
- **Our own data is never read from a shared chain.** A process's own
  rank is answered from the job chain only (host data); its puts come
  from its own store, which is current.
- **A miss is not proof.** Between fences the local chain can be behind
  the server, so a named-rank miss is `PMIX_ERR_NOT_FOUND` even when the
  hidden copy exists - unlike `gds/hash`, which can say
  `PMIX_ERR_EXISTS_OUTSIDE_SCOPE` because its store is current. A scope
  that contradicts the target's location is answered
  `PMIX_ERR_EXISTS_OUTSIDE_SCOPE` at once, and a `PMIX_RANK_UNDEF` search
  whose only copies were excluded by the reader's own scope says so too.

Locality is read per rank from the job chain: the rank's `PMIX_HOSTNAME`
against ours (`pmix_gds_base_host_locality()`), the reader's
`PMIX_LOCAL`/`PMIX_REMOTE` scope standing in when the job data has none.
Nothing of `nptr` is touched - this runs on the application's thread.

### Every value type lives in the segment

A reader follows every pointer in a stored value at the address the
server wrote it, so everything a stored value reaches has to be inside
the segment, at every depth and for every element type. Every copy into
a segment goes through `pmix_bfrops_base_tma_copy_value()` with the
segment's allocator, and every copy routine in
[`bfrop_base_tma.h`](../../bfrops/base/bfrop_base_tma.h) passes that
allocator down. Three types cannot simply be copied with it:

- **A cpuset and a topology are hwloc objects**, and hwloc allocates them
  itself (`hwloc_bitmap_dup()`, `hwloc_topology_dup()`) with no way to
  supply an allocator. Through an allocator they are stored **flat**: a
  cpuset as its list-format string, a topology as its XML export, both
  under the source `PMIX_HWLOC_FLAT_SOURCE` (see
  [`src/hwloc/pmix_hwloc.h`](../../../hwloc/pmix_hwloc.h)). A copy out of
  the segment - with no allocator - rebuilds a live object, so a reader
  gets the type that was put. Rebuilding a topology parses its XML on
  every read; that was judged acceptable, since topologies rarely travel
  this way.
- **A data buffer is copied by `pmix_bfrops_base_tma_copy_dbuf_payload()`**,
  not `PMIx_Data_copy_payload()`: the latter allocates from the heap and
  writes its source, which a reader maps read-only.

Nothing is left out of a segment, so a segment needs no record of having
left something out. This replaced a hold-back that kept these three
types in the server's own store and marked the segment `incomplete`;
its checks looked inside only info and value arrays, so the types still
reached a segment inside any other container, with heap pointers.
`test/unit/tma_segment_copy` checks every container and payload through a
test allocator over one region (every pointer inside it, the copy-out
read-only); `test/unit/shmem3_value_types` reads each back from a real
client with `PMIX_OPTIONAL`.

### How large a segment is

A segment is made before anything is stored in it, so its size is an
estimate, and a generous one: building twice costs more than address
space. Three rules keep the excess from costing anything else.

- **A segment is cut to what its allocator handed out before it is
  sealed.** Every publish routine passes its allocator to
  `seal_if_built_here()`, which calls `pmix_shmem_segment_trim()`. So
  `shmem->size`, the number a client is told, is the size of what is in
  the segment, whatever the estimate was. In an arena slot the rest goes
  back to the reservation. A trim that fails leaves a longer segment and
  nothing else.
- **The ceiling is on the data, not on the estimate.** The ceiling is
  `gds_shmem3_max_segment_size` if set, else the node's physical memory,
  and never past `RLIMIT_FSIZE` (`segment_size_ceiling()`): past that, the
  memfd resize would raise `SIGXFSZ` and end the server. An estimate above
  it is built at the ceiling. Only a build that has filled a segment of
  that size is refused.
- **A modex or local generation is built in an arena slot first when it is
  likely to fit one**, though its estimate would not. The estimate allows
  for data that decompresses to five times its size and then multiplies;
  "likely" is the same structures with twice the data as it arrived.

`segment_build_size()` decides all of it, and every build asks it before
each attempt. `test/unit/shmem3_segment_size` checks each rule.

What is allocated counts as used, written or not. The modex's key index
is sized for as many keys as the first rank's blob could hold, so it can
be much larger than the keys need. Its unused part takes no memory, but
it does count toward the ceiling and the slot.

After a modex or local store of 16 MB or more the server calls
`malloc_trim()`, where the C library has it (`return_freed_memory()`). The data passed
through the heap on its way to the segment, and glibc otherwise keeps what
was freed.

### A segment that outgrows its estimate

Every segment is sized before anything is stored in it, and the estimate
can be wrong: a great many small keys, or an array of info (each element
carries a 512-byte key field), cost far more than their packed size. A
segment never grows, so no build aborts when its segment fills. Each one
is given back and built again larger.

- `tma_out_of_space()` fails the allocation and sets the allocator's
  `exhausted` mark. It never ends the process.
- The owner of each build checks the mark, not only `rc`, before it
  publishes: not every failed allocation below `pmix_hash_store()` comes
  back as an error.
- On a full segment the owner notes its `segment_capacity()`, releases
  the build slot and builds again. `segment_build_size()` gives the next
  attempt at least twice that capacity, but no more than the ceiling. Once
  a segment at the ceiling has been filled it refuses, and says why. That
  is a failed operation, not a dead server. A refusal makes no segment and
  so sets no `exhausted` mark, which is what ends the loop that asked.
- The owners:
  - modex: `server_store_modex()` (with `server_store_modex_cb()`
    returning `PMIX_ERR_SILENT` on the mark) puts `modex_generation`
    back, notes the capacity in `job->modex_tried` and rewinds the buffer;
  - local data: `server_build_local()`;
  - a job's registration, its job and session segments together:
    `server_register_new_job_info()`. `release_registration_build()`
    gives back both slots and the arena the attempt reserved
    (`arena_rewind()`), and clears `session->described`, since the
    description it marks was in the segment given back;
  - a session update: `publish_session_update()`;
  - a job-data addition: `server_add_job_data()` around
    `add_job_write()`, which also rewinds the static arena space.

This is safe only because the segment being built is unpublished. No
reader can reach it until its publish routine runs at the end of a
successful build. Do not publish part of one early.

Any failed build, full or not, also empties its build slot.
`pmix_shmem_segment_create()` refuses a handle that is still attached,
so a half-built segment left there would block every later build of
that slot. An occupied modex slot is also what tells the next walk that
a generation is already under way, so a half-built one left there would
be carried into the next fence.

A failed build never takes the job's tracker with it. The registration
loop is still using the tracker when a create or placement fails, and
a registration that fails for good leaves it with an empty job chain,
which is what the next client to connect looks for to build again.

A repeated build repeats its side effects. For the modex that is the
deleted-key notice to local clients, which is idempotent. A registration
records the session description again (`pmix_gds_shmem3_session_record()`
merges, so the second is a no-op).

### Who may open a segment

No one opens a segment. It is handed over, and once it is handed over no
one can write it.

- **The server makes it as a memfd.** `pmix_shmem_segment_create()`
  calls `memfd_create(MFD_CLOEXEC | MFD_ALLOW_SEALING)` and opens a
  second, read-only descriptor by reopening the first through
  `/proc/self/fd` - accepted only if it reached the same memfd. A memfd
  is in no directory, so nothing names a segment. The server maps it
  read-write through the writable descriptor (`shmem->wfd`) and builds
  it.
- **The server seals it before telling anyone of it.** Each publish
  routine (`publish_modex_generation()`, `publish_local_generation()`,
  `pmix_gds_shmem3_publish_job_segment()`,
  `pmix_gds_shmem3_publish_session_segment()`) first calls
  `seal_if_built_here()`, which calls `pmix_shmem_segment_seal()`: the
  server's own mapping is replaced, in place, by a read-only one made
  from the read-only descriptor; `F_SEAL_WRITE | F_SEAL_SHRINK |
  F_SEAL_GROW | F_SEAL_SEAL` are added; and the writable descriptor is
  closed. The order is the kernel's: `F_SEAL_WRITE` is refused while a
  writable shared mapping exists, and a shared mapping made through a
  writable descriptor counts as one even if it is read-only, which is
  why the remap goes through the read-only descriptor. A child forked
  while the segment was being mapped can hold such a mapping until it
  execs, so the seal is tried again for up to a second - see
  `src/util/AGENTS.md`. After the seal
  the kernel refuses every write, writable mapping and resize, through
  any descriptor - the server's own included. So **nothing may write a
  published segment**, not even to tidy up. That includes
  `PMIX_RETAIN()` and `PMIX_RELEASE()` of an object in one, which write
  its reference count.
- **A client is handed a descriptor.** `pack_shmem3_connection_info()`
  puts a copy of the server's read-only descriptor on the message the seg
  blob travels in (`pmix_buffer_t.fds`), and the ptl sends it with the
  message over the local socket - see "Descriptors travel with a message"
  in `src/mca/ptl/base/AGENTS.md`. It borrows it from
  `pmix_shmem_segment_reader()`, which gives none for a segment that is
  not sealed, so an unsealed segment cannot be handed out. The client
  takes the descriptor out of the delivered message
  (`unpack_shmem3_connection_info()`), maps the segment read-only from it
  at the fixed address, and closes it.
- **What a client can then do.** Read the segment, and nothing else. The
  descriptor was opened read-only, so no mapping made from it can be
  writable, and the mapping cannot be made writable later. A process
  that reopens the memfd for writing - one of the server's own user can,
  through the server's `/proc/<pid>/fd`, and so can root - still cannot
  write it, map it writable or resize it: the seal does not depend on
  modes or on who the process is. Once it has mapped the segment the
  client holds no descriptor on it at all.
  `test/unit/shmem3_segment_access` checks each of these from a real
  client, reopening every segment it can for writing - its own mappings
  and the server's descriptors - and `test/unit/util/util_shmem.c`
  checks the segment itself.
- **Who is handed one.** A job's own processes, for the job's segments.
  At a fence, the namespaces the fence spans are described only to a peer
  `pmix_server_peer_may_access()` admits; any other peer misses locally
  and asks the server, which applies the access rule. A session segment
  goes only to the jobs of that session copy's user, because a peer is
  only ever described its own job's session. See
  `docs/hosts/access-control.rst`.
- **Only the local socket carries descriptors**, so only a peer there is
  given shmem3. The module says so (`local_only` in
  `pmix_gds_base_module_t`): a client of an earlier release, over TCP, is
  given another module, and is refused if its namespace is already on
  shmem3 (`ptl_base_connection_hdlr.c`; `test/unit/ptl_accept`).
- **A blob with no descriptor** - none was sent, or the index names none -
  fails its attach with `PMIX_ERR_FILE_OPEN_FAILURE`, which
  `shmem3_attach()` turns into `PMIX_ERR_TAKE_NEXT_OPTION`, like a
  fixed-address map that could not be placed.

The cost on the server is one descriptor per live segment, held for the
segment's life by the segment's handle (`shmem->reader`, a
`pmix_fd_holder_t`) and shared by reference with every message that
carries it. A retired generation's descriptor goes when its handle and
the last reply still carrying it are gone
(`test_shmem3_reply_refresh_keeps_job_segment()` in
`test/unit/gds_datastore.c` holds fifty replies and expects one).

The client tells generations apart by the **backing path**, which the
seg blob already carries, so this is not a wire-format change and needs
no version gate. An older client short-circuits on `ATTACHED` and keeps
reading the generation it has: stale, but a consistent snapshot.

This replaced writing every modex into the first one's segment, which
was not a latent problem. A segment is sized from the payload that
created it, and the allocator behind it is a bump allocator, so a larger
second modex overran it and **aborted the server** — taking the daemon,
and the job, with it. `examples/modex_twice.c` reproduces that from four
nodes up.

**A finished generation stays needed - until a whole one replaces
it.** A contribution carries, per process, only what the fence's
participant set has not been sent - each key's newest value and a
tombstone for each key deleted, read from the sending server's
per-process modex log (see "A contribution can be a delta" in
[`src/server/AGENTS.md`](../../../server/AGENTS.md) and
`docs/how-things-work/modex.rst`). So the generations before it are
still the only copy of everything it left out, and must stay mapped and
answerable. Nothing on the wire says how much a contribution carries:
the flag byte in the envelope says only whether the server collected.
The exception is a rank blob flagged `PMIX_GDS_MODEX_COMPLETE` - the
sender had dropped a tombstone this set was never sent.
`server_store_modex_cb()` then calls `store_stale_tombstones()`, which
reads what is held for the rank (the chain through
`pmix_gds_shmem3_modex_held()`, plus the held-back values in `mypeer`'s
hash store), and stores a `PMIX_UNDEF` tombstone in the generation being
built for each held key the blob does not carry. It is idempotent, so a
rebuild that re-walks the payload after `PMIX_ERR_SILENT` stores the same
tombstones again.

Within a generation a process carries each key at most once, because the
sending log keeps one entry per key. Every collecting fence publishes a
generation, so it is `max_generations` that keeps the chain bounded -
see "Bounding the chains" below.

Every generation is published onto `job->modex_chain`. `modex_fetch()`
in `gds_shmem3_fetch.c` walks it newest-first: a keyed lookup stops at
the newest generation holding the key, a NULL-key lookup consults every
generation and drops a copy of a key a newer one already supplied
(`drop_shadowed()`, which compares a `PMIX_QUALIFIED_VALUE` by its inner
key and qualifiers), or the caller sees it twice with the stale value
second.

The chain holds only one generation until a second fence arrives, so
a job that fences once does the single lookup it always has.

`examples/modex_twice.c` is the canary, and
`contrib/dockerswarm/run-gds-tests.sh` drives it. It tests the chain
because its `gen1` keys are published before the first fence and never
again, so they exist *only* in the earlier generation.

### Bounding the chains

Both the modex chain and the local chain are held to
`gds_shmem3_max_generations` (K, default 4) generations.

**The server builds a whole generation when the chain is empty or at
K** (`build_whole()`). A whole generation answers everything the chain
does, so it replaces the chain instead of joining it: it is published
with `pmix_gds_shmem3_chain_replace()`, and the chain it replaces is
retired (see the `is_tsafe` section) rather than released.

- **Modex.** The server holds no copy of the modex outside the chain,
  so the whole generation is built from it. `modex_replay_chain()`
  replays every published generation into the new segment, oldest
  first, through `pmix_gds_shmem3_modex_replay()`. That copies each
  rank's values from the generation's own table, leaving out keys a
  tombstone shadows there, and storing a qualified value with its
  qualifiers (`pmix_gds_shmem3_store_qualified()`). The contribution is
  then stored on top. `get_modex_sizing_data()` adds what the chain
  holds (`measure_chain()`) to the contribution's estimate, so the
  replay is in the segment's size. Both loops run between
  `pmix_hash_fill_begin()` and `pmix_hash_fill_end()`, which give the
  storing of each rank's values an index on this server's heap; nothing
  of it is in the segment. Leaving tombstoned keys out is
  load-bearing: a tombstone shadows generations up to the one it was
  made at, and the whole generation's number is newer than that.
- **Local.** The server's own `hash` store holds the current value of
  every local key, so `local_gather()` gathers every rank the chain
  holds, and every rank pending, from there - not only what changed.

The seg blob says which kind it describes (`SHMEM3_SEG_WHOLE_KEY`, "1"
or "0", sent for every modex and local blob). A blob without the key is
from an older server, which never replaces a chain, and the client keeps
everything it sends, as before.

**A client keeps its chain to K too** (`client_admit_generation()`).
It does not see every generation the server builds: a client that was
not in a fence does not get that fence's reply, and so can miss the
whole generation that compacted the server's chain. It then goes on
receiving deltas onto a chain the server no longer has. So:

- a whole generation replaces the client's chain, as on the server;
- a delta arriving when the client's chain is at K, or one the server
  placed in an arena slot one of the chain's generations still holds,
  makes the client give the chain up and start again from this
  generation;
- a generation placed over a slot the *other* chain holds is not mapped
  (not ours to give back);
- one placed over a retired generation not yet given back waits for
  the reads still walking it (`pmix_gds_shmem3_reclaim_wait()`).

Giving up the local chain costs only speed: a key the chain no longer
has misses and goes to the server, and the server tombstones a key it
replaces, so nothing stale answers. That is why there is no
`local_incomplete`. Giving up the modex chain sets
`job->modex_incomplete` (`client_modex_give_up()`), and so does a delta
arriving onto an empty chain. A chain that is a suffix of the server's
still answers a keyed read correctly: its newest copy of a key is the
newest there is, and a key it lacks misses and goes to the server. A
NULL-key read cannot tell what is missing, so `modex_fetch()` declines
it, and `job_incomplete()` reports the flag. The next whole generation
clears it.

A client numbers its modex generations by the server's number
(`SHMEM3_SEG_GEN_KEY`), as it does its local ones, so a generation it
skipped does not put it behind.

`test/unit/gds_datastore`'s `test_shmem3_modex_fold()` stores 2K + 1
generations into one job: it checks that the server holds no more than
K of them (it counts its descriptors on them in `/proc/self/fd`, since a
segment has no name on disk), that a key only the first generation
carried, a key a later one deleted, a key every generation replaced,
and a qualified value from two generations all read back right, and
that deregistering releases every one. Breaking the replay fails three
of its cases, and never building a whole generation fails the count.

## Sessions: one object, one segment, N jobs

A session legitimately holds more than one job — a persistent PRRTE DVM
running several jobs under one allocation is the ordinary case — so the
session's data is shared rather than copied per job.

`pmix_gds_shmem3_session_t` is the shared object. It carries the session
id **on the tracker**, not only in `smdata`, and that is the whole trick:
`smdata` lives inside the segment, so an id read from there cannot answer
the question that has to be settled *before* the segment exists — which
session is this, and does another job already have it?

`pmix_gds_shmem3_get_session_tracker(job, sid, create)` is the one way in:

| the job holds | asked for | result |
|---|---|---|
| anything | `UINT32_MAX` | what it already holds — a wildcard asks, it does not assign |
| that same id | that id | the object it holds |
| a *different* named id | some id | `PMIX_ERR_BAD_PARAM` — a job is in one session |
| the unnamed default | a named id | the shared object for that id, created and registered if new |

`job_construct()` still gives every job a private object identified as
`UINT32_MAX`. Those are never shared — two jobs that have not named a
session are not thereby in the same one — and never appear on
`pmix_mca_gds_shmem3_component.sessions`. The first named session id to
reach a job replaces that default.

Three consequences worth knowing:

- **The list holds a reference, and only `del_session()` gives it back.**
  So a session outlives the jobs in it, which is the whole point of a
  session: the segment is unmapped when the list's reference and every
  job's have all been released. The library never infers the end from
  the last job leaving — a session with no jobs running is an ordinary
  state — so `PMIx_server_deregister_session` is what ends it. See
  "Sessions are said, not inferred" in [`../AGENTS.md`](../AGENTS.md).
- **A session's segments are a chain**, exactly like the modex's: the
  build slot holds the one being written, and publishing it onto
  `sesh->segments` is what makes it readable. A read consults only the
  chain. That is what a session UPDATE needs - a segment a client has
  mapped can never be rewritten, so a changed description has to be a
  new segment - and it is why "has this session got a segment yet" is
  asked of the chain rather than of the build slot, which is emptied on
  publish.
- **A session can be described before any job exists in it.**
  `add_session` may arrive when there is no segment to write into yet:
  the segment is placed in, and named after, a job. So the description
  is held on the tracker (`sinfo`, a deep copy — the host may release
  its array once the callback returns) and written into the segment by
  the first job in the session. `described` says which half has
  happened, and is what keeps a host registration and a job's own
  session array from both writing the build. That first job's own
  session array is merged into what is held *before* its build starts
  (`merge_own_session_array()`), so the segment carries both, and where
  both name a key it holds the job's value - as an update to a published
  session would, and as gds/hash does. Merging it during the build was
  too late: the store meets the job's array after the held description
  is written, and it went only into `sinfo`.
- **A session's description can be updated, and an update is a new
  segment.** A published segment can never be rewritten - local clients
  have it mapped - so a change goes into a segment of its own at the
  head of the session's chain, carrying only what changed. A read walks
  newest-first, so the changed key answers from the update and
  everything it did not mention still answers from behind it.

  **Both sources of a description go through the same path**, and the
  source is not what decides whether anything is published:

  | source | what it is |
  |---|---|
  | `PMIx_server_register_session` | the host stating the description |
  | `PMIX_SESSION_INFO_ARRAY` in a job registration | how every host did it before that API, and how hosts that have not adopted it still do |

  Treating the second as "a job merely naming its session" and ignoring
  it would mean a host that never adopts the new call could never update
  a session at all — and those hosts will be around for a long time.
  What keeps the cost down is the **comparison**, not the source:
  `pmix_gds_shmem3_session_describe()` reduces a description to the
  entries that differ from what the chain answers today, and publishes
  nothing when nothing changed. Every job in a session carries the same
  session array, so the ordinary case restates and costs nothing.

  A client is handed the session's **whole chain**, oldest first, so it
  rebuilds the same order and its head is the newest. The modex still
  ships only its newest generation.


- **The segment's backing path names the job that built it.** It is
  created by whichever job in the session registers first, and every
  later one is handed that same path in its seg blob. That is exactly
  what `test/unit/gds_datastore`'s shared-session case asserts.

The client learns which tracker a session segment belongs to from
`SHMEM3_SEG_SSID_KEY`, appended to the session seg blob. It has to come
over the wire for the same reason the tracker keeps its own id: on a
client this is the first anyone hears of the session, and whether to map
the segment *is* the question. An older peer skips the key and keeps its
private tracker, which is the behavior it had before.

## The segment chain

Published generations are held on a `pmix_gds_shmem3_chain_t` —
newest first, entered at the head and followed through `->prior`. It is
deliberately **not** a `pmix_list_t`, and the reason is the reader:

- a node is filled in completely *before* it is published and is never
  written again;
- publishing is therefore one release-store of the head
  (`pmix_gds_shmem3_chain_publish()`), replacing the chain one atomic
  exchange of it (`pmix_gds_shmem3_chain_replace()`), and entering it is
  one acquire-load (`pmix_gds_shmem3_chain_head()`);
- so a reader that has the head walks nodes that cannot change beneath
  it, on any thread, with no lock - and a replaced chain stays mapped
  until the reads that could have entered it have finished (see the
  `is_tsafe` section).

A `pmix_list_t` cannot do that: it is doubly linked through a sentinel
and carries a length counter, so a prepend is several stores and a
walker can catch any of them. None of the list operations were wanted
anyway — the chain is only ever prepended to and walked one way — which
is why a node carries a bare `->prior` rather than deriving from
`pmix_list_item_t`.

A node is a plain allocation rather than a `pmix_object_t`. A refcount
would suggest it can be released from more than one place, which is
precisely what a lock-free chain must not permit: `->prior` pointers are
followed without synchronization, so a node must outlive every walk.
`pmix_gds_shmem3_seg_release()` and `pmix_gds_shmem3_chain_destruct()`
are for the callers that know no reader can be walking: the retired
list's reclaim, once the epoch has moved past every read that could
have entered the chain, and a job tracker's destructor, which runs only
after the job left the job directory and was itself reclaimed.

**The head of the chain is the current generation.** There is no
separate "current" for a reader to consult first: a generation is
published onto the chain the moment it is complete, and until then it
exists only in the build fields on the job tracker
(`job->modex_shmem3`, `job->smmodex`, `job->modex_shmem3_status`),
which no reader touches. So a read is one uniform walk, and there is no
window in which it could catch a generation half-built or half-retired.

That is also why the build fields are not the place to ask whether
there is modex data, or which segment to describe to a client. Both
questions are answered from the chain head — `pack_shmem3_seg_blob()`
and `pack_shmem3_connection_info()` describe the newest *published*
generation, because the build slot holds whatever is being assembled
now, which is exactly what a client must not be pointed at.

**All three kinds of data are chains**, and they behave identically:

| | published by | grows when |
|---|---|---|
| job | `register_job_info()` | a host adds to a registered job's data |
| session | the first job in the session | the description changes |
| modex | each collecting fence | every fence |

In each case the build slot on the tracker holds the segment being
written and no reader touches it; publishing onto the chain is what
makes it readable; a read walks newest-first and stops at the first
segment that answers. A keyed read stops at the first hit; a whole-realm
read merges and drops what a newer segment already supplied.

**Nothing is ever taken out of the middle of a chain.** A chain is
prepended to, or replaced whole - and only the modex and local chains
are replaced (see "Bounding the chains"). The job and session chains
grow only when the host changes the data, and are released with the job
or session.

The decision to replace is the server's and is made at build time, by
chain length, not by what the contribution says: nothing on the wire
says whether a contribution repeats everything. An earlier version did
unmap the generations behind a cumulative contribution, under readers
still walking them; the epoch scheme is what makes giving them back
safe now.

## Deletion: a tombstone, and why it is not in the segment (yet)

This component cannot take a key out. The data is in a segment local
clients have mapped, and a segment a client can see is never written
again — so `del_key` records that the key is gone and every read
consults the record.

**The record is process-local**, on `job->tombstones` — an index
(`pmix_gds_shmem3_tombstone_index_t`) of bucket chains, one set by rank
and key and one by rank alone, each with the discipline of the segment
chain: a record is complete before it is published onto a bucket head,
and never rewritten. So recording a deletion and reading one both run
without a lock, and a read walks one bucket, not every record. A key
deleted again at a later generation publishes a *second* record rather
than updating the first, because a published record is immutable;
`tombstoned()` is satisfied by any matching entry, so the newer one says
everything the updated one would have. A repeat that would not change
the answer is skipped.

**Records are not kept for the life of the job.**

- On the server, `del_key()` records nothing for a key no segment holds
  (`pmix_gds_shmem3_chains_hold()`): there is nothing for it to shadow,
  and a client that attaches later maps only what the chains hold. A
  client applies the same test once it holds a modex generation, since
  every generation it maps after that is numbered above the record.
  Before that it records every notice: one can reach it before it has
  mapped the generation holding the key, and its modex count is zero,
  the number that first generation will carry.
- When a whole generation replaces a chain, `prune_tombstones()` keeps
  only the records that still shadow a value something can read: a
  modex generation up to the record's, or a local one below its count,
  that holds the rank's key (`pmix_gds_shmem3_seg_holds()`), on a chain
  or retired and not yet released, since a read may be in it; or job
  data holding the key (`pmix_gds_shmem3_job_holds()`). A pruning that
  would drop nothing leaves the index as it is.
- So a record goes at the first whole generation after nothing it
  shadows is left on a chain. One kept for a retired generation waits
  for the next whole generation of either chain, and one against job
  data is kept for the life of the job, since job data is never
  republished.
- An index is never changed in place except by adding a record. Pruning,
  and growing one that is full (`TOMBSTONE_LOAD` records a bucket),
  build a new index and publish it in one store; the old one is retired
  (`pmix_gds_shmem3_retire()`) and freed once no read can be in it.

Putting it in
shared memory would mean a new segment, mapped by every local client,
for a few bytes per deleted key — and it would not save the step that
matters, because a client attaching after the removal has to be told
either way. Each process builds its own from the notification its server
sends (`pmix_server_notify_deleted`), and `pack_tombstones()` adds the
list to the cached job-info reply so a later arrival gets it at attach
time. Note `del_key()` drops `job->conni` for exactly that reason: the
cached reply still says the key exists.

**A tombstone carries the modex generation it was recorded at.** Job
data is written once and never re-published, so `job_fetch()` asks with
`UINT32_MAX` and a tombstone against it always applies. Modex data can
legitimately come back, so `modex_fetch()` asks with each generation's
own number as it walks, and a tombstone shadows only generations up to
the one it was made at — a key deleted and then published again in a
later fence is alive again.

**Both ends have to advance that counter, and only the server's names
anything.** `job->modex_generation` was introduced to name the next
segment, which is a server-side job — a client is told the name —
so it was documented and treated as server-only. But it is *also* what
dates a tombstone, and `del_key()` runs on the client too. A client that
left it at zero stamped every tombstone with generation zero, and
`generation <= t->generation` then held for every generation it ever
mapped: on that client the removal never expired.

Be accurate about what that cost, because the fallbacks hide most of it.
A keyed `PMIx_Get` filters the key out here, misses, and goes to the
server - which advanced *its* counter and answers correctly - so the
caller gets the right value and pays a round trip. What is genuinely
wrong is a NULL-key read that reaches the modex at all: `modex_fetch()`
drops the re-published key and `shmem3_fetch_from_job()` reports success
because the list is not empty, so nothing looks further. That needs the
local table to miss for the rank, or an explicit `PMIX_REMOTE` scope -
an unqualified NULL-key get of a rank the job data describes is answered
out of the job segment and never consults the modex. So: a real
inconsistency with a narrow blast radius, not a common wrong answer.
`advance_modex_generation()` is called from both sides now. A client
also adopts the server's number when the seg blob carries it
(`SHMEM3_SEG_GEN_KEY`), so a generation it never received - one built
for a fence it was not in - does not leave its count behind; it falls
back to advancing its own only for a server that does not send it. The
counters still only have to advance whenever their process takes on a
new generation: a tombstone is compared with the generations of the
process that made it.

Two shapes of read, two filters. A keyed lookup that finds only
tombstoned entries in a generation keeps walking rather than reporting a
hit; a NULL-key lookup — "everything this process published" — has its
result filtered per generation, bounded by the `mark` so entries from
newer generations are judged against theirs and not this one's.

`gds/hash` leaves `del_key` NULL: a delete reaches its store like any
other scope and it removes the key outright. The macro reads a NULL slot
as success.

## Gotchas

- **Never `PMIX_CONSTRUCT` data destined for shared memory.** As the file's
  own developer note says, an object constructed on the stack records
  addresses of the constructing process; shared objects must be built
  through the TMA (`PMIX_NEW(type, tma)`) so their addresses live in the
  segment. This is the single easiest way to corrupt the store.
- **Clients are read-only, and the kernel enforces it.** The server
  writes; a client maps the segment `PROT_READ` from a read-only
  descriptor it is handed - see "Who may open a segment". A client-side write is a SIGSEGV on the
  instruction that did it rather than corruption some other process trips
  over later. Do not add a client-side write path — it will not silently
  work.

  The header's `ref_count` is no longer used: readers once maintained it,
  which meant every reader opened the file for writing. The creator now
  removes the file itself, and the field stays only so the header's
  layout does not move.

  **Only the server may ever be able to write a segment.** A reader
  follows the pointers stored in it as it finds them, with no bounds
  checks - the structures are built in place, not decoded. That is
  correct only while nothing but the server can write the file, so keep
  its mode free of write bits and keep the client mapping read-only. A
  change to either - a wider mode, a group allowed to write, a client
  mapping with `PROT_WRITE` - has to be weighed against that, not just
  against whether clients still attach.

  Getting here took removing two writes a reader was making. A
  hash-table lookup used to record the table's key type, stamping one
  process's address of a `static const` into memory the others read; and
  the job segment's indices used to be minted against the process-global
  keyindex, which the client rewrote to match the server's. Both are
  gone. If you enable this on a path that still writes, you will find
  out immediately, which is the point.
- **The fixed-address contract is load-bearing.** In-segment pointers are
  only valid because client and server map at the *same* virtual address.
  Anything that changes how the address is chosen, packed, or reattached
  must keep both ends in agreement, and must preserve the
  `PMIX_ERR_TAKE_NEXT_OPTION` fallback for the address-mismatch case.
- **Size segments generously.** A segment that overflows is rebuilt at
  twice the size rather than aborting, but every rebuild is another
  full build, so the estimates still matter. Prefer raising the
  multiplier over shaving the estimates.
- **In a `PMIX_QUALIFIED_VALUE`, position says what is a qualifier.**
  Entry 0 is the value and every entry after it is a qualifier, whether
  or not the sender set `PMIX_INFO_QUALIFIER` on it. But
  `pmix_hash_store()` keeps only the *marked* qualifiers, and drops the
  rest silently, storing the value unqualified. So
  `pmix_gds_shmem3_store_qualified()` marks each one - **after** the
  xfer, because the xfer copies the sender's flags over the
  destination's. It used to mark first, which did nothing, and an
  unmarked qualifier was lost: a fetch naming it missed and an
  unqualified fetch found the value. Nothing in the library sends an
  unmarked one (`make_copy()` in `pmix_hash.c` marks them), which is why
  it went unseen. `gds/hash`'s `store_qualified` had the same order and
  the same fix. The first generation in `test_shmem3_modex_fold()`
  carries an unmarked qualifier for this reason, and
  `test_qualified_unmarked()` covers `gds/hash`.
- **`store`/`assemb_kvs_req`/`accept_kvs_resp` are `NULL` on purpose.**
  They rely on the framework macros' fallback to the local module; do not
  "complete the interface" by pointing them at half-implemented functions.
- **A dropped `job->conni` means "describe it again", never "build it
  again".** The cached job-info reply is released by every path that
  changes what a client attaching now must be told —
  `server_build_local()`, `del_key()`, `publish_session_update()`,
  `server_add_job_data()` — and `server_register_job_info()` builds the
  next one. It builds the job data only when the job chain is still
  empty; otherwise it only repacks the description. It used to rebuild
  whenever the reply was missing, and the registration segment is always
  named `jobdata`, so the second build collided with the first: the
  exclusive create removed the live file as a leftover and put the new
  segment, placed in the next arena slot, at that path. The reply then
  described the first segment's address and size at a path holding the
  second's contents (the second blob being skipped as "already
  attached", since the paths match), and the client died on its first
  fetch following a pointer into the slot it had not mapped. It took a
  client connecting after its namespace's first fence — rare enough to
  surface as an occasional `run_tests18.pl` failure on a loaded Linux CI
  runner. If you add a path that drops the reply, it needs nothing more;
  if you add one that needs the job data rebuilt, publish a new
  generation under its own name, as `server_add_job_data()` does.
- **`smdata` is NULL until its segment exists.** A job tracker is created
  by `server_add_nspace()` at `PMIx_server_register_nspace` time, long
  before `register_job_info()` builds the job segment or a client maps it
  — and a session object exists from `job_construct()` with no session
  data at all (see Sessions above; that object is the unnamed default,
  and a named session replaces it). Anything reaching `job->smdata->…` or
  `job->session->smdata->…` has to establish it is there first; a fetch
  arriving in that window is `PMIX_ERR_NOT_FOUND`, not a fault.
- **The modex half of this component went live in `9d9842e5`** — before
  that the three modex macros resolved `pmix_globals.mypeer` (pinned to
  `"hash"` on both server and client) instead of the peer they were
  given, so it was written but never reached. Anything you read claiming
  this code is dormant predates that commit. It remains the
  least-exercised code here; `contrib/dockerswarm/run-gds-tests.sh` is
  what covers it.
- **`server_store_modex_cb()` must return `PMIX_SUCCESS` for a proc blob
  it consumed.** Its natural exit is the
  unpack end-of-buffer code, and the base envelope walker reads any
  non-success return as a failure of the whole server contribution: it
  stops, and then converts the same code to success for its own caller.
  Returning it would store the first proc of each contribution and
  discard the rest, reporting success. See
  [`../base/AGENTS.md`](../base/AGENTS.md).
- **There is no key-index blob on the wire any more, and do not bring
  one back.** The server used to ship its whole dictionary in the
  job-info reply so the client could renumber its own to match
  (`pack_server_keyindex_info()` / `unpack_srv_kindx_info()` /
  `client_update_global_keyindex_if_necessary()`, about 600 lines). It
  existed because the indices in a segment were minted against the
  *server's global* keyindex, which the client had no reason to agree
  with. Each segment carrying its own index removes the requirement
  rather than satisfying it, so all of that is gone - along with a
  parser that had to be told how many elements it had actually filled,
  and a merge that destructed and rebuilt `pmix_globals.keyindex`
  wholesale. If you find yourself needing to reconcile two dictionaries
  across a process boundary, put the index next to the data instead.

## Things that look like bugs and are not

Recorded so the next review does not re-derive them.

- **`PMIX_RELEASE(x)` sets `x` to `NULL`** when the refcount reaches
  zero — the assignment is inside the macro, in both the debug and the
  default definition. So `cache_connection_info_for_job_shmem3()`
  releasing `job->conni` on its error path does not leave a dangling
  pointer for the next `register_job_info()` to copy from, and
  `newkval()`'s `PMIX_RELEASE(kv); return kv;` returns `NULL` rather
  than the block it just freed. Both read like defects and are not.
- **`modex_fetch()` reports `PMIX_ERR_NOT_FOUND` after a *successful*
  NULL-key read of the current generation** — it falls through to
  `rc = PMIX_ERR_NOT_FOUND` on the way to walking the older ones, and
  when the chain holds only the current generation (the ordinary case)
  that is what it returns. Harmless only because `shmem3_fetch_from_job()` ends with
  `if (0 == pmix_list_get_size(kvs)) ... else rc = PMIX_SUCCESS;`, which
  overrides it. Fragile, but not currently wrong: if you ever make that
  final check narrower, fix this first.
- **`assign_module()` keeps its default bid for a `PMIX_GDS_MODULE` that
  splits to nothing.** The comment says so and the code agrees, but only
  because `PMIx_Argv_split()` returns `NULL` — not an empty array — for
  `""` or `",,,"`, and the `NULL == options` arm breaks out before
  `specified` is set. Covered by `test/unit/gds_datastore`.
- **`get_local_job_data_info()` checks `darray->type` itself rather
  than through `pmix_gds_base_info_array()`.** Every store-side
  `*_INFO_ARRAY` site goes through the shared check (see "Check the
  shape" in [`../AGENTS.md`](../AGENTS.md)); this one is different
  because it probes element zero of **every** data array, whatever its
  key, looking for a session id, and only counts the others. It reads
  an element only once the type is `PMIX_INFO`. `test/unit/gds_datastore`
  covers an array of another type whose leading bytes spell
  `pmix.session.id`.

## Testing

`shmem3` gets **no coverage at all on macOS** — `configure.m4` gates it on
a 64-bit, non-Apple host, with no `|| test "$pmix_testbuild" = "1"` escape,
so it is not even compiled there. A change made on a Mac has not been
compiled until it has been built on Linux.
`contrib/dockerswarm/run-gds-tests.sh` is the suite that does that and then
exercises it: server and clients on `shmem3`, clients forced onto
`hash` with `PMIX_MCA_gds_shmem3_force_client_attach_failure`, and
cross-node fetches that reach the modex.

`test/unit/gds_datastore` covers the *framework* contracts this component
has to honor — notably the modex callback contract above — but runs against
whichever module is assigned, which on a developer's Mac is `hash`.

Its last case, `test_shmem3_job_segment()`, is the exception: it asks
`pmix_gds_base_assign_module()` for `shmem3` by name and, when it gets
it, drives this component end to end in one process — register an nspace,
build the job and session segments through `PMIX_GDS_REGISTER_JOB_INFO`
against a peer bound to this module, read a job-level key and the whole
job back out of the segment, and deregister. Where the component is not
available it prints `SKIP` and passes, so the case is honest on macOS
rather than absent.

`test_shmem3_reply_refresh_keeps_job_segment()` builds a job's segments,
withdraws a key (which drops the cached reply), and asks for the reply
again: the second one must name the job segment exactly once. Against
the unfixed component it names it twice — the two colliding segments
above.

`test_shmem3_modex_outgrows_estimate()` stores a contribution whose first
blob holds one key and whose second holds thousands, so the segment sized
from them is too small. It checks that the rebuild stores every key and
that the next generation still builds behind it.

`test_shmem3_modex_fold()` stores 2K + 1 generations and checks the
chain stays at K and still answers as the whole history would; see
"Bounding the chains". The client half - admission, giving up a chain -
needs a client, and is not covered in one process.

That is as far as one process goes: a fence, a client attach at a fixed
address, and every cross-node path still belong to `run-gds-tests.sh`. But the segment build itself, and the malformed
job-level input that reaches it, now run in `make check` on Linux.
