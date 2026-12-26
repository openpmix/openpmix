.. _man3-PMIx_Spawn:

PMIx_Spawn
==========

.. include_body

``PMIx_Spawn``, ``PMIx_Spawn_nb`` |mdash| Spawn a new job consisting of one or
more applications.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix.h>

   pmix_status_t PMIx_Spawn(const pmix_info_t job_info[], size_t ninfo,
                            const pmix_app_t apps[], size_t napps,
                            pmix_nspace_t nspace);

   pmix_status_t PMIx_Spawn_nb(const pmix_info_t job_info[], size_t ninfo,
                               const pmix_app_t apps[], size_t napps,
                               pmix_spawn_cbfunc_t cbfunc, void *cbdata);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxClient()
  # ... after a successful foo.init() ...
  # jobInfo is a list of Python ``pmix_info_t`` dictionaries
  jobInfo = [{'key': PMIX_NOTIFY_COMPLETION,
              'value': True, 'val_type': PMIX_BOOL}]
  # pyapps is a list of Python ``pmix_app_t`` dictionaries; each app
  # provides at least a command and its argv, plus optional per-app info
  pyapps = [{'cmd': "hello", 'argv': ["hello", "world"],
             'maxprocs': 4, 'info': []}]
  rc, nspace = foo.spawn(jobInfo, pyapps)

  # the non-blocking form returns as soon as the request has been accepted
  # and reports the result by executing a callback on the PMIx progress
  # thread. The callback is run if and only if the call returned
  # PMIX_SUCCESS, and must not itself make a blocking PMIx call.
  def spawncb(status, nspace, cbdata):
      # nspace names the new job, and is None if the spawn failed
      print("spawn completed:", foo.error_string(status), nspace)
  rc = foo.spawn_nb(jobInfo, pyapps, spawncb, "mycbdata")


INPUT PARAMETERS
----------------

* ``job_info``: Pointer to an array of :ref:`pmix_info_t(5) <man5-pmix_info_t>`
  structures conveying job-level directives that apply to the spawned job as a
  whole (see `DIRECTIVES`_). A ``NULL`` value is supported when no job-level
  directives are desired.
* ``ninfo``: Number of elements in the ``job_info`` array.
* ``apps``: Pointer to an array of ``pmix_app_t`` structures, one per application
  to be launched. Each ``pmix_app_t`` describes a single application via the
  following fields:

  * ``cmd`` (char\*) |mdash| the executable to launch.
  * ``argv`` (char\*\*) |mdash| the ``NULL``-terminated argument vector.
  * ``env`` (char\*\*) |mdash| a ``NULL``-terminated array of environment
    variables (in ``name=value`` form) to be set for this application.
  * ``cwd`` (char\*) |mdash| the working directory in which to start the
    application's processes.
  * ``maxprocs`` (int) |mdash| the number of processes to start for this
    application.
  * ``info`` / ``ninfo`` |mdash| an array of :ref:`pmix_info_t(5) <man5-pmix_info_t>`
    structures conveying per-application directives (see `DIRECTIVES`_), and the
    number of elements in it.

  At least one of ``cmd`` or ``argv`` must be provided in every element; an
  element that supplies neither causes the operation to fail with
  ``PMIX_ERR_BAD_PARAM``.
* ``napps``: Number of elements in the ``apps`` array.

The non-blocking form replaces the ``nspace`` output parameter with a callback:

* ``cbfunc``: Callback function of type :ref:`pmix_spawn_cbfunc_t <man5-pmix_spawn_cbfunc_t>` invoked when the
  applications have been launched (or the launch has failed).
* ``cbdata``: Opaque pointer that is passed, unmodified, to ``cbfunc``.


OUTPUT PARAMETERS
-----------------

* ``nspace`` (blocking form): A ``pmix_nspace_t`` (a fixed-size character array of
  at least ``PMIX_MAX_NSLEN + 1`` bytes) into which the namespace of the spawned
  processes is copied on success: the namespace assigned to the new job or, when
  ``PMIX_SPAWN_ADD_TO_NSPACE`` is given, the namespace the processes were added
  to. The buffer is cleared on entry, so it is empty on any error return. The
  library does not allocate this storage: a caller that wants the namespace
  supplies the buffer. A ``NULL`` value indicates that the caller does not
  wish to have the namespace returned.

For the non-blocking form, the same namespace is instead delivered as the
``nspace`` argument to ``cbfunc``; on failure that argument may be ``NULL``. The
value is not protected after the callback returns, so the receiver must copy it
if it needs to be retained.


DESCRIPTION
-----------

Spawn a new job consisting of the applications described in the ``apps`` array.
``PMIx_Spawn`` is the blocking form: it does not return until the job has been
launched (or the operation fails), at which point the namespace assigned to the
new job is returned in ``nspace``. ``PMIx_Spawn_nb`` is the non-blocking form: it
returns immediately, and the provided ``cbfunc`` is invoked with the final status
and the assigned namespace once the launch completes.

Each element of the ``apps`` array describes one application (multiple elements
therefore describe an MPMD job launched as a single unit). Directives that apply
to the job as a whole are passed in ``job_info``; directives that apply to only a
single application are passed in that application's ``info`` array. Where an
attribute is meaningful at both levels, a value in an application's ``info`` array
applies to that application only, while a value in ``job_info`` applies to every
application in the job.

By default, the spawned processes will be PMIx "connected" to the parent process
upon successful launch (see :ref:`PMIx_Connect(3) <man3-PMIx_Connect>` for
details). In practice this means the parent process is given a copy of the new
job's job-level information |mdash| so it can query that information without
incurring communication penalties |mdash| and that both the parent and the members
of the child job receive notification of errors arising anywhere in their combined
assemblage.

Behavior of individual resource managers may differ, but it is expected that
failure of any application process to start will result in termination and cleanup
of *all* processes in the newly spawned job and return of an error code to the
caller.

As with all non-blocking PMIx APIs, callers of ``PMIx_Spawn_nb`` **must** keep the
``job_info`` and ``apps`` arrays (and everything they reference) valid until
``cbfunc`` is invoked.


DIRECTIVES
----------

PMIx libraries are not required to directly support any attributes for this
operation; any provided attributes are passed to the host environment for
processing. Unless otherwise noted, each attribute below may be placed either in
the ``job_info`` array (to apply to the whole job) or in the ``info`` array of an
individual ``pmix_app_t`` (to apply to that application only).

Host environments are **required** to support the following attributes when
present:

* ``PMIX_WDIR`` (char\*) |mdash| working directory in which to start the spawned
  processes.
* ``PMIX_SET_SESSION_CWD`` (bool) |mdash| set the application's current working
  directory to the session working directory assigned by the RM.
* ``PMIX_PREFIX`` (char\*) |mdash| prefix directory to use when looking for the
  application's executables and libraries.
* ``PMIX_HOST`` (char\*) |mdash| comma-delimited list of hosts to use for the
  spawned processes.
* ``PMIX_HOSTFILE`` (char\*) |mdash| hostfile naming the resources to use for the
  spawned processes.

The following attributes are **optional** for host environments that support this
operation. Placement, mapping, and resource selection:

* ``PMIX_ADD_HOST`` (char\*) / ``PMIX_ADD_HOSTFILE`` (char\*) |mdash| add the named
  hosts, or the hosts named in the given hostfile, to the existing allocation.
* ``PMIX_PRELOAD_BIN`` (bool) |mdash| preload the application binaries onto the
  target nodes.
* ``PMIX_PRELOAD_FILES`` (char\*) |mdash| comma-delimited list of files to
  pre-position on the target nodes.
* ``PMIX_PERSONALITY`` (char\*) |mdash| name of the programming-model personality
  to assume for the application (e.g., ``"ompi"``).
* ``PMIX_MAPBY`` (char\*) / ``PMIX_RANKBY`` (char\*) / ``PMIX_BINDTO`` (char\*)
  |mdash| mapping, ranking, and binding policies for the spawned processes.
* ``PMIX_MEMBIND`` (char\*) |mdash| memory attribute (e.g., ``"latency"`` or
  ``"bandwidth"``) to be used when selecting the memory targets to which each
  spawned process is to be bound.
* ``PMIX_PPR`` (char\*) |mdash| number of processes to spawn on each identified
  resource.
* ``PMIX_CPUS_PER_PROC`` (uint32_t) |mdash| number of CPUs to assign to each rank.
* ``PMIX_CPU_LIST`` (char\*) |mdash| list of CPUs to use for this job.
* ``PMIX_NO_PROCS_ON_HEAD`` (bool) |mdash| do not place any processes on the head
  node.
* ``PMIX_NO_OVERSUBSCRIBE`` (bool) |mdash| do not oversubscribe the CPUs.
* ``PMIX_COLOCATE_PROCS`` (pmix_data_array_t\*) |mdash| array of ``pmix_proc_t``
  identifying the processes with which the new job's processes are to be
  colocated.
* ``PMIX_COLOCATE_NPERPROC`` (uint16_t) / ``PMIX_COLOCATE_NPERNODE`` (uint16_t)
  |mdash| number of processes to colocate with each identified process, or on the
  node of each identified process, respectively.
* ``PMIX_SPAWN_TARGET`` (varies) |mdash| specify the allocation(s) to use when
  mapping the applications. The value is a ``char*`` ``PMIX_ALLOC_ID``, or a
  ``pmix_data_array_t`` of such allocation-ID strings.
* ``PMIX_SPAWN_ALLOC`` (pmix_data_array_t\*) |mdash| an entire allocation
  request, to be executed *before* the applications are spawned: the host
  obtains the allocation, waits for it, and only then spawns into it. The array
  is of :ref:`pmix_info_t(5) <man5-pmix_info_t>` and begins with the request's
  directive (``PMIX_ALLOC_REQ_DIRECTIVE``, a
  :ref:`pmix_alloc_directive_t(5) <man5-pmix_alloc_directive_t>`); the
  remaining elements are the info array the request would have carried had it
  been passed to
  :ref:`PMIx_Allocation_request(3) <man3-PMIx_Allocation_request>`. This saves
  a caller the two-step of asking a scheduler for an allocation and then
  invoking a launcher inside it |mdash| issuing the allocation request itself,
  waiting for it, and only then spawning |mdash| and, more importantly, makes
  the two operations one thing that either happens or does not: the spawn is
  not attempted if the allocation is refused, and an allocation obtained for a
  spawn that then fails is released again. See `RETURN VALUE`_ for how the
  caller tells the two failures apart. An allocation obtained this way is the
  spawned job's: it lasts as long as the job and ends with it, whether or
  not the process that asked for the spawn is still there. A launcher that
  detaches from its job leaves the job its allocation.
* ``PMIX_SPAWN_ADD_TO_NSPACE`` (char\*) |mdash| add the processes being spawned
  to the named namespace, which must be a job that is currently executing,
  instead of starting a new job. Each application in the request becomes a new
  application of that job |mdash| its ``PMIX_APPNUM`` follows the job's
  existing ones |mdash| and its processes are given the ranks that follow the
  job's current highest rank, so the ranks of the processes already running
  are unchanged. The job-level information of the namespace, such as
  ``PMIX_JOB_SIZE`` and the process map, is updated wherever the job has
  processes, so a process already in the job sees the new members the next
  time it retrieves that information. The namespace returned in ``nspace`` is
  the one named. The request need not come from a process of the job: a
  tool connected to the host may grow a job too |mdash| typically one started
  by the job's owner, such as a workflow manager resizing the job from
  outside |mdash| subject to the host's authorization of the requester. This
  is the way to grow a running job, as opposed to starting a second one and
  connecting the two (see
  :ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>`). A host that
  knows the attribute but cannot add processes to a running job returns
  ``PMIX_ERR_NOT_SUPPORTED``. A host that predates the attribute may not know
  it, and start a new job instead; a caller that must not get one compares the
  namespace returned in ``nspace`` with the one it named.
* ``PMIX_APP_ARGV`` (char\*) |mdash| the consolidated ``argv`` passed to the spawn
  command for the given application.
* ``PMIX_INDEX_ARGV`` (bool) |mdash| mark each process's ``argv`` with the rank of
  the process.
* ``PMIX_WDIR_USER_SPECIFIED`` (bool) |mdash| indicate that the working directory
  was explicitly specified by the user (accompanies ``PMIX_WDIR``).
* ``PMIX_DISPLAY_MAP`` (bool) |mdash| display the resulting process placement map
  upon spawn.
* ``PMIX_DISPLAY_MAP_DETAILED`` (bool) |mdash| display a highly detailed placement
  map upon spawn.
* ``PMIX_STDIN_TGT`` (pmix_proc_t\*) |mdash| the process that is to receive
  forwarded stdin.

Diagnostic and dry-run output:

* ``PMIX_DISPLAY_ALLOCATION`` (bool) |mdash| display the resource allocation.
* ``PMIX_DISPLAY_TOPOLOGY`` (char\*) |mdash| comma-delimited list of hosts whose
  topology is to be displayed.
* ``PMIX_DISPLAY_PROCESSORS`` (char\*) |mdash| comma-delimited list of hosts whose
  available CPUs are to be displayed.
* ``PMIX_DISPLAY_PARSEABLE_OUTPUT`` (bool) |mdash| render the requested display
  information in a format more amenable to machine parsing.
* ``PMIX_REPORT_BINDINGS`` (bool) |mdash| report the binding of each individual
  process.
* ``PMIX_REPORT_PHYSICAL_CPUS`` (bool) |mdash| report bindings using physical CPU
  IDs.
* ``PMIX_SHOW_LAUNCH_PROGRESS`` (bool) |mdash| provide periodic progress reports on
  the job launch procedure (e.g., after every 100 processes have been spawned).
* ``PMIX_DO_NOT_LAUNCH`` (bool) |mdash| execute all procedures to prepare the
  requested job for launch, but do not launch it. Typically combined with
  ``PMIX_DISPLAY_MAP`` or ``PMIX_DISPLAY_MAP_DETAILED`` for debugging.
* ``PMIX_AGGREGATE_HELP`` (bool) |mdash| aggregate help messages, reporting each
  unique message once accompanied by the number of processes that reported it.

Environment control:

* ``PMIX_SET_ENVAR`` / ``PMIX_ADD_ENVAR`` / ``PMIX_PREPEND_ENVAR`` /
  ``PMIX_APPEND_ENVAR`` (pmix_envar_t\*) |mdash| set, add, prepend to, or append to
  an environment variable in the spawned processes' environment.
* ``PMIX_FIRST_ENVAR`` (pmix_envar_t\*) |mdash| ensure the given value appears
  first in the specified environment variable, using the provided separator.
* ``PMIX_UNSET_ENVAR`` (char\*) |mdash| unset the named environment variable in
  the spawned processes' environment, if present.
* ``PMIX_ENVARS_HARVESTED`` (bool) |mdash| indicates that the requestor has already
  harvested and included the relevant environment variables.
* ``PMIX_FWD_ENVIRONMENT`` (bool) |mdash| forward the local environment to each
  spawned process.
* ``PMIX_SETUP_APP_ENVARS`` (bool) |mdash| direct the spawn library to harvest the
  environment variables relevant to the application's programming model and include
  them with the request. May be placed in the ``job_info`` array or in an individual
  application's ``info`` array. The full set of application-setup-data attributes is
  described under
  :ref:`PMIx_server_setup_application(3) <man3-PMIx_server_setup_application>`.

Behavior, restart, and tool support:

* ``PMIX_JOB_RECOVERABLE`` (bool) |mdash| the application supports recoverable
  operations.
* ``PMIX_MAX_RESTARTS`` (uint32_t) |mdash| maximum number of times to restart a
  failed process.
* ``PMIX_COSPAWN_APP`` (bool) |mdash| the designated application is to be spawned
  as a disconnected job.
* ``PMIX_JOB_CONTINUOUS`` (bool) |mdash| the application is continuous; any failed
  processes should be immediately restarted.
* ``PMIX_ABORT_NON_ZERO_TERM`` (bool) |mdash| abort the spawned job if any process
  terminates with non-zero status.
* ``PMIX_SPAWN_CHILD_SEP`` (bool) |mdash| treat the spawned job as independent from
  the parent |mdash| i.e., do not terminate it if the parent terminates.
* ``PMIX_REPORT_CHILD_SEP`` (bool) |mdash| report the exit status of any child jobs
  separately. If ``false``, the reported status is zero when the primary and all
  child jobs exit normally, or the first non-zero status returned by any of them.
* ``PMIX_RUNTIME_OPTIONS`` (char\*) |mdash| environment-specific runtime directives
  that control job behavior.
* ``PMIX_FORKEXEC_AGENT`` (char\*) |mdash| command line of a fork/exec agent to be
  used for starting local processes.
* ``PMIX_SPAWN_TOOL`` (bool) |mdash| the job being spawned is a tool.
* ``PMIX_SPAWN_RLIMITS`` (char\*) |mdash| comma-delimited list of resource
  limits the requester asks the spawned processes to run under, each given as
  ``<resource>=<soft>:<hard>``. A resource is named as its ``RLIMIT_``
  constant in lower case without the prefix |mdash| e.g., ``core``,
  ``nofile``, ``stack`` |mdash| and each value is a decimal number or
  ``unlimited``. The host applies no limit higher than its own for that
  resource, and ignores a resource it does not support, so a requester can
  lower its job's limits but not raise them. Nothing in the PMIx library sets
  this attribute: a tool that wants its job to run under its own limits adds
  it to the job-level info.
* ``PMIX_CMD_LINE`` (char\*) |mdash| the command line executing in the specified
  namespace. This is informational |mdash| e.g., recorded for, or retrieved from, a
  running job |mdash| rather than a launch directive.

Debugger support:

These attributes support co-launching an application under debugger control and
spawning debugger daemons alongside it.

* ``PMIX_DEBUG_STOP_ON_EXEC`` (varies) |mdash| stop the specified rank(s) upon
  ``exec`` and notify that they are ready to be debugged. The value may be a
  ``bool`` (``true`` for all ranks, ``false`` for none), a ``pmix_rank_t`` (a
  single rank, or ``PMIX_RANK_WILDCARD`` for all), or a ``pmix_data_array_t`` of
  individual processes.
* ``PMIX_DEBUG_STOP_IN_INIT`` (varies) |mdash| stop the specified rank(s) inside
  ``PMIx_Init`` and notify that they are ready to be debugged. Same value forms
  as ``PMIX_DEBUG_STOP_ON_EXEC``. A process stops only the first time it
  initializes, not if it finalizes and calls ``PMIx_Init`` again. A stopped
  process continues when it receives a ``PMIX_DEBUGGER_RELEASE`` event. The
  server accepts that event from a client or tool only if its user may access
  the job of every process the event can reach - see
  :doc:`/hosts/access-control`.
* ``PMIX_DEBUG_STOP_IN_APP`` (varies) |mdash| direct the specified rank(s) to
  stop at an application-defined point and notify that they are ready to be
  debugged. Same value forms as ``PMIX_DEBUG_STOP_ON_EXEC``.
* ``PMIX_DEBUG_TARGET`` (pmix_proc_t\*) |mdash| identifier of the process(es) to
  be debugged. A launcher spawning debugger daemons places this in the daemons'
  job-level information so the daemons can self-determine their specific targets.
* ``PMIX_DEBUG_DAEMONS_PER_PROC`` (uint16_t) |mdash| number of debugger daemons
  to spawn per application process.
* ``PMIX_DEBUG_DAEMONS_PER_NODE`` (uint16_t) |mdash| number of debugger daemons
  to spawn on each node where the target job is executing.
* ``PMIX_DEBUGGER_DAEMONS`` (bool) |mdash| the spawned application consists of
  debugger daemons.

When a process stopped by one of the ``PMIX_DEBUG_STOP_*`` directives is ready to
be debugged, it generates a ``PMIX_READY_FOR_DEBUG`` event accompanied by the
following OUT attribute (delivered to the debugger's event handler, not passed to
``PMIx_Spawn``):

* ``PMIX_BREAKPOINT`` (char\*) |mdash| string identifier of the breakpoint at
  which the process(es) are waiting.

Timeouts:

* ``PMIX_TIMEOUT`` (int) |mdash| time, in seconds, before the operation should be
  declared to have timed out (``0`` means infinite).
* ``PMIX_JOB_TIMEOUT`` (int) |mdash| time, in seconds, before the spawned job
  should time out.
* ``PMIX_SPAWN_TIMEOUT`` (int) |mdash| time, in seconds, before the spawn operation
  itself should time out.
* ``PMIX_TIMEOUT_STACKTRACES`` (bool) |mdash| include process stacktraces in the
  timeout report from a job.
* ``PMIX_TIMEOUT_REPORT_STATE`` (bool) |mdash| report process states in the timeout
  report from a job.

Completion and termination notification:

* ``PMIX_NOTIFY_COMPLETION`` (bool) |mdash| notify the parent process when the
  spawned job terminates, either normally or with an error.
* ``PMIX_NOTIFY_PROC_TERMINATION`` (bool) |mdash| request that the launcher
  generate a ``PMIX_EVENT_PROC_TERMINATED`` event whenever any process in the
  spawned job terminates, normally or abnormally.
* ``PMIX_NOTIFY_PROC_ABNORMAL_TERMINATION`` (bool) |mdash| request that the launcher
  generate a ``PMIX_EVENT_PROC_TERMINATED`` event only when a process terminates
  abnormally.
* ``PMIX_NOTIFY_JOB_EVENTS`` (bool) |mdash| request that the launcher generate the
  ``PMIX_EVENT_JOB_START``, ``PMIX_LAUNCH_COMPLETE``, and ``PMIX_EVENT_JOB_END``
  events, each including at least the job's namespace and a
  ``PMIX_EVENT_TIMESTAMP``.
* ``PMIX_EVENT_SILENT_TERMINATION`` (bool) |mdash| suppress the event that is
  otherwise generated when this job terminates normally. See
  :ref:`PMIx_Notify_event(3) <man3-PMIx_Notify_event>` for the notification-side
  description of this attribute.

A spawned job outlives the job that spawned it, so a tool watching a job it
launched cannot tell from that job's ``PMIX_EVENT_JOB_END`` whether anything it
spawned is still running |mdash| nor, when some later job ends, whether that job
was one of its descendants or somebody else's work sharing the same session.
Host environments are therefore encouraged to describe the *spawn tree* in each
``PMIX_EVENT_JOB_END`` notification:

* ``PMIX_SPAWN_TREE_ROOT`` (char*) |mdash| namespace of the process or tool from
  which the terminating job descends by one or more spawns. A job nobody spawned
  is the root of its own tree and so names itself. Two jobs carrying the same
  value belong to the same tree.
* ``PMIX_SPAWN_TREE_ACTIVE`` (uint32_t) |mdash| number of jobs in that tree which
  have yet to terminate, not counting the one being reported. Because a job can
  only be spawned by a process that is still running, a value of zero means the
  reported job is the last of its tree and no further job can join it |mdash|
  which is what lets a launcher know it has seen everything it started.

Output forwarding:

These attributes control which of the spawned job's streams are forwarded and how
they are tagged, formatted, and directed. They supersede the older, now-deprecated
non-``IOF`` output attributes (see the note below).

Selecting which streams to forward:

If the request names none of the three output attributes below, the spawned job
**inherits its parent's output forwarding**: whoever is receiving the output of
the job that issued the spawn also receives the output of the job it spawned, on
the same channels and with the same formatting. This is what makes a child
launched by an ordinary application process |mdash| an ``MPI_Comm_spawn``, for
example |mdash| appear where its parent's output appears, without the parent
having to describe a destination it has no way to know.

Naming *any* one of them settles the matter for all three: the request is taken
exactly as written. A channel set ``true`` is forwarded where the spawning job's
own output goes |mdash| to the launcher of that job, on that channel |mdash| and
a channel set ``false`` or not named is not forwarded at all, which is how a
spawn asks for silence from a job whose parent is being watched. Partial
requests are not merged into the inherited set. This holds on every server the
job's output reaches, not only the one that took the request: that server
passes all three channels to the host as it resolved them, and the host
registers them with the job. A server that writes output to its own terminal
|mdash| a launcher such as ``prterun`` |mdash| writes only the channels set
``true``. Output files the request names get every channel, forwarded or not
(see :ref:`Output files <man3-PMIx_Spawn-output-files>` below).

A tool is not a member of a job and so has no parent to inherit from: the
channels a tool's spawn names are forwarded to that tool, and a channel it does
not name defaults to being forwarded, so a tool that names none receives all
three.

When there is nothing to inherit |mdash| the request named no channel *and*
nobody is watching the spawning job's output |mdash| no forwarding is set up.
There is deliberately no fallback to forwarding the child's output to the
process that spawned it: output is never forwarded to an application process,
which would only emit it again on its own ``stdout`` for the runtime to
collect and forward a second time.

The host environment has the final say. A host that does not want a spawned
job to inherit |mdash| because the user asked its launcher not to, for example
|mdash| sets ``PMIX_IOF_INHERIT`` to ``false`` in the job-level information it
supplies for the spawned namespace, and no forwarding is inherited for that
job. Absence of the attribute means inheritance is allowed, so a host that has
no opinion sends nothing. This does not override a request that named a channel;
naming a channel has already settled the matter before the host's preference is
consulted.

Inheriting a parent's forwarding includes its formatting: whoever receives the
parent's output writes the child's the same way. Any formatting directive the
request names (``PMIX_IOF_TAG_OUTPUT``, ``PMIX_IOF_TIMESTAMP_OUTPUT`` and the
others listed below) is applied over that, one directive at a time |mdash| a
request naming ``PMIX_IOF_TIMESTAMP_OUTPUT`` adds timestamps to the tagging the
parent's output has, and one setting ``PMIX_IOF_TAG_OUTPUT`` to ``false`` turns
it off. Unlike the channel attributes above, naming a formatting directive does
not turn inheritance off. The receiver of the output need not be the process
the request came from, and learns the request's directives from the job-level
information the host registers for the new job (see
:ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`); a
host that does not register them leaves the child formatted exactly as its
parent is. The same holds for a launcher that is itself the server, such as
``prterun``.

* ``PMIX_FWD_STDIN`` (bool) |mdash| forward this process's ``stdin`` to the target
  processes. This is the opposite direction and has no bearing on the output
  inheritance described above.
* ``PMIX_FWD_STDOUT`` (bool) |mdash| forward the spawned processes' ``stdout``:
  to this process if it is a tool, and otherwise to wherever this process's own
  job's output is forwarded.
* ``PMIX_FWD_STDERR`` (bool) |mdash| forward the spawned processes' ``stderr``,
  to the same place.
* ``PMIX_FWD_STDDIAG`` (bool) |mdash| if a diagnostic channel exists, forward its
  output from the spawned processes, to the same place.

Formatting and destination of the forwarded output:

* ``PMIX_IOF_TAG_OUTPUT`` (bool) |mdash| tag each line of output with the
  ``[local jobid,rank]`` of its source and the channel it came from.
* ``PMIX_IOF_TAG_DETAILED_OUTPUT`` (bool) |mdash| tag output with the
  ``[local jobid,rank][hostname:pid]`` and channel of its source.
* ``PMIX_IOF_TAG_FULLNAME_OUTPUT`` (bool) |mdash| tag output with the
  ``[nspace,rank]`` and channel of its source.
* ``PMIX_IOF_RANK_OUTPUT`` (bool) |mdash| tag output with the rank it came from.
* ``PMIX_IOF_TIMESTAMP_OUTPUT`` (bool) |mdash| timestamp each line of output.
* ``PMIX_IOF_MERGE_STDERR_STDOUT`` (bool) |mdash| merge the ``stderr`` stream
  into the ``stdout`` stream of the application processes.
* ``PMIX_IOF_XML_OUTPUT`` (bool) |mdash| format the forwarded output in XML.
* ``PMIX_IOF_OUTPUT_RAW`` (bool) |mdash| do not buffer output into complete
  lines; emit characters as the stream delivers them.
* ``PMIX_IOF_LOCAL_OUTPUT`` (bool) |mdash| write the output streams to the local
  ``stdout``/``stderr``.
* ``PMIX_IOF_OUTPUT_TO_FILE`` (char\*) |mdash| direct each process's output
  into files of its own, named ``<filename>.<nspace>.<rank>.out`` for its
  ``stdout`` and ``<filename>.<nspace>.<rank>.err`` for its ``stderr``. The
  rank is padded with zeros to the width of the job's largest rank.
* ``PMIX_IOF_OUTPUT_TO_DIRECTORY`` (char\*) |mdash| direct application output
  into files of the form ``<directory>/<nspace>/rank.<rank>/stdout[err]``.
  The named directory is used as given; the ``<nspace>`` and ``rank.<rank>``
  directories beneath it are created by PMIx.
* ``PMIX_IOF_FILE_PATTERN`` (bool) |mdash| use the ``PMIX_IOF_OUTPUT_TO_FILE``
  value as the name, adding nothing to it but ``.out`` or ``.err``. These are
  replaced where they appear in it:

  * ``%n`` |mdash| the namespace of the process
  * ``%r`` |mdash| its rank
  * ``%R`` |mdash| its rank, padded with zeros to the width of the job's
    largest rank
  * ``%h`` |mdash| the name of the node it runs on
  * ``%%`` |mdash| a ``%``

  A name with any other ``%`` in it is not valid. Directory levels the name has are created by PMIx. Processes whose output
  goes to the same name share the file: all of what each of them writes is in
  it, in the order it arrives.
* ``PMIX_IOF_FILE_ONLY`` (bool) |mdash| output only into the designated files; do
  not also emit a copy to ``stdout``/``stderr``. This is the default when files
  are named; set it to ``false`` to have the copy.
* ``PMIX_IOF_FILE_WRITER`` (pmix_proc_t\*) |mdash| the process that writes the
  job's output files, as itself. Added by the PMIx library of a tool that
  spawns a job, naming the tool; a server accepts it only from the process it
  names. Servers then leave the files of that job, and of the jobs it spawns in
  turn, to that process. A caller's own value is ignored.

.. _man3-PMIx_Spawn-output-files:

Output files:

Each output file is written once, by one process:

* **The tool that is sent the job's output writes its files**, where the tool
  runs and as the user it runs as. Relative names are resolved in the tool's
  working directory. This covers the job the tool spawns and every job spawned
  below it. The names given for the tool's own job are used by the tool alone
  and are not passed to the server, so a tool that wants the files has to stay
  connected until the job has ended. A last line that has no newline is
  written when the tool is told that the job has ended (``PMIX_EVENT_JOB_END``)
  or when it finalizes.
* When there is no such tool |mdash| a launcher such as ``prterun`` is itself
  the server |mdash| the servers write the files as the job's owner. A server
  that cannot act as the owner writes none.

**A job that names no files has its parent's**, as part of the output
forwarding it inherits, written by whoever writes the parent's:

* Where the parent's files are named for each process, so are the child's: the
  child's namespace takes the place of the parent's in the name.
* Where the parent's name is a pattern that comes out the same for both, the
  child's output joins that file, which stays as readable as the parent made
  it.
* Where the parent has no files, the child's output goes where the parent's
  does: to the ``stdout`` and ``stderr`` of the launcher.

A copy on the terminal (``PMIX_IOF_FILE_ONLY`` set to ``false``) and a channel
that is not forwarded there are inherited as well. A job that names files of
its own has those instead. A server never writes a job's output to the parent's
files if the two have different owners.

**A channel that is not forwarded still goes to the files.** A request that
names files and sets ``PMIX_FWD_STDOUT``, ``PMIX_FWD_STDERR`` or
``PMIX_FWD_STDDIAG`` to ``false`` has that channel written to the files, and
never to the terminal, even with ``PMIX_IOF_FILE_ONLY`` set to ``false``.

**The writer must be the job's owner.** A child job chooses the names of its
files, and the tool creates them as its own user, so a tool does not write
files named by a job of another user, even one whose
``PMIX_ACCESS_PERMISSIONS`` lets it have the output. The spawn then fails with
``PMIX_ERR_NO_PERMISSIONS`` if the server taking the request can tell. If it
cannot, the job runs, the output is not sent to that tool, and
``PMIX_ERR_IOF_FAILURE`` is raised as an event in those of the job's processes
that registered a handler for that code. ``PMIX_EVENT_AFFECTED_PROC`` names the
process whose output was the first to be refused. A server raises it once for a
job. The same event reports a job that names no files, and whose permissions
keep its output from everyone its parent's goes to.

Files are created readable only by their owner (mode ``0600``), or, for a job
whose ``PMIX_ACCESS_PERMISSIONS`` names groups, also by the first of them
(``0640``). An output file that is not a regular file with a single name, owned
by the user writing it, is not written. See :doc:`/hosts/access-control`.

.. note::
   Several attributes historically used with ``PMIx_Spawn`` to control output
   forwarding |mdash| ``PMIX_TAG_OUTPUT``, ``PMIX_TIMESTAMP_OUTPUT``,
   ``PMIX_MERGE_STDERR_STDOUT``, ``PMIX_OUTPUT_TO_FILE``, and
   ``PMIX_OUTPUT_TO_DIRECTORY`` |mdash| are now deprecated in favor of the
   ``PMIX_IOF_*`` equivalents listed above under **Output forwarding**, as is
   ``PMIX_NON_PMI`` (indicating that the spawned processes will not call
   ``PMIx_Init``); none of these should be used in new code.

Pseudo-terminal:

* ``PMIX_SPAWN_PTY`` (bool) |mdash| spawn the processes under a pseudo-terminal.
* ``PMIX_PTY_TERMIO`` (pmix_byte_object_t) |mdash| the contents of a ``termio``
  structure describing the terminal settings for the pseudo-terminal.
* ``PMIX_PTY_WSIZE`` (pmix_byte_object_t) |mdash| the contents of a window-size
  structure for the pseudo-terminal.


RETURN VALUE
------------

For the blocking form, ``PMIX_SUCCESS`` indicates that the job was successfully
launched and its namespace has been returned in ``nspace``. For the non-blocking
form, a return of ``PMIX_SUCCESS`` indicates only that the request was accepted for
processing; the final status and assigned namespace are delivered to ``cbfunc``.

* ``PMIX_SUCCESS`` |mdash| the job was successfully launched.
* ``PMIX_ERR_JOB_ALLOC_FAILED`` |mdash| the job could not be executed due to
  failure to obtain the specified allocation |mdash| the allocation request
  carried by ``PMIX_SPAWN_ALLOC`` was refused, or timed out. Nothing was
  launched, and this is what distinguishes that outcome from a launch failure.
* ``PMIX_ERR_JOB_APP_NOT_EXECUTABLE`` |mdash| the specified executable could not be
  found or lacks execution privileges.
* ``PMIX_ERR_JOB_NO_EXE_SPECIFIED`` |mdash| the request did not specify an
  executable.
* ``PMIX_ERR_JOB_FAILED_TO_MAP`` |mdash| the launcher was unable to map the
  processes for the request.
* ``PMIX_ERR_JOB_FAILED_TO_LAUNCH`` |mdash| one or more processes failed to launch.
* ``PMIX_ERR_JOB_EXE_NOT_FOUND`` |mdash| the specified executable was not found.
* ``PMIX_ERR_JOB_INSUFFICIENT_RESOURCES`` |mdash| insufficient resources to spawn
  the job.
* ``PMIX_ERR_JOB_SYS_OP_FAILED`` |mdash| a system library operation failed.
* ``PMIX_ERR_JOB_WDIR_NOT_FOUND`` |mdash| the specified working directory was not
  found.
* ``PMIX_ERR_BAD_PARAM`` |mdash| an invalid argument was supplied |mdash| for
  example, an ``apps`` element supplying neither a ``cmd`` nor an ``argv``.
* ``PMIX_ERR_NOT_SUPPORTED`` |mdash| the PMIx server has no host environment
  capable of servicing the spawn request.
* ``PMIX_ERR_UNREACH`` |mdash| the caller is a tool or client that is not connected
  to a PMIx server, and no local fork/exec fallback is available.
* ``PMIX_ERR_NOT_AVAILABLE`` |mdash| the operation cannot be serviced because the
  library's progress engine has been stopped.
* ``PMIX_ERR_INIT`` |mdash| the PMIx library has not been initialized.

Any other negative value indicates an appropriate error condition. PMIx error
constants are defined in ``pmix_common.h``.


NOTES
-----

A job belongs to the user who spawned it, and by default only that user can
access its data and act on it. To allow others, include
``PMIX_ACCESS_PERMISSIONS`` in ``job_info``: a ``pmix_data_array_t`` of
``pmix_info_t`` holding ``PMIX_ACCESS_USERIDS`` and/or ``PMIX_ACCESS_GRPIDS``,
each a data array of user or group IDs (``uint32_t``) or names (``char*``). A
server resolves names when it receives the request, and passes the list to its
host, which records it with the job. See :doc:`/hosts/access-control`.

A launcher process (such as an intermediate launcher started by a tool) that is
not connected to a PMIx server defaults to launching the applications via a local
fork/exec, allowing tools to maintain a single code path for both the connected
and disconnected cases. A tool or client that is not so privileged and cannot
reach a server receives ``PMIX_ERR_UNREACH``.

``PMIx_Spawn_nb`` never returns ``PMIX_OPERATION_SUCCEEDED``, and callers need no
arm for it. The entire product of the operation is the namespace assigned to the
new job, and the callback is the only place it can be delivered |mdash| there is no
output argument on the non-blocking form to put it in. An atomic completion would
therefore have to report success and say nothing about what was started, which the
caller could neither use nor detect. A host environment that answers the
``pmix_server_spawn_fn_t`` up-call with ``PMIX_OPERATION_SUCCEEDED`` is refused for
the same reason, and its spawn fails with ``PMIX_ERR_NOT_SUPPORTED``.


.. include:: /man/no-blocking-in-progress-thread.rst


.. seealso::
   :ref:`PMIx_Init(3) <man3-PMIx_Init>`,
   :ref:`PMIx_Connect(3) <man3-PMIx_Connect>`,
   :ref:`PMIx_Disconnect(3) <man3-PMIx_Disconnect>`,
   :ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>`,
   :ref:`PMIx_Job_control(3) <man3-PMIx_Job_control>`,
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`,
   :ref:`pmix_app_t(5) <man5-pmix_app_t>`,
   :ref:`pmix_nspace_t(5) <man5-pmix_nspace_t>`
