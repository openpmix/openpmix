.. _man3-PMIx_server_register_nspace:

PMIx_server_register_nspace
===========================

.. include_body

``PMIx_server_register_nspace`` |mdash| Register a namespace and its job-level
information with the PMIx server library.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix_server.h>

   pmix_status_t PMIx_server_register_nspace(const pmix_nspace_t nspace, int nlocalprocs,
                                             pmix_info_t info[], size_t ninfo,
                                             pmix_op_cbfunc_t cbfunc, void *cbdata);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxServer()
  # ... after a successful foo.init(pydirs, map) ...
  # the directives is a list of Python ``pmix_info_t`` dictionaries
  pydirs = [{'key': PMIX_UNIV_SIZE,
             'value': 4, 'val_type': PMIX_UINT32},
            {'key': PMIX_JOB_SIZE,
             'value': 4, 'val_type': PMIX_UINT32}]
  rc = foo.register_nspace("myjob", 4, pydirs)

  # the non-blocking form returns as soon as the request has been accepted,
  # and cbfunc(status, cbdata) runs on the PMIx progress thread if and only
  # if the call returned PMIX_SUCCESS. It is the form to use on that
  # thread - in a server-module upcall, an event handler or another
  # callback - where a blocking PMIx call must not be made
  def donecb(status, cbdata):
      print("register_nspace completed:", foo.error_string(status))
  rc = foo.register_nspace("myjob", 4, pydirs, donecb, "mycbdata")


INPUT PARAMETERS
----------------

* ``nspace``: The namespace (a character array of maximum length
  ``PMIX_MAX_NSLEN``) of the job being registered.
* ``nlocalprocs``: The number of processes from this namespace that will be
  launched locally |mdash| i.e., that will connect to this PMIx server. This
  count is required so that the server library can correctly determine when a
  collective operation is locally complete, even if the collective is called
  before all local processes have started.

  In an *update* to a namespace the library already holds
  (``PMIX_NSPACE_UPDATE`` set to ``true``), a count of zero or more is the
  number of the namespace's processes on this node once the update is carried
  out, and a **negative** count leaves the number as it is. See
  `Updating a registered namespace`_.

  A negative value given without ``PMIX_NSPACE_UPDATE`` also makes the call
  an update, leaving the count as it is. This is the form used before
  ``PMIX_NSPACE_UPDATE`` was defined; it is deprecated, and is described
  under `Backward compatibility`_.
* ``info``: Pointer to an array of :ref:`pmix_info_t(5) <man5-pmix_info_t>`
  structures conveying the session-, job-, application-, node-, and
  process-realm information for the namespace (see `DIRECTIVES`_). A ``NULL``
  value is supported when no data is to be registered (for example, when using
  the ``PMIX_REGISTER_NODATA`` directive).
* ``ninfo``: Number of elements in the ``info`` array.
* ``cbfunc``: Callback function of type :ref:`pmix_op_cbfunc_t <man5-pmix_op_cbfunc_t>` invoked when the
  registration completes. A ``NULL`` value makes the call *blocking* (see
  `DESCRIPTION`_).
* ``cbdata``: Opaque pointer that is passed, unmodified, to ``cbfunc``.


DESCRIPTION
-----------

Register a namespace (job) with the PMIx server library so that its job-level
information can be provided to the processes in that job as they connect. The
PMIx connection procedure gives the host PMIx server an opportunity to pass
job-related information down to each child process |mdash| for example, the
number of processes in the job, the relative local ranks of the processes, and
the node and process maps. The host is free to determine which of the supported
elements it provides; the defined values are described in `DIRECTIVES`_.

The host **must** register *every* namespace that will participate in
collective operations involving local processes |mdash| even a namespace from
which this server hosts no local processes |mdash| if any local process might
at some point perform a collective operation involving one or more processes
from that namespace. This is required so the collective can determine when it
is locally complete.

The host **must** register a namespace before it starts any of that
namespace's local processes. A client that connects to this server before its
namespace is registered is refused (``PMIX_ERR_INVALID_CRED``), and the host
is not asked about it |mdash| even when its rank was registered with
:ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>` and
prepared with ``PMIx_server_setup_fork``.

The host **must** include ``PMIX_JOB_SIZE`` whenever it registers a
namespace's job data, either at the top level of ``info`` or inside its
``PMIX_JOB_INFO_ARRAY``. A registration (not an update) without
it is refused with ``PMIX_ERR_BAD_PARAM`` and changes nothing the library
holds for ``nspace``. A registration carrying ``PMIX_REGISTER_NODATA``
registers no job data and need not include it; the update
(``PMIX_NSPACE_UPDATE``) that later delivers that namespace's
``PMIX_JOB_INFO_ARRAY`` must. An update of a namespace whose job data is
already registered need not repeat the size.

Blocking and non-blocking forms
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

``PMIx_server_register_nspace`` supports both a non-blocking and a blocking
mode of operation, selected by the ``cbfunc`` argument. This function is the
canonical example of the PMIx thread-shifting pattern: in both modes the
request parameters are packaged and posted to the library's internal progress
thread, where the actual registration work is performed.

When ``cbfunc`` is **non-**\ ``NULL``, the call is *non-blocking*: the function
posts the request to the progress thread and returns ``PMIX_SUCCESS``
immediately, and the provided ``cbfunc`` is invoked with the final status once
registration completes. As with all non-blocking PMIx APIs, the caller **must**
keep the ``info`` array valid until ``cbfunc`` has been invoked.

When ``cbfunc`` is ``NULL``, the call is *blocking*: the library substitutes an
internal callback, posts the request, and waits for the progress thread to
finish before returning. In this case the result is carried by the return value
itself, and on success the function returns ``PMIX_OPERATION_SUCCEEDED`` to
indicate that the operation completed inline and no callback will fire.


Updating a registered namespace
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

A job's description is not always fixed for the life of the job. Resources may
be added to it, a value the host computed early may be refined, a node may be
lost. **This API is the supported way to revise the job-level data of a
namespace that is already registered**, and it is the method host environments
should use.

Include ``PMIX_NSPACE_UPDATE`` set to ``true`` in the ``info`` array. The
rest of the array is then read as a revision of what the library holds for
``nspace`` rather than as a fresh registration.

An update can change how many of the job's processes this node has |mdash| a
restart that maps processes onto this node or off it, or a job that grows
here. ``nlocalprocs`` says so: a count of zero or more is the number of the
job's processes on this node once the update is carried out, counting the
ranks that are still to be registered here (a rank being restarted here, or
added). A **negative** count leaves the number as it is, for an update that
does not move processes. The count is applied as follows:

* Ranks it counts that are not registered yet are waited for: a collective
  over the whole job started after the update waits for them, and each fills
  the count when it is registered, or connects again under its old rank,
  rather than raising it again.
* A rank registered here leaves the count only when the host deregisters it,
  as described under *Ending a process on this node* below, whatever the
  update says. A count below the number of ranks still registered is
  reached as they are deregistered.
* A count below what the library expected drops the ranks that are not
  registered yet and are no longer coming |mdash| a rank the host had
  counted here and then mapped elsewhere before it started. A collective
  over the whole job that was already counted with that rank in it stops
  waiting for it, and completes if every other participant it counted has
  called.

An update of a namespace the library does not hold fails with
``PMIX_ERR_NOT_FOUND``, and the library is left as it was. This matters when a
job grows onto a node, or a process is restarted on a node, that had none of
the job's processes before: that node's server has never been told about the
namespace, so it has nothing to revise. The host knows which nodes are new to
the job, and gives each of those servers a full registration of the namespace
(without ``PMIX_NSPACE_UPDATE``, with its ``nlocalprocs`` and the whole job
description), while the servers that already hold it receive the update.

``PMIX_NSPACE_UPDATE`` is a directive to this call, not part of the job's
data: it is not stored for the job and cannot be read back with
:ref:`PMIx_Get(3) <man3-PMIx_Get>`.

The array may take either of two shapes, and they are treated identically:

* **only the values that changed**, or
* **the whole description**, with some values in it different from before.

Restating a value that has not changed is explicitly permitted and costs
nothing: each datastore compares every entry against what it already answers
for that key and discards the ones that match, so a host that periodically
restates its full job description does not accumulate anything. Only entries
that are new, or whose value differs, are stored and pushed to clients. This is
not merely an optimization |mdash| the shared-memory datastore cannot reclaim
what it has published, so a restatement that was treated as a change would grow
a job's footprint for the life of the job.

Values are applied at the **job level** (they are stored against
``PMIX_RANK_WILDCARD``) and are pushed to every local client of that namespace
that is already running, so a process that called
:ref:`PMIx_Init(3) <man3-PMIx_Init>` before the update will see the revised
value from its own datastore without having to ask the server for it.

A ``PMIX_JOB_INFO_ARRAY`` is unwrapped and its contents applied as job-level
values.

An update may also revise the job's **layout**: where its processes are, and
what is known about each node, application and process.

* **The maps.** Given both ``PMIX_NODE_MAP`` and ``PMIX_PROC_MAP``, the server
  works out what they imply, exactly as a registration does: each node's
  ``PMIX_LOCAL_PEERS``, ``PMIX_LOCAL_SIZE`` and ``PMIX_LOCALLDR``; each
  process's ``PMIX_HOSTNAME``, ``PMIX_NODEID``, ``PMIX_LOCAL_RANK`` and
  ``PMIX_NODE_RANK``; and the job's ``PMIX_NODE_LIST`` and, unless the update
  gives it, ``PMIX_NUM_NODES``. It does so only for what the maps change
  |mdash| a node whose set of processes differs, a node new to the job, a
  process whose place differs |mdash| and compares the result against what it
  holds, so restating maps that have not changed changes nothing. A node the
  maps no longer name stays known to the job, with no peers and a local size
  of zero. One map without the other is ignored, as it would be at
  registration.

* **The arrays and lone keys.** A ``PMIX_NODE_INFO_ARRAY``,
  ``PMIX_APP_INFO_ARRAY`` or ``PMIX_PROC_INFO_ARRAY`` revises the node,
  application or process it identifies. A lone key of the node realm applies
  to this server's own node, and a lone key of the application realm to
  application 0, as at registration. These are applied after what the maps
  imply, so a value the host gives explicitly wins over the one the server
  would derive.

Like job-level values, layout changes are pushed to every local client of the
namespace that is already running, and only what differs from what the server
holds is stored or sent.

**Session data.** A lone key of the session realm |mdash| ``PMIX_UNIV_SIZE``,
for instance, given at the top level or among the job's values in a
``PMIX_JOB_INFO_ARRAY`` |mdash| or the values in a ``PMIX_SESSION_INFO_ARRAY``
revise the session the job was registered in: the one its ``PMIX_SESSION_ID``
named, at the top level or in its session array. The revision is applied as
:ref:`PMIx_server_register_session(3) <man3-PMIx_server_register_session>`
applies one, so it reaches the running clients of every job in that session,
not only of this one, and either call may be used. As with job-level values,
a session value restated unchanged changes nothing. A session array's other
contents, such as its node arrays, are not revised here.

An update that includes ``PMIX_SESSION_ID`` must name the job's own session; a
job does not move from one session to another, and an update naming another
session fails with ``PMIX_ERR_BAD_PARAM``. A job registered without the
required ``PMIX_SESSION_ID`` holds its session values alone and has no session
an update can revise: an update that changes one of its session values fails
with ``PMIX_ERR_BAD_PARAM``. In both cases nothing in the update is applied.

.. note::

   There is currently **no way to remove a key** through an update. An update
   may add a key or change the value of an existing one; a key once registered
   remains registered for the life of the namespace. Use
   :ref:`PMIx_server_deregister_resources(3) <man3-PMIx_server_deregister_resources>`
   for values that were registered as non-namespace resources.


Changing the number of processes in a job
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

A host may add processes to a running job, or end some of its processes,
without a new namespace. There is no separate API for either: the host uses
the registration calls it already makes, and each server it involves learns of
the change from them.

**Revising the job's size.** The job-level values that describe its size
|mdash| ``PMIX_JOB_SIZE`` and ``PMIX_MAX_PROCS`` |mdash| are revised with an
update (``PMIX_NSPACE_UPDATE``), as described above. Every server hosting
processes of the job must be told, since each answers its own clients. The
library does not derive the size from the processes it is told about; the size
is what the host says it is.

**Revising the universe.** ``PMIX_UNIV_SIZE`` belongs to the session, not the
job. When the session's allocation grows or shrinks, the host revises it in an
update or with
:ref:`PMIx_server_register_session(3) <man3-PMIx_server_register_session>`,
as described under *Session data* above. Either works without adding or
removing a process, and the running clients of every job in the session see
the new value.

**Saying where the processes are.** The library cannot work out where added
processes run, or which processes have left a node: placement is the host's to
give. When the job's membership changes, the host **must** supply the job's
updated ``PMIX_NODE_MAP`` and ``PMIX_PROC_MAP`` in the update (or in the
registration that restates the job), to every server hosting processes of the
job. From them each server revises the values it derives at registration
|mdash| which processes share a node, each process's local and node ranks,
the job's node list |mdash| as described above. Any other per-node or
per-process value the host registered for the job and that the change affects
(a process's ``PMIX_APPNUM`` or CPU binding, a new node's own attributes) is
the host's to supply too, in ``PMIX_NODE_INFO_ARRAY`` and
``PMIX_PROC_INFO_ARRAY`` entries of the same update.

**Adding a process on this node.** The host registers the new rank with
:ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>`,
prepares its environment with ``PMIx_server_setup_fork``, and starts it. The
process calls :ref:`PMIx_Init(3) <man3-PMIx_Init>` exactly as the job's first
processes did, and receives the job's current data. A rank beyond the number
of local processes the namespace was registered with raises that number by
one, so collectives started after it was added wait for it as well.

Alternatively, the host may register the namespace again, without
``PMIX_NSPACE_UPDATE``, with a larger ``nlocalprocs`` before registering the
new ranks. A registration of a namespace this server already holds is applied
as an update: the values it changes are stored and pushed to the running
clients, as for ``PMIX_NSPACE_UPDATE``, and a larger ``nlocalprocs`` raises the
local count to that value. The ranks then registered fill that count rather
than raising it again. Until all of them are registered, a collective that
names ranks of the job individually waits for them. A smaller ``nlocalprocs``
does not lower the count; processes leave as described next.

**Ending a process on this node.** Once the process has terminated, the host
calls
:ref:`PMIx_server_deregister_client(3) <man3-PMIx_server_deregister_client>`.
That takes the rank out of the namespace's local count and out of every
collective still waiting for it. The host revises ``PMIX_JOB_SIZE`` with an
update if the job is now smaller. The ranks that remain keep their numbers,
so a running rank can be at or above the revised size; PMIx still delivers
that rank's data to the job's clients. A group operation that names the job
by its wildcard rank covers the ranks the revised maps place, so the host
supplies maps that account for every rank of the job.

**Restarting a process.** A process that ended and is started again under
its old rank is ended as above and then added as above: the host deregisters
the rank once the old process has terminated, and registers it again before
starting the new one. An update sent for the restart gives this node's count
of the job's processes with the restarted rank in it, or a negative count;
either way the rank is counted once when it is registered again. A restart in place leaves the maps unchanged, and the
host need not restate them. Anything the host registered about the process
that is different for the new one |mdash| ``PMIX_REINCARNATION``, its
``PMIX_LOCALITY_STRING`` and CPU binding if it runs elsewhere on the node, and
so the relative locality its peers compute from that string |mdash| goes in a
``PMIX_PROC_INFO_ARRAY`` for the rank in an update, since
:ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>` takes
no such data. Such an array carries only the keys that change, and the rest of
what is held for the rank is kept. A process restarted on another node is
moved by revised maps: the server it left takes it out of that node's peers,
and the server of the node it joins counts it in when the rank is registered
there (with a full registration of the namespace, if that node held none of
the job's processes before). The update to each of those servers carries that
node's count of the job's processes, so a collective started on the joining
node after the update waits for the rank. In either case the update is best sent before
the new process starts, so the process starts with its new values.

**Collectives already in progress.** A collective is counted when it starts. A
rank added after that, or a rank that had been deregistered and is registered
again, is not waited for: the new process may never make that call. If it does
make it, it is counted then, and the collective completes with its
contribution. A collective started once the rank is registered, or once an
update has counted it, includes it.

The order the host follows is therefore: revise the size and maps, register the new
ranks (or the namespace again, then the ranks), and start the processes; or,
when shrinking, deregister the ended ranks and revise the size and maps; or,
when restarting, deregister the ended rank, revise what changed for it,
register it again, and start the process.

.. note::

   **Telling the running processes is an open question.** An update reaches
   each running client's datastore, so a later ``PMIx_Get`` of
   ``PMIX_JOB_SIZE`` returns the new value. But no event is raised when it
   arrives, and nothing tells a process that the job it belongs to has changed.
   A programming model or application that read the size once, at startup,
   and keeps its own copy (the size of ``MPI_COMM_WORLD``, for instance) is
   not told to refresh it, and processes may disagree about the job's
   membership until each of them reads it again. Neither this library nor the
   PMIx Standard yet defines how a job's processes learn of the change and
   agree on when it takes effect. Until one does, that synchronization is for
   the host and the programming model to arrange |mdash| for example, by a
   host-defined event sent with
   :ref:`PMIx_Notify_event(3) <man3-PMIx_Notify_event>` after the update, or
   by a collective among the processes that are to see the new membership.
   Clients built from PMIx releases before v7.0 are not sent updates at all, and
   see a revised value only by asking the server.


DIRECTIVES
----------

Information is passed through the ``info`` array, organized by *data realm*.
Realm information may be passed either as individual
:ref:`pmix_info_t(5) <man5-pmix_info_t>` entries or grouped inside a
``pmix_data_array_t`` labeled with the corresponding ``*_INFO_ARRAY``
attribute. The following attributes are required to be supported by all PMIx
libraries for use with this API:

* ``PMIX_REGISTER_NODATA`` (bool) |mdash| the registration is for the namespace
  only; do not copy any job data. Used to pre-register a namespace whose data
  will follow later.
* ``PMIX_NSPACE_UPDATE`` (bool) |mdash| the call is an update to a namespace
  the library already holds, revising its data; a non-negative
  ``nlocalprocs`` is its new number of processes on this node, and a
  negative one leaves that number as it is. See
  `Updating a registered namespace`_. Defaults to ``false``.
* ``PMIX_SESSION_INFO_ARRAY`` (pmix_data_array_t\*) |mdash| an array of
  session-realm information for the session containing this job. A
  session can also be registered on its own, before its first job and
  beyond its last: see
  :ref:`PMIx_server_register_session(3) <man3-PMIx_server_register_session>`.
* ``PMIX_JOB_INFO_ARRAY`` (pmix_data_array_t\*) |mdash| an array of job-realm
  information for this namespace. A key of the session, node or application
  realm placed in it (``PMIX_UNIV_SIZE``, for instance) is taken exactly as
  when it is given alone at the top level: a session key belongs to the job's
  session, a node key to this server's own node, and an application key to
  application 0. ``PMIX_SESSION_ID`` does not belong here; a job names its
  session at the top level or in its ``PMIX_SESSION_INFO_ARRAY``.
* ``PMIX_APP_INFO_ARRAY`` (pmix_data_array_t\*) |mdash| an array of
  application-realm information; required (one array per application) when the
  job contains more than one application.
* ``PMIX_PROC_INFO_ARRAY`` (pmix_data_array_t\*) |mdash| an array of
  process-realm information for a process in the job.
* ``PMIX_NODE_INFO_ARRAY`` (pmix_data_array_t\*) |mdash| an array of node-realm
  information for a node participating in the job.

Session-realm information
^^^^^^^^^^^^^^^^^^^^^^^^^^

* ``PMIX_UNIV_SIZE`` (uint32_t) |mdash| number of process slots allocated to
  the session.
* ``PMIX_MAX_PROCS`` (uint32_t) |mdash| maximum number of processes; must be
  provided if ``PMIX_UNIV_SIZE`` is not given.
* ``PMIX_SESSION_ID`` (uint32_t) |mdash| identifier of the session the job
  belongs to. **Required** whenever the job's data is registered, as it has
  been since version 4.0 of the PMIx Standard. The library cannot work out a
  job's session for itself: a host's own numbering decides what the session
  is called (PRRTE's first session is 0, for instance), so only the host can
  say. ``UINT32_MAX`` is not a session; it means none was given. The library
  still accepts a registration without this attribute, as hosts written to
  earlier versions of the Standard omit it, but the session values of a job
  registered that way (``PMIX_UNIV_SIZE``, and anything in its
  ``PMIX_SESSION_INFO_ARRAY``) belong to that job alone: no other job sees
  them, no session-level call reaches them, and an update cannot revise them
  (see *Session data* in `DESCRIPTION`_).

Job-realm information
^^^^^^^^^^^^^^^^^^^^^

* ``PMIX_NSPACE`` (char\*) |mdash| namespace of the job being registered.
* ``PMIX_JOBID`` (char\*) |mdash| job identifier assigned by the resource
  manager.
* ``PMIX_JOB_SIZE`` (uint32_t) |mdash| total number of processes in the job.
  **Required** whenever the job's data is registered; see `DESCRIPTION`_.
* ``PMIX_NODE_MAP`` (char\*) |mdash| regular-expression representation of the
  nodes hosting the job (see ``PMIx_generate_regex2``).
* ``PMIX_PROC_MAP`` (char\*) |mdash| regular-expression representation of the
  process-to-node mapping.
* ``PMIX_NODE_MAP_RAW`` (char\*) |mdash| comma-delimited list of the nodes
  containing processes for this job, provided as an alternative to the
  regular-expression form in ``PMIX_NODE_MAP``.
* ``PMIX_PROC_MAP_RAW`` (char\*) |mdash| semicolon-delimited list of strings,
  each a comma-delimited list of the ranks on the corresponding node, provided
  as an alternative to the regular-expression form in ``PMIX_PROC_MAP``.
* ``PMIX_ANL_MAP`` (char\*) |mdash| process mapping in ANL notation, as used by
  PMI-1 and PMI-2. A host need not supply it: when a local process asks for
  it and it was not registered, the server works it out from the job's node
  list and per-node local peers, keeps it as job-level data, and answers
  from it. No value is produced when that data does not place every rank or
  when the mapping cannot be expressed within the 1024 bytes a PMI-2 value
  may occupy.
* ``PMIX_APP_MAP_TYPE`` (char\*) |mdash| type of mapping used to lay out the
  application (e.g., ``cyclic``).
* ``PMIX_APP_MAP_REGEX`` (char\*) |mdash| regular expression describing the
  result of the mapping.
* ``PMIX_JOB_NUM_APPS`` (uint32_t) |mdash| number of applications in the job;
  required when the job contains more than one application.
* ``PMIX_SERVER_NSPACE`` (char\*) |mdash| namespace of the PMIx server itself.
* ``PMIX_SERVER_RANK`` (pmix_rank_t) |mdash| rank of the PMIx server itself.

The host environment is expected to supply a broad range of additional
session-, job-, application-, node-, and process-realm information as required
by the job. See the "Reserved Keys" chapter of the PMIx Standard for the full
list and for the rules governing how each key is retrieved.

Spawned jobs and output forwarding
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The output of a job created by
:ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` is forwarded to whoever receives its
parent's output, formatted the way that receiver formats the parent's. The
server that receives the job's output need not be the one that processed the
spawn, and only sees what the host registers with it. For a spawned job, the
host therefore registers the namespace with every server that may receive its
output for a tool, and includes:

* ``PMIX_PARENT_ID`` (pmix_proc_t\*) |mdash| the process that spawned the job,
  in the job-level or per-process data. This is how the server finds the
  subscriptions the job inherits.
* the **output formatting directives** the spawn request carried |mdash|
  ``PMIX_IOF_TAG_OUTPUT``, ``PMIX_IOF_TAG_DETAILED_OUTPUT``,
  ``PMIX_IOF_TAG_FULLNAME_OUTPUT``, ``PMIX_IOF_RANK_OUTPUT``,
  ``PMIX_IOF_TIMESTAMP_OUTPUT``, ``PMIX_IOF_XML_OUTPUT``,
  ``PMIX_IOF_MERGE_STDERR_STDOUT`` and ``PMIX_IOF_OUTPUT_RAW`` |mdash| with
  the value each was given, a ``false`` included. The server sends them to each
  receiver with the first of the job's output (``PMIX_IOF_JOB_DIRECTIVES``).
* the **output channels** the spawn request named, if it named any |mdash|
  ``PMIX_FWD_STDOUT``, ``PMIX_FWD_STDERR`` and ``PMIX_FWD_STDDIAG``, as the
  server passed them to the host's ``spawn`` function: all three, each with the
  value the server resolved it to. A job registered with them inherits its
  parent's forwarding on the channels set ``true`` and no others, and a server
  that writes the job's output to its own ``stdout`` and ``stderr`` writes only
  those channels there. Output files the job names get every channel.
* the **output file directives** the spawn request carried, if any |mdash|
  ``PMIX_IOF_OUTPUT_TO_FILE``, ``PMIX_IOF_OUTPUT_TO_DIRECTORY``,
  ``PMIX_IOF_FILE_PATTERN`` and ``PMIX_IOF_FILE_ONLY`` |mdash| and the
  ``PMIX_IOF_FILE_WRITER`` the server passed with them. The files a tool names
  for the job it spawns are not among them: the tool keeps those to itself.
* ``PMIX_HOSTNAME`` (char\*), in the data of each process. The server sends it
  to a tool that writes the output files of a job it did not spawn, for the
  ``%h`` in a file name.
* optionally, ``PMIX_IOF_INHERIT`` (bool) set to ``false``, if the job is not to
  inherit its parent's forwarding at all.

The host does not need to copy the parent's formatting or output files onto
the child: PMIx supplies those itself, also for output that the server writes
rather than a tool. That needs the parent to be registered before the child.
A host that omits the request's own directives loses only those, and the child
is formatted exactly as its parent is.


CALLBACK FUNCTION
-----------------

When ``cbfunc`` is provided, it has the signature ``pmix_op_cbfunc_t``:

.. code-block:: c

   typedef void (*pmix_op_cbfunc_t)(pmix_status_t status, void *cbdata);

The library invokes ``cbfunc`` from its progress thread once registration
completes. ``status`` is ``PMIX_SUCCESS`` if the namespace and its data were
registered successfully, or a negative PMIx error constant otherwise.
``cbdata`` is the opaque pointer passed to ``PMIx_server_register_nspace``,
allowing the host to correlate the completion with its originating request.


RETURN VALUE
------------

For the non-blocking form (``cbfunc`` is non-``NULL``), a return of
``PMIX_SUCCESS`` indicates only that the request was accepted for processing;
the final status is delivered to ``cbfunc``.

For the blocking form (``cbfunc`` is ``NULL``), the return value carries the
result directly:

* ``PMIX_OPERATION_SUCCEEDED`` |mdash| the registration completed successfully
  inline; no callback is or will be invoked.
* ``PMIX_ERR_INIT`` |mdash| the PMIx server library has not been initialized.
* ``PMIX_ERR_NOT_AVAILABLE`` |mdash| the operation cannot be serviced because
  the library's progress engine has been stopped.
* ``PMIX_ERR_BAD_PARAM`` |mdash| ``nspace`` is ``NULL`` or empty, the
  registration carries the job's data without ``PMIX_JOB_SIZE``,
  ``PMIX_NSPACE_UPDATE`` is given a value that is not a ``bool``,
  ``PMIX_NSPACE_UPDATE`` is ``false`` and ``nlocalprocs`` is negative (see
  `Backward compatibility`_), or the ``PMIX_USERID`` or ``PMIX_GRPID``
  given is not the user or group of a client already registered for the
  job (a message says which). Nothing is changed.
* ``PMIX_ERR_NOT_FOUND`` |mdash| the call is an update and the library holds
  nothing for ``nspace``.
* ``PMIX_ERR_NOT_FOUND`` |mdash| also returned when a ``PMIX_USERID`` or ``PMIX_GRPID`` was given
  as a name that does not resolve to a user or group.
* ``PMIX_ERR_WOULD_BLOCK`` |mdash| the blocking form was called from the
  library's own progress thread (for example, from inside a
  :ref:`pmix_server_module_t(5) <man5-pmix_server_module_t>` upcall), where
  waiting for the request would be waiting for the caller. Use the
  non-blocking form from that context.

Both forms return ``PMIX_ERR_INIT``, ``PMIX_ERR_NOT_AVAILABLE`` and, for a
``NULL`` or empty ``nspace``, ``PMIX_ERR_BAD_PARAM`` directly, since they are
detected before the request is accepted. The other errors are detected once
the request is processed, so the non-blocking form reports them to
``cbfunc``.

Any other negative value indicates an appropriate error condition. PMIx error
constants are defined in ``pmix_common.h``.


NOTES
-----

There is no requirement that a namespace be registered before its clients are
registered; if
:ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>` is
called for an as-yet-unregistered namespace, the library creates a placeholder
namespace in anticipation of the eventual ``PMIx_server_register_nspace`` call.
However, collective operations cannot complete locally until the namespace has
been registered with its ``nlocalprocs`` count, and the namespace must be
registered before any of its clients is started: a client that connects while
its namespace is only a placeholder is refused.

Large ``PMIX_NODE_MAP`` and ``PMIX_PROC_MAP`` values are commonly generated in
compressed form using ``PMIx_generate_regex2`` prior to registration.

A self-started tool - one the host did not start - may have taken a namespace
name for itself. Registering that name in full (not as an update)
takes it back: the tool's namespace, and everything the library held for it, is
removed, any tool process still connected in it is closed, and the host's job
is built fresh as though the name had been free. An update
(``PMIX_NSPACE_UPDATE``) revises what the tool's namespace holds and leaves the tool
connected. A host that registers a namespace for a tool during its
``tool_connected2`` upcall gives the tool that name; see
:ref:`pmix_server_module_t(5) <man5-pmix_server_module_t>`.

The job's ``PMIX_USERID`` and ``PMIX_GRPID`` may be given either as numbers
(``uint32_t``) or as a user and group name (``char*``), at the top level of
``info`` or inside an info array such as ``PMIX_JOB_INFO_ARRAY``. The library
resolves a name when the namespace is registered, and stores and reports only
the number. The ``info`` array itself is not changed.

``PMIX_USER_GRPIDS`` (a ``pmix_data_array_t`` of group ids or names) gives the
groups the job's owner belongs to - primary and supplementary - and may also be
given inside ``PMIX_JOB_INFO_ARRAY``. **The host is responsible for providing
it**: the library never looks a user's groups up. Without it, the owner's
requests are judged by the one group each is made under, so a group in another
job's access list admits the owner only if it is exactly that group. A later
registration that gives it replaces the groups the library had for that user.

These identify the job's *owner*, and ``PMIX_ACCESS_PERMISSIONS`` (holding
``PMIX_ACCESS_USERIDS`` and/or ``PMIX_ACCESS_GRPIDS``, whose entries may also be
names) names further users and groups allowed to access the job. The library
records both when the namespace is registered; a later registration that names a
list replaces it, and one that does not keeps it. If no owner is given, the job
belongs to the user and group its clients are registered with.

**Every process of a job runs as one user and one group, which are the
job's owner's.** Jobs whose processes run as more than one user or group
are not supported. A ``PMIX_USERID`` or ``PMIX_GRPID`` that is not the
user or group of a client already registered for the job (with
:ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>`,
which a host may call first) fails the registration with
``PMIX_ERR_BAD_PARAM``, and a client registered afterwards must be the
owner's user and group. A host may name the user alone: the group is
then the first client's. A malformed
``PMIX_ACCESS_PERMISSIONS`` fails the registration with ``PMIX_ERR_BAD_PARAM``.
See :doc:`/hosts/access-control` for how the library uses them.


Backward compatibility
^^^^^^^^^^^^^^^^^^^^^^

Before ``PMIX_NSPACE_UPDATE`` was defined, a host marked a call as an update
by passing a **negative** ``nlocalprocs``. To remain compatible with hosts
written that way, the library continues to recognize a negative
``nlocalprocs`` as an update, exactly as though ``PMIX_NSPACE_UPDATE`` had
been given as ``true`` with a negative count: the number of local processes
is left as it is. This form is **deprecated**: new code should use
``PMIX_NSPACE_UPDATE``.

The two forms combine as follows:

* ``PMIX_NSPACE_UPDATE`` ``true``: an update, whatever the value of
  ``nlocalprocs``, which sets the number of local processes when it is zero
  or more.
* ``PMIX_NSPACE_UPDATE`` not given: an update if ``nlocalprocs`` is negative,
  a registration otherwise.
* ``PMIX_NSPACE_UPDATE`` ``false``: a registration. A negative
  ``nlocalprocs`` contradicts it, and the call is refused with
  ``PMIX_ERR_BAD_PARAM``.

A host that must work with PMIx releases both with and without the attribute
can test for ``PMIX_CAP_NSPACE_UPDATE`` in ``pmix_version.h``, which is
defined by releases that recognize it. An older release does not recognize
``PMIX_NSPACE_UPDATE`` and would read the call as a registration, so such a
host passes a negative ``nlocalprocs`` when the flag is absent.


.. include:: /man/no-blocking-in-progress-thread.rst


.. seealso::
   :ref:`PMIx_server_deregister_nspace(3) <man3-PMIx_server_deregister_nspace>`,
   :ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>`,
   :ref:`PMIx_server_register_resources(3) <man3-PMIx_server_register_resources>`,
   :ref:`PMIx_server_register_session(3) <man3-PMIx_server_register_session>`,
   :ref:`PMIx_generate_regex2(3) <man3-PMIx_generate_regex2>`,
   :ref:`PMIx_server_init(3) <man3-PMIx_server_init>`,
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`,
   :ref:`pmix_nspace_t(5) <man5-pmix_nspace_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`
