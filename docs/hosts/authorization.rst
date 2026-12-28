.. _label-host-env-authorization:

Deciding What a Requester May Do
================================

Once a process is connected, every request it makes is either handled
by the PMIx library or passed up to the host. **Whoever performs the
operation decides whether the requester may have it.** The library
decides for what it does itself. The host decides for everything passed
up to it - and the library gives the host what it needs to decide.

The host itself is not restricted. These rules govern requests made by
clients and tools.


Who is asking
-------------

Every up-call made for a client or tool identifies the requester - the
process connected to this server - as its connection established it, or,
for a request a peer relays for a process connected elsewhere, as that
process's server established it (see "Requests that pass through more than
one server" below):

* **The requester's process ID** is the up-call's ``proc`` argument.
  Where an up-call has no such argument (``iof_pull``,
  ``register_events``), it is ``PMIX_REQUESTOR`` in the info array.
* **PMIX_USERID** and **PMIX_GRPID** are the uid and gid PMIx
  established when the requester connected. Any the requester put in
  its request are removed, unless it relays the request as below. This
  is the identity to authorize. ``PMIX_GRPID`` is always identity, never
  a group the request asks for.
* **PMIX_REQUESTOR_PID** is the pid of the requester's process, as the
  kernel gives it: on the local socket, the one it reports for the
  connection, on platforms that do; over TCP, where only a process of an
  earlier release connects, that of the process the server found holding
  the connection. It is absent where there is neither, and is never the
  pid the peer's library sent. Any ``PMIX_REQUESTOR_PID`` the
  requester put in its request is removed, unless it relays the request.
* **PMIX_REQUESTED_GRPID** is the group the requester asked to have the
  work charged to, if it named one with ``PMIX_REQUESTED_GRPID``. A
  ``PMIX_GRPID`` is not taken for one: earlier releases did, and a
  requester that still sends one has it replaced. PMIx
  resolves a group name to a number but **does not check that the
  requester belongs to the group it names**. If the group matters to
  your decision, check membership yourself, and refuse the request
  (for example with ``PMIX_ERR_NO_PERMISSIONS``) if it fails. A request
  that names more than one, or a name that cannot be resolved, is
  refused before it reaches you.

Each appears at most once. A few up-calls differ:

* ``fence_nb``, ``connect``, ``disconnect`` and ``group`` are made for
  all participants, not for one requester. They carry no identity.
  PMIx has already checked that each local caller is a participant.
* ``publish`` carries only ``PMIX_USERID`` and ``PMIX_GRPID``: its info array
  is the data being published, so nothing more is added that a host might
  store as a published key. Skip those when you store the data.
* ``client_connected2`` and ``tool_connected2`` carry only what the
  connection established: ``PMIX_USERID``, ``PMIX_GRPID``,
  ``PMIX_IDENTITY_FROM_KERNEL``, which says whether the kernel reported
  those two, and, where there is one, ``PMIX_REQUESTOR_PID``. Any requester pid, requested group or
  ``PMIX_REQUESTOR`` the tool sent is removed. A tool
  that asked for an identity of its own is named by ``PMIX_NSPACE`` and
  ``PMIX_RANK``.
* ``direct_modex`` carries ``PMIX_REQUESTOR``, ``PMIX_USERID``,
  ``PMIX_GRPID`` and, where there is one, ``PMIX_REQUESTOR_PID`` for
  the requesters it stands for. It carries no requested group.
* ``notify_event``, for an event a client raised, carries that
  client's ``PMIX_USERID``, ``PMIX_GRPID`` and, where there is one,
  ``PMIX_REQUESTOR_PID``; the ``source`` argument is the client. A
  host passing an event on decides with that identity whether it may.
  **For** ``PMIX_DEBUGGER_RELEASE``, **check, before relaying or
  delivering it, that the user may access every job the release can
  reach** - the jobs named in a custom range (a wildcard namespace
  meaning every job); the source's own job for
  ``PMIX_RANGE_NAMESPACE``; and for any wider range, every job you
  would deliver it to. PMIx applies that rule itself to the jobs
  registered with this server; for any other, the decision is yours.
  When you relay any event to other servers, pass its ``PMIX_USERID``
  and ``PMIX_GRPID`` along unchanged: each receiving server sends the
  event only to the processes whose jobs that user may access (see
  :doc:`/how-things-work/event_notification`). An event the server raised
  itself reaches ``notify_event`` carrying the server's own user and
  group - or, for a group invitation, its outcome, or a member's answer
  to one, those of the process it is raised for.
* The deprecated ``abort`` has no info array; use ``abort2``, which
  carries the identity.

When the host itself calls a PMIx API that is serviced by its own
module, the up-call names the server as the requester and adds nothing.

The full list, per up-call, is under "The requester's identity" in
:ref:`pmix_server_module_t(5) <man5-pmix_server_module_t>`.


Requests that pass through more than one server
-----------------------------------------------

A request can travel through several servers. For example, a workflow
manager relays a request from its own client to the resource manager,
or a launcher relays one to a scheduler. Whether to pass a request on is
policy - and it belongs to the host at each level. PMIx does not relay
a peer's request on its own: a request it cannot serve goes to your
up-call, and is refused if you have none.

The identity that travels with a request is the one the server the
requesting process connected to established for it: that server stamps
``PMIX_USERID``, ``PMIX_GRPID`` and, where there is one,
``PMIX_REQUESTOR_PID`` from the connection, and every server after it
passes them on unchanged.

* **When you relay a request,** pass on the ``PMIX_USERID``,
  ``PMIX_GRPID``, ``PMIX_REQUESTOR_PID`` and ``PMIX_REQUESTED_GRPID``
  your up-call gave you, as they are, and for a spawn its
  ``PMIX_REQUESTOR_IS_TOOL`` and ``PMIX_REQUESTOR_IS_CLIENT``. Never
  replace them with your own.
* **What the next server keeps.** A server keeps the identity a peer
  relays only when that peer runs as root or as the server's own user -
  by the uid its connection established, whatever kind of process it
  is. Such a peer can already act as the server can. A host that runs
  several users' work - a multi-user runtime - runs as root, so what it
  relays is kept. From any other peer, PMIx stamps the peer's own
  identity in place of whatever it sent, so a request relayed by another
  user's process is judged as that process's own: it fails safe. A
  relayed identity is kept only whole - ``PMIX_USERID`` with its
  ``PMIX_GRPID``, both numbers - and a request carrying any of these
  more than once is refused.
* **A peer of that kind speaks for whoever it names.** Its own request,
  carrying a ``PMIX_USERID`` and ``PMIX_GRPID``, is taken as made by
  that user. This is how resource managers already work - SLURM takes a
  job submitted on another user's behalf only from root or its own
  user - and it grants nothing such a peer could not do anyway. A
  request that carries neither is the peer's own.
* **Carry the identity between your own daemons** when you forward a
  request from one node to another.


The access rule
---------------

PMIx has one rule for access to a job: a requester may access a job if
any of these holds:

#. its uid is 0 (root);
#. its uid is the server's own effective uid;
#. its uid is the job owner's;
#. its uid is in the job's access list;
#. it belongs to a group in the job's access list.

The job's owner and access list come from the host, when it registers
the job (``PMIX_USERID``, ``PMIX_GRPID``,
``PMIX_ACCESS_PERMISSIONS``). If the host gives no owner, the owner is
the user the job's clients were registered as, and failing that the
server's own user. A host running as a service account should
therefore always register each job's owner.

The rule, what it covers, and how it handles data held on other nodes
are described in full in :doc:`/hosts/access-control`.


What PMIx decides
-----------------

PMIx applies the rule to requests it answers or performs itself:

* reading another job's data (``PMIx_Get``), whether held locally or
  fetched from another node;
* queries and resolve requests it can answer itself;
* monitoring of processes on its own node;
* cleanup directives on ``PMIx_Job_control``;
* output that follows a job into the jobs it spawns;
* the ownership and mode of output files and shared-memory job data.

PMIx also checks participation: a process calling ``PMIx_Fence``,
``PMIx_Connect``, ``PMIx_Disconnect``, ``PMIx_Group_construct`` or
``PMIx_Group_destruct`` must be one of the participants it names, or
the call fails with ``PMIX_ERR_NOT_A_MEMBER``.


What the host decides
---------------------

PMIx does not decide whether a requester may have an operation it
passes up. The host does. In particular, **PMIx makes no access check
on the targets of these up-calls**:

.. list-table::
   :header-rows: 1
   :widths: 26 74

   * - Up-call
     - The host decides
   * - :ref:`abort2 <man5-pmix_server_module_t-abort2>` / :ref:`abort <man5-pmix_server_module_t-abort>`
     - whether the requester may terminate the processes it names.
   * - :ref:`job_control <man5-pmix_server_module_t-job_control>`
     - whether the requester may signal, kill, pause, resume, or
       otherwise act on the processes it names.
   * - :ref:`push_stdin <man5-pmix_server_module_t-push_stdin>`
     - whether the requester may send input to the processes it names.
   * - :ref:`spawn <man5-pmix_server_module_t-spawn>`
     - whether the requester may launch the job, with the resources and
       options it asks for.
   * - :ref:`allocate <man5-pmix_server_module_t-allocate>`, :ref:`session_control <man5-pmix_server_module_t-session_control>`, :ref:`resource_block <man5-pmix_server_module_t-resource_block>`
     - whether the requester may obtain, change, or release the
       resources or session concerned.
   * - :ref:`iof_pull <man5-pmix_server_module_t-iof_pull>`
     - whether the requester may receive output from the named
       processes. PMIx forwards nothing until the host approves.
   * - :ref:`monitor <man5-pmix_server_module_t-monitor>`
     - whether the requester may monitor processes on other nodes.
       (PMIx handles processes on its own node.)
   * - :ref:`query <man5-pmix_server_module_t-query>`
     - what the requester may learn from the queries PMIx could not
       answer itself.
   * - :ref:`publish <man5-pmix_server_module_t-publish>`, :ref:`lookup <man5-pmix_server_module_t-lookup>`, :ref:`unpublish <man5-pmix_server_module_t-unpublish>`
     - who may see and remove each published item, honoring any
       ``PMIX_ACCESS_PERMISSIONS`` the publisher gave.
   * - :ref:`log2 <man5-pmix_server_module_t-log2>` / :ref:`log <man5-pmix_server_module_t-log>`
     - whether the requester may log to the channels it names.
   * - :ref:`fabric <man5-pmix_server_module_t-fabric>`
     - what fabric information the requester may receive.
   * - :ref:`get_credential <man5-pmix_server_module_t-get_credential>`, :ref:`validate_credential <man5-pmix_server_module_t-validate_credential>`
     - whether to issue or check a credential for the requester.

**Collectives: the host decides who may take part together.** For
:ref:`fence_nb <man5-pmix_server_module_t-fence_nb>`,
:ref:`connect <man5-pmix_server_module_t-connect>`,
:ref:`disconnect <man5-pmix_server_module_t-disconnect>` and
:ref:`group <man5-pmix_server_module_t-group>`, PMIx checks only that each
local caller is one of the participants it names. It does not check the
others, which may be processes of other jobs and other users. These
up-calls are made for all of the participants, so they carry no requester
identity. A host that restricts which jobs or users may be combined must
check the participants against its own record of who owns each job, and
fail the operation if it does not allow it.

A host that wants its own operations to follow the library's rule tests
the same conditions against its own record of each job's owner and access
list and of the requester's groups. See "The rule" and "What a host needs
to do" in :doc:`/hosts/access-control`.


Summary for host developers
---------------------------

* Register each job's owner and access list on every node that hosts
  part of the job.
* Accept ``PMIX_ACCESS_PERMISSIONS`` in spawn requests and carry it
  with the job.
* Authorize every operation PMIx passes up, using ``PMIX_USERID`` from
  the up-call - never an identity the request itself claims.
* Check group membership yourself before acting on a
  ``PMIX_REQUESTED_GRPID``.
* Before relaying or delivering a ``PMIX_DEBUGGER_RELEASE``, check that
  its raiser may access every job it can reach.
* When you pass a request to another server, carry the up-call's
  ``PMIX_USERID``, ``PMIX_GRPID`` and ``PMIX_REQUESTOR_PID`` on
  unchanged.
* Carry the requester's ``PMIX_USERID``, ``PMIX_GRPID`` and
  ``PMIX_REQUESTOR`` with
  :ref:`PMIx_server_dmodex_request2(3) <man3-PMIx_server_dmodex_request2>`
  when you fetch data for it.
