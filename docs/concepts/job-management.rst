.. _std-chap-api-job-mgmt:

Job Management and Reporting
============================

The job management APIs provide an application with the ability to orchestrate
its operation in partnership with the SMS. Members of this category include the
:ref:`PMIx_Allocation_request(3) <man3-PMIx_Allocation_request>`,
:ref:`PMIx_Job_control(3) <man3-PMIx_Job_control>`, and
:ref:`PMIx_Process_monitor(3) <man3-PMIx_Process_monitor>` APIs.


.. _std-chap-api-job-mgmt-alloc:

Allocation Requests
-------------------

This section defines functionality to request new allocations from the RM, and
request modifications to existing allocations. These are primarily used in the
following scenarios:

* *Evolving* applications that dynamically request and return resources as they
  execute.

* *Malleable* environments where the scheduler redirects resources away from
  executing applications for higher priority jobs or load balancing.

* *Resilient* applications that need to request replacement resources in the
  face of failures.

* *Rigid* jobs where the user has requested a static allocation of resources
  for a fixed period of time, but realizes that they underestimated their
  required time while executing.

PMIx attempts to address this range of use-cases with a flexible API.

``PMIx_Allocation_request``
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Allocation_request(3) <man3-PMIx_Allocation_request>`.

``PMIx_Allocation_request_nb``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Allocation_request_nb(3) <man3-PMIx_Allocation_request>`.


.. _std-api-struct-attributes-joballoc:

Job Allocation attributes
^^^^^^^^^^^^^^^^^^^^^^^^^

Attributes used to describe the job allocation - these are values passed to
and/or returned by the :ref:`PMIx_Allocation_request_nb(3)
<man3-PMIx_Allocation_request>` and :ref:`PMIx_Allocation_request(3)
<man3-PMIx_Allocation_request>` APIs and are not accessed using the
:ref:`PMIx_Get(3) <man3-PMIx_Get>` API.

* :pmix:attr:`PMIX_ALLOC_REQ_ID` (char\*) |mdash| User-provided string
  identifier for this allocation request which can later be used to query
  status of the request.

* :pmix:attr:`PMIX_ALLOC_ID` (char\*) |mdash| A string identifier (provided by
  the host environment) for the resulting allocation which can later be used to
  reference the allocated resources in, for example, a call to
  :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`.

* :pmix:attr:`PMIX_ALLOC_QUEUE` (char\*) |mdash| Name of the WLM queue to which
  the allocation request is to be directed, or the queue being referenced in a
  query.

* :pmix:attr:`PMIX_ALLOC_NUM_NODES` (uint64_t) |mdash| The number of nodes
  being requested in an allocation request.

* :pmix:attr:`PMIX_ALLOC_NODE_LIST` (char\*) |mdash| Regular expression of the
  specific nodes being requested in an allocation request.

* :pmix:attr:`PMIX_ALLOC_NUM_CPUS` (uint64_t) |mdash| Number of PUs being
  requested in an allocation request.

* :pmix:attr:`PMIX_ALLOC_NUM_CPU_LIST` (char\*) |mdash| Regular expression of
  the number of PUs for each node being requested in an allocation request.

* :pmix:attr:`PMIX_ALLOC_CPU_LIST` (char\*) |mdash| Regular expression of the
  specific PUs being requested in an allocation request.

* :pmix:attr:`PMIX_ALLOC_MEM_SIZE` (float) |mdash| Number of Megabytes[base2]
  of memory (per process) being requested in an allocation request.

* :pmix:attr:`PMIX_ALLOC_FABRIC` (array) |mdash| Array of :ref:`pmix_info_t(5)
  <man5-pmix_info_t>` describing requested fabric resources. This must include
  at least: :pmix:attr:`PMIX_ALLOC_FABRIC_ID`,
  :pmix:attr:`PMIX_ALLOC_FABRIC_TYPE`, and
  :pmix:attr:`PMIX_ALLOC_FABRIC_ENDPTS`, plus whatever other descriptors are
  desired.

* :pmix:attr:`PMIX_ALLOC_FABRIC_ID` (char\*) |mdash| The key to be used when
  accessing this requested fabric allocation. The fabric allocation will be
  returned/stored as a :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` whose first element is composed of
  this key and the allocated resource description. The type of the included
  value depends upon the fabric support. For example, a TCP allocation might
  consist of a comma-delimited string of socket ranges such as ``"32000-32100,
  33005,38123-38146"``. Additional array entries will consist of any provided
  resource request directives, along with their assigned values. Examples
  include: :pmix:attr:`PMIX_ALLOC_FABRIC_TYPE` - the type of resources
  provided; :pmix:attr:`PMIX_ALLOC_FABRIC_PLANE` - if applicable, what plane
  the resources were assigned from; :pmix:attr:`PMIX_ALLOC_FABRIC_QOS` - the
  assigned QoS; :pmix:attr:`PMIX_ALLOC_BANDWIDTH` - the allocated bandwidth;
  :pmix:attr:`PMIX_ALLOC_FABRIC_SEC_KEY` - a security key for the requested
  fabric allocation. NOTE: the array contents may differ from those requested,
  especially if ``PMIX_INFO_REQD`` was not set in the request.

* :pmix:attr:`PMIX_ALLOC_BANDWIDTH` (float) |mdash| Fabric bandwidth (in
  Megabits[base2]/sec) for the job being requested in an allocation request.

* :pmix:attr:`PMIX_ALLOC_FABRIC_QOS` (char\*) |mdash| Fabric quality of service
  level for the job being requested in an allocation request.

* :pmix:attr:`PMIX_ALLOC_TIME` (uint32_t) |mdash| Total session time (in
  seconds) being requested in an allocation request.

* :pmix:attr:`PMIX_ALLOC_FABRIC_TYPE` (char\*) |mdash| Type of desired
  transport (e.g., *"tcp"*, *"udp"*) being requested in an allocation request.

* :pmix:attr:`PMIX_ALLOC_FABRIC_PLANE` (char\*) |mdash| ID string for the
  :term:`fabric plane` to be used for the requested allocation.

* :pmix:attr:`PMIX_ALLOC_FABRIC_ENDPTS` (size_t) |mdash| Number of endpoints to
  allocate per :term:`process` in the job.

* :pmix:attr:`PMIX_ALLOC_FABRIC_ENDPTS_NODE` (size_t) |mdash| Number of
  endpoints to allocate per :term:`node` for the job.

* :pmix:attr:`PMIX_ALLOC_FABRIC_SEC_KEY` (pmix_byte_object_t) |mdash| Request
  that the allocation include a fabric security key for the spawned job.

Job Allocation Directives
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_alloc_directive_t(5) <man5-pmix_alloc_directive_t>`.


.. _std-chap-api-job-mgmt-jctrl:

Job Control
-----------

This section defines APIs that enable the application and host environment to
coordinate the response to failures and other events. This can include
requesting termination of the entire job or a subset of processes within a job,
but can also be used in combination with other PMIx capabilities (e.g.,
allocation support and event notification) for more nuanced responses. For
example, an application notified of an incipient over-temperature condition on
a node could use the :ref:`PMIx_Allocation_request_nb(3)
<man3-PMIx_Allocation_request>` interface to request replacement nodes while
simultaneously using the :ref:`PMIx_Job_control_nb(3) <man3-PMIx_Job_control>`
interface to direct that a checkpoint event be delivered to all processes in
the application. If replacement resources are not available, the application
might use the :ref:`PMIx_Job_control_nb(3) <man3-PMIx_Job_control>` interface
to request that the job continue at a lower power setting, perhaps sufficient
to avoid the over-temperature failure.

The job control APIs can also be used by an application to register itself as
available for preemption when operating in an environment such as a cloud or
where incentives, financial or otherwise, are provided to jobs willing to be
preempted. Registration can include attributes indicating how many resources
are being offered for preemption (e.g., all or only some portion), whether the
application will require time to prepare for preemption, etc. Jobs that request
a warning will receive an event notifying them of an impending preemption
(possibly including information as to the resources that will be taken away,
how much time the application will be given prior to being preempted, whether
the preemption will be a suspension or full termination, etc.) so they have an
opportunity to save their work. Once the application is ready, it calls the
provided event completion callback function to indicate that the SMS is free to
suspend or terminate it, and can include directives regarding any desired
restart.

``PMIx_Job_control``
^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Job_control(3) <man3-PMIx_Job_control>`.

``PMIx_Job_control_nb``
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Job_control_nb(3) <man3-PMIx_Job_control>`.


.. _std-api-struct-constants-jobcontrol:

Job control constants
^^^^^^^^^^^^^^^^^^^^^

The following constants are specifically defined for return by the job control
APIs:

* ``PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES`` (-51) |mdash| Conflicting
  directives given for job/process cleanup.


.. _std-api-struct-events-jobcontrol:

Job control events
^^^^^^^^^^^^^^^^^^

The following job control events may be available for registration, depending
upon implementation and host environment support:

* ``PMIX_JCTRL_CHECKPOINT`` (-106) |mdash| Monitored by PMIx client to trigger
  a checkpoint operation.

* ``PMIX_JCTRL_CHECKPOINT_COMPLETE`` (-107) |mdash| Sent by a PMIx client and
  monitored by a PMIx server to notify that requested checkpoint operation has
  completed.

* ``PMIX_JCTRL_PREEMPT_ALERT`` (-108) |mdash| Monitored by a PMIx client to
  detect that an RM intends to preempt the job.

* ``PMIX_ERR_PROC_RESTART`` (-4) |mdash| Error in process restart.

* ``PMIX_ERR_PROC_CHECKPOINT`` (-5) |mdash| Error in process checkpoint.

* ``PMIX_ERR_PROC_MIGRATE`` (-6) |mdash| Error in process migration.


.. _std-api-struct-attributes-jobcontrol:

Job control attributes
^^^^^^^^^^^^^^^^^^^^^^

Attributes used to request control operations on an executing application -
these are values passed to the job control APIs and are not accessed using the
:ref:`PMIx_Get(3) <man3-PMIx_Get>` API.

* :pmix:attr:`PMIX_JOB_CTRL_ID` (char\*) |mdash| Provide a string identifier
  for this request. The user can provide an identifier for the requested
  operation, thus allowing them to later request status of the operation or to
  terminate it. The host, therefore, shall track it with the request for future
  reference.

* :pmix:attr:`PMIX_JOB_CTRL_PAUSE` (bool) |mdash| Pause the specified
  processes.

* :pmix:attr:`PMIX_JOB_CTRL_RESUME` (bool) |mdash| Resume ("un-pause") the
  specified processes.

* :pmix:attr:`PMIX_JOB_CTRL_CANCEL` (char\*) |mdash| Cancel the specified
  request - the provided request ID must match the
  :pmix:attr:`PMIX_JOB_CTRL_ID` provided to a previous call to
  :ref:`PMIx_Job_control(3) <man3-PMIx_Job_control>`. An ID of ``NULL`` implies
  cancel all requests from this requestor.

* :pmix:attr:`PMIX_JOB_CTRL_KILL` (bool) |mdash| Forcibly terminate the
  specified processes and cleanup.

* :pmix:attr:`PMIX_JOB_CTRL_RESTART` (char\*) |mdash| Restart the specified
  processes using the given checkpoint ID.

* :pmix:attr:`PMIX_JOB_CTRL_CHECKPOINT` (char\*) |mdash| Checkpoint the
  specified processes and assign the given ID to it.

* :pmix:attr:`PMIX_JOB_CTRL_CHECKPOINT_EVENT` (bool) |mdash| Use event
  notification to trigger a process checkpoint.

* :pmix:attr:`PMIX_JOB_CTRL_CHECKPOINT_SIGNAL` (int) |mdash| Use the given
  signal to trigger a process checkpoint.

* :pmix:attr:`PMIX_JOB_CTRL_CHECKPOINT_TIMEOUT` (int) |mdash| Time in seconds
  to wait for a checkpoint to complete.

* :pmix:attr:`PMIX_JOB_CTRL_CHECKPOINT_METHOD` (pmix_data_array_t) |mdash|
  Array of :ref:`pmix_info_t(5) <man5-pmix_info_t>` declaring each method and
  value supported by this application.

* :pmix:attr:`PMIX_JOB_CTRL_SIGNAL` (int) |mdash| Send given signal to
  specified processes.

* :pmix:attr:`PMIX_JOB_CTRL_PROVISION` (char\*) |mdash| Regular expression
  identifying nodes that are to be provisioned.

* :pmix:attr:`PMIX_JOB_CTRL_PROVISION_IMAGE` (char\*) |mdash| Name of the image
  that is to be provisioned.

* :pmix:attr:`PMIX_JOB_CTRL_PREEMPTIBLE` (bool) |mdash| Indicate that the job
  can be pre-empted.

* :pmix:attr:`PMIX_JOB_CTRL_TERMINATE` (bool) |mdash| Politely terminate the
  specified processes.

* :pmix:attr:`PMIX_REGISTER_CLEANUP` (char\*) |mdash| Comma-delimited list of
  files to be removed upon process termination.

* :pmix:attr:`PMIX_REGISTER_CLEANUP_DIR` (char\*) |mdash| Comma-delimited list
  of directories to be removed upon process termination.

* :pmix:attr:`PMIX_CLEANUP_RECURSIVE` (bool) |mdash| Recursively cleanup all
  subdirectories under the specified one(s).

* :pmix:attr:`PMIX_CLEANUP_EMPTY` (bool) |mdash| Only remove empty
  subdirectories.

* :pmix:attr:`PMIX_CLEANUP_IGNORE` (char\*) |mdash| Comma-delimited list of
  filenames that are not to be removed.

* :pmix:attr:`PMIX_CLEANUP_LEAVE_TOPDIR` (bool) |mdash| When recursively
  cleaning subdirectories, do not remove the top-level directory (the one given
  in the cleanup request).


.. _std-chap-api-job-mgmt-monitor:

Process and Job Monitoring
--------------------------

In addition to external faults, a common problem encountered in HPC
applications is a failure to make progress due to some internal conflict in the
computation. These situations can result in a significant waste of resources as
the SMS is unaware of the problem, and thus cannot terminate the job. Various
watchdog methods have been developed for detecting this situation, including
requiring a periodic "heartbeat" from the application and monitoring a
specified file for changes in size and/or modification time.

The following APIs allow applications to request monitoring, directing what is
to be monitored, the frequency of the associated check, whether or not the
application is to be notified (via the event notification subsystem) of stall
detection, and other characteristics of the operation. In addition, statistics
on the resource usage at the individual process level and/or overall node level
(including usage information on disks and/or network interfaces) can be
measured and periodically reported back to the requestor.

``PMIx_Process_monitor``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Process_monitor(3) <man3-PMIx_Process_monitor>`.

``PMIx_Process_monitor_nb``
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Process_monitor_nb(3) <man3-PMIx_Process_monitor>`.

``PMIx_Heartbeat``
^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Heartbeat(3) <man3-PMIx_Heartbeat>`.


.. _std-api-struct-events-monitor:

Monitoring events
^^^^^^^^^^^^^^^^^

The following monitoring events may be available for registration, depending
upon implementation and host environment support:

* ``PMIX_MONITOR_HEARTBEAT_ALERT`` (-109) |mdash| Heartbeat failed to arrive
  within specified window. The process that triggered this alert will be
  identified in the event.

* ``PMIX_MONITOR_FILE_ALERT`` (-110) |mdash| File failed its monitoring
  detection criteria. The file that triggered this alert will be identified in
  the event.

* ``PMIX_MONITOR_RESUSAGE_UPDATE`` (-112) |mdash| Resource usage update - the
  report will be included in the event information.

Monitoring Datatypes
^^^^^^^^^^^^^^^^^^^^

The following datatype definitions have been created to support monitoring
operations and information.

Node PID Structure
~~~~~~~~~~~~~~~~~~

See :ref:`pmix_node_pid_t(5) <man5-pmix_node_pid_t>`.

Node PID support functions
~~~~~~~~~~~~~~~~~~~~~~~~~~

See ``PMIx_Nodepid_construct``, ``PMIx_Nodepid_destruct``, ``PMIx_Nodepid_create``, ``PMIx_Nodepid_free``.


.. _std-api-struct-attributes-monitor:

Monitoring attributes
^^^^^^^^^^^^^^^^^^^^^

Attributes used to control monitoring of an executing application- these are
values passed to the :ref:`PMIx_Process_monitor_nb(3)
<man3-PMIx_Process_monitor>` API and are not accessed using the
:ref:`PMIx_Get(3) <man3-PMIx_Get>` API.

* :pmix:attr:`PMIX_MONITOR_ID` (char\*) |mdash| Provide a string identifier for
  this request.

* :pmix:attr:`PMIX_MONITOR_CANCEL` (char\*) |mdash| Identifier to be canceled
  (``NULL`` means cancel all monitoring for this process).

* :pmix:attr:`PMIX_MONITOR_APP_CONTROL` (bool) |mdash| The application desires
  to control the response to a monitoring event - i.e., the application is
  requesting that the host environment not take immediate action in response to
  the event (e.g., terminating the job).

* :pmix:attr:`PMIX_MONITOR_HEARTBEAT` (void) |mdash| Register to have the PMIx
  server monitor the requestor for heartbeats.

* :pmix:attr:`PMIX_SEND_HEARTBEAT` (void) |mdash| Send heartbeat to local PMIx
  server.

* :pmix:attr:`PMIX_MONITOR_HEARTBEAT_TIME` (uint32_t) |mdash| Time in seconds
  before declaring heartbeat missed.

* :pmix:attr:`PMIX_MONITOR_HEARTBEAT_DROPS` (uint32_t) |mdash| Number of
  heartbeats that can be missed before generating the event.

* ``PMIX_MONITOR_FILE_CHANGES`` (pmix_data_array_t\*) |mdash| Monitor the file
  characteristics specified in the provided :ref:`pmix_data_array_t(5)
  <man5-pmix_data_array_t>` of :ref:`pmix_info_t(5) <man5-pmix_info_t>`. If the
  provided array is ``NULL``, then all optional file characteristics shall be
  monitored. Target filenames \*\*must\*\* be provided in the associated
  ``directives`` array. If no target nodes are specified, then the target files
  will be monitored on all nodes in the session where they are present. Note
  that the values in the provided structures will be ignored (i.e., only the
  attribute keys are relevant) except where noted. Optional attributes include:

  * :pmix:attr:`PMIX_MONITOR_FILE_SIZE`

  * :pmix:attr:`PMIX_MONITOR_FILE_ACCESS`

  * :pmix:attr:`PMIX_MONITOR_FILE_MODIFY`

* ``PMIX_MONITOR_TARGET_FILES`` (pmix_data_array_t\*) |mdash| Array of string
  filenames to be monitored for signs of life.

* :pmix:attr:`PMIX_MONITOR_FILE_SIZE` (bool) |mdash| Monitor that file is
  growing in size to determine if the application is running.

* :pmix:attr:`PMIX_MONITOR_FILE_ACCESS` (bool) |mdash| Monitor that time since
  last access has changed to determine if the application is running.

* :pmix:attr:`PMIX_MONITOR_FILE_MODIFY` (bool) |mdash| Monitor that time since
  last modified has changed to determine if the application is running.

* :pmix:attr:`PMIX_MONITOR_FILE_CHECK_TIME` (uint32_t) |mdash| Time in seconds
  between checking the file.

* :pmix:attr:`PMIX_MONITOR_FILE_DROPS` (uint32_t) |mdash| Number of file checks
  that can be missed before generating the event.

* :pmix:attr:`PMIX_MONITOR_TARGET_PROCS` (pmix_data_array_t\*) |mdash| Arrray
  of process IDs specifying the processes to be monitored. Can include a
  ``PMIX_RANK_WILDCARD`` to indicate that all processes from a given namespace
  are to be included. If omitted, then all processes in the session will be
  monitored. May be included multiple times to fully specify all processes to
  be included.

* :pmix:attr:`PMIX_MONITOR_TARGET_PIDS` (pmix_data_array_t\*) |mdash| Array of
  :ref:`pmix_node_pid_t(5) <man5-pmix_node_pid_t>` structures to be monitored.
  Can include a structure containing a hostname with a pid value of ``-1`` to
  indicate all processes on that node are to be included. May be included
  multiple times to fully specify all processes to be included.

* :pmix:attr:`PMIX_MONITOR_TARGET_NODES` (pmix_data_array_t\*) |mdash| Array of
  string host names to be monitored

* :pmix:attr:`PMIX_MONITOR_TARGET_NODEIDS` (pmix_data_array_t\*) |mdash| Array
  of node IDs (``uint32_t``) to be monitored

* :pmix:attr:`PMIX_MONITOR_TARGET_DISKS` (pmix_data_array_t\*) |mdash| Array of
  strings representing :pmix:attr:`PMIX_DISK_ID`\ s to be monitored

* :pmix:attr:`PMIX_MONITOR_TARGET_NETS` (pmix_data_array_t\*) |mdash| Array of
  strings representing :pmix:attr:`PMIX_NETWORK_ID`\ s to be monitored

* :pmix:attr:`PMIX_MONITOR_RESOURCE_RATE` (uint32_t) |mdash| Monitor resource
  usage every N seconds, where N is the value provided by the attribute.

* :pmix:attr:`PMIX_MONITOR_LOCAL_ONLY` (bool) |mdash| Restrict data collection
  to the local host, regardless of any provided targets

* :pmix:attr:`PMIX_MONITOR_PROC_RESOURCE_USAGE` (pmix_data_array_t\*) |mdash|
  Monitor the resources specified in the provided :ref:`pmix_data_array_t(5)
  <man5-pmix_data_array_t>` of :ref:`pmix_info_t(5) <man5-pmix_info_t>`. If the
  provided array is ``NULL``, then all resources shall be monitored. If no
  targets are provided in the associated ``directives`` array, then all
  processes in the session will be monitored. Note that the values in the
  provided structures will be ignored (i.e., only the attribute keys are
  relevant) except where noted, and that the :pmix:attr:`PMIX_PROC_SAMPLE_TIME`
  will always be included in the returned data (there is no need to include it
  in the request). Optional attributes include:

  * :pmix:attr:`PMIX_HOSTNAME`. Report the hostname where the process is
    located.

  * :pmix:attr:`PMIX_NODEID`. Report the node ID where the process is located.

  * :pmix:attr:`PMIX_PROC_PID`

  * :pmix:attr:`PMIX_PROC_OS_STATE`

  * :pmix:attr:`PMIX_PROC_TIME`

  * :pmix:attr:`PMIX_PROC_PERCENT_CPU`

  * :pmix:attr:`PMIX_PROC_PRIORITY`

  * :pmix:attr:`PMIX_PROC_NUM_THREADS`

  * :pmix:attr:`PMIX_PROC_PSS`

  * :pmix:attr:`PMIX_PROC_VSIZE`

  * :pmix:attr:`PMIX_PROC_RSS`

  * :pmix:attr:`PMIX_PROC_PEAK_VSIZE`

  * :pmix:attr:`PMIX_PROC_CPU`

  * :pmix:attr:`PMIX_PROC_SAMPLE_TIME`.

* :pmix:attr:`PMIX_MONITOR_NODE_RESOURCE_USAGE` (pmix_data_array_t\*) |mdash|
  Monitor the resources specified in the provided :ref:`pmix_data_array_t(5)
  <man5-pmix_data_array_t>` of :ref:`pmix_info_t(5) <man5-pmix_info_t>`. If the
  provided array is ``NULL``, then all resources shall be monitored. If no
  targets are provided in the associated ``directives`` array, then all nodes
  in the session will be monitored. Note that the values in the provided
  structures will be ignored (i.e., only the attribute keys are relevant)
  except where noted, and that the :pmix:attr:`PMIX_NODE_SAMPLE_TIME` will
  always be included in the returned data (there is no need to include it in
  the request). Optional attributes include:

  * :pmix:attr:`PMIX_NODE_LOAD_AVG`

  * :pmix:attr:`PMIX_NODE_LOAD_AVG5`

  * :pmix:attr:`PMIX_NODE_LOAD_AVG15`

  * :pmix:attr:`PMIX_NODE_MEM_TOTAL`

  * :pmix:attr:`PMIX_NODE_MEM_FREE`

  * :pmix:attr:`PMIX_NODE_MEM_BUFFERS`

  * :pmix:attr:`PMIX_NODE_MEM_CACHED`

  * :pmix:attr:`PMIX_NODE_MEM_SWAP_CACHED`

  * ``PMIX_NODE_MEM_SWAP_TOTAL``

  * :pmix:attr:`PMIX_NODE_MEM_SWAP_FREE`

  * :pmix:attr:`PMIX_NODE_MEM_MAPPED`

  * :pmix:attr:`PMIX_NODE_SAMPLE_TIME`.

* :pmix:attr:`PMIX_MONITOR_DISK_RESOURCE_USAGE` (pmix_data_array_t\*) |mdash|
  Monitor the resources specified in the provided :ref:`pmix_data_array_t(5)
  <man5-pmix_data_array_t>` of :ref:`pmix_info_t(5) <man5-pmix_info_t>`. If the
  provided array is ``NULL``, then all disk resources shall be monitored. If no
  :pmix:attr:`PMIX_DISK_ID` targets are provided in the associated
  ``directives`` array, then all disks on the local node (or on the specified
  target nodes, if given) will be monitored. Note that the values in the
  provided structures will be ignored (i.e., only the attribute keys are
  relevant) except where noted, and that the :pmix:attr:`PMIX_DISK_SAMPLE_TIME`
  will always be included in the returned data (there is no need to include it
  in the request). Optional attributes include:

  * :pmix:attr:`PMIX_DISK_READ_COMPLETED`

  * :pmix:attr:`PMIX_DISK_READ_MERGED`

  * :pmix:attr:`PMIX_DISK_READ_SECTORS`

  * :pmix:attr:`PMIX_DISK_READ_MILLISEC`

  * :pmix:attr:`PMIX_DISK_WRITE_COMPLETED`

  * :pmix:attr:`PMIX_DISK_WRITE_MERGED`

  * :pmix:attr:`PMIX_DISK_WRITE_SECTORS`

  * :pmix:attr:`PMIX_DISK_WRITE_MILLISEC`

  * :pmix:attr:`PMIX_DISK_IO_IN_PROGRESS`

  * :pmix:attr:`PMIX_DISK_IO_MILLISEC`

  * :pmix:attr:`PMIX_DISK_IO_WEIGHTED`

  * :pmix:attr:`PMIX_DISK_SAMPLE_TIME`

* ``PMIX_MONITOR_NETWORK_RESOURCE_USAGE`` (pmix_data_array_t\*) |mdash| Monitor
  the resources specified in the provided :ref:`pmix_data_array_t(5)
  <man5-pmix_data_array_t>` of :ref:`pmix_info_t(5) <man5-pmix_info_t>`. If the
  provided array is ``NULL``, then all network resources shall be monitored. If
  no :pmix:attr:`PMIX_NETWORK_ID` targets are provided in the associated
  ``directives`` array, then all network interfaces on the local node (or on
  the specified target nodes, if given) will be monitored. Note that the values
  in the provided structures will be ignored (i.e., only the attribute keys are
  relevant) except where noted, and that the :pmix:attr:`PMIX_NET_SAMPLE_TIME`
  will always be included in the returned data (there is no need to include it
  in the request). Optional attributes include:

  * :pmix:attr:`PMIX_NET_RECVD_BYTES`

  * :pmix:attr:`PMIX_NET_RECVD_PCKTS`

  * :pmix:attr:`PMIX_NET_RECVD_ERRS`

  * :pmix:attr:`PMIX_NET_SENT_BYTES`

  * :pmix:attr:`PMIX_NET_SENT_PCKTS`

  * :pmix:attr:`PMIX_NET_SENT_ERRS`

  * :pmix:attr:`PMIX_NET_SAMPLE_TIME`.


.. _std-api-struct-attributes-resusage:

Resource usage attributes
^^^^^^^^^^^^^^^^^^^^^^^^^

Operating systems typically maintain a running measure of resource utilization
by active processes, attached disks, and local network interfaces. Though the
precise values being tracked can vary by OS flavor and local configuration, the
following attributes are defined to provide a means for requesting and
returning the available metrics.

Process resource usage
~~~~~~~~~~~~~~~~~~~~~~

* :pmix:attr:`PMIX_PROC_RESOURCE_USAGE` (pmix_data_array_t\*) |mdash| An array
  of :ref:`pmix_info_t(5) <man5-pmix_info_t>` describing the resource usage of
  the specified process, with the first element containing the ID of the
  process (marked by either the :pmix:attr:`PMIX_PROCID` or
  :pmix:attr:`PMIX_PROC_PID` key) whose usage is reported in the array. The
  list of included information may vary across implementations and OSs,
  depending upon availability and access restrictions, and the provided list of
  requested values. Except for the process ID as the first element, ordering of
  information in the array is arbitrary.

Optional information that may be included (see `PROCSTATS
<https://www.kernel.org/doc/html/latest/filesystems/proc.html>`__ for a
detailed description of the following fields):

* :pmix:attr:`PMIX_PROCID`

* :pmix:attr:`PMIX_PROC_PID`

* :pmix:attr:`PMIX_HOSTNAME`

* :pmix:attr:`PMIX_NODEID`

* :pmix:attr:`PMIX_CMD_LINE`. Typically limited solely to the argv[0] for the
  process

* :pmix:attr:`PMIX_PROC_OS_STATE` (char\*) |mdash| The state of the process as
  reported by the OS - for Linux, this is expressed as a single character.

* :pmix:attr:`PMIX_PROC_TIME` (struct timeval) |mdash| Cumulative CPU time

* :pmix:attr:`PMIX_PROC_PERCENT_CPU` (float) |mdash| Percent cpu utilization by
  the process. Often, it is the CPU time used divided by the time the process
  has been running (cputime/realtime ratio), expressed as a percentage.

* :pmix:attr:`PMIX_PROC_PRIORITY` (int32_t) |mdash| Priority of the process.
  Higher number means higher priority.

* :pmix:attr:`PMIX_PROC_NUM_THREADS` (uint16_t) |mdash| Number of threads
  operating in the process

* :pmix:attr:`PMIX_PROC_PSS` (float) |mdash| Proportional share size, the
  non-swapped physical memory, with shared memory proportionally accounted to
  all tasks mapping it (MBytes)

* :pmix:attr:`PMIX_PROC_VSIZE` (float) |mdash| Virtual memory size of the
  process (MBytes)

* :pmix:attr:`PMIX_PROC_RSS` (float) |mdash| Resident set size, the non-swapped
  physical memory that a task has used (MBytes)

* :pmix:attr:`PMIX_PROC_PEAK_VSIZE` (float) |mdash| Peak virtual memory size of
  the process (MBytes)

* :pmix:attr:`PMIX_PROC_CPU` (uint16_t) |mdash| Processor that process last
  executed on

* :pmix:attr:`PMIX_PROC_SAMPLE_TIME` (time_t) |mdash| Time when sample was
  taken

Disk resource usage
~~~~~~~~~~~~~~~~~~~

* :pmix:attr:`PMIX_DISK_ID` (char\*) |mdash| String identifier of a disk

* :pmix:attr:`PMIX_DISK_RESOURCE_USAGE` (pmix_data_array_t\*) |mdash| An array
  of :ref:`pmix_info_t(5) <man5-pmix_info_t>` describing the resource usage of
  the specified disk, with the first element containing the string name of the
  disk (marked by the :pmix:attr:`PMIX_DISK_ID` key) whose usage is reported in
  the array. The list of included information may vary across implementations
  and OSs, depending upon availability and access restrictions, and the
  provided list of requested values. Except for the disk ID as the first
  element, ordering of information in the array is arbitrary.

Optional information that may be included (see `IOSTATS
<https://www.kernel.org/doc/html/latest/admin-guide/iostats.html)>`__ for a
detailed description of the following fields):

* :pmix:attr:`PMIX_DISK_ID`

* :pmix:attr:`PMIX_DISK_READ_COMPLETED` (uint64_t) |mdash| Number of completed
  read operations

* :pmix:attr:`PMIX_DISK_READ_MERGED` (uint64_t) |mdash| Number of merged reads

* :pmix:attr:`PMIX_DISK_READ_SECTORS` (uint64_t) |mdash| Number of sectors read

* :pmix:attr:`PMIX_DISK_READ_MILLISEC` (uint64_t) |mdash| Number of
  milliseconds spent reading the disk

* :pmix:attr:`PMIX_DISK_WRITE_COMPLETED` (uint64_t) |mdash| Number of completed
  write operations

* :pmix:attr:`PMIX_DISK_WRITE_MERGED` (uint64_t) |mdash| Number of merged write
  operations

* :pmix:attr:`PMIX_DISK_WRITE_SECTORS` (uint64_t) |mdash| Number of sectors
  written

* :pmix:attr:`PMIX_DISK_WRITE_MILLISEC` (uint64_t) |mdash| Number of
  milliseconds spent writing to the disk

* :pmix:attr:`PMIX_DISK_IO_IN_PROGRESS` (uint64_t) |mdash| Number of disk IO
  operations in progress

* :pmix:attr:`PMIX_DISK_IO_MILLISEC` (uint64_t) |mdash| Number of milliseconds
  spent in IO operations

* :pmix:attr:`PMIX_DISK_IO_WEIGHTED` (uint64_t) |mdash| Number of IOs in
  progress times the number of milliseconds spent doing IO since last update of
  the field - indicator of backlog that may be accumulating

* :pmix:attr:`PMIX_DISK_SAMPLE_TIME` (time_t) |mdash| Time when sample was
  taken

Network resource usage
~~~~~~~~~~~~~~~~~~~~~~

* :pmix:attr:`PMIX_NETWORK_ID` (char\*) |mdash| String identifier of a network
  interface

* :pmix:attr:`PMIX_NETWORK_RESOURCE_USAGE` (pmix_data_array_t\*) |mdash| An
  array of :ref:`pmix_info_t(5) <man5-pmix_info_t>` describing the resource
  usage of the specified network, with the first element containing the string
  name of the interface (marked by the :pmix:attr:`PMIX_NETWORK_ID` key) whose
  usage is reported in the array. The list of included information may vary
  across implementations and OSs, depending upon availability and access
  restrictions, and the provided list of requested values. Except for the
  network ID as the first element, ordering of information in the array is
  arbitrary.

Optional information that may be included (see `NETSTATS
<https://www.kernel.org/doc/html/latest/networking/statistics.html>`__ for a
detailed description of the following fields):

* :pmix:attr:`PMIX_NETWORK_ID`

* :pmix:attr:`PMIX_NET_RECVD_BYTES` (uint64_t) |mdash| Number of bytes received

* :pmix:attr:`PMIX_NET_RECVD_PCKTS` (uint64_t) |mdash| Number of packets
  received

* :pmix:attr:`PMIX_NET_RECVD_ERRS` (uint64_t) |mdash| Number of receive errors

* :pmix:attr:`PMIX_NET_SENT_BYTES` (uint64_t) |mdash| Number of bytes sent

* :pmix:attr:`PMIX_NET_SENT_PCKTS` (uint64_t) |mdash| Number of packets sent

* :pmix:attr:`PMIX_NET_SENT_ERRS` (uint64_t) |mdash| Number of send errors

* :pmix:attr:`PMIX_NET_SAMPLE_TIME` (time_t) |mdash| Time when sample was taken

Node resource usage
~~~~~~~~~~~~~~~~~~~

* :pmix:attr:`PMIX_NODE_RESOURCE_USAGE` (pmix_data_array_t\*) |mdash| An array
  of :ref:`pmix_info_t(5) <man5-pmix_info_t>` describing the overall resource
  usage on the specified node, with the first element containing the ID of the
  node (marked by the :pmix:attr:`PMIX_HOSTNAME` or :pmix:attr:`PMIX_NODEID`
  key) whose usage is reported in the array. The list of included information
  may vary across implementations and OSs, depending upon availability and
  access restrictions, and the provided list of requested values. Except for
  the node ID as the first element, ordering of information in the array is
  arbitrary.

  Optional information that may be included (see `KERNEL
  <https://www.kernel.org/doc/html/latest/filesystems/proc.html#kernel-data>`__
  and `MEMINFO
  <https://www.kernel.org/doc/html/latest/filesystems/proc.html#meminfo>`__ for
  a detailed description of the following fields):

  * :pmix:attr:`PMIX_HOSTNAME`

  * :pmix:attr:`PMIX_NODEID`

  * :pmix:attr:`PMIX_NODE_LOAD_AVG` (float) |mdash| Load average of last minute

  * :pmix:attr:`PMIX_NODE_LOAD_AVG5` (float) |mdash| Load average of last five
    minutes

  * :pmix:attr:`PMIX_NODE_LOAD_AVG15` (float) |mdash| Load average of last
    fifteen minutes

  * :pmix:attr:`PMIX_NODE_MEM_TOTAL` (float) |mdash| Total usable RAM (i.e.,
    physical RAM minus reserved bits and kernel binary code). In MBytes

  * :pmix:attr:`PMIX_NODE_MEM_FREE` (float) |mdash| Total free RAM. In MBytes

  * :pmix:attr:`PMIX_NODE_MEM_BUFFERS` (float) |mdash| Temporary storage for
    raw disk blocks. In MBytes

  * :pmix:attr:`PMIX_NODE_MEM_CACHED` (float) |mdash| In-memory cache for files
    read from the disk (the pagecache) as well as tmpfs and shmem. In MBytes.
    Doesn't include :pmix:attr:`PMIX_NODE_MEM_SWAP_CACHED`.

  * :pmix:attr:`PMIX_NODE_MEM_SWAP_CACHED` (float) |mdash| Memory that once was
    swapped out, is swapped back in but still also is in the swapfile. In
    MBytes

  * ``PMIX_NODE_MEM_SWAP_TOTAL`` (float) |mdash| Total amount of swap space
    available. In MBytes

  * :pmix:attr:`PMIX_NODE_MEM_SWAP_FREE` (float) |mdash| Memory which has been
    evicted from RAM, and is temporarily on the disk. In MBytes

  * :pmix:attr:`PMIX_NODE_MEM_MAPPED` (float) |mdash| files which have been
    mmapped, such as libraries. Note that some kernel configurations might
    consider all pages part of a larger allocation (e.g., THP) as “mapped”, as
    soon as a single page is mapped. In MBytes

  * :pmix:attr:`PMIX_DISK_RESOURCE_USAGE` One for each disk attached to the
    node, if requested.

  * :pmix:attr:`PMIX_NETWORK_RESOURCE_USAGE` One for each network interface on
    the node, if requested.

  * :pmix:attr:`PMIX_NODE_SAMPLE_TIME` (time_t) |mdash| Time when sample was
    taken


.. _std-chap-api-job-mgmt-logging:

Logging
-------

The logging interface supports posting information by applications and SMS
elements to persistent storage. This function is *not* intended for output of
computational results, but rather for reporting status and saving state
information such as inserting computation progress reports into the
application's SMS job log or error reports to the local syslog.

``PMIx_Log``
^^^^^^^^^^^^

See :ref:`PMIx_Log(3) <man3-PMIx_Log>`.

``PMIx_Log_nb``
^^^^^^^^^^^^^^^

See :ref:`PMIx_Log_nb(3) <man3-PMIx_Log>`.


.. _std-api-struct-attributes-log:

Log attributes
^^^^^^^^^^^^^^

Attributes used to describe :ref:`PMIx_Log(3) <man3-PMIx_Log>` behavior - these
are values passed to the :ref:`PMIx_Log(3) <man3-PMIx_Log>` API and therefore
are not accessed using the :ref:`PMIx_Get(3) <man3-PMIx_Get>` API.

* :pmix:attr:`PMIX_LOG_SOURCE` (pmix_proc_t\*) |mdash| ID of source of the log
  request.

* :pmix:attr:`PMIX_LOG_STDERR` (char\*) |mdash| Log string to ``stderr``.

* :pmix:attr:`PMIX_LOG_STDOUT` (char\*) |mdash| Log string to ``stdout``.

* :pmix:attr:`PMIX_LOG_SYSLOG` (char\*) |mdash| Log data to syslog. Defaults to
  ``ERROR`` priority. Will log to global syslog if available, otherwise to
  local syslog.

* :pmix:attr:`PMIX_LOG_LOCAL_SYSLOG` (char\*) |mdash| Log data to local syslog.
  Defaults to ``ERROR`` priority.

* :pmix:attr:`PMIX_LOG_GLOBAL_SYSLOG` (char\*) |mdash| Forward data to system
  "gateway" and log msg to that syslog Defaults to ``ERROR`` priority.

* :pmix:attr:`PMIX_LOG_SYSLOG_PRI` (int) |mdash| Syslog priority level.

* :pmix:attr:`PMIX_LOG_TIMESTAMP` (time_t) |mdash| Timestamp for log report.

* :pmix:attr:`PMIX_LOG_GENERATE_TIMESTAMP` (bool) |mdash| Generate timestamp
  for log.

* :pmix:attr:`PMIX_LOG_TAG_OUTPUT` (bool) |mdash| Label the output stream with
  the channel name (e.g., "stdout").

* :pmix:attr:`PMIX_LOG_TIMESTAMP_OUTPUT` (bool) |mdash| Print timestamp in
  output string.

* :pmix:attr:`PMIX_LOG_XML_OUTPUT` (bool) |mdash| Print the output stream in
  XML format.

* :pmix:attr:`PMIX_LOG_ONCE` (bool) |mdash| Only log this once with whichever
  channel can first support it, taking the channels in priority order.

* :pmix:attr:`PMIX_LOG_EMAIL` (pmix_data_array_t) |mdash| Log via email based
  on :ref:`pmix_info_t(5) <man5-pmix_info_t>` containing directives. The array
  must contain at least one of the ``PMIX_LOG_BLOB`` or
  :pmix:attr:`PMIX_LOG_MSG` attributes containing the body of the message. In
  addition, it must contain at least the :pmix:attr:`PMIX_LOG_EMAIL_ADDR` and
  :pmix:attr:`PMIX_LOG_EMAIL_SUBJECT` attributes identifying the intended
  recipients and the subject for the message. The array can optionally include
  the server information (:pmix:attr:`PMIX_LOG_EMAIL_SERVER` and
  :pmix:attr:`PMIX_LOG_EMAIL_SRVR_PORT`) if required by the local system, and a
  return email address for the sender (:pmix:attr:`PMIX_LOG_EMAIL_SENDER_ADDR`.
  No specific ordering of these directives is required.

* :pmix:attr:`PMIX_LOG_EMAIL_ADDR` (char\*) |mdash| Comma-delimited list of
  email addresses that are to receive the message.

* :pmix:attr:`PMIX_LOG_EMAIL_SENDER_ADDR` (char\*) |mdash| Return email address
  of sender.

* :pmix:attr:`PMIX_LOG_EMAIL_SUBJECT` (char\*) |mdash| Subject line for email.

* :pmix:attr:`PMIX_LOG_MSG` (char\*) |mdash| Message to be included in a log
  operation.

* ``PMIX_LOG_BLOB`` (pmix_byte_object_t) |mdash| Message blob (e.g., PDF
  attachment) to be included in a log operation.

* :pmix:attr:`PMIX_LOG_EMAIL_SERVER` (char\*) |mdash| Hostname (or IP address)
  of SMTP server.

* :pmix:attr:`PMIX_LOG_EMAIL_SRVR_PORT` (int32_t) |mdash| Port the email server
  is listening to.

* :pmix:attr:`PMIX_LOG_GLOBAL_DATASTORE` (pmix_data_array_t) |mdash| Store the
  log data in a global data store (e.g., database). Directs the host
  environment to store the provided message in a data store available to the
  host. The associated array must contain at least one of the ``PMIX_LOG_BLOB``
  or :pmix:attr:`PMIX_LOG_MSG` attributes containing the data to be stored.

* :pmix:attr:`PMIX_LOG_JOB_RECORD` (char\*) |mdash| Log the provided message to
  the host environment's job record. An error must be returned if the host does
  not support this service.
