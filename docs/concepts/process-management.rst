.. _std-chap-api-proc-mgmt:

Process Management
==================

This chapter defines functionality processes can use to create and manage
processes. The management features presented in this chapter include aborting
processes, connecting and disconnecting processes and determining the relative
locality of local processes.


.. _std-chap-api-proc-mgmt-spawn:

Process Creation
----------------

The :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` commands spawn new processes and/or
applications in the PMIx universe. This may include requests to extend the
existing resource allocation or obtain a new one, depending upon provided and
supported attributes.

``PMIx_Spawn``
^^^^^^^^^^^^^^

See :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`.

``PMIx_Spawn_nb``
^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Spawn_nb(3) <man3-PMIx_Spawn>`.


.. _std-api-struct-constants-spawn:

Spawn-specific constants
^^^^^^^^^^^^^^^^^^^^^^^^

In addition to the generic error constants, the following spawn-specific error
constants may be returned by the spawn APIs:

* ``PMIX_ERR_JOB_ALLOC_FAILED`` (-188) |mdash| The job request could not be
  executed due to failure to obtain the specified allocation.

* ``PMIX_ERR_JOB_APP_NOT_EXECUTABLE`` (-177) |mdash| The specified application
  executable either could not be found, or lacks execution privileges.

* ``PMIX_ERR_JOB_NO_EXE_SPECIFIED`` (-178) |mdash| The job request did not
  specify an executable.

* ``PMIX_ERR_JOB_FAILED_TO_MAP`` (-179) |mdash| The launcher was unable to map
  the processes for the specified job request.

* ``PMIX_ERR_JOB_FAILED_TO_LAUNCH`` (-181) |mdash| One or more processes in the
  job request failed to launch.

* ``PMIX_ERR_JOB_EXE_NOT_FOUND`` (-190) |mdash| Specified executable not found

* ``PMIX_ERR_JOB_INSUFFICIENT_RESOURCES`` (-234) |mdash| Insufficient resources
  to spawn job

* ``PMIX_ERR_JOB_SYS_OP_FAILED`` (-235) |mdash| System library operation failed

* ``PMIX_ERR_JOB_WDIR_NOT_FOUND`` (-233) |mdash| Specified working directory
  not found


.. _std-api-struct-attributes-spawn:

Spawn attributes
^^^^^^^^^^^^^^^^

Attributes used to describe :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` behavior -
they are values passed to the :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` API and
therefore are not accessed using the :ref:`PMIx_Get(3) <man3-PMIx_Get>` APIs
when used in that context. However, some of the attributes defined in this
section can be provided by the host environment for other purposes - e.g., the
host might provide the :pmix:attr:`PMIX_MAPBY` attribute in the job-related
information so that an application can use :ref:`PMIx_Get(3) <man3-PMIx_Get>`
to discover the mapping used for determining process locations. Multi-use
attributes and their respective access reference rank are denoted below.

* :pmix:attr:`PMIX_PERSONALITY` (char\*) |mdash| Name of personality
  corresponding to programming model used by application - supported values
  depend upon PMIx implementation.

* :pmix:attr:`PMIX_HOST` (char\*) |mdash| Comma-delimited list of hosts to use
  for spawned processes.

* :pmix:attr:`PMIX_HOSTFILE` (char\*) |mdash| Hostfile to use for spawned
  processes. The format of this file is determined by the host environment,
  therefore a file may not be portable across different host environments.

* :pmix:attr:`PMIX_ADD_HOST` (char\*) |mdash| Comma-delimited list of hosts to
  add to the allocation.

* :pmix:attr:`PMIX_ADD_HOSTFILE` (char\*) |mdash| Hostfile containing hosts to
  add to existing allocation. The format of this file is determined by the host
  environment, therefore a file may not be portable across different host
  environments.

* :pmix:attr:`PMIX_PREFIX` (char\*) |mdash| Prefix to use for starting spawned
  processes - i.e., the directory where the executables can be found.

* :pmix:attr:`PMIX_WDIR` (char\*) |mdash| Working directory for spawned
  processes.

* :pmix:attr:`PMIX_DISPLAY_MAP` (bool) |mdash| Display process mapping upon
  spawn. The format of the displayed map is specific to the host environment
  providing it.

* :pmix:attr:`PMIX_PPR` (char\*) |mdash| Number of processes to spawn on each
  identified resource.

* :pmix:attr:`PMIX_MAPBY` (char\*) |mdash| Process mapping policy - when
  accessed using :ref:`PMIx_Get(3) <man3-PMIx_Get>`, use the
  ``PMIX_RANK_WILDCARD`` value for the rank to discover the mapping policy used
  for the provided namespace. Supported values are launcher specific.

* :pmix:attr:`PMIX_RANKBY` (char\*) |mdash| Process ranking policy - when
  accessed using :ref:`PMIx_Get(3) <man3-PMIx_Get>`, use the
  ``PMIX_RANK_WILDCARD`` value for the rank to discover the ranking algorithm
  used for the provided namespace. Supported values are launcher specific.

* :pmix:attr:`PMIX_BINDTO` (char\*) |mdash| Process binding policy - when
  accessed using :ref:`PMIx_Get(3) <man3-PMIx_Get>`, use the
  ``PMIX_RANK_WILDCARD`` value for the rank to discover the binding policy used
  for the provided namespace. Supported values are launcher specific.

* :pmix:attr:`PMIX_PRELOAD_BIN` (bool) |mdash| Preload executables onto nodes
  prior to executing launch procedure.

* :pmix:attr:`PMIX_PRELOAD_FILES` (char\*) |mdash| Comma-delimited list of
  files to pre-position on nodes prior to executing launch procedure.

* :pmix:attr:`PMIX_STDIN_TGT` (uint32_t) |mdash| Spawned process rank that is
  to receive any forwarded ``stdin``.

* :pmix:attr:`PMIX_SET_SESSION_CWD` (bool) |mdash| Set the current working
  directory to the session working directory assigned by the RM - can be
  assigned to the entire job (by including attribute in the ``job_info`` array)
  or on a per-application basis in the ``info`` array for each
  :ref:`pmix_app_t(5) <man5-pmix_app_t>`.

* :pmix:attr:`PMIX_TAG_OUTPUT` (bool) (deprecated) |mdash| Tag
  ``stdout``/``stderr`` with the identity of the source process - can be
  assigned to the entire job (by including attribute in the ``job_info`` array)
  or on a per-application basis in the ``info`` array for each
  :ref:`pmix_app_t(5) <man5-pmix_app_t>`. The format of how the text is tagged
  is implementation dependent.

* :pmix:attr:`PMIX_TIMESTAMP_OUTPUT` (bool) (deprecated) |mdash| Timestamp
  output - can be assigned to the entire job (by including attribute in the
  ``job_info`` array) or on a per-application basis in the ``info`` array for
  each :ref:`pmix_app_t(5) <man5-pmix_app_t>`. The format of how the text is
  tagged is implementation dependent.

* :pmix:attr:`PMIX_MERGE_STDERR_STDOUT` (bool) (deprecated) |mdash| Merge
  ``stdout`` and ``stderr`` streams - can be assigned to the entire job (by
  including attribute in the ``job_info`` array) or on a per-application basis
  in the ``info`` array for each :ref:`pmix_app_t(5) <man5-pmix_app_t>`.

* :pmix:attr:`PMIX_OUTPUT_TO_FILE` (char\*) (deprecated) |mdash| Direct output
  (both stdout and stderr) into files of form ``"<filename>.rank"`` - can be
  assigned to the entire job (by including attribute in the ``job_info`` array)
  or on a per-application basis in the ``info`` array for each
  :ref:`pmix_app_t(5) <man5-pmix_app_t>`.

* :pmix:attr:`PMIX_OUTPUT_TO_DIRECTORY` (char\*) (deprecated) |mdash| Direct
  output into files of form ``"<directory>/ <jobid>/ rank.<rank>/
  stdout[err]"`` - can be assigned to the entire job (by including attribute in
  the ``job_info`` array) or on a per-application basis in the ``info`` array
  for each :ref:`pmix_app_t(5) <man5-pmix_app_t>`.

* :pmix:attr:`PMIX_INDEX_ARGV` (bool) |mdash| If set to true, will use the
  given name of the executable (``argv[0]``) as a base name and each rank will
  be invoked with ``argv[0]`` set to the base name with the string "-<*rank*>"
  appended to it, where *rank* is the PMIx rank of the process being invoked
  (e.g. a.out-0, a.out-1, etc.). The executable invoked will remain the same
  for all processes, only the value of ``argv[0]`` will be different for each
  process.

* :pmix:attr:`PMIX_CPUS_PER_PROC` (uint32_t) |mdash| Number of PUs to assign to
  each rank - when accessed using :ref:`PMIx_Get(3) <man3-PMIx_Get>`, use the
  ``PMIX_RANK_WILDCARD`` value for the rank to discover the PUs/process
  assigned to the provided namespace.

* :pmix:attr:`PMIX_NO_PROCS_ON_HEAD` (bool) |mdash| Do not place processes on
  the head node.

* :pmix:attr:`PMIX_NO_OVERSUBSCRIBE` (bool) |mdash| Do not oversubscribe the
  nodes - i.e., do not place more processes than allocated slots on a node.

* :pmix:attr:`PMIX_REPORT_BINDINGS` (bool) |mdash| Report bindings of the
  individual processes. How and where this information is reported is host
  environment dependent as well as dependent on whether the processes are
  created through a launching tool or by a direct call to :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>`.

* :pmix:attr:`PMIX_CPU_LIST` (char\*) |mdash| List of PUs to use for this job -
  when accessed using :ref:`PMIx_Get(3) <man3-PMIx_Get>`, use the
  ``PMIX_RANK_WILDCARD`` value for the rank to discover the PU list used for
  the provided namespace.

* :pmix:attr:`PMIX_JOB_RECOVERABLE` (bool) |mdash| Application supports
  recoverable operations.

* :pmix:attr:`PMIX_JOB_CONTINUOUS` (bool) |mdash| Application is continuous,
  all failed processes should be immediately restarted.

* :pmix:attr:`PMIX_MAX_RESTARTS` (uint32_t) |mdash| Maximum number of times to
  restart a process - when accessed using :ref:`PMIx_Get(3) <man3-PMIx_Get>`,
  use the ``PMIX_RANK_WILDCARD`` value for the rank to discover the max
  restarts for the provided namespace.

* :pmix:attr:`PMIX_SPAWN_TOOL` (bool) |mdash| Indicate that the job being
  spawned is a tool. The repercussions of setting this attribute varies based
  on the underlying host environment. For example, some host environments may
  not perform cpu-binding on a process marked as a tool.

* :pmix:attr:`PMIX_TIMEOUT_STACKTRACES` (bool) |mdash| Include process
  stacktraces in timeout report from a job.

* :pmix:attr:`PMIX_TIMEOUT_REPORT_STATE` (bool) |mdash| Report process states
  in timeout report from a job.

* :pmix:attr:`PMIX_NOTIFY_JOB_EVENTS` (bool) |mdash| Requests that the launcher
  generate the ``PMIX_EVENT_JOB_START``, ``PMIX_LAUNCH_COMPLETE``, and
  ``PMIX_EVENT_JOB_END`` events. Each event is to include at least the
  namespace of the corresponding job and a :pmix:attr:`PMIX_EVENT_TIMESTAMP`
  indicating the time the event occurred. Note that the requester must register
  for these individual events, or capture and process them by registering a
  default event handler instead of individual handlers and then process the
  events based on the returned status code. Another common method is to
  register one event handler for all job-related events, with a separate
  handler for non-job events - see :ref:`PMIx_Register_event_handler(3)
  <man3-PMIx_Register_event_handler>` for details.

* :pmix:attr:`PMIX_NOTIFY_COMPLETION` (bool) |mdash| Requests that the launcher
  generate the ``PMIX_EVENT_JOB_END`` event for normal or abnormal termination
  of the spawned job. The event shall include the returned status code
  (:pmix:attr:`PMIX_JOB_TERM_STATUS`) for the corresponding job; the identity
  (:pmix:attr:`PMIX_PROCID`) and exit status (:pmix:attr:`PMIX_EXIT_CODE`) of
  the first failed process, if applicable; and a
  :pmix:attr:`PMIX_EVENT_TIMESTAMP` indicating the time the termination
  occurred. Note that the requester must register for the event or capture and
  process it within a default event handler.

* :pmix:attr:`PMIX_NOTIFY_PROC_TERMINATION` (bool) |mdash| Requests that the
  launcher generate the ``PMIX_EVENT_PROC_TERMINATED`` event whenever a process
  either normally or abnormally terminates.

* :pmix:attr:`PMIX_NOTIFY_PROC_ABNORMAL_TERMINATION` (bool) |mdash| Requests
  that the launcher generate the ``PMIX_EVENT_PROC_TERMINATED`` event only when
  a process abnormally terminates.

* :pmix:attr:`PMIX_LOG_PROC_TERMINATION` (bool) |mdash| Requests that the
  launcher log the ``PMIX_EVENT_PROC_TERMINATED`` event whenever a process
  either normally or abnormally terminates.

* :pmix:attr:`PMIX_LOG_PROC_ABNORMAL_TERMINATION` (bool) |mdash| Requests that
  the launcher log the ``PMIX_EVENT_PROC_TERMINATED`` event only when a process
  abnormally terminates.

* :pmix:attr:`PMIX_LOG_JOB_EVENTS` (bool) |mdash| Requests that the launcher
  log the ``PMIX_EVENT_JOB_START``, ``PMIX_LAUNCH_COMPLETE``, and
  ``PMIX_EVENT_JOB_END`` events using :ref:`PMIx_Log(3) <man3-PMIx_Log>`,
  subject to the logging attributes of Section
  :ref:`std-api-struct-attributes-log`.

* :pmix:attr:`PMIX_LOG_COMPLETION` (bool) |mdash| Requests that the launcher
  log the ``PMIX_EVENT_JOB_END`` event for normal or abnormal termination of
  the spawned job using :ref:`PMIx_Log(3) <man3-PMIx_Log>`, subject to the
  logging attributes of Section :ref:`std-api-struct-attributes-log`. The event
  shall include the returned status code (:pmix:attr:`PMIX_JOB_TERM_STATUS`)
  for the corresponding job; the identity (:pmix:attr:`PMIX_PROCID`) and exit
  status (:pmix:attr:`PMIX_EXIT_CODE`) of the first failed process, if
  applicable; and a :pmix:attr:`PMIX_EVENT_TIMESTAMP` indicating the time the
  termination occurred.

* :pmix:attr:`PMIX_EVENT_SILENT_TERMINATION` (bool) |mdash| Do not generate a
  ``PMIX_EVENT_JOB_END`` event when this job normally terminates.

* :pmix:attr:`PMIX_ENVARS_HARVESTED` (bool) |mdash| Environmental parameters
  have been harvested by the spawn requestor - the server does not need to
  harvest them.

* :pmix:attr:`PMIX_JOB_TIMEOUT` (int) |mdash| Time in seconds before the
  spawned job should time out and be terminated (0 => infinite), defined as the
  total runtime of the job (equivalent to the walltime limit of typical batch
  schedulers).

* :pmix:attr:`PMIX_SPAWN_TIMEOUT` (int) |mdash| Time in seconds before spawn
  operation should time out (0 => infinite). Logically equivalent to passing
  the :pmix:attr:`PMIX_TIMEOUT` attribute to the :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>` API, it is provided as a separate attribute to distinguish
  it from the :pmix:attr:`PMIX_JOB_TIMEOUT` attribute.

Attributes used to adjust remote environment variables prior to spawning the
specified application processes.

* :pmix:attr:`PMIX_SET_ENVAR` (pmix_envar_t\*) |mdash| Set the envar to the
  given value, overwriting any pre-existing one

* :pmix:attr:`PMIX_UNSET_ENVAR` (char\*) |mdash| Unset the environment variable
  specified in the string.

* :pmix:attr:`PMIX_ADD_ENVAR` (pmix_envar_t\*) |mdash| Add the environment
  variable, but do not overwrite any pre-existing one

* :pmix:attr:`PMIX_PREPEND_ENVAR` (pmix_envar_t\*) |mdash| Prepend the given
  value to the specified environmental value using the given separator
  character, creating the variable if it does not already exist

* :pmix:attr:`PMIX_APPEND_ENVAR` (pmix_envar_t\*) |mdash| Append the given
  value to the specified environmental value using the given separator
  character, creating the variable if it does not already exist

* :pmix:attr:`PMIX_FIRST_ENVAR` (pmix_envar_t\*) |mdash| Ensure the given value
  appears first in the specified envar using the separator character, creating
  the envar if it does not already exist

Application Structure
^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_app_t(5) <man5-pmix_app_t>`.


.. _std-chap-api-proc-mgmt-abort:

Abort
-----

PMIx provides a dedicated API by which an application can request that
specified processes be aborted by the system.

``PMIx_Abort``
^^^^^^^^^^^^^^

See :ref:`PMIx_Abort(3) <man3-PMIx_Abort>`.


.. _std-chap-api-proc-mgmt-connect:

Connecting and Disconnecting Processes
--------------------------------------

This section defines functions to connect and disconnect processes in two or
more separate PMIx namespaces. The PMIx definition of *connected* solely
implies that the host environment should treat the failure of any process in
the assemblage as a reportable event, taking action on the assemblage as if it
were a single application. The call requests that PMIx, together with the RM,
should treat connected processes as a single assemblage for the purposes of
event notification and responses to abnormal process termination. For example,
if the environment defaults (in the absence of any application directives) to
terminating an application upon failure of any process in that application,
then the environment should terminate all processes in the connected assemblage
upon failure of any member.

The host environment may choose to assign a new namespace to the connected
assemblage and/or assign new ranks for its members for its own internal
tracking purposes. For implementations which use this approach, it is up to the
implementation whether such namespaces are exposed to users or clients (e.g.,
in response to an appropriate call to :ref:`PMIx_Query_info_nb(3)
<man3-PMIx_Query_info>`). The host environment is required to generate a
``PMIX_ERR_PROC_TERM_WO_SYNC`` event should any process in the assemblage
terminate or call :ref:`PMIx_Finalize(3) <man3-PMIx_Finalize>` without first
*disconnecting* from the assemblage. If the job including the process is
terminated as a result of that action, then the host environment is required to
also generate the ``PMIX_ERR_JOB_TERM_WO_SYNC`` for all jobs that were
terminated as a result.

.. admonition:: Advice to users

   Attempting to *connect* processes solely within the same namespace is
   essentially a *no-op* operation. While not explicitly prohibited, users are
   advised that a PMIx implementation or host environment may return an error
   in such cases.

.. admonition:: Advice to host environments

   The *connect* operation does not require the exchange of job-level
   information nor the inclusion of information posted by participating
   processes via :ref:`PMIx_Put(3) <man3-PMIx_Put>`. Indeed, the callback
   function utilized in :ref:`pmix_server_connect_fn_t
   <man5-pmix_server_module_t>` cannot pass information back into the PMIx
   server library. However, host environments are advised that collecting such
   information at the participating daemons represents an optimization
   opportunity as participating processes are likely to request such
   information after the connect operation completes.

``PMIx_Connect``
^^^^^^^^^^^^^^^^

See :ref:`PMIx_Connect(3) <man3-PMIx_Connect>`.

``PMIx_Connect_nb``
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Connect_nb(3) <man3-PMIx_Connect>`.

``PMIx_Disconnect``
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Disconnect(3) <man3-PMIx_Disconnect>`.

``PMIx_Disconnect_nb``
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Disconnect_nb(3) <man3-PMIx_Disconnect>`.


.. _std-chap-api-proc-mgmt-locality:

Process Locality
----------------

The relative locality of processes is often used to optimize their interactions
with the hardware and other processes. PMIx provides a means by which the host
environment can communicate the locality of a given process using the
:ref:`PMIx_server_generate_locality_string(3)
<man3-PMIx_server_generate_locality_string>` to generate an abstracted
representation of that value. This provides a human-readable format and allows
the client to parse the locality string with a method of its choice that may
differ from the one used by the server that generated it.

There are times, however, when relative locality and other PMIx-provided
information does not include some element required by the application. In these
instances, the application may need access to the full description of the local
hardware topology. PMIx is not required to generate a description but offers an
abstraction method by which users can obtain a pointer to the description. This
transparently enables support for different methods of sharing the topology
between the host environment (which may well have already generated it prior to
the local start of application processes) and the clients - e.g., through
passing of a shared memory region.

``PMIx_Load_topology``
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Load_topology(3) <man3-PMIx_Load_topology>`.

``PMIx_Get_relative_locality``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Get_relative_locality(3) <man3-PMIx_Get_relative_locality>`.

``PMIx_Parse_cpuset_string``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Parse_cpuset_string(3) <man3-PMIx_Parse_cpuset_string>`.

``PMIx_Get_cpuset``
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Get_cpuset(3) <man3-PMIx_Get_cpuset>`.

``PMIx_Compute_distances``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Compute_distances(3) <man3-PMIx_Compute_distances>`.

``PMIx_Compute_distances_nb``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Compute_distances_nb(3) <man3-PMIx_Compute_distances>`.

Device type
^^^^^^^^^^^

See :ref:`pmix_device_type_t(5) <man5-pmix_device_type_t>`.

Device Distance Structure
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_device_distance_t(5) <man5-pmix_device_distance_t>`.

Device distance support macros
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See ``PMIX_DEVICE_DIST_STATIC_INIT``.

Device distance support functions
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Device_distance_construct(3) <man3-PMIx_Device_distance_construct>`, :ref:`PMIx_Device_distance_destruct(3) <man3-PMIx_Device_distance_destruct>`, :ref:`PMIx_Device_distance_create(3) <man3-PMIx_Device_distance_create>`, :ref:`PMIx_Device_distance_free(3) <man3-PMIx_Device_distance_free>`.


.. _std-api-netenddist-attrs:

Device distance attributes
^^^^^^^^^^^^^^^^^^^^^^^^^^

The following attributes can be used to retrieve device distances from the PMIx
data store. Note that distances stored by the host environment are based on the
process location at the time of start of execution and may not reflect changes
to location imposed by the process itself.

* :pmix:attr:`PMIX_DEVICE_DISTANCES` (pmix_data_array_t) |mdash| Return an
  array of :ref:`pmix_device_distance_t(5) <man5-pmix_device_distance_t>`
  containing the minimum and maximum distances of the given process location to
  all devices of the specified type on the local node.

* :pmix:attr:`PMIX_DEVICE_TYPE` (pmix_device_type_t) |mdash| Bitmask specifying
  the type(s) of device(s) whose information is being requested. Only used as a
  directive/qualifier.

* :pmix:attr:`PMIX_DEVICE_ID` (string) |mdash| System-wide UUID or node-local
  OS name of a particular device.
