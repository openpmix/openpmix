.. _man3-PMIx_Allocation_request:

PMIx_Allocation_request
=======================

.. include_body

``PMIx_Allocation_request``, ``PMIx_Allocation_request_nb`` |mdash| Request an
allocation operation from the host resource manager or scheduler.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix.h>

   pmix_status_t PMIx_Allocation_request(pmix_alloc_directive_t directive,
                                         pmix_info_t *info, size_t ninfo,
                                         pmix_info_t **results, size_t *nresults);

   pmix_status_t PMIx_Allocation_request_nb(pmix_alloc_directive_t directive,
                                            pmix_info_t *info, size_t ninfo,
                                            pmix_info_cbfunc_t cbfunc, void *cbdata);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxClient()
  # ... after a successful foo.init() ...
  # the directives is a list of Python ``pmix_info_t`` dictionaries
  pyinfo = [{'key': PMIX_ALLOC_NUM_NODES,
             'value': 4, 'val_type': PMIX_UINT64}]
  rc, results = foo.allocation_request(PMIX_ALLOC_EXTEND, pyinfo)

  # the non-blocking form returns as soon as the request has been accepted
  # and reports the result by executing a callback on the PMIx progress
  # thread. The callback is run if and only if the call returned
  # PMIX_SUCCESS, and must not itself make a blocking PMIx call.
  def resultcb(status, results, cbdata):
      # results is a list of Python ``pmix_info_t`` dictionaries
      print("allocation completed:", foo.error_string(status), results)
  rc = foo.allocation_request_nb(PMIX_ALLOC_EXTEND, pyinfo,
                                 resultcb, "mycbdata")


INPUT PARAMETERS
----------------

* ``directive``: An allocation directive of type ``pmix_alloc_directive_t``
  identifying the requested operation (see `DIRECTIVES`_).
* ``info``: Pointer to an array of :ref:`pmix_info_t(5) <man5-pmix_info_t>`
  structures describing and qualifying the request (see `ATTRIBUTES`_). A
  ``NULL`` value is supported when no attributes are desired.
* ``ninfo``: Number of elements in the ``info`` array.


OUTPUT PARAMETERS
-----------------

* ``results`` (blocking form): Address where a pointer to an array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` structures containing the results of
  the request is returned. Set to ``NULL`` when no data is returned. The caller
  is responsible for releasing the returned array with ``PMIX_INFO_FREE`` when
  done.
* ``nresults`` (blocking form): Address where the number of elements in the
  returned ``results`` array is stored.

The non-blocking form replaces ``results`` and ``nresults`` with a callback:

* ``cbfunc``: Callback function of type :ref:`pmix_info_cbfunc_t <man5-pmix_info_cbfunc_t>` invoked with the
  final status and any returned data once the request has been processed.
* ``cbdata``: Opaque pointer that is passed, unmodified, to ``cbfunc``.


DESCRIPTION
-----------

Request an allocation operation from the host resource manager or scheduler.
Several broad categories of operation are envisioned, including the ability to:

* Request allocation of additional resources, including memory, bandwidth, and
  compute. Note that the new allocation will be disjoint from (i.e., not
  affiliated with) the allocation of the requestor |mdash| thus the termination
  of one allocation will not impact the other.
* Extend the reservation on currently allocated resources, subject to
  scheduling availability and priorities. This includes extending the time
  limit on current resources and/or requesting that additional resources be
  allocated to the requesting job. Any additional allocated resources will be
  considered part of the current allocation, and thus will be released at the
  same time.
* Release currently allocated resources that are no longer required. This is
  intended to support partial release of resources, since all resources are
  normally released upon termination of the job. Time can be released too: a
  job that will finish early can shorten its allocation's time limit.
* "Lend" resources back to the scheduler with an expectation of getting them
  back at some later time in the job, together with the corresponding ability
  to "reacquire" resources previously released.

``PMIx_Allocation_request`` is the blocking form: it does not return until the
operation is complete. Results are returned in the ``results``
and ``nresults`` parameters. ``PMIx_Allocation_request_nb`` is the non-blocking
form: it returns immediately, and the provided ``cbfunc`` is invoked with the
final status and any returned data once the operation has been processed.

A status other than ``PMIX_SUCCESS`` may come with results too |mdash| for
example, a host environment that answers ``PMIX_OPERATION_IN_PROGRESS`` can
return the identifier of the request. Both forms deliver whatever the host
returned, so a caller of the blocking form should check ``results``, and release
it, whatever the status.

If the request is for additional resources and it succeeds, the returned
results include the host environment's allocation identifier
(``PMIX_ALLOC_ID``) that the requester can use to reference the resulting
resources in, for example, a later spawn request.

As with all non-blocking PMIx APIs, callers of
``PMIx_Allocation_request_nb`` **must** keep the ``info`` array valid until
``cbfunc`` is invoked.


DIRECTIVES
----------

The ``directive`` argument is a value of type ``pmix_alloc_directive_t`` that
identifies the requested operation:

* ``PMIX_ALLOC_NEW`` |mdash| a new allocation is being requested. The resulting
  allocation will be disjoint (i.e., not connected in a job sense) from the
  requesting allocation.
* ``PMIX_ALLOC_EXTEND`` |mdash| extend the existing allocation, either in time
  or by adding resources. Time asked for with ``PMIX_ALLOC_TIME`` is added to
  what the allocation's limit has left.
* ``PMIX_ALLOC_RELEASE`` |mdash| release part or all of the existing
  allocation: some or all of its resources, or some of its time. Time given
  with ``PMIX_ALLOC_TIME`` is taken off what the allocation's limit has left.
  Attributes in the accompanying ``info`` array may be used to specify
  "lending" of those resources for some period of time.
* ``PMIX_ALLOC_REAQUIRE`` |mdash| reacquire resources that were previously
  "lent" back to the scheduler.
* ``PMIX_ALLOC_REQ_CANCEL`` |mdash| cancel the indicated allocation request.
* ``PMIX_ALLOC_ACTIVATE`` |mdash| bring resources the requestor already holds
  into service |mdash| e.g., start a daemon on an allocated node the runtime is
  not yet spanning so that jobs can be launched there. Nothing is asked of the
  scheduler and nothing is added to the allocation, so a host environment may
  honor this request where it must refuse a request for new resources.

Values at or above ``PMIX_ALLOC_EXTERNAL`` are reserved for
implementer-defined directives.


ATTRIBUTES
----------

PMIx libraries are not required to directly support any attributes for this
operation. However, any provided attributes must be passed to the host
environment for processing, and the PMIx library is required to add the
``PMIX_USERID`` and ``PMIX_GRPID`` attributes of the client process making the
request, in place of any the request carries. A request may name, with
``PMIX_REQUESTED_GRPID``, the group or account the allocation is to be charged
to, given as a number or a group name; the library passes it (as a number)
beside the process's group, and the host environment decides whether the
requester may use it. A group name that does not resolve fails the request
with ``PMIX_ERR_NOT_FOUND``. A ``PMIX_GRPID`` the request carries is not taken
as such a group: it is replaced like the ``PMIX_USERID``. A host relaying a
user's request passes on the ``PMIX_USERID`` and ``PMIX_GRPID`` its own up-call
carried; the server it relays to keeps them when the host runs as root or as
that server's own user (see :doc:`/hosts/authorization`).

Host environments that implement support for this operation are required to
support the following attributes:

* ``PMIX_ALLOC_REQ_ID`` (char*) |mdash| user-provided string identifier for
  this allocation request, which can later be used to query its status.
* ``PMIX_ALLOC_NUM_NODES`` (uint64_t) |mdash| number of nodes being requested.
* ``PMIX_ALLOC_NUM_CPUS`` (uint64_t) |mdash| number of CPUs being requested.
* ``PMIX_ALLOC_TIME`` (char*) |mdash| time for which the resources are being
  requested, specified in the usual ``months:days:hours:minutes:seconds``
  format, scanned from right to left (i.e., a value of ``"2"`` equates to two
  seconds). It is a duration, and the directive says what is done with it:
  with ``PMIX_ALLOC_NEW`` it is the allocation's time limit; with
  ``PMIX_ALLOC_EXTEND`` it is added to what the limit has left; with
  ``PMIX_ALLOC_RELEASE`` it is taken off. An allocation with no limit keeps
  none when time is added to or taken off it. A new allocation whose request
  names no time may be given a default limit by the scheduler; a query for
  ``PMIX_QUERY_DEFAULT_ALLOC_TIME`` returns it.

The following attributes are optional for host environments that support this
operation.

* ``PMIX_REQUESTOR`` (pmix_proc_t\*) |mdash| identifier of the process on whose
  behalf the request is being made, used when one process relays the operation
  to the PMIx library on behalf of another (the API itself takes no requestor
  parameter).

Identifying an existing allocation (for the ``PMIX_ALLOC_EXTEND``,
``PMIX_ALLOC_RELEASE``, ``PMIX_ALLOC_REAQUIRE``, and ``PMIX_ALLOC_REQ_CANCEL``
directives):

* ``PMIX_ALLOC_ID`` (char*) |mdash| the host-provided string identifier of the
  allocation to be operated upon (used both as a qualifier on input and, for a
  new-resource request, returned on output |mdash| see below).

Describing the resources being requested:

* ``PMIX_ALLOC_NODE_LIST`` (char*) |mdash| regular expression of the specific
  nodes being requested.
* ``PMIX_ALLOC_EXCLUDE`` (char*) |mdash| regular expression of nodes to exclude
  from scheduling consideration.
* ``PMIX_ALLOC_NUM_CPU_LIST`` (char*) |mdash| regular expression of the number
  of CPUs being requested on each node.
* ``PMIX_ALLOC_CPU_LIST`` (char*) |mdash| regular expression of the specific
  CPUs being requested on each node.
* ``PMIX_ALLOC_MEM_SIZE`` (float) |mdash| amount of memory being requested, in
  Mbytes.
* ``PMIX_ALLOC_RES_BLOCK`` (char*) |mdash| name of a previously-defined
  resource block to be allocated.
* ``PMIX_ALLOC_NUM_BLOCKS`` (uint64_t) |mdash| number of the specified resource
  blocks to allocate.
* ``PMIX_ALLOC_MAU`` (pmix_data_array_t*) |mdash| minimum allocatable unit for
  the system, expressed as an array of ``pmix_resource_unit_t`` structures.
* ``PMIX_ALLOC_IMAGE`` (char*) |mdash| name of the image that the requested
  nodes are to have on them.
* ``PMIX_MEM_ALLOC_KIND`` (char*) |mdash| comma-delimited list of memory kinds
  being allocated (e.g., ``system,mpi,rocm:device``).
* ``PMIX_GPU_SUPPORT`` (bool) |mdash| direct the application to enable (true)
  or disable (false) its internal library's GPU support.

Describing fabric resources being requested:

* ``PMIX_ALLOC_FABRIC`` (pmix_data_array_t*) |mdash| array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` structures describing a fabric
  resource request. It must include at least ``PMIX_ALLOC_FABRIC_ID``,
  ``PMIX_ALLOC_FABRIC_TYPE``, and ``PMIX_ALLOC_FABRIC_ENDPTS``, plus any other
  desired descriptors.
* ``PMIX_ALLOC_FABRIC_ID`` (char*) |mdash| key to be used when accessing this
  requested fabric allocation.
* ``PMIX_ALLOC_FABRIC_TYPE`` (char*) |mdash| type of desired transport (e.g.,
  ``tcp``, ``udp``).
* ``PMIX_ALLOC_FABRIC_PLANE`` (char*) |mdash| identifier string for the NIC
  (fabric plane) to be used for this allocation.
* ``PMIX_ALLOC_FABRIC_ENDPTS`` (size_t) |mdash| number of endpoints to allocate
  per process.
* ``PMIX_ALLOC_FABRIC_ENDPTS_NODE`` (size_t) |mdash| number of endpoints to
  allocate per node.
* ``PMIX_ALLOC_FABRIC_QOS`` (char*) |mdash| quality-of-service level being
  requested.
* ``PMIX_ALLOC_BANDWIDTH`` (float) |mdash| bandwidth being requested, in
  Mbits/sec.
* ``PMIX_ALLOC_FABRIC_SEC_KEY`` (pmix_byte_object_t) |mdash| fabric security
  key.

Controlling scheduling, timing, and lifecycle:

* ``PMIX_ALLOC_QUEUE`` (char*) |mdash| name of the queue being referenced.
* ``PMIX_ALLOC_PREEMPTIBLE`` (bool) |mdash| whether the jobs in the resulting
  allocation are to be considered preemptible (overridable at the per-job
  level).
* ``PMIX_ALLOC_BEGIN`` (char*) |mdash| direct the scheduler to defer the
  allocation until the specified time (see the attribute definition in
  ``pmix_common.h`` for the accepted time formats).
* ``PMIX_ALLOC_DEPENDENCY`` (char*) |mdash| defer the start of the allocation
  until the specified dependencies have successfully completed.
* ``PMIX_ALLOC_WAIT_ALL_NODES`` (bool) |mdash| whether to wait for all nodes to
  be scheduled before beginning to initialize and release nodes for use.
* ``PMIX_ALLOC_WARN_TIMEOUT`` (uint32_t) |mdash| request that the scheduler
  provide advance warning of the impending expiration of the allocation. The
  value is the number of seconds prior to expiration at which the warning is to
  be delivered via a ``PMIX_ALLOC_TIMEOUT_WARNING`` event.
* ``PMIX_ALLOC_TIME_LIMIT`` (char*) |mdash| the time limit an existing
  allocation is to have from now on, in the same format as
  ``PMIX_ALLOC_TIME``, replacing the limit it has |mdash| longer or shorter, or
  where it had none. Given with ``PMIX_ALLOC_EXTEND`` or
  ``PMIX_ALLOC_RELEASE``, and not together with ``PMIX_ALLOC_TIME``. A limit
  shorter than the time the allocation has already run ends it.
* ``PMIX_ALLOC_LEND`` (char*) |mdash| estimated time before the lent resources
  shall be available for return, in the same time format as ``PMIX_ALLOC_TIME``
  (used with the ``PMIX_ALLOC_RELEASE`` directive).
* ``PMIX_ALLOC_RELEASABLE`` (bool) |mdash| true if the entire allocation may be
  released.
* ``PMIX_ALLOC_SEQUENCE`` (uint32_t) |mdash| index recording the order in which
  the host environment acquired this allocation relative to the others it holds;
  larger values were acquired later, and no other meaning is implied.
* ``PMIX_ALLOC_SUBMIT_TIME`` (struct timeval) |mdash| time the host received the
  allocation request. Returned with ``PMIX_ALLOC_GRANT_TIME``, on the same
  clock; the difference is how long the request waited.
* ``PMIX_ALLOC_GRANT_TIME`` (struct timeval) |mdash| time the host learned the
  allocation was granted. Returned in the event reporting the grant and in the
  allocation's properties (``PMIX_QUERY_ALLOC_PROPERTIES``).
* ``PMIX_ALLOC_NOSHELL`` (bool) |mdash| immediately exit after allocating
  resources, without running a command.
* ``PMIX_ALLOC_NOT_WAITING`` (bool) |mdash| the requestor is not waiting for
  the allocation to be issued; it will discover the allocation by monitoring
  for the "allocated" event or by querying the system.
* ``PMIX_ALLOC_PROPERTY`` (char*) |mdash| name of an allocation property.

Controlling ownership, sharing, and inheritance:

* ``PMIX_ALLOC_TARGET`` (char*) |mdash| namespace to which the allocated
  resources are to be assigned; the host reserves the resources to members of
  that namespace.
* ``PMIX_ALLOC_SHARE`` (bool) |mdash| if true, make the allocated resources
  generally available within the requestor's session rather than reserving them
  solely for the requestor's namespace (false by default).
* ``PMIX_ALLOC_CHILD_SEP`` (bool) |mdash| whether the resulting allocation is
  independent from its parent, the requester. True asks that it not end when
  the requester terminates: it then lasts until it is released, its time
  limit expires, or the host ends it. False asks that it end with the
  requester, its resources then disposed of as ``PMIX_ALLOC_INHERITANCE``
  says. When the attribute is not given the host decides, and should
  document what it does. A host that grants allocations to tools will
  usually make them independent, since a tool typically exits as soon as it
  has its answer and the allocation is for what runs in it next.
* ``PMIX_ALLOC_INHERITANCE`` (pmix_alloc_inheritance_t) |mdash| inheritance
  rules to be applied to the allocated resources. If not provided, defaults to
  ``PMIX_ALLOC_INHERIT_DEFAULT``.
* ``PMIX_ALLOC_UID`` (uint32_t) |mdash| the user id the allocation is for.
* ``PMIX_ALLOC_GID`` (uint32_t) |mdash| the group id the allocation is for.
  Which values a requester may give is the host's decision; a host would
  typically accept its own user from any requester, and a group the
  requester belongs to. ``PMIX_USERID`` and ``PMIX_GRPID`` cannot say whom an
  allocation is for: they say who made the request.

Naming the resources to be activated (for the ``PMIX_ALLOC_ACTIVATE``
directive):

* ``PMIX_HOST`` (char*) |mdash| comma-delimited list of hosts to activate.
* ``PMIX_HOSTFILE`` (char*) |mdash| hostfile naming the hosts to activate.

At least one of the two must be given. The host environment interprets them
exactly as it interprets the same attributes elsewhere, and it may accept
additional forms within them; it is required to refuse any host the requestor
does not already hold, since granting one would be an allocation.

On successful completion of a request for additional resources, the returned
data includes ``PMIX_ALLOC_ID`` (char*), a host-provided string identifier for
the resulting allocation. Where the request named ``PMIX_ALLOC_UID`` and
``PMIX_ALLOC_GID``, the returned data includes them too, naming the user and
group the allocation was granted for.

Where a scheduler grants less than whole nodes, the returned data describes
what was granted on each node with:

* ``PMIX_ALLOC_NODE_RESOURCES`` (pmix_data_array_t*) |mdash| an array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>`, each a ``PMIX_NODE_INFO_ARRAY``
  for one node. It holds the node's ``PMIX_HOSTNAME`` and any of:

  * ``PMIX_ALLOC_CPUSET`` (char*) |mdash| the processing units granted on the
    node, as hwloc OS indices in hwloc's list syntax (e.g., ``"0-7"``);
  * ``PMIX_ALLOC_DEVICES`` (char*) |mdash| a comma-delimited list of the
    devices granted on the node, each named in a form ``PMIX_DEVICE_ID``
    accepts. A device with a PCI ancestor should be named by its PCI bus id
    (e.g., ``"0000:06:00.0"``), which does not depend on the order in which
    devices were discovered.

  A node granted whole may be listed with neither, or left out, so a grant of
  whole nodes reads as it always has. ``PMIX_ALLOC_NODE_LIST`` still names
  every node in the grant.


RETURN VALUE
------------

For the blocking form, ``PMIX_SUCCESS`` indicates that the request was
processed and any results were returned in ``results`` and ``nresults``. For
the non-blocking form, a return of ``PMIX_SUCCESS`` indicates only that the
request was accepted for processing; the final status and any data are
delivered to ``cbfunc``.

* ``PMIX_SUCCESS`` |mdash| the request was successfully processed.
* ``PMIX_ERR_NOT_SUPPORTED`` |mdash| the operation is not supported in the
  caller's role or environment |mdash| for example, the caller is itself the
  scheduler, or is a system controller with no scheduler attached.
* ``PMIX_ERR_UNREACH`` |mdash| the caller is not connected to a server capable
  of servicing the request.
* ``PMIX_ERR_NOT_AVAILABLE`` |mdash| the operation cannot be serviced because
  the library's progress engine has been stopped.
* ``PMIX_ERR_INIT`` |mdash| the PMIx library has not been initialized.

Any other negative value indicates an appropriate error condition. PMIx error
constants are defined in ``pmix_common.h``.


NOTES
-----

This operation is only meaningful when the caller can reach a scheduler, either
because the caller's server is the scheduler or because the caller is a server
whose host environment provides an allocation entry point that can forward the
request. A process hosted directly by the scheduler cannot issue an allocation
request against itself and will receive ``PMIX_ERR_NOT_SUPPORTED``.

Upon completion of an allocation request, the host environment may generate an
event to notify processes other than the requestor |mdash| for example, the
members of a job affected by the change |mdash| of the result. The result is
conveyed in that event through the ``PMIX_ALLOC_STATUS`` (pmix_status_t)
attribute, which carries the completion status of the allocation request.


.. include:: /man/no-blocking-in-progress-thread.rst


ALLOCATION REQUESTS AND SESSION CONTROL
---------------------------------------

``PMIx_Allocation_request`` is how a user, through one of its processes or a
tool, *asks* for resources to be assigned to it: a new allocation, or more
time or more resources for one it already holds. The scheduler decides, and
its answer goes back to the requester.

A runtime that manages the resulting session |mdash| a distributed virtual
machine (DVM), for example |mdash| is told what was decided by a separate
call. The scheduler uses :ref:`PMIx_Session_control(3)
<man3-PMIx_Session_control>` to direct it: to instantiate a session over the
resources it granted, for the user it granted them to, or to extend an
existing session in time or resources. A ``PMIX_SESSION_INSTANTIATE`` or
``PMIX_SESSION_EXTEND`` directive is therefore not a request for resources:
it carries out a decision that has already been made, and a runtime would
typically accept it only from the scheduler (or, where there is none, from
whoever acts with the scheduler's authority).

The answer to an allocation request may carry much the same information as
the directive the scheduler then sends, but the directive is still needed:

* **The runtime may never see the answer.** The host environment that
  passed the request on is not required to watch for the scheduler's reply,
  and the scheduler cannot know whether it will intercept the answer and
  act on it. A runtime that is told directly needs no such arrangement.
* **The runtime may not know a request was made.** A request can come from a
  tool connected to the scheduler, or to some other server, rather than from
  one of the runtime's own processes. The runtime then has no record of the
  request at all, and only a directive from the scheduler tells it what to
  do.
* **Not every change starts with a request.** A scheduler sometimes needs a
  runtime to change a session for its own reasons |mdash| for example, to
  modify a job's resources to keep the whole system within an overall energy
  limit. There is no allocation request to answer in that case; there is
  only the directive.


EXAMPLES
--------

A process of a job running in an allocation the scheduler identified as
``alloc-42`` asks for its allocation to run for 30 more minutes. Its local
server, part of the runtime managing the session, passes the request to the
scheduler:

.. code-block:: c

    pmix_info_t info[2];
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    pmix_status_t rc;

    PMIx_Info_load(&info[0], PMIX_ALLOC_ID, "alloc-42", PMIX_STRING);
    PMIx_Info_load(&info[1], PMIX_ALLOC_TIME, "30:00", PMIX_STRING);
    rc = PMIx_Allocation_request(PMIX_ALLOC_EXTEND, info, 2,
                                 &results, &nresults);
    /* rc and results are the scheduler's answer, given to this process */
    PMIx_Info_destruct(&info[0]);
    PMIx_Info_destruct(&info[1]);
    if (NULL != results) {
        PMIx_Info_free(results, nresults);
    }

Had it needed less time instead, it would have released some with
``PMIX_ALLOC_RELEASE`` and the same ``PMIX_ALLOC_TIME``, or set the limit
outright with ``PMIX_ALLOC_TIME_LIMIT``.

The scheduler grants the extension and answers the process. The runtime
passed the request on, but the answer is addressed to the requester, and the
runtime has not undertaken to read it. So the scheduler also tells the runtime,
naming the session (here, session 7) that holds the allocation:

.. code-block:: c

    pmix_info_t dirs[2];
    bool flag = true;
    pmix_status_t rc;

    PMIx_Info_load(&dirs[0], PMIX_SESSION_EXTEND, &flag, PMIX_BOOL);
    PMIx_Info_load(&dirs[1], PMIX_ALLOC_TIME, "30:00", PMIX_STRING);
    rc = PMIx_Session_control(7, dirs, 2, NULL, NULL);
    /* PMIX_OPERATION_SUCCEEDED once the runtime has applied it */
    PMIx_Info_destruct(&dirs[0]);
    PMIx_Info_destruct(&dirs[1]);

See :ref:`PMIx_Session_control(3) <man3-PMIx_Session_control>` for a request
that arrives from a tool the runtime knows nothing of.

.. seealso::
   :ref:`PMIx_Init(3) <man3-PMIx_Init>`,
   :ref:`PMIx_Resource_block(3) <man3-PMIx_Resource_block>`,
   :ref:`PMIx_Session_control(3) <man3-PMIx_Session_control>`,
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`,
   :ref:`pmix_alloc_directive_t(5) <man5-pmix_alloc_directive_t>`
