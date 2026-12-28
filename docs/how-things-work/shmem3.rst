The Shared-Memory Datastore: ``gds/shmem3``
===========================================

This document describes the shared-memory datastore — how a PMIx server
builds job, session and modex data *inside* an ``mmap``'d segment, how
every local client reads that same segment in place, how data that
cannot be overwritten is nevertheless updated, and why none of it takes
a lock. It closes with a step-by-step walk of ``PMIx_Get``, from the
public entry point through the pre-computation the library does before
it looks anything up, to the read of the shared segment itself, naming
each thread shift along the way.

It is a companion to :doc:`modex`, which follows a value from
``PMIx_Put`` to the aggregated result; this one is about where that
result *lives*. For a contributor-facing orientation inside the code,
``src/mca/gds/shmem3/AGENTS.md`` covers the component directory and
``src/mca/gds/AGENTS.md`` the framework around it.


The Problem
-----------

A node running many processes of the same job holds the same job data
in every one of them. With the ``hash`` datastore, each client unpacks
the job-level blob its server sends and builds its own hash tables from
it; the modex is worse, because after a collecting fence every local
client holds a full copy of what every process in the job published. On
a fat node that is the largest single block of memory PMIx holds,
replicated once per rank, and every byte of it was unpacked and stored
per rank as well.

``shmem3`` removes both costs at once. The server builds the *actual*
``pmix_list_t``, ``pmix_hash_table_t`` and ``pmix_kval_t`` structures
inside a shared-memory segment, and each local client maps that segment
**at the same virtual address** the server used. N clients then share
one physical copy, and a client's "store" of job data is an ``mmap``
rather than an unpack-and-rebuild.

Two consequences drive everything else in this document:

* Because the structures are read *in place*, the two ends share a
  **memory layout**, not a wire format. Any disagreement about the size
  or shape of those types repoints every field a reader touches.
* Because a segment is mapped by processes the writer does not control,
  **a segment a client can see is never written again**. Updating data
  therefore means publishing a *new* segment, not editing an old one —
  which is what the chains described below exist for, and what makes
  lock-free reading possible.


Scope and Roles
---------------

* The **server** is the sole writer. It creates each segment, allocates
  the structures in it, fills them, and only then makes it readable.
* A **client** is a reader. It maps segments its server describes to it
  and reads them; it maps the whole segment read-only, so this is
  enforced by the MMU rather than assumed.
* A PMIx server is also a client of itself — ``pmix_globals.mypeer`` has
  its own datastore module — but that module is pinned to ``hash``, so a
  server's *own* ``PMIx_Put``/``PMIx_Get`` traffic does not go through
  a segment. What goes through a segment is the data the server holds
  *on behalf of its local clients*.

Where the code lives:

.. list-table::
   :header-rows: 1
   :widths: 30 70

   * - File
     - Contents
   * - ``src/util/pmix_shmem.[ch]``
     - Segment create/attach/detach/protect, the segment header and its
       layout stamp; who maps a segment writable, and who removes it.
   * - ``src/util/pmix_vmem.[ch]``
     - Locating a free address range, and reserving one.
   * - ``src/mca/gds/shmem3/gds_shmem3.h``
     - The trackers, the ``sm*_data_t`` structures that live *in* a
       segment, the layout ID.
   * - ``gds_shmem3.c``
     - The TMA allocator, segment placement/creation/attach, the arena,
       the seg-blob pack/unpack, the module entry points.
   * - ``gds_shmem3_store.c``
     - Writing job and session data into a segment through the TMA.
   * - ``gds_shmem3_fetch.c``
     - The read side: ``pmix_gds_shmem3_fetch()`` and the chain walks.
   * - ``gds_shmem3_utils.c/.h``
     - Tracker lookup, the chain publish/head primitives, per-segment
       status helpers.


When ``shmem3`` Is Selected
---------------------------

Two gates must both pass.

**Build gate** (``configure.m4``). The component is compiled only on a
64-bit, non-Apple host that has ``memfd_create()`` and the file seals.
It depends on a large virtual address space, on the
``/proc/self/maps``-based hole finder, and on sealed memfds for its
segments, so on macOS or a 32-bit target it is not built at all. A
change made on a Mac has not been compiled until it has been built on
Linux.

**Runtime gate** (``component_query`` and ``init``). Even where built,
the component disqualifies itself (priority ``0``) if
``/proc/self/maps`` is not accessible. In a server or launcher, its
``init`` then makes, maps and seals a one-page segment
(``pmix_shmem_probe()``) - a client or tool only maps what it is handed,
so it does not; where that fails
- a kernel without the seals, or a sandbox that blocks memfd or
``/proc`` - the module is not used at all, and job data is kept in
``hash``. There is no unsealed way to hand out a segment. Otherwise it
bids priority **20**, against ``hash``'s 10, so it wins by default.

``assign_module`` bids 20 normally, **100** when the caller named
``PMIX_GDS_MODULE="shmem3"``, and **0** when the caller named some other
module. The server lists the modules it offers, by *name*, to each
client it forks in ``PMIX_GDS_MODULE70``, so client and server agree by
name. ``PMIX_GDS_MODULE``, which releases before v7.0 read, leaves
``shmem3`` out: none of them has it, and some fail their init over a
module they do not have.

The module deliberately leaves ``store``, ``assemb_kvs_req`` and
``accept_kvs_resp`` ``NULL``. The framework macros detect the ``NULL``
slot on a non-``hash`` module and route those operations to the local
server's own module: ``shmem3`` owns the bulk job/modex data path, and
individual put/get traffic falls back. ``cache_job_info`` likewise
returns ``PMIX_ERR_NOT_SUPPORTED`` — unlike ``hash``, ``shmem3`` does not
pre-cache, it builds the segment lazily inside ``register_job_info``
when the first client connects.


The Name and the Stamp
----------------------

The version suffix in ``shmem3`` is load-bearing. A client selects its
module by name, so a client from an older release that recognizes the
name will map the segment — whatever the segment now contains. Since
what is shared is a memory layout, a change to ``pmix_object_t`` or to
anything derived from it silently repoints every field an older peer
reads, and the observed failure is a segfault a long way from the change
that caused it. So each generation *replaces* its predecessor: when the
layout changes, the number is bumped, older peers no longer recognize
the name, and ``hash`` — which never disqualifies itself — wins for them.
The component has been renamed twice for exactly this reason.

Renaming guards *released* peers. It cannot guard two builds that both
call themselves ``shmem3`` and still disagree, and the most common such
case needs no code change at all: ``--enable-debug`` adds
``obj_magic_id`` to the front of ``pmix_object_t`` and two fields to the
back, so a debug build and a default build of the same commit disagree
by 24 bytes in the base class alone.

Every segment therefore carries a **layout stamp** in its header:

.. code-block:: c

   #define PMIX_GDS_SHMEM3_LAYOUT_ID                                     \
       ((uint32_t)(                                                      \
           PMIX_GDS_SHMEM3_LAYOUT_VERSION                                \
         +   3u * (uint32_t)sizeof(pmix_object_t)                        \
         +   5u * (uint32_t)sizeof(pmix_list_t)                          \
         /* ... one term per type that lives in a segment ... */         \
       ))

It is **computed, not maintained** — a hand-maintained version number is
one somebody has to remember to bump — and the distinct prime
multipliers keep a growth in one type from cancelling a shrink in
another. ``pmix_shmem_segment_attach()`` refuses a segment whose stamp
differs, returning ``PMIX_ERR_NOT_SUPPORTED``; ``shmem3_attach()`` turns
that into ``PMIX_ERR_TAKE_NEXT_OPTION`` and the client asks to move to
``hash``, which the server allows only while no client of the namespace
is reading ``shmem3`` (see `When an attach fails`_).

The header that holds the stamp is fixed-width and free of any
class-derived type or debug conditional, on purpose: a stamp that can
itself shift cannot detect a shift.


Anatomy of a Segment
--------------------

A segment is a sealed memfd, mapped ``MAP_SHARED``. Its layout::

    +--------------------------------------------------+  <- hdr_address
    | pmix_shmem_header_t                              |
    |   (unused), magic, layout_id                     |
    |   ... padded out to a page boundary ...          |
    +--------------------------------------------------+  <- data_address
    | shared_{job,session,modex}_data_t                |
    |   <the roots: lists, hash table, key index>      |
    +--------------------------------------------------+
    | everything those roots point at, carved out      |
    | of the same segment by the bump allocator        |
    |                                                  |
    |                        ...                       |
    +--------------------------------------------------+

The header is deliberately outside the data region. It carries the
layout stamp, and a field once used for a shared reference count, kept
so the layout does not move.

**Only the server writes a segment, once, and then no one can.**

* The server creates the segment as a sealable memfd. A memfd has no
  name in any directory, so there is nothing anyone can open. The server
  maps it read-write through its writable descriptor, and opens a
  second, read-only one by reopening the first through ``/proc``.
* The server writes the segment, then seals it before anyone is told of
  it: it remaps its own view read-only, adds the seals that forbid
  writing, growing, shrinking and further sealing, and closes the
  writable descriptor. From then on the kernel refuses every write to
  the segment, every writable mapping of it and every resize, through
  any descriptor - the server's included.
* A client is handed a copy of the read-only descriptor in the message
  that describes the segment, over the local socket. It maps the segment
  read-only from it, at the fixed address, and closes it. Only a sealed
  segment is ever handed out.
* So a client can read a segment and do nothing else with it. That
  holds even for a process that reopens the memfd for writing - as one
  of the server's own user can, or root: the seal does not depend on
  modes or on who the process is.
* **The server's own user, and root, can read every segment.** A
  process allowed to inspect the server - one of its user, or root - can
  reach the server's descriptors through ``/proc/<pid>/fd`` and read
  every segment the server holds, of every job. The kernel stops a
  process of any other user. ``test/unit/shmem3_segment_access`` shows a
  client of the server's user doing this, and the seal holding.
* A client checks that a segment is sealed before it maps it, and
  declines one that is not.
* The writable mapping the server builds a segment through is not
  inherited by a child it forks (``MADV_DONTFORK``): a child holding one
  until it execs would keep the seal from being added. A seal that
  cannot be added is undone whole - the server's mapping is made
  writable again - and the segment is not published.
* The server hands a descriptor only to a peer the access rule admits. A
  peer that is not handed one asks the server, where the rule is applied
  (see :doc:`/hosts/access-control`).
* Only the local socket carries descriptors, so only a peer there uses
  ``shmem3``. A client of an earlier release, which connects over TCP, is
  given another datastore, and is refused if its namespace is already on
  ``shmem3``.
* A segment lives as long as a mapping or a descriptor holds it - one in
  a message not yet read included. When the server drops a segment it
  closes its descriptor; a client that still has it mapped keeps a valid
  mapping. That is what lets one generation of a segment be handed off
  while readers are still on it.
* The server holds one descriptor per live segment.

.. important::

   The ``size`` a client must attach with is the **mapped footprint** —
   the value the creator's handle carries once the segment is sealed,
   which is ``pmix_shmem_utils_segment_footprint()`` of the data it
   holds, not the size of the data. Pass the smaller number and the mapping ends
   a page short of the data region, which nothing can detect until a
   reader faults on the tail. That is why the creator's ``shmem->size``
   goes on the wire.


The allocator
^^^^^^^^^^^^^

Everything in a segment is allocated by a **bump allocator**, the
``pmix_tma_t`` ("temporary memory allocator") wired up in
``gds_shmem3.c``. ``PMIX_NEW(type, tma)`` and the ``pmix_tma_*``
routines carve from the next free address and advance it, 8-byte
aligned; ``free`` is a **no-op**.

The allocator is not in the segment. It is in the server's own memory,
and exists only while the server builds the segment: it is released when
the segment is published or given back. An object in the segment records
its allocator's number, which means nothing to a client, and no class
descriptor. Its constructors run when it is built; no destructor ever
runs, since everything in a segment goes when the segment does.

So **a segment holds no address outside the job's own segments**. The
pointers in it lead to other parts of the job's segments, and nothing in
it refers to the server's heap, its stack or its code.
``test/unit/shmem3_segment_words`` checks that, word by word, for a
segment of each kind.

Two properties are easy to undo by accident:

* **Every block carries a 16-byte header** immediately ahead of the
  address handed out — the extent plus a magic. Its *only* consumer is
  ``tma_realloc()``, which needs the old size to know how much to copy.
  Nothing in the segment is reached by walking allocations, so this is
  not part of the shared layout. It must stay a multiple of 8, or every
  object in the segment is misaligned. It replaced a side hash table
  mapping address to extent, which cost two heap allocations and a
  pointer-keyed hash insert on *every* allocation and only ever grew.

* **Nothing zeroes a block, and nothing needs to.** A bump allocator
  only hands out space no caller has touched, and
  ``pmix_shmem_segment_create()`` makes a new memfd and ``ftruncate``\ s
  it from empty — so every page of a fresh segment reads as zero. A
  memfd is always new: its name is only a label, so nothing an earlier
  run left behind can be picked up.

A segment is made before it is known what it will hold, from a generous
estimate, and cut to what was allocated in it just before it is sealed.
So the size of a published segment is the size of what is in it, however
large the estimate was.

A segment never grows. When a build overflows its segment, the
allocation fails and the allocator marks the build as out of room. Every
segment the server builds is unpublished while it is written, so its
owner gives the segment back and builds it again at twice the size or
more, until it fits or has filled the largest segment allowed. An
estimate above that largest size is built at that size: only data that
really does not fit is refused. That holds for every kind: job, session,
modex and local data. The estimates still matter: each rebuild is another
full build.

What is allocated counts, used or not. A modex segment's key index is
sized for as many keys as the first rank's data could hold, which can take
several times the space of that data. The unused part takes no memory, but
it is part of the segment's size and counts toward the largest allowed.

.. warning::

   Never ``PMIX_CONSTRUCT`` an object destined for shared memory.
   An object constructed on the stack records addresses of the
   constructing process; shared objects must be built through the TMA
   (``PMIX_NEW(type, tma)``) so their addresses live in the segment.
   This is the single easiest way to corrupt the store.


The four kinds of segment
^^^^^^^^^^^^^^^^^^^^^^^^^

.. list-table::
   :header-rows: 1
   :widths: 14 26 60

   * - ID
     - Root structure
     - Holds
   * - ``JOB``
     - ``shared_job_data_t``
     - ``local_hashtab`` (all job-level and per-rank job data),
       ``nodeinfo`` and ``appinfo`` lists, and the segment's key index.
   * - ``SESSION``
     - ``shared_session_data_t``
     - ``sessioninfo`` and ``nodeinfo`` lists for the session. Shared
       between every job in that session.
   * - ``MODEX``
     - ``shared_modex_data_t``
     - ``hashtab`` holding one collecting fence's aggregated result (every
       process's ``PMIX_REMOTE`` and ``PMIX_GLOBAL`` data), and the
       segment's key index.
   * - ``LOCAL``
     - ``shared_modex_data_t``
     - what the server's own clients committed since the previous local
       generation: ``hashtab`` holding what they put at ``PMIX_LOCAL``,
       ``globaltab`` what they put at ``PMIX_GLOBAL``, and the segment's
       key index, which both tables share. See `Local data`_.

Each is placed, created and attached by
``shmem3_segment_create_and_attach()``, and each is filled through an
allocator of its own: an allocation is always made against the segment
the object will live in.


Hash tables here are keyed by rank
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Both ``local_hashtab`` and the modex ``hashtab`` hold **one element per
rank**. ``pmix_hash_store()`` looks up a single ``pmix_proc_data_t`` for
the rank and hangs that rank's values off it in a pointer array; the
values are not table elements. Job-level keys all share the one element
belonging to ``PMIX_RANK_WILDCARD``.

That makes two different numbers matter when pre-sizing a segment, and
they are not interchangeable — the *element* count sizes the table and
the per-rank structures, while the *key/value pair* count sizes the
stored values and the key index. Feeding the pair count into the table
is the original bug in this arithmetic: a 32-rank job built a table with
tens of thousands of elements.

The sizing code asks the code that spends the memory rather than
restating it. Four entry points exist for that, each living beside what
it describes:

.. list-table::
   :header-rows: 1
   :widths: 45 55

   * - Ask
     - For
   * - ``pmix_hash_table_sizeof_storage(n)``
     - the element array ``pmix_hash_table_init(ht, n)`` allocates
   * - ``pmix_hash_sizeof_proc_storage()``
     - one rank's per-proc object and its two pointer arrays
   * - ``pmix_keyindex_sizeof_storage(nkeys)``
     - a key index sized for ``nkeys``
   * - ``pmix_hash_sizeof_key_entry(len)``
     - one newly registered key

Do not open-code any of them here. And whatever is put in a segment must
be in that segment's estimate *before* it is put there: the allocator
cannot grow, so an index that rehashes runs off the end of the segment,
and the whole build is done again at twice the size. That is correct,
but it costs a second build every time.


Every segment carries its own key index
---------------------------------------

Inside the datastore a key is not a string but an integer (see
:doc:`modex`, "The Key Index"). In a shared segment that integer
crosses a process boundary: the server writes it, every local client
reads it. The two ends agree in two different ways, and only one of them
needs anything stored in the segment.

* **Reserved attributes agree by construction.** Their ids come from the
  generated dictionary and are pinned in ``contrib/dictionary_ids.txt``
  precisely so that they are the same in every process and every
  release. Nothing has to be carried, so nothing is: ``lookup_key()``
  resolves any id below ``PMIX_INDEX_BOUNDARY`` against the
  process-global index instead.

* **Non-reserved keys do not agree.** A key the Standard does not define
  is numbered on first encounter, in an order that depends on what
  arrived and when. Those go in the segment's own index, beside the data
  they describe, where they only have to be consistent within that one
  segment — which they are, because exactly one process writes it.

So ``job->smdata->keyindex`` and ``job->smmodex->keyindex`` are allocated
in their segments through the segment's TMA and hold the non-reserved
keys only. A private index numbers from ``PMIX_INDEX_BOUNDARY`` upward,
so the id itself says which half it came from.

.. important::

   A client maps the segment read-only, so a reader must reach these
   only through the non-registering lookups — ``pmix_hash_find_key()``,
   or ``pmix_hash_lookup_key()`` with a known index. Registering on a
   lookup would mean a reader writing into the segment, and a key that
   was never stored cannot be found anyway.

This replaces an earlier scheme in which the server shipped its whole
key index in the job-info reply and the client renumbered its own global
index to match. Putting the index next to the data removes the
requirement rather than satisfying it; there is no key-index blob on the
wire any more, and it should not come back. If you find yourself needing
to reconcile two dictionaries across a process boundary, put the index
next to the data instead.


The Fixed-Address Contract
--------------------------

In-segment pointers are stored raw. They are valid in a client only
because the client maps the segment at the **same virtual address** the
server used, so no fix-up is needed on attach. The server packs, per
segment, a *seg blob* naming the backing path, the mapped size, and the
header address, and the client maps there.

Choosing an address that a *different* process can also obtain is the
hard part.

Placement
^^^^^^^^^

``pmix_vmem_find_hole()`` parses ``/proc/self/maps`` and locates the
biggest hole in the address space. Two refinements matter:

* **Not the midpoint.** ``VMEM_HOLE_BIGGEST`` aims at the middle of the
  biggest hole, and hwloc and Open MPI — which share this routine's
  ancestry — aim there too. That convergence is exactly what makes an
  address picked in one process likely to be taken in another.
  ``VMEM_HOLE_BIGGEST_OFFSET`` (the ``offset_placement`` parameter, on
  by default) lands a **quarter** of the way in instead: far from the
  crowded midpoint, far from the populated region near the binary, and
  still deep inside tens of terabytes of empty space. Placing at the
  *top* of the hole was tried first and failed immediately — the top of
  that hole is the underside of the executable's load address, where
  ASLR moves things most and where the heap grows.

* **Scattered by namespace.** Deterministic placement is what lets a
  server and its clients agree on an address without exchanging one, but
  it also makes two things that have no reason to agree land on top of
  each other — concurrent jobs on a node being exactly that. The address
  is therefore displaced within a window by a scatter value derived from
  hashing the namespace (FNV-1a): identical for every process of one job,
  different between jobs. The independent-placement path mixes in the
  segment id and the retry count as well, so a job's three segments are
  not all aimed at one address and a retry does not keep naming the
  address it just lost.

The scan itself is not the expensive part, and this is recorded so the
suspicion is not re-derived: measured cost is about **0.17 µs per VMA**,
essentially linear (16 VMAs → 5 µs; 2016 → 345 µs). A PRRTE daemon
carries about 72 VMAs, so the scan costs it roughly 15 µs, under 1% of
the per-segment cost. Caching a hole would trade that for a stale-address
failure mode on a path whose whole correctness rests on client and server
agreeing about an address.

The address-space arena
^^^^^^^^^^^^^^^^^^^^^^^

A client attaches the **job** segment during ``PMIx_Init``, when its
address space is nearly empty. It attaches a **modex** segment at a
*fence*, by which time it has loaded an MPI stack, opened components,
grown arenas and registered fabric memory. The server picks both
addresses from its own map. The first attach almost always works; the
second is a gamble, and openpmix#4156 was that gamble lost — about one
run in 25 on a four-node job, taking every rank on a node at once.

The fix is to stop asking. At ``register_job_info`` time the server
calls ``arena_reserve()``, which claims **one contiguous range** — the
job segment's footprint plus one slot per modex generation that can be
live at once — using ``pmix_vmem_reserve()``, an inaccessible
``PROT_NONE`` mapping that commits no memory and costs one VMA. The
range travels to clients on every seg blob, and each client claims the
same range inside ``PMIx_Init``, the one moment it reliably can. Every
later mapping is then ``MAP_FIXED`` over ground the process already
holds (``PMIX_SHMEM_MAP_OVER_RESERVATION``), which cannot lose a race.

Four things about it are load-bearing:

* **Carve by the footprint, not the requested size.** A segment maps a
  page of header ahead of its data. Carving to the requested size
  overlapped each segment with the next by one page, and the next
  ``MAP_FIXED`` silently replaced it.
* **Detach restores the reservation.** ``pmix_shmem_segment_detach()``
  re-maps ``PROT_NONE`` over an in-arena range rather than unmapping it,
  or the first released segment would punch a hole in the arena for
  something else to take.
* **A modex generation holds its slot for as long as it is readable**,
  which is not just until the next one arrives. ``arena_alloc_modex()``
  therefore reads occupancy off the live segments — the build slots,
  every published generation, and every retired generation a read may
  still be in — and takes the lowest free slot. It gives back what it
  can first (``pmix_gds_shmem3_reclaim()``). Deriving it rather than
  keeping a tally means no path that releases a generation can leave
  the accounting stale.
* **Local generations take their slots from the same pool.** The
  occupancy scan covers both chains, so a local generation and a modex
  generation never share a slot, and twice ``arena_modex_slots`` are
  reserved. A job that runs many fences, each adding a little data,
  fills slots from both chains; MPICH's start-up does exactly that, and
  ``examples/get_scope`` runs that pattern. With each chain held to
  ``max_generations``, the default of one slot more than that is enough
  for a full chain and the generation being built.
* **The session segment is deliberately outside the arena.** A session's
  segment is held by jobs other than the one that built it, while
  ``job_destruct()`` unmaps the arena wholesale, so a session placed
  inside it would go away under a live holder.

A generation whose estimate is larger than a slot is still built in one
first, when its data is likely to fit.

If the arena cannot be reserved, or a generation does not fit its slot,
every segment places itself independently exactly as before — degraded,
never broken.

When an attach fails
^^^^^^^^^^^^^^^^^^^^

``shmem3_attach()`` turns "could not map at the required address" and
"layout stamp does not match" alike into **``PMIX_ERR_TAKE_NEXT_OPTION``**.
That propagates up unchanged to ``fallback_to_hash()`` in
``src/client/pmix_client.c``: the client switches to ``hash`` and reports
it with ``PMIX_GDS_FALLBACK_CMD``.

A namespace has one datastore, which every client of it uses, so the
server's answer depends on the namespace's other clients:

* The server records, for each client, the datastore its job data went
  out in. A client puts the namespace's datastore *in use* the first time
  it sends any command other than the job-data request, a hash report or
  an abort, holding job data in that datastore.
* While ``shmem3`` is not in use, a hash report switches the namespace to
  ``hash``, and the client is sent its job data again in that format.
  Every other client that reports hash is then sent the same.
* Once ``shmem3`` is in use, a hash report is refused. The client's
  ``PMIx_Init`` fails, and it prints a help message saying why.
* A client whose job data went out in ``shmem3`` before the namespace
  switched reads data the server no longer updates. On its next command
  other than an abort, the server closes its connection, prints a help
  message, and handles the close as the loss of the client, which tells
  the host.

So when every client on a node fails to map, which is the usual case,
since they share the cause, the job runs on ``hash``. When only some do,
the job fails, and the help messages say to set ``PMIX_MCA_gds=hash`` for
every process of the job. The details are in "One datastore per
namespace" in ``src/mca/gds/AGENTS.md``.

**That switch exists only at init**, and the distinction is carried
explicitly rather than inferred. ``PMIx_Init`` can switch because it
re-requests its job data and the server can re-register it in another
module's format. Nothing that arrives *afterwards* can: a completed modex
cannot be re-delivered in ``hash`` format without a new wire command, and
an update to job or session data arrives on a one-way notification with
no re-request behind it at all.

So each of the three deliveries into
``client_connect_to_shmem3_from_buffi()`` names which kind it is —
``PMIX_GDS_SHMEM3_ATTACH_INIT`` for the job-info reply,
``PMIX_GDS_SHMEM3_ATTACH_UPDATE`` for a modex generation or an update —
and the failure path keys off that:

* **INIT** drops the job tracker and lets ``PMIX_ERR_TAKE_NEXT_OPTION``
  propagate, because nothing will read that tracker again.
* **UPDATE** clears only the failed segment's status, keeps everything
  the client has been reading since ``PMIx_Init``, and swallows the
  status. The client misses on whatever that one segment held, and the
  miss goes up to the server like any other.

That test used to be on the *segment id* — sparing the modex and nothing
else — so a session update that failed to map dropped the whole job
tracker, and with it the job and session segments the client had been
reading since ``PMIx_Init``. That is openpmix#4156 reached by a
different delivery.

``test/unit/update_attach_fail`` holds it, and has to ask with
``PMIX_OPTIONAL`` to do so: an ordinary ``PMIx_Get`` misses locally,
goes up to the server and is answered correctly, so the only visible
cost is a round trip per lookup — which is exactly how a defect like
this survives.

Keeping the tracker is only half of it, though, and the other half is
not a slower answer but a **wrong** one. An update publishes a segment
carrying the values that *changed*, and ``job_fetch()`` stops at the
newest segment holding the key. A client that could not map that
segment therefore does not miss: the older segment is still on its
chain and still answers, with the value the new one was published to
replace, ``PMIX_SUCCESS``, for the rest of the run — while every peer
that did map it reads the new value. So a refused delivery marks that
realm ``chain_incomplete`` and the realm declines locally until a
delivery completes with nothing refused. Declining turns the silent
wrong answer back into the miss the paragraph above describes, and the
server answers it correctly.

One caller sees that as a failure rather than a round trip, and it is
worth knowing which. ``PMIX_OPTIONAL`` says "do not ask the server", so
a request carrying it against a realm that is declining has nowhere to
be answered from and returns ``PMIX_ERR_NOT_FOUND``. That is the honest
answer — the process genuinely cannot answer without asking — but a
caller that uses ``PMIX_OPTIONAL`` as a cheap presence test will see a
key it had before appear to vanish, until a delivery completes with
nothing refused and the realm answers locally again.

Clients are read-only, and the MMU enforces it
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

A client maps the whole segment read-only, its header page included,
from the read-only descriptor it was handed. A client-side write is then
a SIGSEGV on the instruction that did it, rather than corruption some
*other* process trips over later. The client cannot make the mapping
writable either: the segment is sealed (see `Anatomy of a Segment`_).

Nothing needs the header to be writable. It once held a reference count
that readers maintained; that field is unused now. As the last step of
attaching, a client still calls ``pmix_shmem_segment_protect_data()``,
which makes the data region read-only. For a mapping that is read-only
already, it changes nothing.

Getting here required removing two writes a reader was making: a
hash-table lookup that recorded the table's key type, and the job
segment's indices being minted against the process-global key index that
the client then rewrote to match the server's. Both are gone. Do not add
a client-side write path; it will not silently work.


How Data Is Written
-------------------

What a segment may hold
^^^^^^^^^^^^^^^^^^^^^^^

A segment holds every value type. A reader follows the pointers in a
stored value at the address the server wrote them, so everything a stored
value reaches is copied into the segment through the segment's
allocator, at every depth of every container: arrays of values, info,
key-values, apps, pdata, queries and arrays of arrays.

Three types cannot be copied with that allocator as they are:

* ``PMIX_PROC_CPUSET`` and ``PMIX_TOPO`` hold hwloc objects, which hwloc
  allocates itself. In a segment they are stored *flat*: a cpuset as its
  list-format string (``0-3,8``), a topology as its XML export, with the
  source ``PMIX_HWLOC_FLAT_SOURCE``. A reader's copy out of the segment
  rebuilds the hwloc object in its own memory, so ``PMIx_Get`` returns
  the type that was put. A topology is rebuilt, from its XML, on every
  read.
* ``PMIX_DATA_BUFFER`` is copied byte for byte into the segment, and
  copied out by a routine that only reads it, since a reader maps the
  segment read-only.

A ``PMIX_POINTER`` value is stored without its pointer, and an array of
them with no elements: an address in the server means nothing to a
reader. ``PMIx_Get`` returns the value with a ``NULL`` pointer, as it does
from ``gds/hash``, whose values are packed on their way to a client.

A flat cpuset or topology exists only inside a segment. Routines that
need a live hwloc object (pack, print, compare) refuse one rather than
read the string as an object.

Job and session data
^^^^^^^^^^^^^^^^^^^^

The first client of a namespace to connect drives
``register_job_info``, and the server does the following, all on the
progress thread:

#. ``fetch_local_job_data()`` asks for a complete copy of the job-level
   information the host registered.
#. ``get_local_job_data_info()`` packs it to measure it, producing both
   the element count and the key/value count discussed above.
#. ``merge_own_session_array()``: if the host registered the job's
   session before this first job, that description is held, waiting for
   a segment. The job's own ``PMIX_SESSION_INFO_ARRAY`` is merged into
   it now, so the build writes both. Where both name a key, the job's
   value is the one kept, as it is wherever a session is described
   again.
#. ``prepare_shmem3_stores_for_local_job_data()`` reserves the arena and
   creates the job (and, if the job named a session, session) segments
   at the computed sizes.
#. ``pmix_gds_shmem3_store_local_job_data_in_shmem3()`` walks the fetched
   list and writes it through the segment's TMA. It recognizes
   ``PMIX_APP_INFO_ARRAY``, ``PMIX_NODE_INFO_ARRAY``,
   ``PMIX_PROC_INFO_ARRAY`` and ``PMIX_SESSION_INFO_ARRAY`` and routes
   each to its own store; anything else is a plain job-level key stored
   into ``local_hashtab`` under ``PMIX_RANK_WILDCARD``, against the
   segment's own key index.
#. If either segment ran out of room, ``release_registration_build()``
   gives both build slots back (and the arena the attempt reserved), and
   the two steps above run again with the full one twice the size. Any other
   failure gives the slots back too, and leaves the job's tracker in
   place, so the next client to connect builds again.
#. ``publish_registration()`` marks the segments ``READY_FOR_USE`` and
   **publishes** them (below). The job's goes first: a client told about
   the session before the job would find a job tracker with nothing in
   it.
#. ``cache_connection_info_for_job_shmem3()`` packs ``job->conni`` — the
   namespace name, a seg blob per published job segment, the tombstone
   list, and a seg blob per published session segment. That buffer is
   cached and copied into the reply for every later client, so the work
   above happens once per namespace.

On the client, ``store_job_info`` is simply
``client_connect_to_shmem3_from_buffi()``: unpack each seg blob, attach
if not already attached, publish locally. That runs on the client's
progress thread during ``PMIx_Init``.

Modex data
^^^^^^^^^^

A fence result carries every participant's data, this server's own
clients' included. Their blobs (flagged ``PMIX_GDS_MODEX_OWN`` by the
walker) are not stored: this server's ``gds/hash`` store holds their data,
current, at every scope, and nothing would read the copy - a reader on
this node reads them from the local chain (below), and a reader on
another node reads its own server's modex. A result carrying only this
server's ranks builds no generation.

``server_store_modex`` delegates to the base envelope walker
(``pmix_gds_base_store_modex``) with ``server_store_modex_cb()`` as the
per-proc callback. Each modex gets a **new segment**, one per
generation:

* An empty build slot means this blob starts a generation. If a
  generation is already published, the counter advances first — it names
  the segment (``modexdata.<generation>``), so successive
  generations do not collide, and it dates tombstones.
* ``get_modex_sizing_data()`` estimates the segment from the blob, the
  segment is created and attached, and ``modex_smdata_construct()``
  builds the hash table and key index inside it.
* Each unpacked ``pmix_kval_t`` is stored into that table against *that
  segment's* key index.
* A ``NULL`` blob means the walker is done: the generation is marked
  ``READY_FOR_USE`` and published.

A finished generation is never written again. Writing a second modex
into the first one's segment is not a latent problem but a prompt one:
the segment was sized from the payload that created it and the allocator
behind it cannot grow, so a larger second modex overran it and aborted
the server — taking the daemon, and the job, with it.
``examples/modex_twice.c`` reproduces that from four nodes up.

The handoff is safe because dropping the server's handle closes only the
server's descriptors: a client that still has the segment mapped keeps a
valid mapping, and one that has not yet read the message describing it
gets the descriptor that message carries.

.. note::

   ``server_store_modex_cb()`` must return ``PMIX_SUCCESS`` for a proc
   blob it consumed. Its natural exit is the unpack end-of-buffer code,
   and the base envelope walker reads any non-success return as failure
   of the whole server contribution — it stops, and then converts the
   same code to success for its own caller. Returning it would store the
   first proc of each contribution, discard the rest, and report success.


Local data
^^^^^^^^^^

A ``gds/shmem3`` client answers a ``PMIx_Get`` from its server's segments
without asking the server. The modex chain holds what the fences
collected: the ``PMIX_REMOTE`` and ``PMIX_GLOBAL`` data of each process
that is not one of the server's own clients. That is the right answer
for a peer on another node and the wrong one for a peer on the reader's
node, whose ``PMIX_REMOTE`` data it must never be
shown. A same-node peer used to get exactly that ``PMIX_REMOTE`` copy
(openmpi#14873).

So the server keeps a second chain, the **local chain**, beside the modex
chain. It uses the same generation machinery: its own segment names
(``localdata.<generation>``), its own slots in the arena, its own key
index per segment, and tombstones dated by its own generation numbers.
The two differ only in what goes in and who reads it:

.. list-table::
   :header-rows: 1
   :widths: 20 40 40

   * -
     - Modex chain
     - Local chain
   * - Holds
     - the ``PMIX_REMOTE`` and ``PMIX_GLOBAL`` data of every process
       that is not one of the server's own clients
     - the server's own clients' ``PMIX_LOCAL`` and ``PMIX_GLOBAL`` data,
       each scope in a table of its own, as ``gds/hash``'s ``local`` and
       ``global`` tables hold them
   * - Built from
     - the fence's collected modex
     - the server's own ``gds/hash`` store
   * - Read for
     - a target on another node
     - a target on the reader's node

A same-node get reads only the local chain and an other-node get reads
only the modex chain. A process's ``PMIX_GLOBAL`` data is in the one
chain its readers read: the local chain for the server's own clients,
the modex chain for everyone else.

A local generation keeps the two scopes apart: ``hashtab`` holds what
was put at ``PMIX_LOCAL`` and ``globaltab`` what was put at
``PMIX_GLOBAL``, each filled by an exact read of the matching
``gds/hash`` table. A same-node reader reads both. A read asking for
exactly one scope (``scope_exact`` on the fetch) reads only that
scope's table, and that read is what lets the server tell a value it
may send to another node from one it may not. A value is in only one of
the tables, as in ``gds/hash``, and a tombstone, which names a key,
hides it in both. The modex chain does not keep the scopes apart, so an
exact read at ``PMIX_REMOTE`` reads as an ordinary one.

The server's one copy
"""""""""""""""""""""

Once a local generation is published, the server takes what it holds out
of its own ``gds/hash`` store. The chain is then the server's only copy
of its own clients' ``PMIX_LOCAL`` and ``PMIX_GLOBAL`` data, so a node
holds each value once rather than twice. Every value one of the server's
own clients committed is in exactly one place:

.. list-table::
   :header-rows: 1
   :widths: 28 32 40

   * - Data
     - Where it lives
     - Who reads it
   * - Put at ``PMIX_LOCAL``
     - the local generation's ``hashtab`` only
     - the server's clients; the server, for a same-node request
   * - Put at ``PMIX_GLOBAL``
     - the local generation's ``globaltab`` only
     - the server's clients; the server, which also sends it to other
       nodes
   * - Put at ``PMIX_REMOTE``
     - ``gds/hash``'s ``remote`` table only
     - the server, which sends it to other nodes
   * - Committed since the last fence
     - ``gds/hash`` only, until the next local generation holds it
     - the server
   * - A type a segment cannot hold
     - ``gds/hash`` only; it is never published
     - the server

The server reads this data in several places: answering a get, filling a
fence, connect or group contribution, answering a direct modex, and
answering ``PMIX_GET_REFRESH_CACHE``, and the host's own ``PMIx_Get``
and ``PMIx_Query_info``. Each reads through
``pmix_gds_base_fetch_committed()``, which reads ``gds/hash`` and then
the namespace's own module (``gds/shmem3`` for a job it serves), and
merges the two so that the answer is the one ``gds/hash`` alone gave
before the fence moved anything. For a namespace whose module is ``gds/hash`` itself, the
read is ``gds/hash`` alone.

Two module slots carry it. ``drop_published``, which ``gds/hash`` fills,
takes a published value out of the store; ``gds/shmem3`` calls it for
each value after a local generation is published. ``local_committing``,
which ``gds/shmem3`` fills, runs before a commit changes anything (see
"Between fences").

When a generation is built
""""""""""""""""""""""""""

At a fence, and only at a fence. A fence is the one moment the server
knows its participants have committed, and the fence reply already
carries segment descriptions to every local client, so a new generation
costs no extra message.

* The server builds a local generation at every fence that has local
  data no earlier local generation holds. That includes the all-local
  fence the server completes without the host
  (``pmix_server_fence_localonly_opt``), which stores no modex, so a
  single-node job reads its peers from the local chain too.
* A generation is a **delta**: it holds only the keys committed since
  the previous local generation. A fence with nothing new adds no
  generation. A job that commits once and then fences once has a single
  local generation for its whole life.
* The server tracks what it owes the next generation the same way a
  client tracks what it owes its next commit: a per-namespace record of
  the ranks and keys committed at ``PMIX_LOCAL`` or ``PMIX_GLOBAL`` since
  the last build, cleared when the generation is published.

Between fences
""""""""""""""

Local data is visible at commit, not at a fence, so the local chain can
fall behind the server's store in a way the modex chain cannot:

* **A key first committed after the last fence** is in no generation. The
  get misses the chain and goes to the server, which answers it.
* **A key changed after the last fence** is in an older generation with
  its old value. Before the server applies a commit that changes a value
  some local generation holds (a put of the same key and qualifiers,
  which for a ``PMIX_REMOTE`` put means one held at ``PMIX_GLOBAL``, or
  any delete of the key), it copies the key's published values, from
  both tables, back into its own store and marks them owed to the next
  generation. Then the change is applied as ``gds/hash`` always applies
  it, which matters when the scopes differ: a ``PMIX_LOCAL`` put over a
  published ``PMIX_GLOBAL`` value keeps the old value for other nodes,
  and a ``PMIX_DEL_REMOTE`` keeps it for this node. For a put, the server
  then records a tombstone for the key, as ``del_key`` does, and tells
  its clients; a delete records its own. Readers miss the key in the
  chain and ask the server, and the next generation carries the current
  values, which a tombstone dated earlier does not shadow. The copy
  reads only that key's values, so a commit costs about the same however
  much else the rank has published.

* **Tombstones do not accumulate.** None is recorded for a key no
  segment holds. Each process keeps its records in an index by rank and
  key, so a read checks one bucket rather than every record. When a whole
  generation replaces a chain, the records it leaves nothing to shadow
  are dropped: what remains is about what the last ``max_generations``
  fences deleted or re-put, plus any against the job's own data, which
  stay for the life of the job.

* **A get of "everything a process posted"** (a ``NULL`` key) over a rank
  that has any tombstone goes to the server. A keyed get of a withdrawn key
  misses and asks; an aggregate would just come back without it. The
  server answers from its own store, merged with the chain, so its answer
  is current and complete.

That second point is also what keeps ``PMIX_GET_REFRESH_CACHE`` honest.
The refresh brings the server's current values into the client's own
cache, but the next plain get reads the chain first. Without the
tombstone it would find the old value there.

What a reader is told
"""""""""""""""""""""

The local chain is shipped like the modex chain: a fence reply carries
the newest generation, and a client attaching later is told about the
rest at its next fence. ``pmix_gds_base_rank_is_local()`` decides which
chain a rank is read from, by comparing node IDs (see :doc:`data_scope`,
"Who is on my node"). The rules themselves, and the full table of
answers, are in :doc:`data_scope`.


How Data Is Updated
-------------------

Since a published segment can never be rewritten, an update is a new
segment carrying only what changed, published at the head of a chain. A
read walks the chain newest-first and stops at the first segment that
answers.

The chain
^^^^^^^^^

.. code-block:: c

   typedef struct pmix_gds_shmem3_seg_t {
       struct pmix_gds_shmem3_seg_t *prior;   /* written once, never again */
       pmix_gds_shmem3_job_shmem3_id_t smid;
       pmix_gds_shmem3_status_t status;
       pmix_shmem_t *shmem3;
       void *smdata;                          /* the shared_*_data_t root */
       uint32_t generation;
   } pmix_gds_shmem3_seg_t;

   typedef _Atomic(pmix_gds_shmem3_seg_t *) pmix_gds_shmem3_chain_t;

It is deliberately **not** a ``pmix_list_t``, and that difference is the
whole point:

* a node is filled in completely *before* it is published and is never
  written again;
* publishing is therefore one release-store of the head
  (``pmix_gds_shmem3_chain_publish()``), replacing the chain one atomic
  exchange of it (``pmix_gds_shmem3_chain_replace()``), and entering it
  is one acquire-load (``pmix_gds_shmem3_chain_head()``);
* so a reader that has the head walks nodes that cannot change beneath
  it, on any thread, with no lock; a replaced chain is given back only
  once no read that could have entered it is still running (see
  :ref:`shmem3-reclaim`).

A ``pmix_list_t`` cannot do that: it is doubly linked through a sentinel
and carries a length counter, so a prepend is several stores and a
walker can catch any of them. None of the list operations are wanted
anyway — the chain is only ever prepended to and walked one way — which
is why a node carries a bare ``->prior`` rather than deriving from
``pmix_list_item_t``. A node is a plain allocation rather than a
``pmix_object_t``, because a refcount would suggest it can be released
from more than one place, which is precisely what a lock-free chain must
not permit.

**All three kinds of data are chains**, and they behave identically:

.. list-table::
   :header-rows: 1
   :widths: 16 42 42

   * - Chain
     - Published by
     - Grows when
   * - ``job_chain``
     - ``register_job_info()``, ``server_add_job_data()``
     - a host adds to an already-registered job's data
   * - ``session->segments``
     - the first job in the session
     - the session's description changes
   * - ``modex_chain``
     - each collecting fence
     - every fence; replaced whole at ``max_generations``
   * - ``local_chain``
     - each fence that has new local data
     - such a fence; replaced whole at ``max_generations``

In each case the build slot on the tracker (``job->shmem3``/``smdata``,
``job->modex_shmem3``/``smmodex``, ``sesh->shmem3``/``smdata``) holds the
segment being written and **no reader touches it**; publishing onto the
chain is what makes it readable, and it empties the slot. So there is no
separate "current" for a reader to consult first, and no window in which
a reader could catch a segment half-built or half-retired.

That is also why the build fields are not the place to ask whether there
is data, or which segment to describe to a client: both questions are
answered from the chain head.

**Nothing is taken out of the middle of a chain.** A chain is prepended
to, or replaced whole. The job and session chains are only prepended to,
and released with the job or session. The modex and local chains are
held to ``gds_shmem3_max_generations`` generations: a generation built
onto an empty chain, or onto one already that long, is *whole* — it
answers everything the chain answers — and replaces it. See
:ref:`shmem3-bounding`.

What clients are told
^^^^^^^^^^^^^^^^^^^^^

* The **job** and **session** chains are packed **oldest first**
  (``pack_seg_chain()``, recursively). Order is load-bearing: the client
  publishes each segment as it attaches it, so describing them oldest
  first leaves its chain in the same order as the server's, newest at
  the head.
* The **modex** ships only its newest generation, with the server's
  number for it and whether it is whole. A client already holding older
  generations keeps them unless this one is whole; one attaching now is
  told about the rest at its next fence.
* The **local** chain ships whole, oldest first, in every fence reply.
* A running client learns of a new job segment through
  ``pmix_server_notify_gds_update()`` and of a session update through
  ``server_pack_update``/``client_accept_update`` — all of which funnel
  into the same unpacker, whose duplicate check is what makes an update
  idempotent.

Delta modex generations
^^^^^^^^^^^^^^^^^^^^^^^

A contribution carries, for each process, only what that fence's
participant set has not been sent yet — each key's newest value, and a
tombstone for each key deleted — read from the contributing server's
per-process modex log (see :ref:`modex-delta`). A generation is therefore
not self-contained: the generations before it are still the only copy of
everything it did not repeat, so they must stay mapped and answerable.
That is why the modex is a chain and not a single current segment, and why
the arena allocates slots rather than alternating between two.

Nothing tells this component how much a contribution carries, and nothing
needs to. The flag byte in the modex envelope says only whether the
contributing server collected; every generation is published onto the
chain, whatever it holds, until the chain is long enough to be replaced
by a whole one (see :ref:`shmem3-bounding`).

The one exception is a rank's blob flagged ``PMIX_GDS_MODEX_COMPLETE``:
the sending server had dropped a tombstone this participant set was never
sent, so the blob is everything the process now holds. ``shmem3`` reads
what it holds for the rank - the chain (``pmix_gds_shmem3_modex_held()``)
and the held-back values in ``mypeer``'s hash store - and stores a
tombstone in the generation being built for each key the blob does not
carry, which shadows the older copies like any other tombstone. A
rebuild after the segment fills re-walks the payload. The keys still in
the chain are tombstoned again (and their deletion announced again, which
a client takes as a no-op); the keys held only in the hash store were
taken out of it on the first walk, and need no tombstone, since the
segment never held them.

``modex_fetch()`` accordingly walks newest-first. A keyed lookup stops
at the newest generation holding the key. A ``NULL``-key lookup —
"everything this process published" — consults every generation and
drops a copy of a key a newer one already supplied, or the caller sees
that key twice with the stale value second.

Within one generation a process carries a key at most once: the sending
server's log keeps one entry per key, so a key committed several times
between two fences arrives as its newest value alone. (It used to arrive
as every intervening value, in commit order, and the store kept the last.)
What the log does not bound is the number of generations: each collecting
fence publishes one. ``gds_shmem3_max_generations`` does.

A job that has fenced once holds a single generation, so the ordinary case
is the single lookup it has always been. ``examples/modex_twice.c`` is the
canary, and ``contrib/dockerswarm/run-gds-tests.sh`` drives it.

.. _shmem3-bounding:

Bounding the chains
^^^^^^^^^^^^^^^^^^^

The modex chain and the local chain each hold at most
``gds_shmem3_max_generations`` (K, default 4) generations.

**On the server**, a generation built onto an empty chain, or onto a
chain that already holds K, is *whole*: it answers every question the
chain answers, so it replaces the chain instead of joining it. It is
published with ``pmix_gds_shmem3_chain_replace()``, which swaps the head
in one atomic exchange, and the chain it replaced is *retired* — given
back once no read that could have entered it is still running (see
:ref:`shmem3-reclaim`). The two chains are made whole differently:

* **Modex.** The server keeps no copy of the modex outside the chain, so
  the whole generation is built out of it: every published generation
  is replayed into the new segment, oldest first
  (``modex_replay_chain()``, ``pmix_gds_shmem3_modex_replay()``), each
  rank's values copied out of that generation's table, without any key a
  tombstone shadows there and with a qualified value's qualifiers. The
  contribution is then stored on top, so its values win. The segment's
  size estimate adds what the chain holds to what the contribution
  needs. Leaving tombstoned keys out matters: the whole generation has a
  newer number than any tombstone made before it, so a tombstone would
  not shadow a deleted key copied into it.
* **Local.** The server's own ``hash`` store holds the current value of
  every local key, so the whole generation gathers every rank the chain
  holds, and every rank with new data, from there.

Every modex and local seg blob says whether its generation is whole
(``SHMEM3_SEG_WHOLE_KEY``). A blob without that key comes from an older
server, which never replaces a chain, and the client keeps everything it
is sent.

**On a client**, the chain is kept to K by ``client_admit_generation()``.
A client does not see every generation its server builds: a client that
was not in a fence does not get that fence's reply. If that fence built
the whole generation, the client goes on receiving deltas onto a chain
its server no longer has, and would grow it without end. So a whole
generation replaces the client's chain, and a delta arriving when the
chain already holds K makes the client give the chain up and start
again from that delta. Two more cases come from the arena. The server
placed the generation in a slot that is free by *its* reckoning, which
need not be the client's:

* a slot one of the same chain's generations still holds: the client
  gives that chain up and maps the new generation there;
* a slot the *other* chain holds: the client does not map the
  generation;
* a slot a retired generation still holds: the client waits for the
  reads still walking it, which are short and never wait themselves.

Giving up the **local** chain costs only speed. A key the chain no
longer has misses and goes to the server, and the server tombstones a
key it replaces, so nothing stale answers. Giving up the **modex** chain
sets ``job->modex_incomplete``, as does a delta arriving onto an empty
chain. What is left is the newest part of the server's chain, so a keyed
read is still right: its newest copy of a key is the newest there is,
and a key it lacks misses and goes to the server. A ``NULL``-key read
cannot tell what is missing, so it declines and the server answers. The
next whole generation clears the flag.

``test/unit/gds_datastore``'s ``test_shmem3_modex_fold()`` covers the
server half in one process: 2K + 1 generations, no more than K backing
files at any point, and every kind of key — one only the first
generation had, one deleted, one replaced every time, qualified values —
reading back as the whole history says it should.

Deletion: tombstones
^^^^^^^^^^^^^^^^^^^^

This component cannot take a key out — the data is in a segment local
clients have mapped. ``del_key`` records that the key is gone and every
read consults the record.

The record is **process-local**, on ``job->tombstones``: an index of
bucket chains, one set by rank and key and one by rank, each with the
same discipline as the segment chain. A record is complete before it is
published onto a bucket and never rewritten, so recording a deletion and
reading one both run without a lock, and a read walks one bucket. A key
deleted again at a later generation publishes a *second* record rather
than updating the first; ``tombstoned()`` is satisfied by any matching
entry, so the newer one says everything an update would have. A repeat
that would not change the answer is skipped.

Records are not kept for the life of the job:

* No process records a key none of its segments holds, except a client
  that has yet to map a modex generation: a notice can reach it before
  it has mapped the generation that holds the key, so it records every
  notice until then.
* When a whole generation replaces a chain, ``prune_tombstones()`` keeps
  only the records that still shadow a value something can read: one in
  a generation the record covers that holds its key, on a chain or
  retired and still in use; or one in the job's data, which is kept for
  the life of the job.
* Pruning, and growing a full index, build a new index and publish it in
  one store. The old one is retired and freed once no read can be in it.

Putting tombstones in shared memory would mean a new segment, mapped by
every local client, for a few bytes per deleted key — and it would not
save the step that matters, because a client attaching afterwards has to
be told either way. Each process builds its own from the notification
its server sends, and ``pack_tombstones()`` adds the list to the cached
job-info reply for later arrivals. ``del_key()`` drops ``job->conni``
for exactly that reason: the cached reply still says the key exists.

**A tombstone carries the modex generation it was recorded at.** Job
data is written once and never re-published, so ``job_fetch()`` asks with
``UINT32_MAX`` and a tombstone against it always applies. Modex data can
legitimately come back, so ``modex_fetch()`` asks with each generation's
own number as it walks, and a tombstone shadows only generations up to
the one it was made at.

**The local chain dates tombstones the same way, by its own counter.** A
tombstone records both chains' generation numbers at the moment it was
made, and each chain's walk compares against its own. The local chain
leans on tombstones more than the modex does: besides ``del_key``, the
server records one whenever a commit replaces a key a local generation
holds (see `Between fences`_).

**A tombstone applies to qualified values too.** A
``PMIX_QUALIFIED_VALUE`` is stored under that one key with the real key
and its qualifiers inside, so a tombstone matched only against the stored
key never removed one. ``drop_tombstoned()`` looks inside a qualified
value and removes it on the same terms ``gds/hash``'s delete does.

Both ends advance ``job->modex_generation``, and only the server's names
anything. It was introduced as a server-side counter naming the next
segment, but it is also what dates a tombstone, and ``del_key()``
runs on the client too. A client that left it at zero stamped every
tombstone with generation zero, so ``generation <= t->generation`` held
for every generation it ever mapped and the removal never expired there.
A client takes the server's number from the seg blob where the server
sends it, so a generation built for a fence the client was not in does
not leave the client's count behind. Otherwise it advances its own; a
tombstone is only ever compared with the generations of the process
that made it.


How Locks Are Avoided
---------------------

``pmix_shmem3_module.is_tsafe`` is ``true``, and that is not decorative.
``try_local_fetch()`` tests it on every keyed ``PMIx_Get`` — so on a
client, ``pmix_gds_shmem3_fetch()`` normally runs on whatever thread
called ``PMIx_Get``, while the progress thread carries on underneath
it.

There is no lock on that path, and that is the design. A lock here is
paid by every ``PMIx_Get``, and a library pulling thousands of values
during its init pays it thousands of times — which is precisely what
this component exists to avoid.

What makes it safe is that everything a read walks is one of three
things:

.. list-table::
   :header-rows: 1
   :widths: 40 60

   * - What a read walks
     - Why it needs nothing
   * - the contents of a segment
     - written once, before any client can see it, and never again
   * - the segment itself
     - not unmapped while a read that could reach it is in progress
   * - the job directory and the chains (job, session, modex, local,
       tombstones)
     - published whole: a node or array is complete before it is
       published and never rewritten

Entering a chain is a single acquire-load paired with the release-store
that published its head; the ``->prior`` pointers are immutable, so the
rest of the walk is ordinary pointer chasing.

.. _shmem3-reclaim:

Giving things back under readers
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The progress thread does take things away from readers. A job is
deregistered; a whole modex or local generation replaces the chain behind
it; the job directory is replaced whenever a job comes or goes. It does
each by making the thing unreachable first — the job leaves the
directory, the chain's head is exchanged — and then putting it on the
component's ``retired`` list rather than releasing it. It is given back
once no read that could have reached it is still running. Knowing that
without a lock is an epoch scheme (``gds_shmem3_utils.c``):

* **A read** calls ``pmix_gds_shmem3_read_begin()``, which counts it into
  the counter for the current epoch's parity and then re-reads the
  epoch. If the epoch moved in between, the count may have come too late
  to be seen, so the read backs out and counts itself into the new one.
  ``read_end()`` takes the count away. That is an increment and a
  decrement; a read never waits.
* **The progress thread** stamps a retired thing with the epoch E at
  which it became unreachable, and moves the epoch on only when no read
  is counted in the parity it is moving to. A thing stamped E is given
  back once the epoch has reached E + 2: moving to E + 2 saw no read of
  epoch E or earlier, and any read of a later epoch began after the thing
  was unreachable. Both sides use sequentially consistent operations, so
  either the progress thread sees a read's count, or the read sees the
  new epoch and with it the state that no longer leads to what was taken
  away.

``pmix_gds_shmem3_reclaim()`` does this without waiting and runs
whenever something is retired and before a modex or local arena slot is
chosen. Only ``reclaim_wait()`` waits — at finalize, and when a client
must map a generation over a slot a retired one still holds — and then
only for reads already running, which never wait on anything.

A read finds its job through ``pmix_gds_shmem3_find_job_reading()``,
which searches the job directory: an immutable array of the jobs,
republished copy-on-write by ``pmix_gds_shmem3_publish_jobdir()``
whenever the jobs list changes. The list itself is the progress thread's
alone. A job the directory no longer names is released through the
retired list too, so a read that found it in the old directory still
has it until it ends.

The only other synchronization is the atomics themselves: the chain
heads, the tombstone head, the directory pointer, and
``job->modex_generation`` (an ``pmix_atomic_uint32_t``, because a reader
on another thread compares a tombstone against it).

Two earlier designs stood here. A component ``joblock`` mutex guarded the
jobs list: every read took it to find its job and retain it, so that a
deregistration could not release the job mid-read. It was the one lock
on the ``PMIx_Get`` path, and it was replaced by the job directory and
the epochs when chains started losing generations. Before that, a
``job->datalock`` was needed because none of the three rows above were
true: a retired generation could be unmapped under a reader, the current
generation was moved between two fields in several stores, and the
tombstone list was an ordinary ``pmix_list_t`` being appended to. Each
was fixed in turn rather than locked around.

The component's *sessions* list has no lock, and the reason is an
invariant rather than an oversight: it is only ever walked from the
progress thread.

That is **not** because a session-realm get is served somewhere else. It
is served right here, out of the session segments, by
``fetch_sessioninfo()``. What differs is the thread it arrives on.
``try_local_fetch()`` is a short circuit onto the caller's own thread,
and declining it does not route the request away from ``shmem3`` — it
means the ordinary ``PMIX_THREADSHIFT(cb, get_data)`` path runs instead
and the same ``pmix_gds_shmem3_fetch()`` is called from the progress
thread. A realm request is declined because resolving one is not a plain
lookup: ``get_data()`` may first have to fetch another proc's session id
and rebuild the info array around it, which is progress-thread work.

Both ways into ``fetch_sessioninfo()`` are covered. A
``PMIX_SESSION_INFO`` qualifier sets ``lg->sessioninfo`` and
``lg->sessiondirective``; a session-classified key sets one of the three
realm flags; and the whole-job read that also lands there has a ``NULL``
key. Every one of those is in the decline list. Note this does not
depend on the two sides classifying a key in the same order — they do
not, ``process_request()`` tries node/app/session and
``shmem3_fetch_from_job()`` tries session/node/app — because *all three*
realm flags decline, so a key landing in any realm declines whichever
one it landed in.

``pmix_gds_shmem3_get_session_tracker()`` also *writes* ``job->session``
on its way through, so an application thread arriving there would be a
race on the tracker, not only on the list spine. Relaxing that gating
means giving this list the same treatment the job directory gives the
jobs list.

.. important::

   If you add state that a read consults, make it **immutable**, publish
   it whole, and **retire** what it replaces. Do not reach for a mutex: a
   lock on this path is paid by every ``PMIx_Get``.


``PMIx_Get``, Step by Step
--------------------------

This section follows a single ``PMIx_Get`` on a client. The code is
``src/client/pmix_client_get.c`` and, for the datastore half,
``src/mca/gds/shmem3/gds_shmem3_fetch.c``.

Step 0: entry checks
^^^^^^^^^^^^^^^^^^^^

``PMIx_Get`` rejects, in order: an uninitialized library
(``PMIX_ERR_INIT``), a ``NULL`` ``val`` (there is no way to hand back an
answer), a stopped progress thread (``PMIX_ERR_NOT_AVAILABLE``), and a
key longer than ``PMIX_MAX_KEYLEN``. Nothing shared has been touched
yet; all of this is on the caller's thread.

Step 1: pre-computation — the ``lg`` struct
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

``lg = PMIX_NEW(pmix_get_logic_t)`` allocates the object that carries
everything the request means, as opposed to what the caller literally
wrote. ``process_request()`` fills it in. This is the whole of the
library's interpretation of the request, and it happens **before** any
thread shift, because it touches nothing shared.

.. code-block:: c

   typedef struct {
       pmix_object_t super;
       pmix_proc_t p;            /* the resolved target */
       bool pntrval;             /* PMIX_GET_POINTER_VALUES */
       bool stval;               /* PMIX_GET_STATIC_VALUES  */
       bool optional;            /* PMIX_OPTIONAL           */
       bool immediate;           /* PMIX_IMMEDIATE (server acts on it) */
       bool refresh_cache;       /* PMIX_GET_REFRESH_CACHE  */
       pmix_scope_t scope;       /* PMIX_DATA_SCOPE         */
       bool sessioninfo, sessiondirective;  uint32_t sessionid;
       bool nodeinfo,    nodedirective;     char *hostname; uint32_t nodeid;
       bool appinfo,     appdirective;      uint32_t appnum;
   } pmix_get_logic_t;

``process_request()`` does six distinct things:

**a. Reject the two unusable combinations.** Both ``proc`` and ``key``
``NULL`` is ``PMIX_ERR_BAD_PARAM``; so is a ``NULL`` key with
``PMIX_RANK_WILDCARD``, since "all data from every rank" has no answer.

**b. Infer the realm from the key.** ``pmix_check_node_info(key)``,
``pmix_check_app_info(key)`` and ``pmix_check_session_info(key)`` set
``lg->nodeinfo`` / ``appinfo`` / ``sessioninfo``. A key like
``PMIX_NUM_SLOTS`` is a node-realm question whether or not the caller
said so.

**c. Walk the caller's info array.** Each recognized qualifier lands in
``lg``. Typed qualifiers are validated here rather than trusted:
``PMIX_DATA_SCOPE`` must really carry a ``PMIX_SCOPE``, ``PMIX_HOSTNAME``
a non-``NULL`` string (and it is ``strdup``\ 'd, because ``lg`` outlives
the call and the caller's array is not ours), and ``PMIX_NODEID`` /
``PMIX_APPNUM`` / ``PMIX_SESSION_ID`` go through
``PMIx_Value_get_number()``. The explicit realm directives
(``PMIX_JOB_INFO``, ``PMIX_NODE_INFO``, ``PMIX_APP_INFO``,
``PMIX_SESSION_INFO``) *override* the inference in (b) and set the
matching ``*directive`` flag, which later distinguishes "the caller
asked for this realm" from "we deduced it".

**d. Answer the requests that need no datastore at all.** Three keys are
served straight from ``pmix_globals``: ``PMIX_PROCID`` (with a ``NULL``
proc), ``PMIX_VERSION_NUMERIC``, and ``PMIX_RANK`` when the caller passed
our own nspace and ``PMIX_RANK_INVALID``. Each returns
``PMIX_OPERATION_SUCCEEDED`` with ``*val`` already prepared, honoring
``lg->stval`` (copy into the caller's storage) and ``lg->pntrval`` (hand
back ``&pmix_globals.myidval`` / ``myrankval``). These never post an
event and touch nothing shared, which is why the progress-thread check
in step 2 sits *below* this point — they remain usable from inside an
event handler.

**e. Resolve the target into ``lg->p``.** A ``NULL`` or empty nspace
means our own. A ``NULL`` ``proc`` means the key is expected to be
globally unique, which resolves to ``PMIX_RANK_UNDEF`` — except when a
node or app realm was selected, where "our own" is the sensible referent
and our rank is used instead.

**f. Translate a group.** If the caller named a *group* in
``proc->nspace``, ``pmix_client_convert_group_procs()`` maps it to the
real proc, and exactly one proc must come back.

Step 2: refuse to deadlock
^^^^^^^^^^^^^^^^^^^^^^^^^^

``pmix_progress_thread_check_blocking("PMIx_Get")`` returns true if the
caller is *already standing in* the progress thread. Everything below
either blocks on that thread or hands work to it and waits, so such a
caller would be waiting for itself; ``PMIX_ERR_WOULD_BLOCK`` is returned
instead of hanging.

Step 3: optional cache refresh — a blocking round trip
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

If ``lg->refresh_cache`` is set, ``refresh_cache(&lg->p)`` packs a
``PMIX_REFRESH_CACHE`` command, sends it, and ``PMIX_WAIT_THREAD``\ s on
the reply — on the caller's thread. The reply is unpacked by ``refcb()``
**on the progress thread** (a PTL receive callback) and stored into
``pmix_globals.mypeer``'s module. Note that ``PMIx_Get_nb`` blocks here
too, which is why it carries the same progress-thread guard scoped to
this branch.

Step 4: the caddy
^^^^^^^^^^^^^^^^^

``cb = PMIX_NEW(pmix_cb_t)``, carrying ``lg``, the caller's ``key`` and
``info``/``ninfo`` **by pointer** (the caller guarantees they stay valid),
and — for the blocking form — ``cb->cbfunc.valuefn = _value_cbfunc`` with
``cb->cbdata = cb``, so completion sets ``cb->status``/``cb->value`` and
wakes ``cb->lock``. The non-blocking form stores the caller's callback
instead and sets ``cb->checked = true`` to route completion through
``gcbfn()``.

Step 5: the local short circuit — no thread shift at all
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

``try_local_fetch(cb, lg)`` answers the request on the caller's own
thread when the datastore holding the answer can be read from one. This
is where ``shmem3`` earns its place: the thread shift is the dominant
cost of a get that hits locally — measured at roughly **4.9 µs** against
about **130 ns** of actual lookup underneath it.

The gating is deliberately narrow. It declines if:

* ``pmix_client_globals.fast_get`` is off — that is, the developer
  switch ``PMIX_GET_ON_PROGRESS_THREAD`` is set in the environment (see
  below);
* the key is ``NULL`` — "everything this proc put" is an aggregate
  across scopes, not a lookup;
* any realm redirection is in play (``nodeinfo``/``appinfo``/
  ``sessioninfo``, any ``*directive``, a ``hostname``, a ``nodeid``) —
  resolving those takes further fetches and an info-array rebuild that
  belong on the progress thread;
* ``refresh_cache`` was asked for;
* this is a singleton, or we are not connected;
* ``PMIX_GDS_FETCH_IS_TSAFE(pmix_client_globals.myserver)`` says no.

That last check is re-resolved **every time** rather than cached: it is
cheap, and a cached answer would have to be kept in step with the
namespace's module, which ``fallback_to_hash()`` changes during
``PMIx_Init``.

On a pass it sets ``cb->proc = &lg->p``, ``cb->scope = lg->scope``,
calls ``PMIX_GDS_FETCH_KV`` — which lands in
``pmix_gds_shmem3_fetch()``, described in step 8, running on the
caller's thread — and shapes the result with ``process_values()``. A
miss, or a ``process_values()`` that declines, drains ``cb->kvs`` and
falls through to the ordinary path. This is a short circuit, never a
partial one: the drain matters because ``process_values()`` distinguishes
"the value" from "an aggregate of everything this proc put" by *counting*
that list, so one entry left behind by a failed fetch would turn a scalar
get into a data array.

.. admonition:: Thread shift 1
   :class: note

   ``PMIX_THREADSHIFT(cb, get_data)`` — taken only when the short
   circuit above declines. The blocking form then does
   ``PMIX_WAIT_THREAD(&cb->lock)``; the non-blocking form returns
   immediately.

Step 6: ``get_data()`` on the progress thread
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Everything from here runs on the progress thread.

**Realm resolution.** If ``lg->nodeinfo``, ``lg->appinfo`` or
``lg->sessioninfo`` is set, the request first has to be given the
identity of the node, app or session it is about. Each branch:

* uses what we already know if the target is us
  (``pmix_globals.hostname``, ``nodeid``, ``appnum``, ``sessionid``);
* otherwise issues a small ``PMIX_OPTIONAL`` sub-fetch on a stack caddy
  for ``PMIX_HOSTNAME`` / ``PMIX_NODEID`` / ``PMIX_APPNUM`` /
  ``PMIX_SESSION_ID`` — against ``pmix_client_globals.myserver``'s
  module on a client, ``pmix_globals.mypeer``'s on a server, because a
  client's job-level data is stored against the server's module;
* short-circuits when the identifier *is* what was asked for (a get of
  ``PMIX_HOSTNAME`` in the node realm is answered right there);
* otherwise copies the caller's directives into a fresh array with room
  for two or three more (``copy_directives()``), appends the realm
  directive if it was inferred rather than given, the identifier, and
  ``PMIX_OPTIONAL``, and sets ``cb->infocopy``. That array is what
  ``_pack_get()`` will put on the wire.

The transfer status matters here and is checked: ``PMIx_Info_xfer()``
sets the destination's type before it can fail, so a directive that
would not copy leaves a slot naming a type with nothing behind it — not
an empty slot the server can skip.

**The local lookups (label ``doget``).** In order:

#. ``PMIX_GDS_FETCH_KV(pmix_client_globals.myserver, cb)`` — the data the
   server provided. For ``shmem3`` this is the shared segments.
#. On a miss, ``DRAIN_KVS(cb)``, then — unless both ends are on ``hash``,
   in which case the two peers point at the same tables —
   ``PMIX_GDS_FETCH_KV(pmix_globals.mypeer, cb)``, our own hash tables
   (where our own puts and any cached direct-modex answers live).

Either hit goes to ``process_values()`` and completes.

.. note::

   What is deliberately **not** here is a retry at
   ``PMIX_RANK_WILDCARD``. ``PMIX_RANK_UNDEF`` means "anything in this
   nspace", and job-level data is part of that even though it is filed
   under no rank — answering it is the datastore's job. Both in-tree
   modules once searched only the per-rank tables, and a client-side
   retry hid that for years. The retry is gone;
   ``test/unit/get_api.c`` holds the module behavior directly.

**Going to the server.** On a miss the caddy records
``cb->pname`` (the nspace/rank the reply will be matched against) and:

* a ``NULL`` key does *not* go up, unless we are asking about another
  namespace's job-level info, in which case the request rank is rewritten
  to ``PMIX_RANK_WILDCARD``;
* a reserved key goes up like any other — the server's *host* frequently
  knows values it chose not to push down, and it is asked only if the
  request is surfaced to it;
* a server that is not a tool, a disconnected process,
  ``PMIX_ERR_EXISTS_OUTSIDE_SCOPE``, or ``lg->optional`` all end the
  request here;
* otherwise the pending-request list is scanned with ``same_target()``
  (exact rank *and* nspace). A matching outstanding request means this
  caddy is simply appended and no message is sent — the reply will
  satisfy both.

Finally ``_pack_get()`` builds a ``PMIX_GETNB_CMD`` message — nspace,
rank, the (possibly rebuilt) info array, and the key if there is one —
the caddy is appended to ``pmix_client_globals.pending_requests``, and
``PMIX_PTL_SEND_RECV`` sends it with ``_getnb_cbfunc`` as the reply
handler.

Step 7: the reply
^^^^^^^^^^^^^^^^^

``_getnb_cbfunc()`` is a PTL receive callback, so it is **already on the
progress thread — no shift is needed**. It unpacks the status, calls
``PMIX_GDS_ACCEPT_KVS_RESP`` to store the payload (for ``shmem3`` this
is where a client takes delivery of segment information rather than
data), then walks every pending request matching the same target and
answers each: fetch from ``mypeer``, retry at ``PMIX_RANK_WILDCARD`` if
the request was at ``PMIX_RANK_UNDEF``, fall back to ``myserver``'s
module, then ``process_values()``.

An empty buffer means the connection was lost, and every waiter is told
``PMIX_ERR_LOST_CONNECTION`` rather than the "not found" the status was
seeded with — those are different facts.

Completion for each waiter is either ``gcbfn()`` (non-blocking:
invoke the caller's callback, release ``lg`` and the caddy) or
``cb->cbfunc.valuefn`` — ``_value_cbfunc()`` for the blocking form,
which sets ``cb->status``/``cb->value`` and calls
``PMIX_WAKEUP_THREAD(&cb->lock)``, releasing the caller in step 5.

Step 8: inside ``pmix_gds_shmem3_fetch()``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

This is the read of the shared segments, and it may be running on the
application's thread (step 5) or the progress thread (step 6).

**a. Find the tracker.** ``pmix_gds_shmem3_read_begin()`` counts the
read into the current epoch, and ``pmix_gds_shmem3_find_job_reading()``
looks the nspace up in the job directory. No such tracker means
``PMIX_ERR_INVALID_NAMESPACE`` — for a reader, simply "nothing to read
here". ``read_end()`` at the end is the only synchronization the rest of
the read has: until then, nothing the read could reach is given back
(see :ref:`shmem3-reclaim`).

**b. Is there anything to read?** ``shmem3_fetch_from_job()`` asks the
*chain* whether a job segment has been published. A tracker exists from
``PMIx_server_register_nspace`` time, long before ``register_job_info()``
builds a segment, so a fetch arriving in that window is
``PMIX_ERR_NOT_FOUND``, not a fault. Whether there is modex data is the
same question asked of ``modex_chain``.

**c. The whole-job case.** ``NULL`` key with ``PMIX_RANK_WILDCARD``
means "a complete copy of the job-level info": job data under
``PMIX_RANK_WILDCARD``, then session info, then node info and app info
across the job chain, then one ``PMIX_PROC_INFO_ARRAY`` per rank built
from that rank's entries.

**d. Realm dispatch.** The qualifiers are scanned for
``PMIX_SESSION_INFO`` / ``PMIX_NODE_INFO`` / ``PMIX_APP_INFO``; failing
that, the *key* is classified the same way ``process_request()`` did.
Session requests go to ``fetch_sessioninfo()`` (which walks the
session's own chain newest-first). Node and app requests with a
non-valid rank go to ``chain_fetch_nodeinfo()`` /
``chain_fetch_appinfo()``, which consult every job segment, since an
addition published later carries its own lists.

**e. A get of another process's data.** When the fetch answers a
``PMIx_Get`` from a process of the job (its ``visibility`` argument is
set), ``visible_fetch()`` answers and the steps below are not reached.
It first refuses a scope that contradicts where the target is. For a
target on the reader's node it then reads the **local** chain, and for
any other target the **modex** chain, after the job chain for an unscoped
or ``PMIX_GLOBAL`` get. A target whose node is not known is read from
both, as before the rules existed. For ``PMIX_RANK_UNDEF`` it does this
rank by rank in ascending order and returns the first rank that answers.
A miss is returned to the caller, which asks the server. What it may
return is set out in :doc:`data_scope`. The steps below are what every
other fetch does: the library's own reads and the host's.

**e2. Choose the store.** ``PMIX_INTERNAL``, ``PMIX_SCOPE_UNDEF`` and any
wildcard-rank request read the **job** chain. ``PMIX_LOCAL`` reads the
**local** chain and ``PMIX_REMOTE`` the **modex** chain, after the job
chain. ``PMIX_GLOBAL`` reads all three. Anything else is
``PMIX_ERR_BAD_PARAM``.

**f. The lookup (label ``doover``).** For ``PMIX_RANK_UNDEF`` the fetch
sweeps ranks from 0 up to ``nprocs-1`` or the highest rank any of the job's
chains holds, whichever is larger: a host that shrinks a running job does
not renumber the ranks that remain, so a live rank can sit at or above the
job's size. A keyed request returns at the first hit.
On the job pass only, it then also asks ``PMIX_RANK_WILDCARD``, because
job-level data is filed under no rank and ``PMIX_RANK_UNDEF`` means
"anything in this nspace". That extra lookup is confined to the job
pass on purpose — the ``doover`` retry returns here for the modex, where
job data never is, and repeating it would collect the same value twice,
which the client's ``process_values()`` would shape into a
``PMIX_DATA_ARRAY`` of duplicates.

For a specific rank it is a single ``job_fetch()`` or ``modex_fetch()``.

**g. The scope retry.** On success with ``PMIX_GLOBAL``, and on failure
with ``PMIX_GLOBAL`` or ``PMIX_SCOPE_UNDEF``, ``useremote`` is set and
control jumps back to ``doover`` to try the other store. Everything past
that label dispatches on this flag rather than on a table pointer,
because the modex is a chain of generations rather than one table —
arriving there with the flag unset ran the job fetch against the modex
data paired with the wrong key index, which missed on the *ordinary*
path (an unqualified get arrives as ``PMIX_SCOPE_UNDEF`` and reaches the
modex only through here).

**h. The chain walks themselves.**

* ``job_fetch()`` walks ``job->job_chain`` newest-first; per segment it
  calls ``pmix_hash_fetch()`` with **that segment's** key index (an index
  is minted per segment, so table and index cannot be separated), then
  ``drop_tombstoned(..., UINT32_MAX, mark)``. A keyed request stops at
  the newest segment that has the key; a ``NULL``-key request continues
  and ``drop_shadowed()`` removes anything a newer segment already
  supplied.
* ``modex_fetch()`` does the same over ``job->modex_chain``, passing
  each segment's own ``generation`` to ``drop_tombstoned()``, and calls
  ``strip_undef()`` to remove entries whose value is ``PMIX_UNDEF`` —
  those are not data but the contributing process saying the key is
  gone, which ``hash`` acts on by removing the key and this component
  cannot.

**i. Not found, but elsewhere.** If nothing was collected and the rank
was valid, a ``PMIX_LOCAL`` request checks the modex and a
``PMIX_REMOTE`` request checks the job data; if the key exists there,
the result is discarded and ``PMIX_ERR_EXISTS_OUTSIDE_SCOPE`` is
returned, so the caller is told rather than left to time out.

**j. Final status.** A non-empty list is success, whichever pass filled
it. (``modex_fetch()`` can report ``PMIX_ERR_NOT_FOUND`` after a
successful ``NULL``-key read of the current generation; this final check
is what overrides it. It is fragile rather than wrong — if that check is
ever made narrower, fix ``modex_fetch()`` first.)

Step 9: shaping the answer
^^^^^^^^^^^^^^^^^^^^^^^^^^

``process_values()`` turns ``cb->kvs`` into a single ``pmix_value_t``:

* exactly one entry **and** a non-``NULL`` key → that value, with
  ownership taken from the kval. A ``PMIX_QUALIFIED_VALUE`` is unwrapped
  to the value at element 0 of its embedded info array — after the shape
  is verified, because the datastore is also filled from the server and
  nothing screens it on the way out;
* an empty list → ``PMIX_ERR_NOT_FOUND``;
* anything else → a ``PMIX_DATA_ARRAY`` of ``pmix_info_t``, which is
  what a ``NULL``-key get returns.

Back in ``PMIx_Get``, ``lg->stval`` copies into the caller's storage
(and reports a failed transfer rather than handing back a type with
nothing behind it), otherwise ``*val`` takes the value. A success with
nothing behind it is converted to ``PMIX_ERR_NOT_FOUND``: ``PMIx_Get``
entitles the caller to dereference ``*val`` when it says success.

Summary of thread shifts
^^^^^^^^^^^^^^^^^^^^^^^^

.. list-table::
   :header-rows: 1
   :widths: 34 30 36

   * - Point
     - Mechanism
     - When it happens
   * - ``PMIx_Get`` → ``get_data()``
     - ``PMIX_THREADSHIFT``, then ``PMIX_WAIT_THREAD``
     - only when ``try_local_fetch()`` declines
   * - ``PMIx_Get_nb`` → ``get_data()``
     - ``PMIX_THREADSHIFT``, returns immediately
     - same
   * - ``PMIx_Get_nb`` answered by ``process_request()``
     - ``PMIX_THREADSHIFT(cb, gcbfn)``
     - ``PMIX_PROCID`` / ``PMIX_VERSION_NUMERIC`` / ``PMIX_RANK``, so the
       callback still fires from the progress thread
   * - ``refresh_cache()``
     - no shift; blocking ``PMIX_WAIT_THREAD`` on a PTL round trip
     - ``PMIX_GET_REFRESH_CACHE``
   * - ``_getnb_cbfunc()``, ``refcb()``
     - none needed — PTL receive callbacks already run there
     - every server reply
   * - ``try_local_fetch()`` → ``pmix_gds_shmem3_fetch()``
     - **none** — runs on the caller's thread
     - keyed get, no realm redirection, ``is_tsafe`` module

Note what ``PMIx_Get`` never does: it never takes a lock on the datastore
it reads. Finding the tracker costs an atomic increment and decrement,
and the only wait is the one a *blocking* caller does on its own
completion.


MCA Parameters
--------------

.. list-table::
   :header-rows: 1
   :widths: 34 12 54

   * - Parameter
     - Default
     - Meaning
   * - ``gds_shmem3_segment_size_multiplier``
     - ``1.0``
     - Scales the estimate a segment is first built at; the published
       segment is cut to what it holds. A segment that overflows is
       built again at twice the size; raise this if that happens often
       (each rebuild is reported at verbose level).
   * - ``gds_shmem3_max_segment_size``
     - ``0``
     - The largest a segment may be, in bytes. This limits the data, not
       the estimate: a larger estimate is built at this size, and only if
       that fills is the data not stored and the refusal reported. ``0`` sets no fixed ceiling: a segment
       may grow to the node's physical memory. Whatever this is set to,
       a segment never grows past the process's file-size limit
       (``RLIMIT_FSIZE``), since growing one past it would raise
       ``SIGXFSZ`` and end the server.
   * - ``gds_shmem3_arena_slot_size``
     - 1 GiB
     - Address space reserved per modex slot. ``0`` disables the arena
       and restores independent placement. Virtual address space only —
       nothing is committed.
   * - ``gds_shmem3_max_generations``
     - ``4``
     - The most generations a job's modex chain, and separately its local
       chain, holds. A generation built onto an empty chain, or onto one
       this long, is whole and replaces the chain (see
       :ref:`shmem3-bounding`). ``0`` is taken as ``1``.
   * - ``gds_shmem3_arena_modex_slots``
     - ``max_generations`` + 1
     - How many generations of each of a job's modex and local data the
       arena can hold at once; the default holds a full chain plus the
       generation being built. ``0`` reserves none. This many are
       reserved for each of the two, and the total is capped at 32. A
       generation past the last slot is placed outside the arena.
   * - ``gds_shmem3_arena_job_slots``
     - ``8``
     - How many job segments the arena reserves room for. The job's own
       is the first; each addition a host makes to a registered job
       publishes another, since a published segment is never rewritten.
       A segment past the last slot is placed independently, and a
       client may then fail to map it where the server put it.
   * - ``gds_shmem3_offset_placement``
     - ``true``
     - Place segments a quarter of the way into the biggest hole rather
       than at its midpoint.
   * - ``gds_shmem3_force_client_attach_failure``
     - ``false``
     - **Testing only** — force *every* client attach to fail, so the
       init-time switch to ``hash`` can be exercised.
   * - ``gds_shmem3_force_modex_attach_failure``
     - ``false``
     - **Testing only** — force only the *modex* attach to fail. This is
       the case the parameter above cannot reach, since that one leaves
       the client on ``hash`` before it ever reaches a fence.
   * - ``gds_shmem3_force_update_attach_failure``
     - ``false``
     - **Testing only** — force a *job or session* segment delivered
       after ``PMIx_Init`` to fail. Neither parameter above reaches that
       path. Drives ``test/unit/update_attach_fail``.

``pmix_hash_proc_alloc`` (``src/runtime/pmix_params.c``) is also
relevant: it sets how many key slots each rank's pointer array starts
with, and for ``shmem3`` that inflates the segment estimate for every
rank in the job.

One more switch belongs to this component's behavior without being an
MCA parameter. Setting ``PMIX_GET_ON_PROGRESS_THREAD`` in the
environment — to any value; only its presence is read — clears
``pmix_client_globals.fast_get``, so ``try_local_fetch()`` declines
every request and each ``PMIx_Get`` is thread-shifted the ordinary way.
It is read once, in ``pmix_rte_init()``
(``src/runtime/pmix_init.c``).

It is deliberately **not** an MCA parameter, and so does not show up in
``pmix_info``. An MCA parameter is a knob offered to a user, and no user
has a reason to ask for a slower answer to the same question. This one
is for a developer: it is how a datastore suspected of answering
differently depending on which thread asked gets tested both ways, and
how the test harness exercises the ordinary thread-shifted path on a
build where ``shmem3`` would otherwise short circuit past it. The
dockerswarm suite runs ``datatypes`` and ``modex_twice`` both ways for
exactly that reason.


Testing
-------

``shmem3`` gets **no coverage at all on macOS** — ``configure.m4`` gates
it on a 64-bit, non-Apple host with sealable memfds, with no
``--enable-test-build`` escape, so it is not even compiled there.

* ``contrib/dockerswarm/run-gds-tests.sh`` is the suite that builds it
  on Linux and then exercises it: server and clients on ``shmem3``,
  clients forced onto ``hash``, cross-node fetches that reach
  the modex, and ``examples/modex_twice.c``.
* ``test/unit/gds_datastore`` covers the framework contracts this
  component has to honor, against whichever module is assigned. Its last
  case, ``test_shmem3_job_segment()``, asks for ``shmem3`` by name and
  drives it end to end in one process — register an nspace, build the
  job and session segments, read a job-level key and the whole job back
  out, deregister — printing ``SKIP`` where the component is not
  available.
* ``test/unit/update_attach_fail`` and ``test/unit/session_update`` each
  fork and exec themselves as a real client behind a real socket, which
  is the only way to reach the delivery paths above from ``make check``:
  the first asserts that a failed *update* attach costs only its own
  segment, the second that a session update reaches a running client.
* ``test/unit/get_api.c`` holds the ``PMIX_RANK_UNDEF`` behavior
  described in step 8f directly, from a real client.
* ``test/unit/run_getscope.pl`` drives ``examples/get_scope`` on one
  node, and on Linux that reads the local chain: the scope tables, the
  legacy ``NULL``-proc reads, a cpuset value left out of the segment, a
  ``NULL``-key get of the rank it was left out for, a key overwritten
  between fences, and many fences in a row. It runs once with the server
  completing the fence itself and once through the host, so the local
  chain is read both with and without a modex chain beside it. The swarm
  suite runs the same program across two nodes.
* ``test/unit/util/util_shmem.c`` holds the segment itself to its
  contract: a memfd, writable by its creator until sealed, and after
  that refusing every write, writable mapping, resize and seal change -
  through a descriptor its owner reopened for writing too.
  ``test/unit/shmem3_segment_access`` checks the same from a real client
  of a real server, on every segment it is handed and on every segment
  the server holds; run as root, it can reopen them for writing, and
  the seal has to hold anyway.
* ``test/unit/util/util_vmem.c`` pins the placement and scatter
  properties against the placement function, where they are decidable —
  ASLR hides them in any live test.
