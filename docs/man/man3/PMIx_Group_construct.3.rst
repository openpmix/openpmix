.. _man3-PMIx_Group_construct:

PMIx_Group_construct
====================

.. include_body

``PMIx_Group_construct``, ``PMIx_Group_construct_nb`` |mdash| Construct a new
PMIx group from a specified set of processes.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix.h>

   pmix_status_t PMIx_Group_construct(const char grp[],
                                      const pmix_proc_t procs[], size_t nprocs,
                                      const pmix_info_t directives[], size_t ndirs,
                                      pmix_info_t **results, size_t *nresults);

   pmix_status_t PMIx_Group_construct_nb(const char grp[],
                                         const pmix_proc_t procs[], size_t nprocs,
                                         const pmix_info_t info[], size_t ninfo,
                                         pmix_info_cbfunc_t cbfunc, void *cbdata);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxClient()
  # the peers is a list of Python ``pmix_proc_t`` dictionaries
  peers = [{'nspace': "testnspace", 'rank': 0},
           {'nspace': "testnspace", 'rank': 1}]
  # the directives is a list of Python ``pmix_info_t`` dictionaries
  pydirs = [{'key': PMIX_GROUP_ASSIGN_CONTEXT_ID,
             'value': True, 'val_type': PMIX_BOOL}]
  rc, results = foo.group_construct("mygroup", peers, pydirs)

The non-blocking form takes a Python callback in place of the returned
results, and reports only the status of the request itself:

.. code-block:: python3

  from pmix import *

  # the callback is executed on the PMIx progress thread once the group
  # has formed. It must not make a blocking PMIx call - hand the result
  # to another thread instead
  def mycb(status:int, results:list, cbdata):
      print("CONSTRUCT COMPLETE", status, results)
      cbdata.set()

  foo = PMIxClient()
  done = threading.Event()
  # passing None for the peers means "everyone in my job"
  rc = foo.group_construct_nb("mygroup", None, pydirs, mycb, done)
  # mycb is executed only if rc is PMIX_SUCCESS


INPUT PARAMETERS
----------------

* ``grp``: A NULL-terminated character string identifying the group. The string
  must be of length less than or equal to ``PMIX_MAX_NSLEN`` and may contain
  only characters accepted by the standard string comparison functions (e.g.,
  ``strncmp``). Each simultaneously-active group construct operation must use a
  unique identifier.
* ``procs``: Pointer to an array of ``pmix_proc_t`` structures naming the
  processes that are to compose the group.
* ``nprocs``: Number of elements in the ``procs`` array.
* ``directives`` (``info`` for the non-blocking form): Pointer to an array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` structs conveying user directives that
  qualify the operation (see `DIRECTIVES`_).
* ``ndirs`` (``ninfo`` for the non-blocking form): Number of elements in the
  ``directives`` array.

The blocking form returns results directly:

* ``results``: Address of a pointer that, upon successful return, is set to an
  array of :ref:`pmix_info_t(5) <man5-pmix_info_t>` structs containing any values
  returned by the operation (e.g., an assigned context ID). On a failed return it
  is set only when the values name members that never took part
  (``PMIX_COLLECTIVE_NONPARTICIPANTS``), and is ``NULL`` otherwise. May be
  ``NULL`` if the caller does not want the returned values. The caller is
  responsible for releasing the array with ``PMIX_INFO_FREE`` whenever it is set.
* ``nresults``: Address of a ``size_t`` that is set to the number of elements in
  the returned ``results`` array.

The non-blocking form takes two additional parameters in place of ``results``
and ``nresults``:

* ``cbfunc``: Callback function of type :ref:`pmix_info_cbfunc_t <man5-pmix_info_cbfunc_t>` to be executed once
  the group has been constructed.
* ``cbdata``: Opaque pointer that is passed, unmodified, to ``cbfunc``.


DESCRIPTION
-----------

Construct a new group composed of the specified processes and identified with
the provided group identifier. A *group* is a collection of processes desiring a
unified identifier for a purpose such as a group-wide event notification, or for
efficient collective operations across a subset of the processes in one or more
jobs. Upon completion of the construct procedure, each group member has access
to the job-level information of all namespaces represented in the group and the
contact information for every group member.

.. important::
   Only data the calling process has **committed** is exchanged. A value
   staged with :ref:`PMIx_Put(3) <man3-PMIx_Put>` and not yet committed has
   not been made public, so it is not shared here: commit it with
   :ref:`PMIx_Commit(3) <man3-PMIx_Commit>` before this call if the other
   participants are to see it. Data committed earlier remains available
   whether or not it has since been exchanged by a
   :ref:`PMIx_Fence(3) <man3-PMIx_Fence>`.

That contact information is contributed by the members themselves, and what it
consists of is worth being precise about: each member supplies exactly the
values it posted with :ref:`PMIx_Put(3) <man3-PMIx_Put>` at ``PMIX_REMOTE`` or
``PMIX_GLOBAL`` scope, less any reserved key. Every member of a group calls one
of the group construction entry points |mdash| that is what makes it a member
|mdash| so each supplies its own, and no server or host is required to sweep
the membership collecting it. The corollary is that the exchange contains what
its members put and nothing more; information the runtime computed rather than
the application posting it, such as fabric endpoint assignments, is job-level
data and reaches members that way instead. Where the group was assigned a
context ID, each contributed value is stored qualified by it, so the same key
from the same process in two different groups does not collide.

``PMIx_Group_construct`` is the blocking form: it does not return until all
specified processes have joined the group (or the operation fails). Returned
values are delivered in the ``results`` array. ``PMIx_Group_construct_nb`` is the
non-blocking form: it returns immediately, and the provided ``cbfunc`` is invoked
with the final status and any returned values once the operation completes.

Where the host knows that some members were alive but never took part, the
returned values include ``PMIX_COLLECTIVE_NONPARTICIPANTS``, an array of
``pmix_proc_t`` naming them. The non-blocking form delivers it whatever the
final status. The blocking form returns ``results`` on success and, on failure,
only when they include this list |mdash| so a caller that may receive one must
free ``results`` whenever it is set. See :ref:`collective-participants-label`.

As with all non-blocking PMIx APIs, callers of ``PMIx_Group_construct_nb`` **must**
keep the ``grp``, ``procs``, and ``info`` arrays valid until ``cbfunc`` is invoked.

Processes may engage in multiple simultaneous group construct operations, so long
as each is provided with a unique group ID. Processes in a group under
construction are not allowed to leave the group until construction is complete.

Construction methods
^^^^^^^^^^^^^^^^^^^^^

For purposes of construction, PMIx distinguishes two classes of group member.
*Leaders* have some global view of the group at construction time |mdash| for
example, the number of leaders or the process IDs of all leaders. *Members* know
only the group ID they are to join, with no other knowledge of the group's size
or membership. ``PMIx_Group_construct`` supports two collective construction
methods, selected by how the caller populates the ``procs`` array and the
directives; the fully asynchronous *invite* method is handled by the separate
:ref:`PMIx_Group_invite(3) <man3-PMIx_Group_invite>` API.

* **Collective method.** Every leader knows the process IDs of all other leaders
  and calls ``PMIx_Group_construct`` with the full array of leader process IDs.
  All leaders must call the API, and each must name the same processes, though not
  necessarily in the same order. A process named twice counts once, and
  ``PMIX_RANK_WILDCARD`` is the same as naming every process of that namespace.
  This is the traditional form of the operation.

* **Bootstrap method.** Each leader knows only *how many* leaders will participate,
  not their identities |mdash| the common case when two or more collections of
  processes join together (e.g., an MPI connect/accept) and only the "root"
  process of each collection knows of the others. Each leader passes only its own
  process ID in ``procs`` and **must** provide the ``PMIX_GROUP_BOOTSTRAP``
  attribute with a value equal to the number of leaders in the operation.
  Construction completes once the specified number of leaders (plus any added
  members) have called the API.

In either method, a leader may name additional processes that are to end up in the
final group |mdash| but that are not among the leaders |mdash| by supplying the
``PMIX_GROUP_ADD_MEMBERS`` attribute with an array of their process IDs. The PMIx
server library and host jointly aggregate the added members contributed across
leaders. Every process on an "additional member" list **must** itself call
``PMIx_Group_construct`` with ``NULL`` in the ``procs`` argument; this marks the
caller as an added member (rather than a leader) and lets the library register the
necessary events on its behalf. The construct operation cannot complete until all
leaders **and** all added members have called ``PMIx_Group_construct``, so that any
group or endpoint information provided by the added members is included in the
returned ``results`` array.

**A caller that names processes in** ``procs`` **must be among them.** This
holds for every leader, whatever the method. In the collective method the
``procs`` array lists every participant, so the caller is one of them. A
bootstrap leader names its own process ID. A leader supplying
``PMIX_GROUP_ADD_MEMBERS`` names the leaders, and is one of them. Any group
identifier appearing in ``procs`` is resolved to that group's members before
the check is made. A caller that is not among the processes it names is refused
with ``PMIX_ERR_NOT_A_MEMBER`` before the request reaches the host. The only
exception is an added member: it passes ``NULL`` in ``procs``, names nobody, and
is not checked.

**An add-members construct's ID is in use while it is being built.** On each
server, the first add-members leader to call records the leaders it names,
with any group identifier among them resolved to its members. Another leader
joins the construct there only if it names the same leaders. Any other
construct of that group ID is refused with ``PMIX_ERR_EXISTS``: a call naming
other leaders, a call of the collective method, and a bootstrap call. Every
leader on a server must therefore name the same set of leaders.

**One group ID is constructed by one method.** While a construct of the
collective method is waiting on a server for the rest of its callers, a call for
the same group ID joins it only if the caller is one of the processes the first
call named (``PMIX_ERR_NOT_A_MEMBER`` otherwise), and it names the same processes
as the first call did (``PMIX_ERR_BAD_PARAM`` otherwise). A leader that gives
``PMIX_GROUP_ADD_MEMBERS`` for that group ID is refused with
``PMIX_ERR_BAD_PARAM``.

The bootstrap and add-members methods are checked only this far. Their
``procs`` arrays list some of the participants, not all of them, and the
added members are named across leaders, some of them on other nodes. So the
library cannot tell whether the added members that call are the ones the
leaders named, or whether all of them called. That check belongs to the
host. Each call it is
handed carries ``PMIX_LOCAL_PARTICIPANTS``, which names the process that
actually made the call (see :ref:`collective-participants-label`).

.. note:: Versions of PMIx before v7.0 did not check bootstrap or add-members
   leaders. A bootstrap leader that passed some other process's ID in ``procs``
   was handed to the host under that ID. It is now refused. Code that passes
   its own ID, as this page has always required, is unaffected.

These methods and the responsibilities of the client library, server, and host are
described in full in
:ref:`Group Construction, Destruction, and Fault Tolerance <group-construction-label>`.

Membership changes and failures
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

If ``PMIX_GROUP_LEADER`` is provided, the declared leader (and only the leader)
will receive a ``PMIX_GROUP_MEMBER_FAILED`` event whenever a process fails or
terminates prior to calling ``PMIx_Group_construct(_nb)``. In the absence of a
declared leader, all participants that registered for the event receive it. The
event contains the identifier of the failed process plus any other information
the resource manager provided, giving the leader an opportunity to react |mdash|
for example, to invite an alternative member or to proceed with a smaller group.
The decision to proceed with a smaller group is communicated back to the PMIx
library in the results array returned at the end of the event handler, allowing
PMIx to adjust its accounting for completion of the procedure.

When construct is complete, each participant is given the final membership in the
results it returns (see ``PMIX_GROUP_MEMBERSHIP`` in `DIRECTIVES`_). No event
reports it.

Failure of the leader at any time causes a ``PMIX_GROUP_LEADER_FAILED`` event to
be delivered to all participants so they can optionally declare a new leader. A
new leader is identified by providing the ``PMIX_GROUP_LEADER`` attribute in the
results array returned from the event handler; only one process is permitted to
do so. The outcome of leader selection is communicated to all participants via a
``PMIX_GROUP_LEADER_SELECTED`` event. If no leader was selected, the status code
in that event carries an error value so participants can take appropriate action.

Any participant that returns ``PMIX_GROUP_CONSTRUCT_ABORT`` from the leader-failed
event handler aborts the construct procedure. Processes engaged in the blocking
form return with the ``PMIX_GROUP_CONSTRUCT_ABORT`` status; non-blocking
participants have their callback function invoked with that status.

.. note::

   Two of the features described here have not been implemented. They are under
   consideration, and may or may not be added:

   * ending the construct by returning ``PMIX_GROUP_CONSTRUCT_ABORT`` from an event
     handler; and
   * naming a new leader by returning ``PMIX_GROUP_LEADER`` from one.

   Three more are under construction. They will be added, but are not in this
   release:

   * telling the declared leader, and only the leader, that a process failed,
     whichever node each of them is on;
   * choosing, by what a handler returns, to proceed with a smaller group; and
   * replacing a process that failed, or did not join, with another.

   Nothing a handler returns currently changes the course of a construct. Whether
   it proceeds with a smaller group is decided by the directives it was given:
   ``PMIX_GROUP_FT_COLLECTIVE``.

   ``PMIX_GROUP_MEMBER_FAILED`` goes to every surviving participant that
   registered for it, on any node, whether or not there is a leader. It may arrive
   before or after the construct returns.

   The library does not itself raise the ``PMIX_GROUP_LEADER_SELECTED`` event: an
   application that wants a new leader has to agree on it by its own means, and
   can then announce the choice by raising that event with
   :ref:`PMIx_Notify_event(3) <man3-PMIx_Notify_event>`.


DIRECTIVES
----------

The following attributes are relevant to this operation:

* ``PMIX_GROUP_ID`` (char*) |mdash| the user-provided group identifier. This is
  normally passed as the ``grp`` argument; the attribute form is accepted as an
  equivalent means of conveying the identifier.
* ``PMIX_GROUP_LEADER`` (bool) |mdash| declare this process to be the leader of
  the construction procedure. If a process provides this attribute, failure
  notification for any participating process goes only to that process. In the
  absence of a declared leader, failure events go to all participants. This is
  under construction: see the note in `Membership changes and failures`_.
* ``PMIX_GROUP_OPTIONAL`` (bool) |mdash| participation is optional; do not return
  an error if any of the specified processes terminate without having joined
  (default: ``false``).
* ``PMIX_GROUP_NOTIFY_TERMINATION`` (bool) |mdash| establishes the group's failure
  policy for the eventual teardown: when a member is lost before it calls destruct,
  report the loss to the survivors via a ``PMIX_GROUP_MEMBER_FAILED`` event and
  complete the destruct with success, rather than reporting an error (default:
  ``false``). This directive is supplied here at construct time but governs
  :ref:`PMIx_Group_destruct(3) <man3-PMIx_Group_destruct>`; the library remembers it
  and re-applies it to the destruct automatically.
* ``PMIX_GROUP_ASSIGN_CONTEXT_ID`` (bool) |mdash| request that the resource
  manager assign a unique numerical (``size_t``) context ID to the group. The
  value is returned in the ``results`` array (or in the callback).
* ``PMIX_GROUP_BOOTSTRAP`` (size_t) |mdash| select the *bootstrap* construction
  method (see `DESCRIPTION`_). The value is the number of leaders that will start
  the construction. Each leader passes only its own process ID in ``procs``.
  Required of every leader participating in a bootstrap operation.
* ``PMIX_GROUP_ADD_MEMBERS`` (pmix_data_array_t\*) |mdash| an array of
  ``pmix_proc_t`` naming processes that are not included in the ``procs`` array but
  are to be part of the final group. May be supplied by any leader in either the
  collective or bootstrap method. Each named process must itself call
  ``PMIx_Group_construct`` with ``NULL`` for ``procs``.
* ``PMIX_GROUP_FT_COLLECTIVE`` (bool) |mdash| if true, complete the construct on
  the surviving members when a required member is lost, delivering a
  ``PMIX_GROUP_MEMBER_FAILED`` event for each loss, instead of aborting the
  operation (default: ``false``). If every member on a node is lost before any
  of them called, the server there has nothing to pass to its host, and the
  construct may wait for that node. Give ``PMIX_TIMEOUT`` as well, to bound the
  wait.
* ``PMIX_GROUP_INFO`` (pmix_data_array_t\*) |mdash| an array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` containing data that is to be shared
  across all members of the group during construction. When the array is passed
  to the host, its first element must be the process ID (marked by
  ``PMIX_PROCID``) of the process that provided it.
* ``PMIX_GROUP_LOCAL_CID`` (size_t) |mdash| the local context ID for the
  providing process as a member of this group. It is supplied as an entry within
  the process's ``PMIX_GROUP_INFO`` array so that it is shared with the other
  group members during construction.
* ``PMIX_GROUP_LOCAL_ONLY`` (bool) |mdash| the group operation involves only
  processes that are local to this node, allowing the library to complete it
  without engaging the host environment.
* ``PMIX_TIMEOUT`` (int) |mdash| return an error if the group does not assemble
  within the specified number of seconds. This targets the scenario where a
  process fails to participate due to hanging.

The following values may be returned in the ``results`` array (or the
non-blocking callback):

* ``PMIX_GROUP_CONTEXT_ID`` (size_t) |mdash| the numerical context ID assigned to
  the group by the resource manager, returned when ``PMIX_GROUP_ASSIGN_CONTEXT_ID``
  was requested.
* ``PMIX_GROUP_MEMBERSHIP`` (pmix_data_array_t\*) |mdash| an array of
  ``pmix_proc_t`` giving the final membership of the constructed group. The
  library does not reorder the membership the host returns, and a group rank -
  the group ID used as a namespace, with a rank - counts across this array in
  the order given. PRRTE, for example, returns the members in the order the participants
  listed them in their ``procs`` arrays.


RETURN VALUE
------------

For the blocking form, ``PMIX_SUCCESS`` indicates that the group was successfully
constructed and any returned values are available in ``results``. For the
non-blocking form, a return of ``PMIX_SUCCESS`` indicates only that the request
was successfully accepted for processing; the final status is delivered to
``cbfunc``, and the callback is not invoked if any other value is returned.

* ``PMIX_SUCCESS`` |mdash| the group was successfully constructed.
* ``PMIX_GROUP_CONSTRUCT_ABORT`` |mdash| a participant aborted the construct
  procedure in response to a member or leader failure.
* ``PMIX_ERR_NOT_A_MEMBER`` |mdash| the caller named processes in ``procs`` but
  is not itself among them. This applies to a leader of any method, including a
  bootstrap leader that did not pass its own ID. It is never returned to an
  added member, which passes ``NULL``. Also returned when the construct already
  under way for this group ID does not name the caller.
* ``PMIX_ERR_EXISTS`` |mdash| the group identifier is in use: by a group
  the server holds, as the name of a job the server knows, or by an
  add-members construct being built on the server, unless the caller is an
  add-members leader naming the same leaders.
* ``PMIX_ERR_BAD_PARAM`` |mdash| a required argument was invalid (e.g., a ``NULL``,
  empty, or over-length group identifier), or the call does not match the
  construct already under way for this group ID: it names other processes, or
  uses another method.
* ``PMIX_ERR_TIMEOUT`` |mdash| the group did not assemble within the time given
  by ``PMIX_TIMEOUT``, or the call came after that time had passed.
* ``PMIX_ERR_OUT_OF_RESOURCE`` |mdash| the caller already has as many group
  operations waiting to complete as the server allows one connection (1024), or
  a participant is in as many groups as it allows one process (65536).
* ``PMIX_ERR_NOT_SUPPORTED`` |mdash| the host environment does not support group
  operations.
* ``PMIX_ERR_INIT`` |mdash| the PMIx library has not been initialized.

Any other value indicates an appropriate error condition.


.. include:: /man/no-blocking-in-progress-thread.rst


.. seealso::
   :ref:`PMIx_Group_invite(3) <man3-PMIx_Group_invite>`,
   :ref:`PMIx_Group_join(3) <man3-PMIx_Group_join>`,
   :ref:`PMIx_Group_leave(3) <man3-PMIx_Group_leave>`,
   :ref:`PMIx_Group_destruct(3) <man3-PMIx_Group_destruct>`,
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`,
   :ref:`pmix_proc_t(5) <man5-pmix_proc_t>`
