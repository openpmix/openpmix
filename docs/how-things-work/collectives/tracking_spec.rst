.. _collectives-tracking-spec:

Specification: Tracking Local Collective Participation
======================================================

.. note::

   This is a *design specification*. It states how the PMIx server is
   required to track local participation in collective operations, and
   in particular how it must account for participants whose connections
   are lost. It documents the intended behavior and the invariants that
   any implementation must preserve. The companion implementation plan
   lives alongside this document in the same directory.

Scope
-----

This specification covers the server-side tracking of *local*
participation in the collective operations that PMIx assembles on a node
before forwarding to the host environment:

* ``PMIx_Fence`` / ``PMIx_Fence_nb`` (``PMIX_FENCENB_CMD``)
* ``PMIx_Connect`` / ``PMIx_Connect_nb`` (``PMIX_CONNECTNB_CMD``)
* ``PMIx_Disconnect`` / ``PMIx_Disconnect_nb`` (``PMIX_DISCONNECTNB_CMD``)
* ``PMIx_Group_construct`` / ``_destruct`` (``PMIX_GROUP_CONSTRUCT_CMD``,
  ``PMIX_GROUP_DESTRUCT_CMD``)

It does **not** cover the global (inter-node) phase, which is the
responsibility of the host environment, nor the wire encoding of the
collected data, which belongs to ``bfrops``.

Background: how a collective is assembled
-----------------------------------------

A collective names a set of participating processes. Some of those
processes are *local* — clients connected to this
server — and some may be remote. The server's job in the local phase is
to wait until **every local participant has contributed** its call, then
pass the assembled operation up to the host for global completion.

The server represents each in-flight collective with a *tracker*. For
fence/connect/disconnect this is ``pmix_server_trkr_t`` (defined in
``src/include/pmix_globals.h``); group operations use the parallel
``grp_block_t`` / ``grp_trk_t`` structures in
``src/server/pmix_server_group.c``. Trackers live on the server-global
lists ``pmix_server_globals.collectives`` and
``pmix_server_globals.grp_collectives`` respectively.

A tracker records, among other things:

* the participant list (``pcs`` / ``npcs``) as originally supplied;
* the *expected* number of local participants (``nlocal``) — the number
  of distinct local procs the participant list names, so a proc named
  more than once, or both by rank and by its namespace's wildcard,
  is expected to contribute once;
* a list of the contributions received so far (``local_cbs``, a list of
  ``pmix_server_caddy_t``, one entry per contributing peer);
* whether the tracker *definition* is complete (``def_complete``: every
  participating namespace has been registered so ``nlocal`` is known to
  be final);
* whether the operation has already been handed to the host
  (``host_called``).

When a local client calls the collective, the server locates or creates
the matching tracker and appends the caller's caddy to ``local_cbs``.

The counter-based completion test and its flaw
----------------------------------------------

Historically, local completion has been decided by comparing a count of
contributions against the expected local count. In the current code the
test appears (in several places) as:

.. code-block:: c

   if (trk->def_complete &&
       pmix_list_get_size(&trk->local_cbs) == trk->nlocal) {
       /* local phase complete -- forward to host */
   }

That is: *the number of contributions received equals the number of
local participants expected.* This is a **cardinality** test — it counts
contributions and expected participants, but it does not record *which*
specific participants have contributed.

Separately, when a client's connection is lost, the server must account
for its departure so that a collective it was expected to join does not
hang forever. The lost-connection handler
(``lost_connection`` in ``src/mca/ptl/base/ptl_base_sendrecv.c``)
currently, for each tracker the departing peer belongs to:

#. decrements the expected count (``--trk->nlocal``); and
#. removes any contribution the peer had already made from
   ``local_cbs`` (matched by process name).

Because participation is tracked only as a count, these two adjustments
race against the ordinary participation path. The failure has two
distinct symptoms.

**1. Early completion.** A cardinality test cannot tell the difference
between "this participant has not called yet" and "this participant
called and then died." If the expected count is reduced for a
participant whose contribution was already counted, the remaining live
participants can drive the count to the (now lowered) threshold before
they have all actually called in. The collective completes early and is
forwarded to the host with a subset of the intended local contributions.

   *Illustration.* A fence expects three local participants: ranks 0, 1,
   and 2. Rank 0 calls the fence; its contribution is counted. Rank 0
   then dies before ranks 1 and 2 call. In a pure counter model, rank
   0's contribution remains counted while the expected total is
   decremented to two; when ranks 1 and 2 call, the count reaches the
   lowered threshold of two and the fence completes — even though it was
   supposed to also include the (still-live-at-call-time) semantics of
   all three, and rank 2 may not yet have called at all.

**2. Loss of already-delivered data.** For a data-collecting fence, a
participant's contribution *is* its modex data. Discarding a departed
participant's contribution after it was delivered removes that data from
the assembled collective, so the surviving participants receive an
incomplete result — a silent correctness error, not merely a timing one.

The root cause in both cases is the same: **participation is tracked as a
count rather than by participant identity.** A count cannot answer the
one question the lost-connection handler must ask — *"has this specific
participant already contributed?"*

Required model: track participation by identity
-----------------------------------------------

The server must track local collective participation **by participant
identity**, not by a bare counter. Conceptually, each tracker maintains
three sets of local participants:

``expected``
    The local participants the collective is waiting on. Established as
    namespaces register and as the participant list is resolved against
    the set of local processes (including ``PMIX_RANK_WILDCARD``
    expansion). A participant enters ``expected`` when it is known to be
    a local member of the operation.

``contributed``
    The local participants that have delivered their call for this
    collective, together with whatever data or info that call carried.
    A participant enters ``contributed`` exactly once per required
    contribution.

``departed``
    Local participants that were lost **before** contributing - by
    abnormal termination, or by the host deregistering the client. A
    participant enters ``departed`` only if it was expected and had not
    already contributed. A rank that dropped its connection by calling
    ``PMIx_Finalize`` is **not** departed — see *A graceful finalize is
    not a departure* below.

Completion rule
~~~~~~~~~~~~~~~

The local phase is complete when the tracker definition is complete
(``def_complete``) **and every expected participant has been accounted
for** — that is, each expected participant is either in ``contributed``
or in ``departed``:

.. code-block:: text

   local_complete  ==  def_complete
                       AND  (contributed ∪ departed)  ⊇  expected

Equivalently, the collective is still pending as long as at least one
expected participant has neither contributed nor departed.

This must be the **single** completion predicate used everywhere the
question "is this collective locally complete?" is asked. Today that
question is asked, with a hand-rolled cardinality test, in at least six
places (the fence, connect, and disconnect contribution paths; the two
late-registration re-checks in ``pmix_server_registration.c``; and the lost-connection
handler). All of them must consult one shared predicate so the accounting
can never diverge between call sites.

Lost-connection accounting rules
---------------------------------

When a connection is lost, or the host deregisters a client
(``PMIx_server_deregister_client``), for every tracker (on **both** the
``collectives`` and ``grp_collectives`` lists) in which the departing
peer is an expected participant, the server must apply exactly one of the
following, based on whether that specific participant has already
contributed:

**Case A — the participant had already contributed.**
   *Ignore the loss for purposes of this collective.* The contribution
   stands: it remains in ``contributed`` and its delivered data remains
   part of the assembled collective. The expected count is **not**
   reduced and the contribution is **not** removed. The participant has
   already discharged its obligation to this collective; its subsequent
   death is irrelevant to local completion.

**Case B — the participant had not yet contributed.**
   The participant can never contribute now, so move it from
   ``expected`` accounting into ``departed`` (in the counter view: it is
   removed from the set of contributions still being waited on). This
   allows the collective to complete once the remaining live participants
   contribute, rather than hanging forever on a participant that will
   never call.

In both cases the completion predicate is then re-evaluated. If the
collective has become locally complete as a result, it is processed
exactly as it would be on a normal final contribution (see *Interaction
with the host handoff* below).

Note the asymmetry with the current implementation, which in every case
both decrements the expected count *and* removes any prior contribution.
Case A above forbids both of those adjustments; that is the specific
change that fixes the flaw.

A graceful finalize is not a departure
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Neither case applies to a socket that dropped because the client called
``PMIx_Finalize``. Such a rank has **not** left the accounting: the
server deliberately keeps it — ``nptr->nlocalprocs`` is not decremented,
the peer object is tombstoned rather than retired, and the rank stays a
registered member of its namespace — precisely so it may ``PMIx_Init``
again and be counted. Every tracker's ``expected`` set therefore still
contains it, and it is still free to contribute.

Recording it in ``departed`` as well counts the one rank twice, and the
collective can then complete without it. The MPI Sessions cycle
(``PMIx_Init`` → fence → ``PMIx_Finalize``, repeatedly) makes that
routine: the ranks of cycle *N* finalizing behind a faster peer that has
already opened cycle *N+1*'s fence satisfy that fence's ``expected``
count between them, so it completes on a single contribution and reports
``PMIX_ERR_LOST_CONNECTION``. The fence sequence then desynchronizes by
whole cycles — the surviving ranks open a fence the fast rank has
already passed, its next fence merges into theirs (a collect/no-collect
mismatch there surfaces as ``PMIX_ERR_INVALID_ARG``), and the run either
limps on out of step or wedges. See issue #4113, and #3931 for the
original diagnosis.

The rule is therefore: **loss accounting applies to an abnormal
termination only.** A finalizing rank that had already contributed is
Case A in any event, so ignoring the finalize entirely gives up nothing
but Case B — which is the case that must not fire here.

The server cannot tell whether a finalized rank will return. The host
can: once the process has terminated, the host deregisters the client
(``PMIx_server_deregister_client``), and that **is** a departure. Every
tracker that names the rank and has not received its contribution
records it in ``departed`` (Case B), so a rank that finalizes and never
returns does not leave its peers waiting. ``PMIX_TIMEOUT`` is optional
and cannot be relied on for this. Guessing at finalize that the rank is
not coming back is what breaks every well-formed program that recycles.

A host that never deregisters its clients gives up that release: a
collective waiting on a finalized rank that never returns then waits
until its ``PMIX_TIMEOUT``, or indefinitely if it has none. See
:doc:`/how-things-work/connections`.

A departure also has to reach collectives that do not exist yet. A
collective over a whole namespace (``PMIX_RANK_WILDCARD`` - what
``PMIx_Fence(NULL, 0)`` sends, and so what ``MPI_Finalize`` uses) expects
``nptr->nlocalprocs`` local contributions, so a departed rank must leave
that count too. Both kinds of departure - an abnormal termination, and the
host's deregistration - go through one routine,
``pmix_server_rank_lost()``, which records the rank as departed in every
tracker in flight and decrements the count, **once**: the rank entry's
``lost`` flag is how the second of the two to arrive knows the first has
done it. They can arrive in either order. A host typically deregisters a
dead process as it reaps it, which can be before the server has read the
closed socket, and deregistration then closes the socket itself, so the
lost-connection handler never sees it at all. A departed rank leaves
``nfinalized`` as well, so that ``nlocalprocs == nfinalized`` still means
"every remaining local process has finalized".

A departed rank can come back: the host starts its process again under the
same rank - registering it again, with or without having deregistered it,
or simply handing the new process the rank through
``PMIx_server_setup_fork``. ``pmix_server_rank_returned()`` then counts it
back into ``nlocalprocs``, so every collective counted from then on waits for
it. (A process that execs is not one: the program it becomes finds no
identity in its environment and comes up as a singleton.)

Collectives in flight when it returns are left as they are, because the new
process may never join them. If it does, its contribution is counted exactly
once, by ``pmix_server_trk_join()`` (and ``grp_member_joined()`` for groups):

* lost while the collective waited for it - it is on ``departed``, and is
  taken off;
* lost before the collective was counted - it was left out of ``nlocal`` and
  recorded on the tracker's ``excluded`` list, so it is counted in now. Left
  alone, its contribution would stand in for a participant that has not
  called, and the collective would complete without that one;
* already contributed through the connection it lost - the same process
  calling again, counted once (``nduplicate``).

The last applies to every rank, returned or not: a contribution from a
rank already on ``local_cbs`` - a second call on the same connection, or
one made after it reconnected - is counted in ``nduplicate``, so the
contributed set gains nothing from it. Its caddy is answered with the
others.

A lost rank is left out of a collective's count however the collective names
it. A whole-namespace count comes from ``nlocalprocs``, which the loss
lowered; a collective naming ranks individually used to count a lost rank
that had not yet been deregistered, and so waited for a process that was
gone. And one left out and then lost again before contributing is not
counted as departed either, since it was never counted as expected.

When an update changes the count
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The host can also change ``nlocalprocs`` itself. An update
(``PMIx_server_register_nspace`` with ``PMIX_NSPACE_UPDATE``) carrying a
count of zero or more gives the job's number of processes on this node
after a restart or a growth; ``set_local_count()`` applies it. It never
goes below the ranks still registered: each of those leaves through
``pmix_server_rank_lost()`` when the host deregisters it, and lowering the
count for it here as well would take it out twice. What is above them is
*room* - places for ranks that have not arrived.

**Room is kept by the growth that made it.** A whole-namespace collective
counts ``nlocalprocs`` when it is counted, so whether it waits for a given
unarrived rank depends on whether that rank's place existed then. Room as
a single number cannot say that, so ``nptr->room`` holds one
``pmix_grow_room_t`` per growth: the growth's number, taken from the
server-wide ``grow_epoch`` counter, and how many of its places are still
empty; ``nptr->grow_room`` is their total. A fence tracker records the
counter's value when it counts a namespace (its ``nslist`` entry), and a
group block when it counts its members, so a collective counted a growth's
places exactly when its recorded value is at least the growth's number.
The places the registration itself counted carry no growth - every
collective that counted the namespace counted them - and are what is left
of ``nlocalprocs`` after the live ranks and ``grow_room``.

**A rank takes the place it was counted in.** A rank registering for the
first time (``pmix_server_rank_added()``) fills one of the registration's
places while any is left, and only then the oldest growth's. A rank
coming back (``count_back_in()``) takes a growth's place, or a new one:
it left ``nlocalprocs`` when it was lost, so the registration's places
were never its. The rank carries the number of the place it filled, and a
collective counted before that growth puts it on ``excluded`` rather than
waiting for it, to be counted in if it joins - the returning-rank rules
above. Filling a growth's place first would give a rank the registration
counted a number a collective counted before the growth did not cover:
that collective would exclude a rank it was waiting for, and go on
waiting for the growth's rank, which it never counted.

**A count below what is outstanding drops places, and every collective
that counted one stops waiting for it.** ``room_drop()`` takes the newest
growth's places first, then the registration's, and for each it hands
``pmix_server_trk_room_dropped()`` and ``pmix_server_grp_room_dropped()``
the growth's number and how many places went. Each lowers ``nlocal`` on
every collective in flight that counted those places and names the
namespace with ``PMIX_RANK_WILDCARD``, and hands it on if that leaves it
complete - ``PMIX_EXECUTE_COLLECTIVE`` for a tracker, ``forward_to_host``
for a group block. A collective that names ranks individually is not
touched: it counts a namespace only once every rank it names is
registered, which no outstanding room allows. Without this, a collective
counted with a dropped place waited for a rank that was not coming,
bounded only by ``PMIX_TIMEOUT``.

Two orderings follow from dropping room being able to complete a
collective:

* The update applies its count only after the rest of it has been
  stored. A collective handed to the host cannot be taken back if the
  update then fails.
* ``pmix_server_execute_collective`` drops a tracker that is already
  ``host_called`` or ``completion_fired``. The drop, like the
  registration sweeps, queues the tracker, and a contribution that
  arrives before the queued run finds it complete and hands it on first.

The "dropped room" cases in ``test/unit/rank_lost`` (fence) and
``test/unit/server_group`` (group) and the "room an update adds" phase of
``test/unit/nspace_grow`` (which place a rank fills) cover this.

Status reporting on loss
~~~~~~~~~~~~~~~~~~~~~~~~~

When a loss affects a collective, the server continues to report the
outcome to the surviving participants via the
``PMIX_LOCAL_COLLECTIVE_STATUS`` info field on the tracker:

* If at least one expected participant still remains after the loss is
  accounted for, the status is ``PMIX_ERR_PARTIAL_SUCCESS``.
* If the loss leaves no remaining live participants, the status is
  ``PMIX_ERR_LOST_CONNECTION``.

A loss falling under Case A (the participant already contributed) does
not by itself change the set of remaining participants and therefore does
not, on its own, downgrade the status.

Required architecture: a single tracking service
-------------------------------------------------

The behaviors above must be provided by **one collective-tracking service
with a single code path**, shared by all four operations, rather than by
per-operation copies of the accounting logic.

Today the logic is duplicated. Fence, connect, and disconnect use
``pmix_server_trkr_t`` on ``pmix_server_globals.collectives``; group
operations use the parallel ``grp_block_t`` / ``grp_trk_t`` pair on
``pmix_server_globals.grp_collectives``. The two carry essentially the
same state — participant list, expected count, definition-complete flag,
contribution list, host-handoff flag, lock, event — split across slightly
different layouts, and the completion test is hand-rolled at each of the
six-plus call sites that ask "is this collective locally complete?" This
duplication is precisely what let the group path drift out of sync: the
lost-connection handler was never taught about ``grp_collectives``, so
group collectives receive no loss accounting at all.

Consolidating removes that class of defect by construction. The service
must own:

* tracker lifecycle (locate-or-create, release);
* the identity accounting — the ``expected`` / ``contributed`` /
  ``departed`` sets;
* the single completion predicate defined above, evaluated in exactly one
  function;
* lost-connection accounting (Case A / Case B), applied uniformly to
  every tracker on a single tracker list;
* the host-handoff gate (``host_called``); and
* delivery of results to the surviving local participants.

Behavior that genuinely differs between operations must be confined to a
small set of per-operation hooks the service invokes — which host
callback to forward to, and how to assemble the operation's payload
(modex-data collection for fence; context-id assignment and group-info
aggregation for group construct). Everything else is shared. Sharing the
logic in exactly one place is the only tractable way to keep the
invariants below true: a predicate or a rule that exists once cannot
drift out of agreement with a copy of itself.

**What "single" means in practice.** The fence, connect, and disconnect
operations do share one tracker type (``pmix_server_trkr_t``), and for
them the requirement is literal: one struct, one predicate, one loss
routine. The group operations are the exception. Their tracker is a
two-level structure — a ``grp_block_t`` owning a list of ``grp_trk_t``
members, one per call signature — because a single group construct can
be assembled from several distinct signatures (leader, followers,
bootstrap), the contribution count is the number of member trackers
rather than the size of a single contribution list, and the block carries
group-only state (context-id assignment, group-info aggregation). Forcing
that onto ``pmix_server_trkr_t`` would be an invasive rewrite of delicate,
HPC-critical code that currently has no automated test coverage. The
consolidation requirement for the group family is therefore satisfied by
sharing the *semantics* — the same completion-predicate shape
(contributed + departed ≥ expected) and the same Case A / Case B
lost-connection rules — expressed in the group's own structure and
reached through a single exported entry point, rather than by collapsing
the two structs into one. Invariant 7 below is stated in these terms.

Additional required behaviors
-----------------------------

**A rank has one peer at a time.** A server refuses a second
connection for a rank that already has one (see
:doc:`/how-things-work/connections`), so the expected count
(``nlocal``), the contribution check and loss accounting are all per
*rank*, matched by process name. A rank that loses its connection and
connects again is a new peer of the same rank. Whatever its earlier peer
delivered stays in the collective, because **a loss never removes a
contribution at all** (Case A does nothing).

**Contribution is idempotent and terminal.** A given required
contribution is recorded once. Once recorded, it is never removed by
loss accounting (Case A). A duplicate call for the same required
contribution must not double-count toward completion.

**Late registration must not race the accounting.** Namespaces and
clients may register after a collective has already begun (the host may
spawn a client that calls in before the local ``register_client`` event
fires). The paths that raise ``nlocal`` / grow ``expected`` on late
registration and then re-test completion must use the same identity-based
predicate, so that a late registration and a concurrent loss cannot
combine to complete a collective early. An update that drops room lowers
``nlocal`` and re-tests completion through the same predicate.

**A group waits for a job it has not been told of, but not for one that has
ended.** A group block naming a namespace the server does not hold is not
counted until that namespace is registered. The exception is a namespace
that has ended here: it will not be registered, so it counts as having no
local procs, and the block goes to the host once the other members have
called. The host decides what becomes of an operation naming a job that is
over. The server remembers the last 256 namespaces to end
(``pmix_server_nspace_has_ended()``), and looks at the waiting blocks again
when one does. A process of the ended job that had already called is counted
in when the block is, because its contribution stands (Case A) and would
otherwise fill the place of a member that has not called.

**Interaction with the host handoff.** Once a tracker has been forwarded
to the host (``host_called`` is set), local completion has already
occurred and the local accounting is frozen: a subsequent loss must not
attempt to re-complete or re-forward the collective. The server waits for
the host to return, then delivers the result to whichever local
participants are still connected. Losing a participant after handoff only
affects whether a reply can be delivered to that participant — never the
completion or contents of the collective.

**A driven completion claims the tracker.** ``host_called`` covers only
the handoff to the host. A collective that never reaches the host - a
strictly local fence is the ordinary case, and two error paths
deliberately clear ``host_called`` - is completed by calling the
tracker's own completion function, and that call is asynchronous: it
thread-shifts, and only when the handler runs does it reply to the
participants on ``local_cbs``, unlink the tracker from the collectives
list and release it. Until then the tracker is still on the list and
still satisfies the completion predicate, because ``local_cbs`` is
drained by that handler and by nothing earlier. It therefore looks, to
anything walking the list, exactly like a collective that is complete
and unclaimed.

Driving its completion a second time in that window hands two handlers
the same tracker to unlink and release: the second reads and re-releases
memory the first freed, and unlinks through freed list links, corrupting
the collectives list. Admitting a *new* participant in that window is
the same mistake from the other side - the caddy is freed with the
tracker without ever being answered, hanging a client whose only mistake
was to call its next collective promptly. A tracker whose completion has
been driven must therefore be marked as spoken for, and every path that
can reach a tracker - the lost-connection sweep, the collective timeouts,
and the tracker lookup that joins a contributor to an in-flight
collective - must honor that mark.

**Group operations have the same requirement.** The group
construct/destruct trackers (``grp_block_t`` / ``grp_trk_t`` on
``grp_collectives``) use the same counter-based accounting and are
subject to the same flaw. They must adopt the identity-based
model and must be traversed by the lost-connection handler, which today
walks only the ``collectives`` list.

**A voluntary group leave is the deliberate cousin of a loss.** When a
member calls ``PMIx_Group_leave`` it will never contribute to an
in-flight construct/destruct of that group, exactly as a lost member
never will — the only difference is that the departure is intentional and
scoped to one named group rather than triggered by a dropped socket. The
group family therefore accounts a voluntary leave through the *same*
``departed`` machinery as a loss: the per-block routine
(``account_departed``) is reached from two entry points —
``pmix_server_grp_peer_lost`` (walks every block for a dropped peer) and
``pmix_server_grp_member_left`` (walks only the blocks for the named
group, invoked when the server intercepts the ``PMIX_GROUP_LEFT`` event
the leaving client generates). Case A / Case B and the completion
predicate are identical; a leave that completes a block's local phase
forwards it to the host on the survivors just as a loss does.

Invariants
----------

An implementation of this specification must preserve the following at
all times:

#. **A contribution, once recorded, is only ever removed by delivering
   the collective's result to that participant — never by loss
   accounting.**
#. **The expected participation set is reduced for a lost participant
   only if that participant had not yet contributed.**
#. **Local completion is decided by one shared predicate**, evaluated
   identically at every call site, expressed in terms of the
   ``expected``, ``contributed``, and ``departed`` sets.
#. **A collective completes locally if and only if its definition is
   complete and every expected participant has either contributed or
   departed-before-contributing.**
#. **After ``host_called`` is set, local loss accounting never re-drives
   completion** for that tracker.
#. **Once a tracker's completion function has been driven, nothing drives
   it again and no new participant joins it.** The completion is
   asynchronous, so the tracker outlives the call on the collectives list;
   for the duration it is spoken for, and every path that can reach a
   tracker must skip it.
#. **The rules apply uniformly** to fence, connect, disconnect, and group
   operations, and to every directly-connected client.
#. **Loss accounting is driven by abnormal termination and by host
   deregistration only.** A rank whose connection dropped because it
   called ``PMIx_Finalize`` is not recorded as departed and does not
   degrade a collective's status, since it remains in the expected set
   and may return - until the host deregisters it.
#. **Participation logic is shared, not copied.** Fence, connect, and
   disconnect are tracked by one tracker representation with one
   completion predicate and one lost-connection routine. Group operations,
   whose two-level tracker differs materially, reuse the same completion-
   predicate shape and the same Case A / Case B loss semantics through a
   single exported entry point rather than a private copy. No operation
   carries its own divergent copy of the participation rules.

Relationship to the current implementation
-------------------------------------------

The behaviors above are partially and fragilely approximated today: the
fence/connect/disconnect path attempts to remove a departed peer's
contribution from ``local_cbs`` while also decrementing ``nlocal``, but
it does so by process name, it discards
already-delivered data (violating invariant 1), it duplicates the
completion test across many call sites, and it does not cover group
operations at all. The implementation plan describes how to collapse the
two tracker families into the single identity-based tracking service
required here — one tracker representation, one completion predicate, one
lost-connection routine — while preserving the established tracker
lifecycle, the thread-safety (progress-thread / caddy) rules, and full
ABI and wire-format compatibility (the tracker structures are internal to
``libpmix``; no public type, API signature, or on-wire message layout
changes).
