Modex: Exchanging Process Data
==============================

This document describes how data published by one process with
``PMIx_Put`` reaches every other process in a job — the operation
universally called the **modex** (short for "module exchange", a name
inherited from the MPI runtimes that first needed it). It follows a
single value from the ``PMIx_Put`` that creates it, through
``PMIx_Commit``, the server's collection of local contributions, the
handoff to the host environment, and the storage of the aggregated
result. It then explains the **key index** — the integer that PMIx
substitutes for a key string inside the datastore — because that index
is the reason modex data is stored where it is, and the constraint that
governs any attempt to move it.

For a code-oriented orientation aimed at contributors working *inside*
the datastore, ``src/mca/gds/AGENTS.md`` covers the framework and each
component directory carries its own. :doc:`shmem3` covers the
shared-memory datastore itself — its segments, how they are updated, and
why reading one takes no lock.


The Problem
-----------

A process that wants to communicate with its peers must publish
something about itself — a network endpoint, a shared-memory key, a
device identifier — and must learn the same about everyone else. PMIx
offers two ways to do this:

* **Direct modex**, in which a process asks for one specific peer's data
  and the request is routed to whichever server owns that peer. This is
  lazy and cheap when only a few peers are of interest.

* **Full modex**, in which every process contributes its data to a
  collective (``PMIx_Fence`` with ``PMIX_COLLECT_DATA``) and every
  server ends up holding the data of every process. This costs one
  all-gather but makes every subsequent lookup local.

This document is about the second. The distinguishing property of a full
modex is that the result is *bulk* data — on a large job, the single
largest block of memory PMIx holds — which is why where and how it is
stored matters so much.


Scope and Roles
---------------

Three roles appear throughout:

* the **client**, an application process that calls ``PMIx_Put``,
  ``PMIx_Commit``, ``PMIx_Fence`` and ``PMIx_Get``;
* the **PMIx server**, embedded in the resource manager's local daemon,
  which holds data on behalf of its local clients;
* the **host environment**, the RM itself, which performs the actual
  cross-node all-gather. PMIx does not move the bytes between nodes; it
  hands the host a blob and receives an aggregated blob back.

Note that a PMIx server is also a client of itself: it has its own
``pmix_globals.mypeer`` peer object and its own datastore module.


Following a Value
-----------------

Publication: ``PMIx_Put``
^^^^^^^^^^^^^^^^^^^^^^^^^

``PMIx_Put`` (``src/client/pmix_client.c``) validates its arguments and
thread-shifts to ``_putfn``, which builds a ``pmix_kval_t`` holding a
copy of the key string and the value exactly as the caller supplied it,
and hands it to the datastore::

    PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &pmix_globals.myid, cb->scope, kv);
    ...
    mark_dirty(cb->scope, kv);

Two things about the destination are fixed and worth knowing:

#. A client pins its **own** peer to the ``hash`` module during
   ``PMIx_Init`` unless the application explicitly asked for another via
   ``PMIX_GDS_MODULE``.
#. The ``shmem3`` module leaves its ``store`` slot ``NULL`` on purpose,
   and ``PMIX_GDS_STORE_KV`` routes a ``NULL`` slot to the local
   module.

So a ``PMIx_Put`` **always** lands in ``gds/hash``, whatever module the
namespace otherwise uses. ``pmix_gds_hash_store`` files the value by
scope into one of four hash tables on the namespace's tracker:
``internal`` (for ``PMIX_INTERNAL``), ``local``, ``remote`` and
``global``, each value in one of them.

The value is *not* sent anywhere yet. ``PMIx_Put`` is purely local; all
that happens beyond the store is that the key is recorded as owed to the
server, for the commit below to pick up.

Transmission: ``PMIx_Commit``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

``pmix_client_pack_commit`` reads the process's own contributions back
out of the datastore and packs each scope's into a sub-buffer preceded
by its scope::

    PMIX_COMMAND (PMIX_COMMIT_CMD)
    PMIX_SCOPE (PMIX_LOCAL)   PMIX_BUFFER < kval, kval, ... >
    PMIX_SCOPE (PMIX_REMOTE)  PMIX_BUFFER < kval, kval, ... >
    PMIX_SCOPE (PMIX_GLOBAL)  PMIX_BUFFER < kval, kval, ... >

**A global value travels once**, in the ``PMIX_GLOBAL`` block, which the
server files at both scopes - as every server back to v3.2 does - rather
than once in the local block and again in the remote one. The datastore
holds each value once, in the table for the scope it was put at, and
each block is read from exactly its own table.

The message is sent even when the process contributed nothing, so the
server always learns that this client has finished contributing.

**Only what has changed is sent.** ``PMIx_Put`` records each key it
stores against the scope it stored it at, and the commit fetches just
those keys. A key is recorded as global, or as local and/or remote,
never both: a global put supersedes what the key owed at either scope,
and a local or remote put after a global one leaves the other scope
still owing the global value, so the key is then owed at both. A key published several times before one commit is recorded
once, because the datastore replaces such a value in place — so the
commit owes the server one copy of it, not one per ``PMIx_Put``.

That record is not the only way a commit is built. Each fetch can also
be made with a ``NULL`` key, which returns everything the process has
published at that scope; that is what every commit did until this
release, and it remains the fallback for the cases a per-key record
cannot express — a qualified value (which has no key a later fetch could
ask for it back by), a tool that has repointed at a different server, or
the first commit after ``PMIx_Init``. The two paths are selected by
``pmix_client_globals.commit_resync``. A resync commit reads each of the
three tables whole, so it too sends a global value once, in the global
block. A key the record holds but the datastore does not makes the
commit a resync.

**The record is kept whether or not there is a server to send to**, which
matters for the process that initializes as a singleton and connects
later: the puts it made beforehand are still owed to whatever server it
eventually reaches.

The server's contribution to a collecting fence is a delta too, but not
by the same mechanism: it is read from a per-process log of what the
process has committed, not from the datastore. See
:ref:`the delta design <modex-delta>`.

**The wire carries key strings, not indices.**
``pmix_bfrops_base_pack_kval`` packs ``kval->key`` as a ``PMIX_STRING``
followed by the value. This is the single most important fact about the
modex format, and the rest of this document depends on it.

Server ingest: ``pmix_server_commit``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

``pmix_server_commit`` (``src/server/pmix_server_fence.c``) unpacks each
scope block and stores its kvals, splitting them by destination::

    if (PMIX_LOCAL == scope || PMIX_GLOBAL == scope) {
        PMIX_GDS_STORE_KV(rc, peer, &proc, scope, kp);
    }
    if (PMIX_REMOTE == scope || PMIX_GLOBAL == scope) {
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, scope, kp);
    }

Local-scope data goes to the contributing peer's module, so sibling
processes on the same node can read it. Remote-scope data goes to the
*server's own* module — that copy is what is later harvested for the
collective, and what answers a direct-modex request from another node.

The server then marks the peer as having contributed, and immediately
services any direct-modex requests that were waiting on this exact
process.

Collection: ``pmix_server_collect_data``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

When a fence carrying ``PMIX_COLLECT_DATA`` has gathered all of its
local participants, ``pmix_server_collect_data`` builds this server's
contribution. For each local participant it packs a per-rank blob — the
``pmix_proc_t``, a flag byte, and then the ``PMIX_REMOTE`` and
``PMIX_GLOBAL`` kvals that process has committed since this participant
set last received them, the keys taken from its modex log and the values
from the datastore (see :ref:`modex-delta`) — then
wraps the collection, compresses it, and wraps it again.

The result is nested three deep::

    buff
     └── PMIX_BYTE_OBJECT          one per contributing server
          ├── bool                 was the rank-level block compressed?
          └── PMIX_BYTE_OBJECT     the rank-level block
               ├── byte            collect flag (PMIX_COLLECT_YES / _NO)
               └── PMIX_BYTE_OBJECT   one per contributing process
                    ├── pmix_proc_t
                    ├── uint8          flags (PMIX_GDS_MODEX_COMPLETE)
                    └── that process's kvals

The collect flag is recorded per server so the receiving end can detect
participants that disagreed about whether data was being collected; a
mismatch raises the ``collection-mismatch`` help message rather than
silently producing a short result.

Handoff to the host
^^^^^^^^^^^^^^^^^^^

The assembled bucket is handed to the resource manager::

    rc = pmix_host_server.fence_nb(trk->pcs, trk->npcs, trk->info, trk->ninfo,
                                   data, sz, trk->modexcbfunc, trk);

PMIx takes no part in the cross-node exchange. The host performs the
all-gather and returns the concatenation of every server's contribution
— which is why the outermost layer of the envelope repeats once per
server.

``trk->info`` also names the local processes that took part
(``PMIX_LOCAL_PARTICIPANTS``), so the host can tell which members it is
still waiting for - see :ref:`collective-participants-label`.

Several paths short-circuit this and invoke the callback directly with a
``NULL`` blob: a fence whose participants are all local, a host with no
``fence_nb`` entry point, a host that returns
``PMIX_OPERATION_SUCCEEDED``, and the error paths.

Return storage
^^^^^^^^^^^^^^

``pmix_server_modex_cbfunc`` may run on the host's own thread, so it does
nothing but thread-shift onto the progress thread, landing in
``_mdxcbfunc`` (``src/server/pmix_server_op_replies.c``). That function stores the returned blob
and then replies to each waiting participant::

    PMIX_LOAD_BUFFER_NON_DESTRUCT(pmix_globals.mypeer, &xfer, scd->data, scd->ndata);
    PMIX_GDS_STORE_MODEX(rc, nspeer, nptr->ns->nspace, &xfer, tracker);

Both datastore components delegate the unwrapping to
``pmix_gds_base_store_modex`` (``src/mca/gds/base/gds_base_fns.c``), so
neither reimplements the envelope. The walker decompresses where
flagged, checks the collect flag for consistency across servers, and
invokes a component-supplied callback once per process blob — plus once
per namespace with a ``NULL`` buffer, to signal that the modex is
complete.

.. note::

   The callback must return ``PMIX_SUCCESS`` for a blob it consumed.
   Running off the end of a blob is how a callback knows it has finished,
   but the walker reads any non-success return as a failure of the whole
   server contribution and abandons the remaining processes in it — while
   still reporting success to its own caller. Convert the end-of-buffer
   status inside the callback.

For ``gds/hash``, the callback stores each kval into the namespace
tracker's ``remote`` table under the contributing process's rank. From
there ``PMIx_Get`` for a remote peer is answered locally.

Reading the result, and re-publishing a key
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The point of a full modex is that the answer is already local, so
``PMIx_Get`` for a peer's key is served from the requesting process's own
copy without touching the network. Two consequences are worth knowing,
because both surprise people.

**Asking for one non-reserved key fetches the peer's whole set.** When a
request does have to go to the server, ``_satisfy_request()``
(``src/server/pmix_server_get.c``) narrows the lookup to a single key only
for *reserved* keys; for a non-reserved key it returns everything that
process published. The comment in the code gives the reasoning — a request
for one value from a proc is usually followed by requests for more — and
the effect is that the first miss for a peer populates the cache for all
of that peer's data at once.

**A second fence does not, by itself, update what a reader sees.**
Suppose a process publishes ``mykey``, fences, and every peer reads it;
then it publishes a *new value* under the same ``mykey`` and fences again.
The new value does reach the other servers — the commit and the collective
work exactly as described above. But a peer that already read ``mykey`` has
it cached, and a plain ``PMIx_Get`` is answered from that cache, so it
keeps returning the first value.

That is deliberate, not an oversight, and ``PMIX_GET_REFRESH_CACHE`` is
the documented way to override it. Its definition in
``include/pmix_common.h.in`` says so directly:

   when retrieving data for a remote process, refresh the existing local
   data cache for the process in case new values have been put and
   committed by it since the last refresh

So a reader that expects an *updated* value has to ask for it:

.. code-block:: c

   pmix_info_t info;
   bool refresh = true;

   PMIX_INFO_LOAD(&info, PMIX_GET_REFRESH_CACHE, &refresh, PMIX_BOOL);
   rc = PMIx_Get(&peer, "mykey", &info, 1, &val);

Because of the first point above, one such refresh brings that peer's
whole published set up to date, not just the key named in the call. See
:ref:`PMIx_Get(3) <man3-PMIx_Get>` for the directive's full description.

This is easy to get wrong. The in-tree fence test has a ``--use-same-keys``
mode that re-publishes the same key names before each fence, and it read
them back with a plain ``PMIx_Get`` — so it saw the previous fence's values
and reported the library broken. The mode had never worked, and nothing
noticed because the harness printed the mismatch and still exited zero.
If you are chasing a "stale modex value," check for this before suspecting
the datastore.

What a get may see of a peer
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Where a value was posted, and where the reader is relative to the poster,
decide what a ``PMIx_Get`` returns. A peer on the reader's node shows its
``PMIX_LOCAL`` and ``PMIX_GLOBAL`` data. A peer on another node shows its
``PMIX_REMOTE`` and ``PMIX_GLOBAL`` data. A key posted at both
``PMIX_LOCAL`` and ``PMIX_REMOTE`` therefore returns a different value
depending on who asks. The full rules, the answer for every combination of
scope and location, and where each rule is applied are in
:doc:`data_scope`.

The part that touches the modex: the rule applies only when a fetch
answers a ``PMIx_Get``. ``PMIx_server_dmodex_request`` answers *another*
node and has to read the target's ``PMIX_REMOTE`` data as stored, and a
fence's contribution reads each value its modex log names (see
:ref:`modex-delta`) from the datastore the same way, as stored.


The Key Index
-------------

Everything above describes strings moving between processes. Inside the
datastore, however, a key is not a string.

``pmix_hash_store`` (``src/util/pmix_hash.c``) converts the key before
storing anything::

    p = pmix_hash_lookup_key(UINT32_MAX, kin->key, keyindex);
    ...
    kid = p->index;

and the stored record carries only the number:

.. code-block:: c

   typedef struct {
       uint32_t index;
       uint32_t qualindex;
       pmix_value_t *value;
   } pmix_dstor_t;

The mapping lives in a ``pmix_keyindex_t``: a ``pmix_pointer_array_t``
of ``pmix_regattr_input_t`` entries in which an entry's **index is its
slot number**, plus a ``next_id`` counter. Retrieval reverses the
substitution — ``make_copy`` rebuilds a ``pmix_kval_t`` from
``p->string`` — so the conversion is invisible from outside.

Every process has one global key index, ``pmix_globals.keyindex``, and
a caller that passes ``NULL`` for the ``kidx`` argument gets it —
``get_keyindex_ptr`` turns that ``NULL`` into the global. It is not the
only one: ``gds/shmem3`` builds a *private* index inside each shared
segment and passes that, for the reason developed below.

Reserved and non-reserved keys
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The index space has two halves, divided at ``PMIX_INDEX_BOUNDARY``:

* **Below the boundary** are the *reserved* keys — the ``PMIX_*``
  attributes defined by the Standard. ``pmix_init_registered_attrs``
  pre-loads them from the generated ``pmix_dictionary[]`` table at
  startup, in dictionary order, so their indices are fixed for the
  lifetime of the process and are identical in any two processes built
  from the *same* PMIx release.

* **At and above the boundary** are the *non-reserved* keys — anything an
  application invents and publishes with ``PMIx_Put``. These cannot be
  known in advance, so ``pmix_hash_lookup_key`` registers them on first
  sight, and ``pmix_hash_register_key`` assigns ``next_id++``.

The consequence is the crux of this document:

.. important::

   A non-reserved key's index is assigned **per process, in order of
   first encounter**. Two processes that publish different keys, or the
   same keys in a different order, assign different indices to the same
   key string. Nothing reconciles them.

Nor is the reserved half as stable as it first appears. The dictionary
is generated from the public headers, so a client and a server built
from *different* PMIx releases have different dictionaries — the same
attribute can occupy a different slot in each. Version interoperability
is a requirement, so no process may assume another's numbering.

Why this is normally invisible
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Because indices never cross a process boundary. Every wire format —
commit, the modex envelope, a ``PMIx_Get`` reply — carries the key
string, and each process re-derives its own index on receipt. A client,
its server, and a remote server therefore run three unrelated index
spaces that never need to agree.

The one place indices *are* shared is ``gds/shmem3``, and that is
precisely what makes it a special case.


Storing the Modex in Shared Memory
----------------------------------

On a node running many processes, every local client holding its own
copy of the full modex is pure duplication. The ``gds/shmem3`` component
exists to remove it: the server builds the data structures inside an
``mmap``'d segment and every local client maps that same segment
**read-only at the same virtual address**, so in-segment pointers
resolve without fix-up and N clients share one physical copy.

Applying that to modex data runs straight into the key index. The shared
hash table stores ``pmix_dstor_t`` records keyed by integer, the server
writes those integers, and every client reads them — so for the first
time, an index really does cross a process boundary.

The approach that was tried first
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The original answer for *job-level* data was to have the server dictate
its numbering to its clients: ``register_job_info`` packed the server's
whole dictionary into the reply, and the client rebuilt
``pmix_globals.keyindex`` to match, appending any entries of its own the
server had not sent.

That worked for job data because it happens once, during ``PMIx_Init``,
before the application has published anything. It does not generalize to
the modex:

* it ships only the reserved dictionary, and a modex is largely
  non-reserved keys;
* the server assigns non-reserved indices in *modex arrival* order, which
  no client can predict, so no scheme that assigns indices earlier can
  converge on it; and
* re-running the rebuild after a fence would renumber indices already
  recorded in the client's own local tables, silently invalidating its
  own stored data.

It also made every read of shared data depend on a process-global
structure that the progress thread rewrites — and the merge itself
destructed and rebuilt ``pmix_globals.keyindex`` wholesale. That
machinery has been removed; there is no key-index blob on the wire.

The approach that does work
^^^^^^^^^^^^^^^^^^^^^^^^^^^

Rather than making every process agree on one global numbering, give the
shared data its own numbering and put it next to the data:

.. code-block:: text

   MODEX SEGMENT (server writes; clients map read-only)
    +---------------------------------------------+
    | pmix_shmem_header_t   (layout id stamp)     |
    +---------------------------------------------+
    | shared modex data                           |
    |   tma, current_addr                         |
    |   keyindex        <-- describes the table   |
    |   hashtab         (pmix_dstor_t.index ->)   |
    +---------------------------------------------+

The key index becomes a property of the segment, not of the process. The
server populates it as it stores; clients read it in place and pass it as
the ``kidx`` argument that ``pmix_hash_store`` and ``pmix_hash_fetch``
already accept. Indices then need only be consistent *within one
segment*, which is guaranteed because exactly one process writes them.

Three existing properties make this practical:

* ``pmix_keyindex_t`` is already allocator-aware — its constructor
  allocates through the ``pmix_tma_t`` of the object it hangs off, and
  ``pmix_pointer_array_t`` is likewise — so it can be built inside a
  segment with no new machinery.
* The segment index needs only the keys whose numbering genuinely cannot
  be agreed in advance — the *non-reserved* ones. A reserved
  attribute's id comes from the generated dictionary and is pinned in
  ``contrib/dictionary_ids.txt``, so it is the same in every process;
  ``lookup_key`` resolves any id below ``PMIX_INDEX_BOUNDARY`` against
  the process-global index instead, and nothing about it is carried in
  the segment.
* The job segment carries one of its own on exactly the same terms, so
  no part of a shared read depends on two processes agreeing about
  global indices.

One rule follows from the client's mapping being read-only:
**the retrieval path must never register a key.** The lookup used by
``pmix_hash_fetch`` has to fail rather than insert, because inserting
would mean writing into a read-only mapping. A key that was never stored
is simply not found, which is the correct answer anyway.

Per-namespace routing
^^^^^^^^^^^^^^^^^^^^^

All local clients *of a given namespace* share a datastore module, but
clients of *different* namespaces need not. A fence can therefore span a
namespace using ``shmem3`` and another using ``hash``, and the returned
modex has to be stored into each participating namespace's module.
``shmem3`` is built for this — its modex segment is per-namespace, so
each namespace's data lands in its own segment, and
``mark_modex_complete`` hands each client the segment information for
every namespace that took part.

Reaching the data from elsewhere
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

A connected **tool** only ever uses ``hash``, but it may still ask for a
value that now lives in a namespace's shared segment. The server answers
on the tool's behalf: when a request cannot be satisfied from the
server's own module, it consults the module assigned to the namespace
that owns the target process. Retrieval returns fully-formed
``pmix_kval_t`` objects with their key strings restored, so the reply is
packed exactly as it always was — the requester never learns which
module produced it.


.. _modex-delta:

Delta Exchange and Data Deletion
--------------------------------

This section covers work tracked as
`openpmix#4087 <https://github.com/openpmix/openpmix/issues/4087>`_. It is
one section because the two halves are one problem: **the mechanism that
lets a modex carry only what changed is the same mechanism that lets a key
be deleted**, and neither can be built without the other.

Both halves are implemented — the commit delta, the server's fence delta,
the ``shmem3`` generation chain
that makes a non-self-contained modex readable, and the ``PMIX_DEL_*``
scopes with the propagation that carries a removal to the other clients
of a server and, through a collecting fence, to the other nodes.

Why deletion needs this
^^^^^^^^^^^^^^^^^^^^^^^

:ref:`PMIx_server_deregister_resources(3) <man3-PMIx_server_deregister_resources>`
removes entries from the server's global cache, but that cache is copied
into a namespace's datastore exactly once — in ``hash_cache_job_info``,
guarded by the per-namespace ``gdata_added`` flag — and nothing re-reads
it. A deregistration therefore governs namespaces registered *afterwards*
while a running job keeps its copy.

Closing that needs a delete-a-key path, and the components do not admit
one symmetrically. For ``hash`` the server can remove the key and message
its local clients. For ``shmem3`` it cannot: a client reads the shared
segment directly, so removing data from it would mean putting a lock on a
read path that is lock-free by design and is the whole reason the
component exists.

The way out is the discipline ``shmem3`` already follows for the modex:
**never write a segment a client can see — write a new one and search
back.** A deletion becomes a *tombstone* in a newer segment rather than an
erasure in an older one, and the search that finds it is the same search
that finds delta data.

Delta with a full resync
^^^^^^^^^^^^^^^^^^^^^^^^

The essential design point is that neither half is "delta only":

.. important::

   The client's commit keeps the cumulative fetch described above as a
   **full-resync fallback**, selected by a flag. Every case a per-key
   record cannot express — a qualified value, a tool that switched
   servers, a commit whose send failed, a singleton that later connected —
   sets that flag and takes the old path. The delta is the fast path, not
   the only path.

   The server needs no such fallback, because its "full" contribution is
   the same thing as its delta from a mark of zero: a participant set it
   has never contributed to is sent the whole of each process's log, which
   is that process's committed data as it now stands. Once the process has
   dropped a tombstone, that contribution is also flagged *complete* (see
   below).

Two watermarks, at two levels:

* **The client** sends what has been put since its last successful commit.
  It cannot use the fence as its boundary even if that were desirable,
  because a client never sees ``PMIX_COLLECT_DATA`` — the directive is
  packed verbatim into the fence message and interpreted only by the
  server. **This half is implemented**; see *Transmission* above.
* **The server** contributes, for each process, what has been committed
  since this participant set was last sent that process's data. A
  barrier-only fence exchanges nothing and so does not move the
  watermark. **Implemented**. The
  watermark moves only once the fence has *completed successfully*. Not
  when the contribution is collected, since the request has arms that
  discard the bucket; and not when the host accepts the bucket either,
  since the host can still end the collective without delivering it - on
  a timeout, or on losing a participant. A mark moved at either point
  loses that data for good: every later fence over the same set skips it.

**The server's watermark is kept per participant set.** A per-process
watermark alone is not sound: a process that contributed to a fence over one
set of peers would contribute nothing to a later fence over a different set,
and the servers holding only the second set's processes would never learn its
keys — two sub-communicators fencing independently is enough to reach it.
Each process therefore carries a mark per participant set it has contributed
to (``modex_marks`` on ``pmix_rank_info_t``, keyed by a digest of the set),
and a set with no mark yet is sent everything.

A process keeps marks for at most ``pmix_server_max_modex_marks`` sets
(default 32, ``0`` for no limit), dropping the set it fenced over least
recently. Forgetting a mark loses nothing: the forgotten set is sent the
process's whole log on its next fence, as a new set would be, and the
receiver keeps the last value it is sent for each key.

**What the server reads is a log of keys, one entry per key.** Every key a
process commits at ``PMIX_REMOTE`` or ``PMIX_GLOBAL`` scope goes on its
``modex_log``, stamped with an increasing id, and a mark is the highest id
that set has been sent. The entry holds the key, not the value: the value
is stored once, and a contribution reads it when it is packed. For most
jobs that one copy is the server's own datastore (``mypeer``'s
``gds/hash`` module, which a read at ``PMIX_REMOTE`` answers from its
remote and global tables). For a job served by ``gds/shmem3``, a fence
moves the process's ``PMIX_GLOBAL`` values out of ``gds/hash`` and into
the node's local chain (see :doc:`shmem3`, "The server's one copy"), so
a contribution reads through ``pmix_gds_base_fetch_committed()``, which
reads ``gds/hash`` and then the job's own module. The one exception is a qualified value, which is
identified by its key and qualifiers together rather than by the
``PMIX_QUALIFIED_VALUE`` key they all travel under, and so keeps its value
on its entry. Distinct qualified values do not replace one another.

A deletion goes on as a *tombstone* — the key, marked deleted — and is
sent as the key with a ``PMIX_UNDEF`` value, since the exchange is
additive and leaving a key out removes nothing at the far end. A live
entry whose key the datastore no longer holds is sent the same way.
Committing a key again, or deleting it, takes the key's existing entry off
the log and appends the new one with a fresh id. That is correct for every
set at once: the new entry's id is above the old one's, so any set that
had not been sent the old entry has not been sent the new one either, and
the receiver keeps the last value it is given for a key, so it never
needed the one replaced. A set that never held the key may be sent a
tombstone for it, which the receiver ignores.

So a fence carries each key at most once per process, and the log's live
entries are bounded by the number of distinct keys the process holds.

**A tombstone is dropped once every set has passed it.** Every set with a
mark at or above a tombstone's id has been sent it. A set with no mark
needs none: it is sent the process's data as it stands, and once any
tombstone has gone that contribution is flagged complete (below), which
removes deleted keys without naming them. So once the lowest mark the
process holds is past a tombstone — or the process holds no marks, in
which case a deletion leaves nothing on the log at all — the tombstone is
taken off the log. A process that deletes keys while some set never fences again
would still hold its tombstones for that set, so they are also bounded: a
process holds no more tombstones than it has live keys, or than
``PMIX_MODEX_MIN_TOMBSTONES`` (64), whichever is larger. Past that, the
server drops the mark furthest behind and reclaims again, until the
process is under the bound. A set whose mark is dropped is sent
everything on its next fence, as a new set would be. A mark dropped while
its own fence is still in flight is not recreated when that fence
completes, for the same reason: its tombstones may have gone with it.

**A set sent everything after a tombstone was dropped is told so.** Such a
set may hold a key that was deleted and whose tombstone it will now never
see. Each rank's blob therefore carries a flag byte after the proc, and
the server sets ``PMIX_GDS_MODEX_COMPLETE`` on it when the set has no mark
and the process has dropped a tombstone. A receiver given a complete blob
takes out every key it holds for that rank that the blob does not carry
(``gds/hash`` removes it from its remote table; ``gds/shmem3`` stores a
tombstone for it in the generation it is building). Only plain keys count,
on both sides: the log never sends a tombstone for a qualified value, and
a value held under qualifiers — a group's construct data, for one — need
not have come from the process's commits. A complete blob must name a
valid rank. A receiver given a blob without the flag stores it on top of
what it holds, as before.

Connect and group read the same log for a different audience — peers that
have seen none of it — and take every live entry, reading the values from
the datastore the same way.

**A server does not store a fence result over its own ranks.** A fence
result carries every participant's data, this server's own processes
included. Those processes' values are already in the datastore the log
reads from, and may be newer than the result: a process can commit again
while a fence over its earlier data is in flight. The fence-result walker
sets ``PMIX_GDS_MODEX_OWN`` on the blob of any rank this server holds a
modex log for, and neither ``gds/hash`` nor ``gds/shmem3`` stores such a
blob. Nothing would read ``gds/shmem3``'s copy: a reader on this node reads
these ranks from the local chain, and a reader on another node reads its
own server's modex. A fence result carrying only this server's ranks
therefore builds no modex generation.

.. note::

   **A Get in the window is answered by the direct-modex path.** A
   process's newer value lives only at its own server until a fence
   carries it. If the process commits during its own in-flight fence (from
   ``PMIx_Fence_nb``, or from another thread), a peer that reads the key
   before the next fence is not sent the newer value by the first one.
   The same holds when the process has two fences in flight over
   different participant sets and their results reach a peer's server in
   the other order: a complete blob packed before the commit can take out
   a key the other fence had just delivered there.

   Nothing is lost at the owning server, which still holds the value: an
   ordinary ``PMIx_Get`` that misses locally asks it through
   ``direct_modex``, which reads the value from that server's datastore.
   A ``PMIx_Get`` given ``PMIX_OPTIONAL`` or ``PMIX_IMMEDIATE`` does not
   make that request, and reads the key as not found until a later fence
   delivers it.

What the envelope says
^^^^^^^^^^^^^^^^^^^^^^

Apart from the complete flag on each rank's blob, a contribution does not
announce whether it is short or complete. Generations are read back
through the chain, so a generation that repeats what an earlier one
carried and one that does not are stored the same way; and a fence whose
participant set has no mark yet sends everything, which is a delta
against nothing rather than a different kind of thing. The complete flag
is needed only to take out keys whose tombstones were dropped.

The per-server flag byte in the envelope says just what it
always said: whether that server collected. That is a job-wide directive,
so every server in one fence must agree, and
``pmix_gds_base_store_modex`` compares the byte pairwise across the
contributing servers and raises the ``collection-mismatch`` help message
when they disagree.

The byte is also screened before it is compared, which matters
independently: the comparison only asks whether the senders agree with
each other, so a value they all agreed on and no datastore could act on
would otherwise pass straight through and its blobs be stored as an
ordinary contribution. Regression coverage is
``test_store_modex_blob_info()`` in ``test/unit/gds_datastore.c``.

.. note::

   A per-server marker distinguishing the two kinds was carried here for
   a while, on the theory that ``shmem3`` could drop the previous
   generation for a complete contribution. Nothing ever acted on it, so it
   is gone; the per-rank complete flag above has a different job.
   ``shmem3`` does now replace its chain, but it decides that itself,
   by the chain's length, and builds the generation that replaces it out
   of the chain - so the wire between servers still does not need to
   say. What does say is the segment blob a server sends its own
   clients, which marks a generation that replaces the chain (see
   :doc:`shmem3`).

Generations in shared memory
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

``shmem3`` gives each modex its own segment, and a contribution need not
repeat what an earlier one carried, so generation N+1 does not stand alone.
The segments are therefore a **newest-to-oldest chain** and a lookup walks
it until it finds the key. This is implemented.

A segment local clients have mapped is never written again, which is what
lets a client walk the chain with no lock. A generation that repeats what
an older one carried makes the older copy redundant rather than wrong,
since the walk stops at the newest segment holding the key, and a deleted
key is shadowed by the tombstone the newer generation carries.

The chain grows by one generation for every collecting fence, up to
``gds_shmem3_max_generations`` (default 4). The generation built onto a
chain that long is built *whole*: the server replays the chain into it,
oldest first and leaving out deleted keys, stores the contribution on top,
and publishes it in place of the chain. The generations it replaces stay
mapped until no client read that could have entered them is still
running, and are then given back; a client that missed the fence that
compacted the chain gives up its own copy rather than grow it. See
"Bounding the chains" in :doc:`shmem3`. What the server-side log bounds
is the *size* of each generation: a contribution carries each key at most
once per process, and a participant set sees only what changed since it
was last sent the process's data.

The walk has two shapes. A keyed lookup stops at the newest generation
that has the key. A ``NULL``-key lookup — "everything this process
published" — has to consult every generation and drop a copy of a key a
newer one already supplied, or the caller gets that key twice with the
stale value second.

Three properties make that work without disturbing the read path:

* Dropping the server's handle on a segment closes only the server's
  descriptor on it, so a client that still has the segment mapped keeps
  a valid mapping.
* Clients tell generations apart by segment name, which the segment blob
  carries.
* Each segment carries its own key index, so a generation is self-describing
  and no two generations need to agree about numbering.

A job that fences once holds a single generation, which is the single
lookup this has always been. The design, the chain and the address-space
arena that each generation is placed in are in :doc:`shmem3`.

Deleting a key
^^^^^^^^^^^^^^

Deletion is expressed through ``PMIx_Put`` rather than a new API, using four
additional ``pmix_scope_t`` values — ``PMIX_DEL_LOCAL``, ``PMIX_DEL_REMOTE``,
``PMIX_DEL_GLOBAL`` and ``PMIX_DEL_INTERNAL`` — that name the same audiences
as their storing counterparts but direct that the key be removed. The value
is ``NULL``. This is a sanctioned extension rather than a deviation:
:ref:`PMIx_Put(3) <man3-PMIx_Put>` already states that an implementation may
support additional scope values and must answer ``PMIX_ERR_NOT_SUPPORTED``
for one it does not.

``PMIX_DEL_INTERNAL`` takes effect immediately, since nothing leaves the
process. The other three are applied locally and then travel in the commit
stream — the commit message is already a sequence of ``{scope, buffer}``
blocks, so a deletion block needs no format change at all, only the new
scope value.

**A deletion cannot ride the delta record.** That record names keys for
the commit to *fetch back*, and a deleted key is precisely the one the
fetch will not find. Deletions are therefore stated directly, as their
own ``PMIX_DEL_*`` block, and they are emitted **before** the data
blocks: the server applies blocks in order, so a key deleted and then
published again in the same interval ends up present, and one published
and then deleted ends up absent. A delete also forces that commit to be
cumulative, which is what removes any need to order the per-key record
against the deletions.

The server screens the scope of every block it receives now. Previously
an unrecognized one silently discarded the data it labelled and carried
on; that is the wrong answer for a peer saying something we cannot act
on, and it is also what makes ``PMIX_ERR_NOT_SUPPORTED`` from
``PMIx_Put`` — checked against the server's version before the request is
ever made — the only way a caller can learn that its server is too old.

Propagation
^^^^^^^^^^^

Removing the key from the server's own store is only half of it. A client
caches what it reads about other processes and holds the job-level data it
was given at initialization, so every local client that ever looked the
key up still has it. The server therefore tells its local clients, on a
PTL tag of its own — a peer too old to know that tag never posted a
receive for it, which is the same reasoning IOF flow control uses. It goes
to every local client and tool that may read the job the key belongs to
from this server, except the one that asked for the deletion. That is not only the job's own
processes: a process may have cached data of any job it was allowed to
read, and one that never held the key removes nothing. A process that may
not read the job here now is not told. The notice is sent before the reply
to a fence whose data removed the key, so a process told the fence is done
no longer reads the key from its cache.

One notice names one process and lists its deleted keys. A commit sends
one notice to each peer however many keys it removes (a new notice for
each 1 MiB of key names), and the modex sends one per process whose keys
it removes.

That is also what finally answers
:ref:`PMIx_server_deregister_resources(3) <man3-PMIx_server_deregister_resources>`.
The global cache is copied into a namespace's datastore once, when that
namespace is first registered, and nothing re-reads it — so a
deregistration used to govern the namespaces registered *afterwards* and
leave every running job with its copy. It now takes the key back from the
namespaces that already hold it, and from their clients.

One case is deliberately excluded. A *qualified* deregistration that
prunes elements out of an entry rather than removing it has asked for
part of a value to go, so the correct propagation is the pruned value —
not a deletion, which would take from a namespace more than the host
asked to remove. That needs an update push, which does not exist.

``gds/shmem3`` needs a different answer, because it cannot take the key
out: a client reads the shared segment directly, and a segment a client
can see is never written again. It records a **tombstone** instead — the
key stays where it is and the module stops answering for it.

The tombstone is deliberately *not* in shared memory. Putting it there
would mean a whole new segment, mapped by every local client, for a few
bytes per deleted key — and it would still not save the step that
actually matters, since a client attaching after the removal has to be
told either way. Each process keeps its own record instead, built from
the notification its server already sends, and the list is added to the
cached job-info reply so a later arrival is told at attach time.

Reads consult it. Job-segment data is written once and never
re-published, so a tombstone against it always applies. Modex data can
legitimately come back, so a tombstone records the modex generation
current when it was made and shadows only generations up to that one —
a key deleted and then published again in a later fence is alive again.

The module interface gained one optional entry point for this,
``del_key``. ``gds/hash`` leaves it ``NULL``, because a delete reaches
its store like any other scope and it simply removes the key; the macro
reads a ``NULL`` slot as success. It exists for a module that keeps data
somewhere its store cannot reach.

**One property to know**: the notification is a one-way push with no
acknowledgement, so a removal reaches the other processes on the node
*promptly* rather than *synchronously*. A reader that raced it can see
the old value once more.

An older server silently discards a scope it does not recognize rather than
reporting an error, so a delete issued against one would appear to succeed
and do nothing. ``PMIx_Put`` therefore checks the server's version and
refuses with ``PMIX_ERR_NOT_SUPPORTED`` up front, and a ``PMIX_CAP_``
capability flag lets companion projects detect support at build time.


Summary
-------

* ``PMIx_Put`` is local; ``PMIx_Commit`` sends; ``PMIx_Fence`` with
  ``PMIX_COLLECT_DATA`` exchanges.
* Every wire format carries **key strings**. Indices are an internal
  storage detail.
* Inside the datastore a key is a ``uint32_t`` index. Reserved keys are
  pre-loaded from the generated dictionary; non-reserved keys are
  numbered on first sight, **per process**, so no two processes can be
  assumed to agree — and neither can two PMIx releases.
* That is harmless while indices stay inside one process, and becomes the
  governing constraint the moment a datastore is shared between
  processes.
* ``gds/shmem3`` resolves it for job data by having the server dictate
  its numbering once at initialization, and for modex data by giving each
  modex segment its own key index, written by the one process that owns
  the segment.
* The commit sends only what changed, and so does the fence
  contribution. The commit keeps the cumulative fetch as a full-resync
  fallback and the fence falls back to the full set when it has nothing
  to be a delta against; a delta is marked in the envelope's existing
  ``shmem3``'s modex generations become a chain that is searched newest to
  oldest.
* **Deleting a key is the same mechanism seen from the other side**: a
  ``PMIX_DEL_*`` scope on ``PMIx_Put``, stated in the commit and in the
  next collecting fence, and answered by a removal in ``hash`` and a
  tombstone in ``shmem3`` — which is what finally lets a deregistration
  retract information a running job already holds.
