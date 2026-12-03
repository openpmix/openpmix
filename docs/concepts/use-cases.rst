.. _std-app-use-cases:

Use-Cases
=========

The PMIx standard provides many generic interfaces that can be composed into
higher-level use cases in a variety of ways. While the specific interfaces and
attributes are standardized, the use cases themselves are not (and should not)
be standardized. Common use cases are included here as examples of how PMIx's
generic interfaces *might* be composed together for a higher-level purpose. The
use cases are intended for both PMIx interface users and library implementors.
Whereby a better understanding of the general usage model within the community
can help users picking up PMIx for the first and help implementors optimize
their implementation for the common cases.

Each use case is structured to provide background information about the
high-level use case as well as specific details about how the PMIx interfaces
are used within the use case. Some use cases even provide code snippets. These
code snippets are apart of larger code examples located within the standard's
source code repository, and each complete code example is fully compilable and
runnable. The related interfaces and attributes collected at the bottom of each
use case are mainly for convenience and link to the full standardized
definitions.


.. _std-app-uc-business-card-exchange:

Business Card Exchange for Process-to-Process Wire-up
-----------------------------------------------------

Use Case Summary
^^^^^^^^^^^^^^^^

Multi-process communication libraries, such as MPI, need to establish
communication channels between a set of those processes. In this scenario, each
process needs to share connectivity information (a.k.a. Business Cards) with
all other processes before communication channels can be established. This
connectivity information may take the form of one or more unique strings that
allow a different process to establish a communication channel with the
originator. The runtime environment must provide a mechanism for the efficient
exchange of this connectivity information. Additional information about the
current state of the job (e.g., number of processes globally and locally) and
of how the process was started (e.g., process binding) is also helpful.

Note: The Instant-On wire-up mechanism is a separate, related use case.

Use Case Details
^^^^^^^^^^^^^^^^

Each process provides their business card to PMIx via one or more
:ref:`PMIx_Put(3) <man3-PMIx_Put>` operations to store the tuple of ``{UID,
key, value}``. The ``UID`` is the unique name for this process in the PMIx
universe (i.e., ``namespace`` and ``rank``). The ``key`` is a unique key that
other processes can reference generically (note that since the ``UID`` is also
associated with the ``key`` there is no need to make the ``key`` uniquely named
per process). The ``value`` is the string representation of the connectivity
information.

Some business card information is meant for remote processes (e.g., TCP or
InfiniBand addresses) while others are meant only for local processes (e.g.,
shared memory information). As such a ``scope`` should be associated with the
:ref:`PMIx_Put(3) <man3-PMIx_Put>` operation to differentiate this intention.

The :ref:`PMIx_Put(3) <man3-PMIx_Put>` operations may be cached local to the
process. Once all :ref:`PMIx_Put(3) <man3-PMIx_Put>` operations have been
called each process should call :ref:`PMIx_Commit(3) <man3-PMIx_Commit>` to
push those values to the local PMIx server. Note that in a multi-library
configuration each library may :ref:`PMIx_Put(3) <man3-PMIx_Put>` then
:ref:`PMIx_Commit(3) <man3-PMIx_Commit>` values - so there may be multiple
:ref:`PMIx_Commit(3) <man3-PMIx_Commit>` calls before a Business Card Exchange
is activated.

After calling :ref:`PMIx_Commit(3) <man3-PMIx_Commit>` a process can activate
the Business Card Exchange collective operation by calling :ref:`PMIx_Fence(3)
<man3-PMIx_Fence>`. The :ref:`PMIx_Fence(3) <man3-PMIx_Fence>` operation is
collective over the set of processes specified in the argument set. That allows
for the collective to span a subset of a namespace or multiple namespaces.
After the completion of the :ref:`PMIx_Fence(3) <man3-PMIx_Fence>` operation,
the data stored by other processes via :ref:`PMIx_Put(3) <man3-PMIx_Put>` is
available to the local process through a call to :ref:`PMIx_Get(3)
<man3-PMIx_Get>` which returns the key/value pairs necessary to establish the
connection(s) with the other processes.

The :ref:`PMIx_Fence(3) <man3-PMIx_Fence>` operation has a "Synchronize Only"
mode that works as a barrier operation. This is helpful if the communication
library requires a synchronization before leaving initialization or starting
finalization, for example.

The :ref:`PMIx_Fence(3) <man3-PMIx_Fence>` operation has a "Sparse" mode in
addition to a "Full" mode for the data exchange. The "Full" mode will fully
exchange all Business Card information with all other processes. This is
helpful for tightly communicating applications. The "Sparse" mode will
dynamically pull the connectivity information on-demand from inside of
:ref:`PMIx_Get(3) <man3-PMIx_Get>` (if it is not already available locally).
This is helpful for sparsely communicating applications. Since which mode is
best for an application cannot be inferred by the PMIx library the caller must
specify which mode works best for their application. The :ref:`PMIx_Fence(3)
<man3-PMIx_Fence>` operation has an option for the end user to specify which
mode they desire for this operation.

Additional information about the current state of the job (e.g., number of
processes globally and locally) and of how the process was started (e.g.,
process binding) is also helpful. This "job level" information is available
immediately after :ref:`PMIx_Init(3) <man3-PMIx_Init>` without the need for any
explicit synchronization.

The number of processes globally in the namespace and this process's rank
within that namespace is important to know before establishing the Business
Card information to best allocate resources.

The number of processes local to the node and this process's local rank is
important to know before establishing the Business Card information to help the
caller determine the scope of the put operation. For example, to designate a
leader to set up a shared memory segment of the proper size before putting that
information into the locally scoped Business Card information.

The number of processes local to a remote node is also helpful to know before
establishing the Business Card information. This information is useful to
pre-establish local resources before that remote node starts to initiate a
connection or to determine the number of connections that need to be advertised
in the Business Card when it is sent out.

Note that some of the job level information may change over the course of the
job in a dynamic application.

.. rubric:: Related Interfaces

:ref:`PMIx_Put(3) <man3-PMIx_Put>` :ref:`PMIx_Put(3) <man3-PMIx_Put>`

:ref:`PMIx_Get(3) <man3-PMIx_Get>` :ref:`PMIx_Get(3) <man3-PMIx_Get>`

:ref:`PMIx_Commit(3) <man3-PMIx_Commit>` :ref:`PMIx_Commit(3)
<man3-PMIx_Commit>`

:ref:`PMIx_Fence(3) <man3-PMIx_Fence>` :ref:`PMIx_Fence(3) <man3-PMIx_Fence>`

:ref:`PMIx_Init(3) <man3-PMIx_Init>` :ref:`PMIx_Init(3) <man3-PMIx_Init>`

.. rubric:: Related Attributes

The following job level information is useful to have before establishing
Business Card information:

* :pmix:attr:`PMIX_NODE_LIST` (char\*) |mdash| Comma-delimited list of nodes
  currently hosting processes in the specified realm. Defaults to the
  :term:`job` realm.

* :pmix:attr:`PMIX_NUM_NODES` (uint32_t) |mdash| Number of nodes currently
  hosting processes in the specified realm. Defaults to the :term:`job` realm.

* :pmix:attr:`PMIX_NODEID` (uint32_t) |mdash| Node identifier expressed as the
  node's index (beginning at zero) in an array of nodes within the active
  session. The value must be unique and directly correlate to the
  :pmix:attr:`PMIX_HOSTNAME` of the node - i.e., users can interchangeably
  reference the same location using either the :pmix:attr:`PMIX_HOSTNAME` or
  corresponding :pmix:attr:`PMIX_NODEID`.

* :pmix:attr:`PMIX_JOB_SIZE` (uint32_t) |mdash| Total number of processes in
  the specified job across all contained applications. Note that this value can
  be different from :pmix:attr:`PMIX_MAX_PROCS`. For example, users may choose
  to subdivide an allocation (running several jobs in parallel within it), and
  dynamic programming models may support adding and removing processes from a
  running :term:`job` on-the-fly. In the latter case, PMIx events may be used
  to notify processes within the job that the job size has changed.

* :pmix:attr:`PMIX_PROC_MAP` (char\*) |mdash| Regular expression describing
  processes on each node in the specified realm - see
  :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>` for
  an explanation of its generation. Defaults to the :term:`job` realm.

* :pmix:attr:`PMIX_LOCAL_PEERS` (char\*) |mdash| Comma-delimited list of ranks
  that are executing on the local node within the specified namespace –
  shortcut for :ref:`PMIx_Resolve_peers(3) <man3-PMIx_Resolve_peers>` for the
  local node.

* :pmix:attr:`PMIX_LOCAL_SIZE` (uint32_t) |mdash| Number of processes in the
  specified job or application on the caller's node. Defaults to job unless the
  :pmix:attr:`PMIX_APP_INFO` and the :pmix:attr:`PMIX_APPNUM` qualifiers are
  given.

For each process this information is also useful (note that any one process may
want to access this list of information about any other process in the system):

* :pmix:attr:`PMIX_RANK` (pmix_rank_t) |mdash| Process rank within the job,
  starting from zero.

* :pmix:attr:`PMIX_LOCAL_RANK` (uint16_t) |mdash| Rank of the specified process
  on its node - refers to the numerical location (starting from zero) of the
  process on its node when counting only those processes from the same job that
  share the node, ordered by their overall rank within that job.

* :pmix:attr:`PMIX_GLOBAL_RANK` (pmix_rank_t) |mdash| Rank of the specified
  process spanning across all jobs in this session, starting with zero. Note
  that no ordering of the jobs is implied when computing this value. As jobs
  can start and end at random times, this is defined as a continually growing
  number - i.e., it is not dynamically adjusted as individual jobs and
  processes are started or terminated.

* :pmix:attr:`PMIX_LOCALITY_STRING` (char\*) |mdash| String describing a
  process's bound location - referenced using the process's rank. The string is
  prefixed by the implementation that created it (e.g., "hwloc") followed by a
  colon. The remainder of the string represents the corresponding locality as
  expressed by the underlying implementation. The entire string must be passed
  to :ref:`PMIx_Get_relative_locality(3) <man3-PMIx_Get_relative_locality>` for
  processing. Note that hosts are only required to provide locality strings for
  local client processes - thus, a call to :ref:`PMIx_Get(3) <man3-PMIx_Get>`
  for the locality string of a process that returns ``PMIX_ERR_NOT_FOUND``
  indicates that the process is not executing on the same node.

* :pmix:attr:`PMIX_HOSTNAME` (char\*) |mdash| Name of the host, as returned by
  the ``gethostname`` utility or its equivalent.

There are other keys that are helpful to have before a synchronization point.
This is not meant to be a comprehensive list.


.. _std-app-uc-debugging:

Debugging
---------

Terminology
^^^^^^^^^^^

Tools vs Debuggers
~~~~~~~~~~~~~~~~~~

A *tool* is a process designed to monitor, record, analyze, or control the
execution of another process. Typically used for the purposes of profiling and
debugging. A *first-party tool* runs within the address space of the
application process while a *third-party tool* run within its own process. A
*debugger* is a third-party tool that inspects and controls an application
process's execution using system-level debug APIs (e.g., ``ptrace``).

Parallel Launching Methods
~~~~~~~~~~~~~~~~~~~~~~~~~~

A *starter* program is a program responsible for launching a parallel runtime,
such as MPI. PMIx supports two primary methods for launching parallel
applications under tools and debuggers: indirect and direct. In the indirect
launching method (Section :ref:`std-chap-api-tools-indirect`, the tool is
attached to the starter. In the direct launching method (Section
:ref:`std-chap-api-tools-direct`, the tool takes the place of the starter. PMIx
also supports attaching to already running programs via the *Process
Acquisition* interfaces (Section :ref:`std-subsubsec-process-acq`).

Process Synchronization
~~~~~~~~~~~~~~~~~~~~~~~

Process Synchronization is a technique tools use to start the processes of a
parallel application such that the tools can still attach to the process early
in its lifetime. Said another away, the tool must be able to start the
application processes without them "running away" from the tool. In the case of
MPI (Version 3.1 or the MPI World Process in future versions), this means
stopping the applications processes before they return from ``MPI_Init`` or
``MPI_Init_thread``.


.. _std-subsubsec-process-acq:

Process Acquisition
~~~~~~~~~~~~~~~~~~~

Process Acquisition is a technique tools use to locate all of the processes,
local and remote, of a given parallel application. This typically boils down to
collecting the following information for every process in the parallel
application: the hostname or IP of the machine running the process, the
executable name, and the process ID.

Use Case Details
^^^^^^^^^^^^^^^^

Direct-Launch Debugger Tool
~~~~~~~~~~~~~~~~~~~~~~~~~~~

PMIx can support the tool itself using the PMIx spawn options to control the
app’s startup, including directing the RM/application as to when to block and
wait for tool attachment, or stipulating that an interceptor library be
preloaded. However, this means that the user is restricted to whatever command
line options the tool vendor has provided for operations such as process
placement and binding, which places a significant burden on the tool vendor. An
example might look like the following: ``dbgr -n 3 ./myapp``.

Assuming it is supported, co-launch of debugger daemons in this use-case is
supported by adding a ``pmix_app_t`` to the :ref:`PMIx_Spawn(3)
<man3-PMIx_Spawn>` command, indicating that the resulting processes are
debugger daemons by setting the :pmix:attr:`PMIX_DEBUGGER_DAEMONS` attribute.

.. _std-fig-direct-launch:

.. figure:: /images/concepts/direct-launch.jpg
   :align: center

   Interaction diagram showing an example of the Direct Launch mechanism

.. rubric:: Related Interfaces

:ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>` :ref:`PMIx_tool_init(3)
<man3-PMIx_tool_init>`

:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`
:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`

:ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>`

:ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`

:ref:`PMIx_Get(3) <man3-PMIx_Get>` :ref:`PMIx_Get(3) <man3-PMIx_Get>`

:ref:`PMIx_Notify_event(3) <man3-PMIx_Notify_event>` :ref:`PMIx_Notify_event(3)
<man3-PMIx_Notify_event>`

.. rubric:: Related Attributes

* :pmix:attr:`PMIX_QUERY_SPAWN_SUPPORT` (bool) |mdash| Return a comma-delimited
  list of supported spawn attributes. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_DEBUG_SUPPORT` (bool) |mdash| Return a comma-delimited
  list of supported debug attributes. NO QUALIFIERS.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_INIT` (bool) |mdash| Included in either the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array in a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>` description (if the directive applies only to that
  application) or in the *job_info* array if it applies to all applications in
  the given spawn request. Indicates that the specified application is being
  spawned under a debugger. The PMIx client library in each resulting
  application process shall notify its PMIx server that it is pausing and then
  pause during :ref:`PMIx_Init(3) <man3-PMIx_Init>` of the spawned processes
  until either released by debugger modification of an appropriate variable or
  receipt of the ``PMIX_DEBUGGER_RELEASE`` event. The launcher (RM or IL) is
  responsible for generating the ``PMIX_READY_FOR_DEBUG`` event (stipulating a
  breakpoint of "pmix-init") when all processes have reached the pause point.

* :pmix:attr:`PMIX_DEBUG_STOP_ON_EXEC` (bool) |mdash| Included in either the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array in a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>` description (if the directive applies only to that
  application) or in the *job_info* array if it applies to all applications in
  the given spawn request. Indicates that the application is being spawned
  under a debugger, and that the local launch agent is to pause the resulting
  application processes on first instruction for debugger attach. The launcher
  (RM or IL) is to generate the ``PMIX_LAUNCH_COMPLETE`` event when all
  processes are stopped at the exec point.

* :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_PROC` (uint16_t) |mdash| Number of
  debugger daemons to be spawned per application process. The launcher is to
  pass the identifier of the namespace to be debugged by including the
  :pmix:attr:`PMIX_DEBUG_TARGET` attribute in the daemon's job-level
  information. The debugger daemons spawned on a given node are responsible for
  self-determining their specific target process(es) - e.g., by referencing
  their own :pmix:attr:`PMIX_LOCAL_RANK` in the daemon debugger job versus the
  corresponding :pmix:attr:`PMIX_LOCAL_RANK` of the target processes on the
  node.

* :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_NODE` (uint16_t) |mdash| Number of
  debugger daemons to be spawned on each node where the target job is
  executing. The launcher is to pass the identifier of the namespace to be
  debugged by including the :pmix:attr:`PMIX_DEBUG_TARGET` attribute in the
  daemon's job-level information. The debugger daemons spawned on a given node
  are responsible for self-determining their specific target process(es) -
  e.g., by referencing their own :pmix:attr:`PMIX_LOCAL_RANK` in the daemon
  debugger job versus the corresponding :pmix:attr:`PMIX_LOCAL_RANK` of the
  target processes on the node.

* :pmix:attr:`PMIX_COSPAWN_APP` (bool) |mdash| Designated application is to be
  spawned as a disconnected job - i.e., the launcher shall not include the
  application in any of the job-level values (e.g., :pmix:attr:`PMIX_RANK`
  within the job) provided to any other application process generated by the
  same spawn request. Typically used to cospawn debugger daemons alongside an
  application.

* :pmix:attr:`PMIX_MAPBY` (char\*) |mdash| Process mapping policy - when
  accessed using :ref:`PMIx_Get(3) <man3-PMIx_Get>`, use the
  ``PMIX_RANK_WILDCARD`` value for the rank to discover the mapping policy used
  for the provided namespace. Supported values are launcher specific.

* :pmix:attr:`PMIX_FWD_STDOUT` (bool) |mdash| Requests that the ability to
  forward the ``stdout`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_FWD_STDERR` (bool) |mdash| Requests that the ability to
  forward the ``stderr`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_NOTIFY_COMPLETION` (bool) |mdash| Requests that the launcher
  generate the ``PMIX_EVENT_JOB_END`` event for normal or abnormal termination
  of the spawned job. The event shall include the returned status code
  (:pmix:attr:`PMIX_JOB_TERM_STATUS`) for the corresponding job; the identity
  (:pmix:attr:`PMIX_PROCID`) and exit status (:pmix:attr:`PMIX_EXIT_CODE`) of
  the first failed process, if applicable; and a
  :pmix:attr:`PMIX_EVENT_TIMESTAMP` indicating the time the termination
  occurred. Note that the requester must register for the event or capture and
  process it within a default event handler.

* :pmix:attr:`PMIX_SETUP_APP_ENVARS` (bool) |mdash| Harvest and include
  relevant environmental variables.

* :pmix:attr:`PMIX_EVENT_AFFECTED_PROC` (pmix_proc_t) |mdash| The single
  process that was affected.

* :pmix:attr:`PMIX_DEBUGGER_DAEMONS` (bool) |mdash| Included in the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array of a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>`, this attribute declares that the application consists of
  debugger daemons and shall be governed accordingly. If used as the sole
  :ref:`pmix_app_t(5) <man5-pmix_app_t>` in a :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>` request, then the :pmix:attr:`PMIX_DEBUG_TARGET` attribute
  must also be provided (in either the *job_info* or in the *info* array of the
  :ref:`pmix_app_t(5) <man5-pmix_app_t>`) to identify the namespace to be
  debugged so that the launcher can determine where to place the spawned
  daemons. If neither :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_PROC` nor
  :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_NODE` is specified, then the launcher
  shall default to a placement policy of one daemon per process in the target
  job.

* :pmix:attr:`PMIX_DEBUG_TARGET` (pmix_proc_t\*) |mdash| Identifier of
  process(es) to be debugged - a rank of ``PMIX_RANK_WILDCARD`` indicates that
  all processes in the specified namespace are to be included.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_APP` (varies) |mdash| Direct specified ranks
  to stop at application-specific point and notify they are ready-to-debug. The
  attribute's value can be any of three data types:

  * bool - true indicating all ranks

  * :ref:`pmix_rank_t(5) <man5-pmix_rank_t>` - the rank of one proc, or
    ``PMIX_RANK_WILDCARD`` for all

  * a :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` if an array of
    individual processes are specified

  The resulting application processes are to notify their server (by generating
  the ``PMIX_READY_FOR_DEBUG`` event) when they reach some
  application-determined location - the event shall include the
  :pmix:attr:`PMIX_BREAKPOINT` attribute indicating where the application has
  stopped. The application shall pause at that point until released by debugger
  modification of an appropriate variable. The launcher (RM or IL) is
  responsible for generating the ``PMIX_READY_FOR_DEBUG`` event when all
  processes have indicated they are at the pause point.

* :pmix:attr:`PMIX_QUERY_LOCAL_PROC_TABLE` (char\*) |mdash| Returns a
  (:ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`) array of
  :ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>`, one entry for each
  process in the specified namespace executing on the same node as the
  requester, ordered by process job rank. REQUIRED QUALIFIER:
  :pmix:attr:`PMIX_NSPACE` indicating the namespace whose local process table
  is being queried. OPTIONAL QUALIFIER: :pmix:attr:`PMIX_HOSTNAME` indicating
  the host whose local process table is being queried. By default, the query
  assumes that the host upon which the request was made is to be used.

.. rubric:: Related Constants

``PMIX_DEBUG_WAITING_FOR_NOTIFY`` ``PMIX_DEBUGGER_RELEASE``

Indirect-Launch Debugger Tool
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Executing a program under a tool using an intermediate launcher such as
``mpiexec`` can also be made possible. This requires some degree of
coordination between the tool and the launcher. Ultimately, it is the launcher
that is going to launch the application, and the tool must somehow inform the
launcher (and the application) that this is being done in a debug session so
that the application knows to "block" until the tool attaches to it.

In this operational mode, the user invokes a tool (typically on a non-compute,
or "head", node) that in turn uses ``mpiexec`` to launch their application – a
typical command line might look like the following: ``dbgr -dbgoption mpiexec
-n 32 ./myapp``.

.. _std-fig-indirect-launch:

.. figure:: /images/concepts/indirect-launch.jpg
   :align: center

   Interaction diagram showing an example of the Indirect Launch mechanism

.. rubric:: Related Interfaces

:ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>` :ref:`PMIx_tool_init(3)
<man3-PMIx_tool_init>`

:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`
:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`

:ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`

:ref:`PMIx_Notify_event(3) <man3-PMIx_Notify_event>` :ref:`PMIx_Notify_event(3)
<man3-PMIx_Notify_event>`

:ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>`
:ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>`

:ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>`

:ref:`PMIx_Get(3) <man3-PMIx_Get>` :ref:`PMIx_Get(3) <man3-PMIx_Get>`

.. rubric:: Related Attributes

* :pmix:attr:`PMIX_LAUNCH_DIRECTIVES` (pmix_data_array_t\*) |mdash| Array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` containing directives for the
  launcher - a convenience attribute for retrieving all directives with a
  single call to :ref:`PMIx_Get(3) <man3-PMIx_Get>`.

* :pmix:attr:`PMIX_SPAWN_TOOL` (bool) |mdash| Indicate that the job being
  spawned is a tool. The repercussions of setting this attribute varies based
  on the underlying host environment. For example, some host environments may
  not perform cpu-binding on a process marked as a tool.

* :pmix:attr:`PMIX_COSPAWN_APP` (bool) |mdash| Designated application is to be
  spawned as a disconnected job - i.e., the launcher shall not include the
  application in any of the job-level values (e.g., :pmix:attr:`PMIX_RANK`
  within the job) provided to any other application process generated by the
  same spawn request. Typically used to cospawn debugger daemons alongside an
  application.

* :pmix:attr:`PMIX_FWD_STDOUT` (bool) |mdash| Requests that the ability to
  forward the ``stdout`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_FWD_STDERR` (bool) |mdash| Requests that the ability to
  forward the ``stderr`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_SETUP_APP_ENVARS` (bool) |mdash| Harvest and include
  relevant environmental variables.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_INIT` (bool) |mdash| Included in either the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array in a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>` description (if the directive applies only to that
  application) or in the *job_info* array if it applies to all applications in
  the given spawn request. Indicates that the specified application is being
  spawned under a debugger. The PMIx client library in each resulting
  application process shall notify its PMIx server that it is pausing and then
  pause during :ref:`PMIx_Init(3) <man3-PMIx_Init>` of the spawned processes
  until either released by debugger modification of an appropriate variable or
  receipt of the ``PMIX_DEBUGGER_RELEASE`` event. The launcher (RM or IL) is
  responsible for generating the ``PMIX_READY_FOR_DEBUG`` event (stipulating a
  breakpoint of "pmix-init") when all processes have reached the pause point.

* :pmix:attr:`PMIX_DEBUG_STOP_ON_EXEC` (bool) |mdash| Included in either the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array in a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>` description (if the directive applies only to that
  application) or in the *job_info* array if it applies to all applications in
  the given spawn request. Indicates that the application is being spawned
  under a debugger, and that the local launch agent is to pause the resulting
  application processes on first instruction for debugger attach. The launcher
  (RM or IL) is to generate the ``PMIX_LAUNCH_COMPLETE`` event when all
  processes are stopped at the exec point.

* :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_PROC` (uint16_t) |mdash| Number of
  debugger daemons to be spawned per application process. The launcher is to
  pass the identifier of the namespace to be debugged by including the
  :pmix:attr:`PMIX_DEBUG_TARGET` attribute in the daemon's job-level
  information. The debugger daemons spawned on a given node are responsible for
  self-determining their specific target process(es) - e.g., by referencing
  their own :pmix:attr:`PMIX_LOCAL_RANK` in the daemon debugger job versus the
  corresponding :pmix:attr:`PMIX_LOCAL_RANK` of the target processes on the
  node.

* :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_NODE` (uint16_t) |mdash| Number of
  debugger daemons to be spawned on each node where the target job is
  executing. The launcher is to pass the identifier of the namespace to be
  debugged by including the :pmix:attr:`PMIX_DEBUG_TARGET` attribute in the
  daemon's job-level information. The debugger daemons spawned on a given node
  are responsible for self-determining their specific target process(es) -
  e.g., by referencing their own :pmix:attr:`PMIX_LOCAL_RANK` in the daemon
  debugger job versus the corresponding :pmix:attr:`PMIX_LOCAL_RANK` of the
  target processes on the node.

* :pmix:attr:`PMIX_MAPBY` (char\*) |mdash| Process mapping policy - when
  accessed using :ref:`PMIx_Get(3) <man3-PMIx_Get>`, use the
  ``PMIX_RANK_WILDCARD`` value for the rank to discover the mapping policy used
  for the provided namespace. Supported values are launcher specific.

* :pmix:attr:`PMIX_QUERY_PROC_TABLE` (char\*) |mdash| Returns a
  (:ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`) array of
  :ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>`, one entry for each
  process in the specified namespace, ordered by process job rank. REQUIRED
  QUALIFIER: :pmix:attr:`PMIX_NSPACE` indicating the namespace whose process
  table is being queried.

* :pmix:attr:`PMIX_QUERY_LOCAL_PROC_TABLE` (char\*) |mdash| Returns a
  (:ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`) array of
  :ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>`, one entry for each
  process in the specified namespace executing on the same node as the
  requester, ordered by process job rank. REQUIRED QUALIFIER:
  :pmix:attr:`PMIX_NSPACE` indicating the namespace whose local process table
  is being queried. OPTIONAL QUALIFIER: :pmix:attr:`PMIX_HOSTNAME` indicating
  the host whose local process table is being queried. By default, the query
  assumes that the host upon which the request was made is to be used.

* :pmix:attr:`PMIX_DEBUGGER_DAEMONS` (bool) |mdash| Included in the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array of a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>`, this attribute declares that the application consists of
  debugger daemons and shall be governed accordingly. If used as the sole
  :ref:`pmix_app_t(5) <man5-pmix_app_t>` in a :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>` request, then the :pmix:attr:`PMIX_DEBUG_TARGET` attribute
  must also be provided (in either the *job_info* or in the *info* array of the
  :ref:`pmix_app_t(5) <man5-pmix_app_t>`) to identify the namespace to be
  debugged so that the launcher can determine where to place the spawned
  daemons. If neither :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_PROC` nor
  :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_NODE` is specified, then the launcher
  shall default to a placement policy of one daemon per process in the target
  job.

* :pmix:attr:`PMIX_NOTIFY_COMPLETION` (bool) |mdash| Requests that the launcher
  generate the ``PMIX_EVENT_JOB_END`` event for normal or abnormal termination
  of the spawned job. The event shall include the returned status code
  (:pmix:attr:`PMIX_JOB_TERM_STATUS`) for the corresponding job; the identity
  (:pmix:attr:`PMIX_PROCID`) and exit status (:pmix:attr:`PMIX_EXIT_CODE`) of
  the first failed process, if applicable; and a
  :pmix:attr:`PMIX_EVENT_TIMESTAMP` indicating the time the termination
  occurred. Note that the requester must register for the event or capture and
  process it within a default event handler.

* :pmix:attr:`PMIX_DEBUG_TARGET` (pmix_proc_t\*) |mdash| Identifier of
  process(es) to be debugged - a rank of ``PMIX_RANK_WILDCARD`` indicates that
  all processes in the specified namespace are to be included.

* :pmix:attr:`PMIX_WAIT_FOR_CONNECTION` (bool) |mdash| Wait until the specified
  process has connected to the requesting tool or server, or the operation
  times out (if the :pmix:attr:`PMIX_TIMEOUT` directive is included in the
  request).

.. rubric:: Related Constants

``PMIX_LAUNCHER_READY`` ``PMIX_LAUNCH_COMPLETE``
``PMIX_DEBUG_WAITING_FOR_NOTIFY`` ``PMIX_DEBUGGER_RELEASE``
``PMIX_LAUNCHER_RNDZ_URI``

Attaching to a Running Job
~~~~~~~~~~~~~~~~~~~~~~~~~~

PMIx supports attaching to an already running parallel job in two ways. In the
first way, the main process of a tool calls :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>` with the :pmix:attr:`PMIX_QUERY_PROC_TABLE` attribute.
This returns an array of structs containing the information required for
:ref:`process acquisition <std-subsubsec-process-acq>`. This includes remote
hostnames, executable names, and process IDs. In the second way, every tool
daemon calls :ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` with the
:pmix:attr:`PMIX_QUERY_LOCAL_PROC_TABLE` attribute. This returns a similar
array of structs but only for processes on the same node.

An example of this use-case may look like the following: ``mpiexec -n 32
./myApp && dbgr attach $!``.

.. _std-fig-proc-acq:

.. figure:: /images/concepts/process-acquisition.jpg
   :align: center

   Interaction diagram showing an example of the attaching to a running job

:ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>` :ref:`PMIx_tool_init(3)
<man3-PMIx_tool_init>`

:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`
:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`

:ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>`

:ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`

.. rubric:: Related Attributes

* :pmix:attr:`PMIX_QUERY_PROC_TABLE` (char\*) |mdash| Returns a
  (:ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`) array of
  :ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>`, one entry for each
  process in the specified namespace, ordered by process job rank. REQUIRED
  QUALIFIER: :pmix:attr:`PMIX_NSPACE` indicating the namespace whose process
  table is being queried.

* :pmix:attr:`PMIX_DEBUGGER_DAEMONS` (bool) |mdash| Included in the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array of a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>`, this attribute declares that the application consists of
  debugger daemons and shall be governed accordingly. If used as the sole
  :ref:`pmix_app_t(5) <man5-pmix_app_t>` in a :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>` request, then the :pmix:attr:`PMIX_DEBUG_TARGET` attribute
  must also be provided (in either the *job_info* or in the *info* array of the
  :ref:`pmix_app_t(5) <man5-pmix_app_t>`) to identify the namespace to be
  debugged so that the launcher can determine where to place the spawned
  daemons. If neither :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_PROC` nor
  :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_NODE` is specified, then the launcher
  shall default to a placement policy of one daemon per process in the target
  job.

* :pmix:attr:`PMIX_DEBUG_TARGET` (pmix_proc_t\*) |mdash| Identifier of
  process(es) to be debugged - a rank of ``PMIX_RANK_WILDCARD`` indicates that
  all processes in the specified namespace are to be included.

* :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_PROC` (uint16_t) |mdash| Number of
  debugger daemons to be spawned per application process. The launcher is to
  pass the identifier of the namespace to be debugged by including the
  :pmix:attr:`PMIX_DEBUG_TARGET` attribute in the daemon's job-level
  information. The debugger daemons spawned on a given node are responsible for
  self-determining their specific target process(es) - e.g., by referencing
  their own :pmix:attr:`PMIX_LOCAL_RANK` in the daemon debugger job versus the
  corresponding :pmix:attr:`PMIX_LOCAL_RANK` of the target processes on the
  node.

* :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_NODE` (uint16_t) |mdash| Number of
  debugger daemons to be spawned on each node where the target job is
  executing. The launcher is to pass the identifier of the namespace to be
  debugged by including the :pmix:attr:`PMIX_DEBUG_TARGET` attribute in the
  daemon's job-level information. The debugger daemons spawned on a given node
  are responsible for self-determining their specific target process(es) -
  e.g., by referencing their own :pmix:attr:`PMIX_LOCAL_RANK` in the daemon
  debugger job versus the corresponding :pmix:attr:`PMIX_LOCAL_RANK` of the
  target processes on the node.

* :pmix:attr:`PMIX_MAPBY` (char\*) |mdash| Process mapping policy - when
  accessed using :ref:`PMIx_Get(3) <man3-PMIx_Get>`, use the
  ``PMIX_RANK_WILDCARD`` value for the rank to discover the mapping policy used
  for the provided namespace. Supported values are launcher specific.

* :pmix:attr:`PMIX_FWD_STDOUT` (bool) |mdash| Requests that the ability to
  forward the ``stdout`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_FWD_STDERR` (bool) |mdash| Requests that the ability to
  forward the ``stderr`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_NOTIFY_COMPLETION` (bool) |mdash| Requests that the launcher
  generate the ``PMIX_EVENT_JOB_END`` event for normal or abnormal termination
  of the spawned job. The event shall include the returned status code
  (:pmix:attr:`PMIX_JOB_TERM_STATUS`) for the corresponding job; the identity
  (:pmix:attr:`PMIX_PROCID`) and exit status (:pmix:attr:`PMIX_EXIT_CODE`) of
  the first failed process, if applicable; and a
  :pmix:attr:`PMIX_EVENT_TIMESTAMP` indicating the time the termination
  occurred. Note that the requester must register for the event or capture and
  process it within a default event handler.

* :pmix:attr:`PMIX_REQUESTOR_IS_TOOL` (bool) |mdash| The requesting process is
  a PMIx tool.

* :pmix:attr:`PMIX_QUERY_NAMESPACES` (char\*) |mdash| Request a comma-delimited
  list of active namespaces. NO QUALIFIERS.

Tool Interaction with RM
~~~~~~~~~~~~~~~~~~~~~~~~

Tools can benefit from a mechanism by which they may interact with a local PMIx
server that has opted to accept such connections along with support for tool
connections to system-level PMIx servers, and a logging feature. To add support
for tool connections to a specified system-level, PMIx server environments
could choose to launch a set of PMIx servers to support a given allocation -
these servers will (if so instructed) provide a tool rendezvous point that is
tagged with their pid and typically placed in an allocation-specific temporary
directory to allow for possible multi-tenancy scenarios. Supporting such
operations requires that a system-level PMIx connection be provided which is
not associated with a specific user or allocation. A new key has been added to
direct the PMIx server to expose a rendezvous point specifically for this
purpose.

:ref:`PMIx_Query_info_nb(3) <man3-PMIx_Query_info>` :ref:`PMIx_Query_info_nb(3)
<man3-PMIx_Query_info>`

:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`
:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`

:ref:`PMIx_Deregister_event_handler(3) <man3-PMIx_Deregister_event_handler>`
:ref:`PMIx_Deregister_event_handler(3) <man3-PMIx_Deregister_event_handler>`

:ref:`PMIx_Notify_event(3) <man3-PMIx_Notify_event>` :ref:`PMIx_Notify_event(3)
<man3-PMIx_Notify_event>`

:ref:`PMIx_server_init(3) <man3-PMIx_server_init>` :ref:`PMIx_server_init(3)
<man3-PMIx_server_init>`

Environmental Parameter Directives for Applications and Launchers
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

It is sometimes desirable or required that standard environmental variables
(e.g., ``PATH``, ``LD_LIBRARY_PATH``, ``LD_PRELOAD``) be modified prior to
executing an application binary or a starter such as ``mpiexec`` - this is
particularly true when tools/debuggers are used to start the application.

.. rubric:: Related Interfaces

:ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`

.. rubric:: Related Structs

:ref:`pmix_envar_t(5) <man5-pmix_envar_t>`

.. rubric:: Related Attributes

* :pmix:attr:`PMIX_SET_ENVAR` (pmix_envar_t\*) |mdash| Set the envar to the
  given value, overwriting any pre-existing one

* :pmix:attr:`PMIX_ADD_ENVAR` (pmix_envar_t\*) |mdash| Add the environment
  variable, but do not overwrite any pre-existing one

* :pmix:attr:`PMIX_UNSET_ENVAR` (char\*) |mdash| Unset the environment variable
  specified in the string.

* :pmix:attr:`PMIX_PREPEND_ENVAR` (pmix_envar_t\*) |mdash| Prepend the given
  value to the specified environmental value using the given separator
  character, creating the variable if it does not already exist

* :pmix:attr:`PMIX_APPEND_ENVAR` (pmix_envar_t\*) |mdash| Append the given
  value to the specified environmental value using the given separator
  character, creating the variable if it does not already exist

Resource managers and launchers must scan for relevant directives, modifying
environmental parameters as directed. Directives are to be processed in the
order in which they were given, starting with job-level directives (applied to
each app) followed by app-level directives.


.. _std-app-uc-hybrid-applications:

Hybrid Applications
-------------------

Use Case Summary
^^^^^^^^^^^^^^^^

Hybrid applications (i.e., applications that utilize more than one programming
model or runtime system, such as an application using MPI that also uses OpenMP
or UPS) are growing in popularity, especially as processors with increasingly
large numbers of cores and/or hardware threads proliferate. Unfortunately, the
various corresponding runtime systems currently operate under the assumption
that they alone control execution. This leads to conflicts in hybrid
applications. Deadlock of parallel applications can occur when one runtime
system prevents the other from making progress due to lack of coordination
between them . Sub-optimal performance can also occur due to uncoordinated
division of hardware resources between the runtime systems implementing the
different programming models or systems . This use-case offers potential
solutions to this problem by providing a pathway for parallel runtime systems
to coordinate their actions.

Use Case Details
^^^^^^^^^^^^^^^^

Identifying Active Parallel Runtime Systems
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The current state-of-the-practice for concurrently used runtime systems in a
single application to detect one another is via set environment variables. For
example, some OpenMP implementations look for environment variables to indicate
that an MPI library is active. Unfortunately, this technique is not completely
reliable as environment variables change over time and with new software
versions, and this detection is implementation specific. Also, the fact that an
environment variable is present doesn't guarantee that a particular runtime
system is in active use since Resource Managers routinely set environment
variables "just in case" the application needs them. PMIx provides a reliable
mechanism by which each library can determine that another runtime library is
in operation.

When initializing PMIx, runtime libraries implementing a parallel programming
model can register themselves, including their name, the library version, the
version of the API they implement, and the threading model. This information is
then cached locally and can then be read asynchronously by other runtime
systems using PMIx's Event Notification system.

This initialization mechanism also allows runtime libraries to share knowledge
of each other's resources and intended resource utilization. For example, if an
OpenMP implementation knows which hardware threads an MPI library is using it
could potentially avoid core and cache contention.

.. rubric:: Code Example

.. code-block:: c

   pmix_proc_t myproc;
   pmix_info_t *info;
   volatile bool wearedone = false;

   PMIX_INFO_CREATE(info, 4);
   PMIX_INFO_LOAD(&info[0], PMIX_PROGRAMMING_MODEL, "MPI", PMIX_STRING);
   PMIX_INFO_LOAD(&info[1], PMIX_MODEL_LIBRARY_NAME, "FooMPI", PMIX_STRING);
   PMIX_INFO_LOAD(&info[2], PMIX_MODEL_LIBRARY_VERSION, "1.0.0", PMIX_STRING);
   PMIX_INFO_LOAD(&info[3], PMIX_THREADING_MODEL, "posix", PMIX_STRING);
   pmix_status_t rc = PMIx_Init(&myproc, info, 4);
   PMIX_INFO_FREE(info, 4);

.. rubric:: Related Interfaces

:ref:`PMIx_Init(3) <man3-PMIx_Init>` :ref:`PMIx_Init(3) <man3-PMIx_Init>`

.. rubric:: Related Attributes

* :pmix:attr:`PMIX_PROGRAMMING_MODEL` (char\*) |mdash| Programming model being
  initialized (e.g., "MPI" or "OpenMP").

* :pmix:attr:`PMIX_MODEL_LIBRARY_NAME` (char\*) |mdash| Programming model
  implementation ID (e.g., "OpenMPI" or "MPICH").

* :pmix:attr:`PMIX_MODEL_LIBRARY_VERSION` (char\*) |mdash| Programming model
  version string (e.g., "2.1.1").

* :pmix:attr:`PMIX_THREADING_MODEL` (char\*) |mdash| Threading model used
  (e.g., "pthreads").

* :pmix:attr:`PMIX_MODEL_NUM_THREADS` (uint64_t) |mdash| Number of active
  threads being used by the model.

* :pmix:attr:`PMIX_MODEL_NUM_CPUS` (uint64_t) |mdash| Number of cpus being used
  by the model.

* :pmix:attr:`PMIX_MODEL_CPU_TYPE` (char\*) |mdash| Granularity - "hwthread",
  "core", etc.

* :pmix:attr:`PMIX_MODEL_PHASE_NAME` (char\*) |mdash| User-assigned name for a
  phase in the application execution (e.g., "cfd reduction").

* :pmix:attr:`PMIX_MODEL_PHASE_TYPE` (char\*) |mdash| Type of phase being
  executed (e.g., "matrix multiply").

* :pmix:attr:`PMIX_MODEL_AFFINITY_POLICY` (char\*) |mdash| Thread affinity
  policy - e.g.: "master" (thread co-located with master thread), "close"
  (thread located on cpu close to master thread), "spread" (threads
  load-balanced across available cpus).

Coordinating at Runtime
~~~~~~~~~~~~~~~~~~~~~~~

The PMIx Event Notification system provides a mechanism by which the resource
manager can communicate system events to applications, thus providing
applications with an opportunity to generate an appropriate response. Hybrid
applications can leverage these events for cross-library coordination.

Runtime libraries can access the information provided by other runtime
libraries during their initialization using the event notification system. In
this case, runtime libraries should register a callback for the
``PMIX_MODEL_DECLARED`` event.

Applications, runtime libraries, and resource managers can also use the PMIx
event notification system to communicate dynamic information, such as entering
a new application phase (:pmix:attr:`PMIX_MODEL_PHASE_NAME`) or a change in
resources used (``PMIX_MODEL_RESOURCES``). This dynamic information can be
broadcast using the :ref:`PMIx_Notify_event(3) <man3-PMIx_Notify_event>`
function. Runtime libraries can register callback functions to run when these
events occur using :ref:`PMIx_Register_event_handler(3)
<man3-PMIx_Register_event_handler>`.

.. rubric:: Code Example

Registering a callback to run when another runtime library initializes:

.. code-block:: c

   static void model_declared_cb(size_t evhdlr_registration_id,
                                 pmix_status_t status, const pmix_proc_t *source,
                                 pmix_info_t info[], size_t ninfo,
                                 pmix_info_t results[], size_t nresults,
                                 pmix_event_notification_cbfunc_fn_t cbfunc,
                                 void *cbdata) {
     printf("Entered %s\n", __FUNCTION__);
     int n;
     for (n = 0; n < ninfo; n++) {
       if (PMIX_CHECK_KEY(&info[n], PMIX_PROGRAMMING_MODEL) &&
           strcmp(info[n].value.data.string, "MPI") == 0) {
         /* ignore our own declaration */
         break;
       } else {
         /* actions to perform when another model registers */
       }
     }
     if (NULL != cbfunc) {
       /* tell the event handler that we are only a partial step */
       cbfunc(PMIX_EVENT_PARTIAL_ACTION_TAKEN, NULL, 0, NULL, NULL, cbdata);
     }
   }

     pmix_status_t code = PMIX_MODEL_DECLARED;
     rc = PMIx_Register_event_handler(&code, 1, NULL, 0, model_declared_cb, NULL, NULL);

Notifying an event:

.. code-block:: c

   PMIX_INFO_CREATE(info, 1);
   PMIX_INFO_LOAD(&info[0], PMIX_EVENT_NON_DEFAULT, NULL, PMIX_BOOL);
   rc = PMIx_Notify_event(PMIX_OPENMP_PARALLEL_ENTERED, &myproc, PMIX_RANGE_PROC_LOCAL, info, 1, notify_complete, (void*)&wearedone);

.. rubric:: Related Interfaces

:ref:`PMIx_Notify_event(3) <man3-PMIx_Notify_event>` :ref:`PMIx_Notify_event(3)
<man3-PMIx_Notify_event>`

:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`
:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`

:ref:`pmix_event_notification_cbfunc_fn_t(5) <man5-pmix_callback_functions>`
:ref:`pmix_event_notification_cbfunc_fn_t(5) <man5-pmix_callback_functions>`

.. rubric:: Related Constants

``PMIX_MODEL_DECLARED`` ``PMIX_MODEL_RESOURCES``
``PMIX_OPENMP_PARALLEL_ENTERED`` ``PMIX_OPENMP_PARALLEL_EXITED``
``PMIX_EVENT_ACTION_COMPLETE``

Coordinating at Runtime with Multiple Event Handlers
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Coordinating with a threading library such as an OpenMP runtime library creates
the need for separate event handlers for threads of the same process. For
example in an MPI+OpenMP hybrid application, the MPI main thread and the OpenMP
primary thread may both want to be notified anytime an OpenMP thread starts
executing in a parallel region. This requires support for multiple threads to
potentially register different event handlers against the same status code.

Multiple event handlers registered against the same event are processed in a
chain-like manner based on the order in which they were registered, as modified
by any directives. Registrations against specific event codes are processed
first, followed by registrations against multiple event codes and then any
default registrations. At each point in the chain, an event handler is called
by the PMIx progress thread and given a function to call when that handler has
completed its operation. The handler callback notifies PMIx that the handler is
done, returning a status code to indicate the result of its work. The results
are appended to the array of prior results, with the returned values combined
into an array within a single :ref:`pmix_info_t(5) <man5-pmix_info_t>` as
follows:

* ``array[0]``: the event handler name provided at registration (may be an
  empty field if a string name was not given) will be in the key, with the
  :ref:`pmix_status_t(5) <man5-pmix_status_t>` value returned by the handler

* ``array[*]``: the array of results returned by the handler, if any.

The current PMIx standard does not actually specify a default ordering for
event handlers as they are being registered. However, it does include an
inherent ordering for invocation. Specifically, PMIx stipulates that handlers
be called in the following categorical order:

* single status event handlers - handlers that were registered against a single
  specific status.

* multi status event handlers - those registered against more than one specific
  status.

* default event handlers - those registered against no specific status.

.. rubric:: Code Example

From the OpenMP primary thread:

.. code-block:: c

   static void parallel_region_OMP_cb(size_t evhdlr_registration_id,
                                      pmix_status_t status,
                                      const pmix_proc_t *source,
                                      pmix_info_t info[], size_t ninfo,
                                      pmix_info_t results[], size_t nresults,
                                      pmix_event_notification_cbfunc_fn_t cbfunc,
                                      void *cbdata) {
     printf("Entered %s\n", __FUNCTION__);
     /* do what we need OpenMP to do on entering a parallel region */
     if (NULL != cbfunc) {
       /* tell the event handler that we are only a partial step */
       cbfunc(PMIX_EVENT_PARTIAL_ACTION_TAKEN, NULL, 0, NULL, NULL, cbdata);
     }
   }

     bool is_true = true;
     pmix_status_t code = PMIX_OPENMP_PARALLEL_ENTERED;
     PMIX_INFO_CREATE(info, 2);
     PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "OpenMP-Primary", PMIX_STRING);
     PMIX_INFO_LOAD(&info[1], PMIX_EVENT_HDLR_FIRST, &is_true, PMIX_BOOL);
     rc = PMIx_Register_event_handler(&code, 1, info, 2, parallel_region_OMP_cb, NULL, NULL);
     if (rc < 0)
       fprintf(stderr, "%s: Failed to register event handler for OpenMP region entrance\n", __FUNCTION__);
     PMIX_INFO_FREE(info, 2);

From the MPI process:

.. code-block:: c

   static void parallel_region_MPI_cb(size_t evhdlr_registration_id,
                                      pmix_status_t status,
                                      const pmix_proc_t *source,
                                      pmix_info_t info[], size_t ninfo,
                                      pmix_info_t results[], size_t nresults,
                                      pmix_event_notification_cbfunc_fn_t cbfunc,
                                      void *cbdata) {
     printf("Entered %s\n", __FUNCTION__);
     /* do what we need the MPI library to do on entering a parallel region */
     if (NULL != cbfunc) {
       /* tell the event handler that we are the last step */
       cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
     }
   }

     pmix_status_t code = PMIX_OPENMP_PARALLEL_ENTERED;
     PMIX_INFO_CREATE(info, 2);
     PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "MPI-Thread", PMIX_STRING);
     PMIX_INFO_LOAD(&info[1], PMIX_EVENT_HDLR_AFTER, "OpenMP-Primary", PMIX_STRING);
     rc = PMIx_Register_event_handler(&code, 1, info, 2, parallel_region_MPI_cb, NULL, NULL);
     if (rc < 0)
       fprintf(stderr, "%s: Failed to register event handler for OpenMP region entrance\n", __FUNCTION__);
     PMIX_INFO_FREE(info, 2);

.. rubric:: Related Interfaces

:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`
:ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`

:ref:`pmix_event_notification_cbfunc_fn_t(5) <man5-pmix_callback_functions>`
:ref:`pmix_event_notification_cbfunc_fn_t(5) <man5-pmix_callback_functions>`

.. rubric:: Related Attributes

* :pmix:attr:`PMIX_EVENT_HDLR_NAME` (char\*) |mdash| String name identifying
  this handler.

* :pmix:attr:`PMIX_EVENT_HDLR_FIRST` (bool) |mdash| Invoke this event handler
  before any other handlers.

* :pmix:attr:`PMIX_EVENT_HDLR_LAST` (bool) |mdash| Invoke this event handler
  after all other handlers have been called.

* :pmix:attr:`PMIX_EVENT_HDLR_FIRST_IN_CATEGORY` (bool) |mdash| Invoke this
  event handler before any other handlers in this category.

* :pmix:attr:`PMIX_EVENT_HDLR_LAST_IN_CATEGORY` (bool) |mdash| Invoke this
  event handler after all other handlers in this category have been called.

* :pmix:attr:`PMIX_EVENT_HDLR_BEFORE` (char\*) |mdash| Put this event handler
  immediately before the one specified in the ``(char*)`` value.

* :pmix:attr:`PMIX_EVENT_HDLR_AFTER` (char\*) |mdash| Put this event handler
  immediately after the one specified in the ``(char*)`` value.

* :pmix:attr:`PMIX_EVENT_HDLR_APPEND` (bool) |mdash| Append this handler to the
  precedence list within its category.

.. rubric:: Related Constants

``PMIX_EVENT_NO_ACTION_TAKEN`` ``PMIX_EVENT_PARTIAL_ACTION_TAKEN``
``PMIX_EVENT_ACTION_DEFERRED``


.. _std-app-uc-mpi-sessions:

MPI Sessions
------------

Use Case Summary
^^^^^^^^^^^^^^^^

MPI Sessions addresses a number of the limitations of the current MPI
programming model. Among the immediate problems MPI Sessions is intended to
address are the following:

* MPI cannot be initialized within an MPI process from different application
  components without a priori knowledge or coordination,

* MPI cannot be initialized more than once, and MPI cannot be reinitialized
  after MPI finalize has been called.

* With MPI Sessions, an application no longer needs to explicitly call
  ``MPI_Init`` to make use of MPI, but rather can use a Session to only
  initialize MPI resources for specific communication needs.

* Unless the MPI process explicitly calls MPI_Init, there is also no explicit
  ``MPI_COMM_WORLD`` communicator. Sessions can be created and destroyed
  multiple times in an MPI process.

Use Case Details
^^^^^^^^^^^^^^^^

.. _std-fig-mpi-s1:

.. figure:: /images/concepts/mpi-sessions1.png
   :align: center

   MPI Communicator from MPI Session Handle using PMIx

A PMIx Process Set (PSET) is a user-provided or host environment assigned label
associated with a given set of application processes. Processes can belong to
multiple process sets at a time. Definition of a PMIx process set typically
occurs at time of application execution - e.g., on a command line: ``prun -n 4
–pset ocean myoceanapp : -n 3 –pset ice myiceapp``

PMIx PSETs are used for query functions (``MPI_SESSION_GET_NUM_PSETS``,
``MPI_SESSION_GET_NTH_PSET)`` and to create ``MPI_GROUP`` from a process set
name.

In OpenMPI's MPI Sessions prototype, PMIx groups are used during creation of
``MPI_COMM`` from an ``MPI_GROUP``. The PMIx group constructor returns a 64-bit
PMIx Group Context Identifier (PGCID) that is guaranteed to be unique for the
duration of an allocation (in the case of a batch managed environment). This
PGCID could be used as a direct replacement for the existing unique identifiers
for communicators in MPI (E.g. Communicator Identifiers (CIDs) in Open MPI),
but may have performance implications.

There is an important distinction between process sets and process groups. The
process set identifiers are set by the host environment and currently there are
no PMIx APIs provided by which an application can change a process set
membership. In contrast, PMIx process groups can only be defined dynamically by
the application.

.. rubric:: Related Interfaces

:ref:`PMIx_Get(3) <man3-PMIx_Get>` :ref:`PMIx_Get(3) <man3-PMIx_Get>`

:ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>`
:ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>`

.. rubric:: Related Attributes

* :pmix:attr:`PMIX_PSET_NAMES` (pmix_data_array_t\*) |mdash| Returns an array
  of ``char*`` string names of the process sets in which the given process is a
  member.

* :pmix:attr:`PMIX_QUERY_NUM_GROUPS` (size_t) |mdash| Return the number of
  process groups defined in the specified range (defaults to session). OPTIONAL
  QUALIFERS: :pmix:attr:`PMIX_RANGE`.

* :pmix:attr:`PMIX_QUERY_GROUP_NAMES` (pmix_data_array_t\*) |mdash| Return a
  :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` containing an array of
  string names of the process groups defined in the specified range (defaults
  to session). OPTIONAL QUALIFERS: :pmix:attr:`PMIX_RANGE`.

* :pmix:attr:`PMIX_QUERY_GROUP_MEMBERSHIP` (pmix_data_array_t\*) |mdash| Return
  a :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` of
  :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` containing the members of the
  specified process group. REQUIRED QUALIFIERS: :pmix:attr:`PMIX_GROUP_ID`.

.. rubric:: Related Constants

``PMIX_SUCCESS`` ``PMIX_ERR_NOT_SUPPORTED``


.. _std-app-uc-cross-version:

Cross-Version Compatibility
---------------------------

Use Case Summary
^^^^^^^^^^^^^^^^

The PMIx interface serves as a conduit between clients (e.g., MPI libraries),
tools (e.g., debuggers), and servers (e.g., RMs). As such, it is probable that
a process operating in one of these roles (e.g., as a client or tool) is
running a different version of the same PMIx implementation than the process
with which it is communicating that is operating in a different role (e.g., as
a server). For processes running in containers cross-version compatibility is
especially important because the container image and the system software levels
will naturally evolve and drift apart. As such, there is a need for PMIx
implementations to provide cross-version compatibility.

The responsibility for providing cross-version compatibility is a feature of a
specific PMIx implementation and not necessarily of the PMIx standard. The PMIx
standard must strive to enable, and never limit, both the cross-version
compatibility in any given PMIx implementation, and the ability for a PMIx
consumer to adapt to cross-version differences in capabilities.

This use case is focused on cross-version compatibility between different
versions of the same PMIx implementation and not between different PMIx
implementations.

Cross-version compatibility responsibilities are not restricted to PMIx, but a
general issue for any library that coordinates across multiple processes. This
includes, but not limited to, client/server libraries, and libraries with a
user-space and kernel-space component (e.g., high-performance interconnect
libraries).

Use Case Details
^^^^^^^^^^^^^^^^

There are three scenarios that a PMIx implementation and a PMIx consumer must
consider. These scenarios use a PMIx Server and a PMIx Client for clarity,
though the scenarios also apply to PMIx Tools.

#. **PMIx Server version matches PMIx Client version**: No cross-version
   considerations are necessary since they are running the same version.

#. **PMIx Server version is older than PMIx Client version**: The
   implementation must negotiate capabilities during the initial handshake.
   This scenario is common if the (possibly containerized) PMIx client
   application is being run on an established system that does not update as
   frequently as the application requires. Thus the PMIx Server in the RM is
   locked to an older version of that PMIx implementation.

#. **PMIx Server version is newer than PMIx Client version**: The
   implementation must negotiate capabilities during the initial handshake.
   This scenario is common if the (possibly containerized) PMIx client
   application is being run after a system software upgrade on the system. Thus
   the PMIx Server in the RM has been upgraded to a newer version of that PMIx
   implementation and the client is still linked against the older version.

When the two PMIx-enabled processes first connect to each other they need to
first check the version of the library that they are each running. This
handshake often occurs during initialization (though it could occur on a
per-operation basis depending on the specific PMIx implementation), for example
during the following operations:

* PMIx Clients: :ref:`PMIx_Init(3) <man3-PMIx_Init>`

* PMIx Tools: :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`,
  :ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>`

* PMIx Servers: :ref:`PMIx_server_init(3) <man3-PMIx_server_init>`,
  :ref:`pmix_server_client_connected2_fn_t <man5-pmix_server_module_t>`,
  :ref:`pmix_server_tool_connection_fn_t <man5-pmix_server_module_t>`

Commonly this cross-version handshake occurs completely transparently to the
consumers of the PMIx interface since it happens inside a specific PMIx
implementation of these interfaces. However, during the negotiation, some
features available in one version might not be available in the other. The
consumer of the PMIx interface should always be prepared to receive the
``PMIX_ERR_NOT_SUPPORTED`` error code from a PMIx interface call that the other
side either does not support or is not available in the version of the library
with which they are linked. After connecting to another PMIx entity, the
consumer of the PMIx interface can use the :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>` API to determine supported functionality and adapt
accordingly.

.. rubric:: Related Interfaces

:ref:`PMIx_Init(3) <man3-PMIx_Init>` :ref:`PMIx_Init(3) <man3-PMIx_Init>`

:ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>` :ref:`PMIx_tool_init(3)
<man3-PMIx_tool_init>`

:ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>`
:ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>`

:ref:`PMIx_server_init(3) <man3-PMIx_server_init>` :ref:`PMIx_server_init(3)
<man3-PMIx_server_init>`

:ref:`pmix_server_client_connected2_fn_t <man5-pmix_server_module_t>`
:ref:`pmix_server_client_connected2_fn_t <man5-pmix_server_module_t>`

:ref:`pmix_server_tool_connection_fn_t <man5-pmix_server_module_t>`
:ref:`pmix_server_tool_connection_fn_t <man5-pmix_server_module_t>`

:ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>`

.. rubric:: Related Constants

``PMIX_SUCCESS`` ``PMIX_ERR_NOT_SUPPORTED``
