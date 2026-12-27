.. _man3-PMIx_Process_monitor:

PMIx_Process_monitor
====================

.. include_body

``PMIx_Process_monitor``, ``PMIx_Process_monitor_nb`` |mdash| Request that
processes, files, or resources be monitored for activity or usage.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix.h>

   pmix_status_t PMIx_Process_monitor(const pmix_info_t *monitor,
                                      pmix_status_t error,
                                      const pmix_info_t directives[], size_t ndirs,
                                      pmix_info_t **results, size_t *nresults);

   pmix_status_t PMIx_Process_monitor_nb(const pmix_info_t *monitor,
                                         pmix_status_t error,
                                         const pmix_info_t directives[], size_t ndirs,
                                         pmix_info_cbfunc_t cbfunc, void *cbdata);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxClient()
  # ... after a successful foo.init() ...
  # the monitor action is given as a list whose first element is the
  # Python ``pmix_info_t`` dictionary naming the monitor
  monitor = [{'key': PMIX_MONITOR_HEARTBEAT,
              'value': True, 'val_type': PMIX_BOOL}]
  # the directives are a list of Python ``pmix_info_t`` dictionaries
  pydirs = [{'key': PMIX_MONITOR_HEARTBEAT_TIME,
             'value': 5, 'val_type': PMIX_UINT32}]
  rc, results = foo.monitor(monitor, PMIX_MONITOR_HEARTBEAT_ALERT, pydirs)

  # the non-blocking form returns as soon as the request has been accepted
  # and reports the result by executing a callback on the PMIx progress
  # thread. The callback is run if and only if the call returned
  # PMIX_SUCCESS, and must not itself make a blocking PMIx call.
  def resultcb(status, results, cbdata):
      # results is a list of Python ``pmix_info_t`` dictionaries
      print("monitor completed:", foo.error_string(status), results)
  rc = foo.monitor_nb(monitor, PMIX_MONITOR_HEARTBEAT_ALERT, pydirs,
                      resultcb, "mycbdata")


INPUT PARAMETERS
----------------

* ``monitor``: Pointer to a single :ref:`pmix_info_t(5) <man5-pmix_info_t>`
  structure whose key specifies the monitoring **action** being requested |mdash|
  for example ``PMIX_MONITOR_HEARTBEAT`` to have the server watch the requestor for
  periodic heartbeats, or ``PMIX_MONITOR_FILE`` to monitor a file for signs of
  life. A ``NULL`` value returns ``PMIX_ERR_BAD_PARAM``.
* ``error``: The ``pmix_status_t`` code the monitor is to use when generating an
  event notification alerting that the monitored condition has been triggered (or
  to carry a periodic resource-usage update). It must be one of:

  * ``PMIX_SUCCESS``, for the monitor's own code (``PMIX_MONITOR_HEARTBEAT_ALERT``
    or ``PMIX_MONITOR_FILE_ALERT``);
  * ``PMIX_MONITOR_HEARTBEAT_ALERT``, ``PMIX_MONITOR_FILE_ALERT`` or
    ``PMIX_MONITOR_RESUSAGE_UPDATE``;
  * a code of the caller's own: a negative value beyond
    ``PMIX_EXTERNAL_ERR_BASE``, or a positive value. A code of its own ensures
    nothing else in the system handles the event.

  Any other code is refused with ``PMIX_ERR_BAD_PARAM``. By default the resulting
  event goes only to the process that asked for the monitor; a ``PMIX_RANGE``
  directive widens it (see `DIRECTIVES`_).
* ``directives``: Pointer to an array of :ref:`pmix_info_t(5) <man5-pmix_info_t>`
  structures characterizing the request |mdash| e.g., the checking frequency or the
  set of target processes, nodes, or files (see `DIRECTIVES`_). A ``NULL`` value is
  supported when no directives are desired.
* ``ndirs``: Number of elements in the ``directives`` array.


OUTPUT PARAMETERS
-----------------

* ``results`` (blocking form): Address where a pointer to an array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` structures containing the results of the
  request is returned. Initialized to ``NULL`` on entry; any returned array must be
  released by the caller with ``PMIX_INFO_FREE``.
* ``nresults`` (blocking form): Address where the number of elements in the
  ``results`` array is returned.

The non-blocking form replaces ``results``/``nresults`` with a callback:

* ``cbfunc``: Callback function of type :ref:`pmix_info_cbfunc_t <man5-pmix_info_cbfunc_t>` invoked with the
  final status and any returned data once the request has been processed.
* ``cbdata``: Opaque pointer that is passed, unmodified, to ``cbfunc``.


DESCRIPTION
-----------

Request that application processes, files, and/or resources be monitored.
``PMIx_Process_monitor`` is the blocking form: it does not return until the
request has been processed, at which point any measured values are returned in the
``results`` array. ``PMIx_Process_monitor_nb`` is the non-blocking form: it returns
immediately, and the provided ``cbfunc`` is invoked with the final status and any
returned data.

This API serves two purposes:

* **Liveness monitoring.** Request that the server watch a process or file for
  activity |mdash| for example, that it monitor a given process for periodic
  heartbeats as an indication that the process has not become "wedged". When a
  monitor detects the specified alarm condition, it generates an event
  notification using the provided ``error`` code and passes along any relevant
  information. It is up to the caller to register a corresponding event handler
  (e.g., for ``PMIX_MONITOR_HEARTBEAT_ALERT`` or ``PMIX_MONITOR_FILE_ALERT``).
* **Resource-usage reporting.** Report resource-usage statistics for processes,
  nodes, disks, or network interfaces. This can be done on a per-request basis, or
  updated periodically on a time interval specified by the
  ``PMIX_MONITOR_RESOURCE_RATE`` directive.

The ``monitor`` argument is an attribute naming the type of monitor being
requested. The ``directives`` argument characterizes the request (e.g., which file
to monitor, or the checking interval and number of allowed misses).

A process that is being watched for heartbeats emits them with the companion
:ref:`PMIx_Heartbeat(3) <man3-PMIx_Heartbeat>` function; a heartbeat may also be
sent by passing the ``PMIX_SEND_HEARTBEAT`` attribute as the ``monitor`` action.

As with all non-blocking PMIx APIs, callers of ``PMIx_Process_monitor_nb`` **must**
keep the ``monitor`` and ``directives`` arrays valid until ``cbfunc`` is invoked.


DIRECTIVES
----------

The ``monitor`` argument may carry any of the following actions:

* ``PMIX_MONITOR_HEARTBEAT`` (bool) |mdash| register to have the server monitor the
  requestor for heartbeats.
* ``PMIX_SEND_HEARTBEAT`` (bool) |mdash| send a heartbeat to the local server
  (equivalent to calling :ref:`PMIx_Heartbeat(3) <man3-PMIx_Heartbeat>`). A server
  is not permitted to use this action and receives ``PMIX_ERR_BAD_PARAM``.
* ``PMIX_MONITOR_FILE`` (char*) |mdash| register to monitor the named file for signs
  of life. Only a file the caller owns is watched (see
  `LIVENESS MONITORS`_).
* ``PMIX_MONITOR_PROC_RESOURCE_USAGE`` / ``PMIX_MONITOR_NODE_RESOURCE_USAGE`` /
  ``PMIX_MONITOR_DISK_RESOURCE_USAGE`` / ``PMIX_MONITOR_NET_RESOURCE_USAGE``
  (pmix_data_array_t*) |mdash| report usage of the resources specified in the
  provided array for processes, nodes, disks, or network interfaces respectively.
* ``PMIX_MONITOR_CANCEL`` (char*) |mdash| cancel a previously requested monitoring
  action, identified by the string supplied via ``PMIX_MONITOR_ID`` (``NULL``
  cancels all). Only monitors the calling process itself requested are
  cancelled; an identifier that matches none of them is not an error.

Action-specific directives (placed in the ``directives`` array) include:

* ``PMIX_MONITOR_HEARTBEAT_TIME`` (uint32_t) |mdash| time, in seconds, before a
  missed heartbeat is declared.
* ``PMIX_MONITOR_HEARTBEAT_DROPS`` (uint32_t) |mdash| number of heartbeats that may
  be missed before the alarm is raised.
* ``PMIX_MONITOR_FILE_SIZE`` (bool) |mdash| track whether the file's size is growing
  to determine that the application is running.
* ``PMIX_MONITOR_FILE_ACCESS`` (char*) |mdash| track time since the file was last
  accessed.
* ``PMIX_MONITOR_FILE_MODIFY`` (char*) |mdash| track time since the file was last
  modified.
* ``PMIX_MONITOR_FILE_CHECK_TIME`` (uint32_t) |mdash| time, in seconds, between file
  checks.
* ``PMIX_MONITOR_FILE_DROPS`` (uint32_t) |mdash| number of file checks that may be
  missed before the alarm is raised.
* ``PMIX_MONITOR_RESOURCE_RATE`` (uint32_t) |mdash| report resource usage every N
  seconds. Each process may hold a limited number of such repeating requests
  on its server - 16 by default, set by the ``pstat_base_max_monitors_per_peer``
  MCA parameter - and one beyond the limit fails with
  ``PMIX_ERR_OUT_OF_RESOURCE``. A repeating request stops counting against the
  limit when it is cancelled or the process disconnects. A report is skipped
  if the server has not finished collecting the one before it.
* ``PMIX_MONITOR_TARGET_PROCS`` (pmix_data_array_t*) |mdash| array of process IDs
  identifying the processes to be monitored. A rank of
  ``PMIX_RANK_WILDCARD`` includes every process of that namespace. Each
  process is sampled at the pid its host recorded for it
  (``PMIX_PROC_PID``); a process with none is skipped. The caller must be
  permitted to access each namespace it names, or the request is refused.
  If no targets are given, every process on the node of a job the caller
  may access is monitored. For this directive, and each of the three that
  follow, an empty array stands for everything on every node.
* ``PMIX_MONITOR_TARGET_PIDS`` (pmix_data_array_t*) |mdash| array of
  ``pmix_node_pid_t`` structures to be monitored. Only the processes the
  caller owns are monitored; a pid the caller does not own is left out, the
  same as a pid with no process. A pid of -1 includes every process on that
  node owned by the caller.
* ``PMIX_MONITOR_TARGET_NODES`` (pmix_data_array_t*) |mdash| array of string host
  names to be monitored. Any name the node is known by will do.
* ``PMIX_MONITOR_TARGET_NODEIDS`` (pmix_data_array_t*) |mdash| array of ``uint32_t``
  node IDs to be monitored.
* ``PMIX_MONITOR_TARGET_DISKS`` (pmix_data_array_t*) |mdash| array of disk
  identifiers to be monitored.
* ``PMIX_MONITOR_TARGET_NETS`` (pmix_data_array_t*) |mdash| array of network
  identifiers to be monitored.

General directives that may accompany any action include:

* ``PMIX_MONITOR_ID`` (char*) |mdash| string identifier for this request, used later
  to cancel it.
* ``PMIX_MONITOR_APP_CONTROL`` (bool) |mdash| the application wishes to control the
  response when the monitor is triggered.
* ``PMIX_MONITOR_LOCAL_ONLY`` (bool) |mdash| restrict data collection to the local
  host, regardless of any provided targets and of where among the directives
  it is given.
* ``PMIX_MONITOR_PROXY`` (pmix_proc_t*) |mdash| the process on whose behalf the
  monitoring is being requested, if different from the caller. A host that
  relays a request this way must also pass the ``PMIX_USERID`` of that process
  (see `WHICH PROCESSES ARE MONITORED`_).
* ``PMIX_RANGE`` (pmix_data_range_t) |mdash| range of the event this monitor
  raises. Without it, or with ``PMIX_RANGE_PROC_LOCAL``, the event goes only
  to the process that asked for the monitor. With any other range, the event
  is treated as one that process raised itself: it carries that process's
  user, and reaches only the processes an event of that process's own would
  reach at that range. The requesting process is sent the event too, except
  at ``PMIX_RANGE_RM``, which delivers it to the host environment's own
  handlers alone. A range beyond the local node is passed to the host
  environment for distribution, as the process's own event would be.

  .. note:: Before v7.0 the default range was ``PMIX_RANGE_NAMESPACE``, and
     the requesting process was not sent the event at all. A process that
     relied on another process of its job seeing the event must now ask for
     ``PMIX_RANGE_NAMESPACE``.

When the library passes a monitoring request to its host environment, the
directives carry the ``PMIX_USERID`` and ``PMIX_GRPID`` of the requesting
process (see :ref:`pmix_server_module_t(5) <man5-pmix_server_module_t>`).


LIVENESS MONITORS
-----------------

Heartbeat and file monitors watch the process that requested them, and are run
by that process's PMIx server.

* **A file monitor watches only a file the caller owns.** The server examines
  the file with its own privileges, so a file owned by any other user is treated
  exactly as a file that does not exist: the request succeeds, and the monitor
  never raises an alert for it. Ownership is checked each time the file is
  examined, so a monitor may name a file that is created later.
* **Name a file on a file system that answers promptly.** A server examines all
  the files it watches, and counts all heartbeats, on one thread. While the
  operating system holds up the examination of one file |mdash| the server of a
  network file system has stopped answering, say |mdash| no other file or
  heartbeat monitor of that PMIx server is checked, and
  :ref:`PMIx_server_finalize(3) <man3-PMIx_server_finalize>` waits for it. A
  node-local file avoids this, as does a heartbeat.
* **The alert describes the monitor that tripped.** Its source is the monitored
  process, and its info carries the ``PMIX_MONITOR_ID`` the request gave, if
  any, and the monitor's settings:

  * heartbeat: ``PMIX_MONITOR_HEARTBEAT``, ``PMIX_MONITOR_HEARTBEAT_TIME``,
    ``PMIX_MONITOR_HEARTBEAT_DROPS``, and ``PMIX_MONITOR_HEARTBEAT_MISSED``
    (uint32_t) - the heartbeats missed in a row;
  * file: ``PMIX_MONITOR_FILE``, whichever of ``PMIX_MONITOR_FILE_SIZE``,
    ``PMIX_MONITOR_FILE_ACCESS`` and ``PMIX_MONITOR_FILE_MODIFY`` were asked
    for, ``PMIX_MONITOR_FILE_CHECK_TIME``, ``PMIX_MONITOR_FILE_DROPS``, and
    ``PMIX_MONITOR_FILE_MISSED`` (uint32_t) - the checks missed.
* **Each process may hold a limited number of liveness monitors**, heartbeat and
  file monitors together - 16 by default, set by the
  ``psensor_base_max_monitors_per_peer`` MCA parameter. A request beyond the
  limit fails with ``PMIX_ERR_OUT_OF_RESOURCE``. A monitor stops counting
  against the limit when it is cancelled, when a file monitor raises its alert,
  or when the process disconnects.


WHICH PROCESSES ARE MONITORED
-----------------------------

A request for process resource usage (``PMIX_MONITOR_PROC_RESOURCE_USAGE``)
is answered on each node by that node's PMIx server. The server finds each
process by its process ID and reads its statistics from the operating system.
It does not use the process ID a client reports about itself.

Which processes are included, and who may ask for them:

* **Processes named with** ``PMIX_MONITOR_TARGET_PROCS``. Each is sampled at the
  process ID its host recorded for it with ``PMIx_Store_internal`` under
  ``PMIX_PROC_PID``. A process whose host recorded no process ID is skipped, so a
  host that wants its processes monitored must record them. The caller must be
  allowed to access each namespace it names, under the job access rule
  described in :doc:`/hosts/access-control`; if it is not, the request fails with
  ``PMIX_ERR_NO_PERMISSIONS``.
* **Processes named with** ``PMIX_MONITOR_TARGET_PIDS``. Only the processes the
  caller owns, as the operating system reports it, are monitored. A process ID
  the caller does not own is left out without an error, exactly as one with no
  process is, so the two cannot be told apart. A process ID of -1 includes
  every process on that node owned by the caller, found again at each periodic
  sample.
* **No targets given.** Every process on the node, in a job the caller may
  access, whose host recorded its process ID. Processes of other jobs are left
  out without an error.

Who the caller is:

* A client or tool is checked as the user it connected as.
* The host environment, making a request on its own behalf, is not restricted.
* A request the host relays from another node carries ``PMIX_MONITOR_PROXY``.
  It must also carry the ``PMIX_USERID`` the requester's own server supplied,
  and it is checked as that user. A relayed request without ``PMIX_USERID`` is
  refused with ``PMIX_ERR_NO_PERMISSIONS``.

Each process must still belong to the expected user each time it is read |mdash|
the user its host registered it as, or the caller for a process named by
process ID. A process that has exited, or whose process ID now belongs to
another user, is left out of the results.

A periodic monitor ends when the process that requested it disconnects from
its server.


RESOURCE USAGE ATTRIBUTES
-------------------------

The following attributes describe the individual resource-usage statistics
associated with the ``PMIX_MONITOR_PROC_RESOURCE_USAGE``,
``PMIX_MONITOR_NODE_RESOURCE_USAGE``, ``PMIX_MONITOR_DISK_RESOURCE_USAGE``, and
``PMIX_MONITOR_NET_RESOURCE_USAGE`` actions. They serve a dual purpose: placed
(as keys, with their values ignored) in the array accompanying a
``*_RESOURCE_USAGE`` action, they select which specific statistics are to be
reported; they then label the corresponding values in the returned data. If the
accompanying array is ``NULL`` or empty, all available statistics are reported. The
availability of any given statistic varies across implementations and operating
systems. Each per-sample container places its subject identifier in the first
element of the array; the ordering of the remaining elements is arbitrary.

Process resource usage:

* ``PMIX_PROC_RESOURCE_USAGE`` (pmix_data_array_t*) |mdash| array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` describing the resource usage of a
  process, with the process ID (marked by ``PMIX_PROCID``) as the first element.
* ``PMIX_PROC_OS_STATE`` (char*) |mdash| the state of the process as reported by
  the OS (on Linux, a single character).
* ``PMIX_PROC_TIME`` (struct timeval) |mdash| cumulative CPU time.
* ``PMIX_PROC_PERCENT_CPU`` (float) |mdash| percent CPU utilization by the
  process (typically the CPU-time / real-time ratio, as a percentage).
* ``PMIX_PROC_PRIORITY`` (int32_t) |mdash| priority of the process (higher
  numbers mean higher priority).
* ``PMIX_PROC_NUM_THREADS`` (uint16_t) |mdash| number of threads operating in
  the process.
* ``PMIX_PROC_PSS`` (float) |mdash| proportional share size |mdash| the
  non-swapped physical memory, with shared memory proportionally accounted to
  all tasks mapping it (MBytes).
* ``PMIX_PROC_VSIZE`` (float) |mdash| virtual memory size of the process
  (MBytes).
* ``PMIX_PROC_RSS`` (float) |mdash| resident set size |mdash| the non-swapped
  physical memory the task has used (MBytes).
* ``PMIX_PROC_PEAK_VSIZE`` (float) |mdash| peak virtual memory size of the
  process (MBytes).
* ``PMIX_PROC_CPU`` (uint16_t) |mdash| the processor on which the process last
  executed.
* ``PMIX_PROC_SAMPLE_TIME`` (time_t) |mdash| time when the sample was taken.
  Always included in returned process-usage data.

Disk resource usage:

* ``PMIX_DISK_RESOURCE_USAGE`` (pmix_data_array_t*) |mdash| array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` describing the resource usage of a
  disk, with the disk name (marked by ``PMIX_DISK_ID``) as the first element.
* ``PMIX_DISK_ID`` (char*) |mdash| string identifier of a disk.
* ``PMIX_DISK_READ_COMPLETED`` (uint64_t) |mdash| number of completed read
  operations.
* ``PMIX_DISK_READ_MERGED`` (uint64_t) |mdash| number of merged reads.
* ``PMIX_DISK_READ_SECTORS`` (uint64_t) |mdash| number of sectors read.
* ``PMIX_DISK_READ_MILLISEC`` (uint64_t) |mdash| milliseconds spent reading the
  disk.
* ``PMIX_DISK_WRITE_COMPLETED`` (uint64_t) |mdash| number of completed write
  operations.
* ``PMIX_DISK_WRITE_MERGED`` (uint64_t) |mdash| number of merged writes.
* ``PMIX_DISK_WRITE_SECTORS`` (uint64_t) |mdash| number of sectors written.
* ``PMIX_DISK_WRITE_MILLISEC`` (uint64_t) |mdash| milliseconds spent writing to
  the disk.
* ``PMIX_DISK_IO_IN_PROGRESS`` (uint64_t) |mdash| number of disk I/O operations
  in progress.
* ``PMIX_DISK_IO_MILLISEC`` (uint64_t) |mdash| milliseconds spent in I/O
  operations.
* ``PMIX_DISK_IO_WEIGHTED`` (uint64_t) |mdash| number of I/Os in progress times
  the milliseconds spent doing I/O since the last update |mdash| an indicator of
  accumulating backlog.
* ``PMIX_DISK_SAMPLE_TIME`` (time_t) |mdash| time when the sample was taken.
  Always included in returned disk-usage data.

Network resource usage:

* ``PMIX_NETWORK_RESOURCE_USAGE`` (pmix_data_array_t*) |mdash| array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` describing the resource usage of a
  network interface, with the interface name (marked by ``PMIX_NETWORK_ID``) as
  the first element.
* ``PMIX_NETWORK_ID`` (char*) |mdash| string identifier of a network interface.
* ``PMIX_NET_RECVD_BYTES`` (uint64_t) |mdash| number of bytes received.
* ``PMIX_NET_RECVD_PCKTS`` (uint64_t) |mdash| number of packets received.
* ``PMIX_NET_RECVD_ERRS`` (uint64_t) |mdash| number of receive errors.
* ``PMIX_NET_SENT_BYTES`` (uint64_t) |mdash| number of bytes sent.
* ``PMIX_NET_SENT_PCKTS`` (uint64_t) |mdash| number of packets sent.
* ``PMIX_NET_SENT_ERRS`` (uint64_t) |mdash| number of send errors.
* ``PMIX_NET_SAMPLE_TIME`` (time_t) |mdash| time when the sample was taken.
  Always included in returned network-usage data.

Node resource usage:

* ``PMIX_NODE_RESOURCE_USAGE`` (pmix_data_array_t*) |mdash| array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` describing the resource usage of a
  node, with the node ID (marked by ``PMIX_HOSTNAME`` or ``PMIX_NODEID``) as the
  first element.
* ``PMIX_NODE_LOAD_AVG`` (float) |mdash| load average over the last minute.
* ``PMIX_NODE_LOAD_AVG5`` (float) |mdash| load average over the last five
  minutes.
* ``PMIX_NODE_LOAD_AVG15`` (float) |mdash| load average over the last fifteen
  minutes.
* ``PMIX_NODE_MEM_TOTAL`` (float) |mdash| total usable RAM |mdash| physical RAM
  minus reserved bits and kernel binary code (MBytes).
* ``PMIX_NODE_MEM_FREE`` (float) |mdash| total free RAM (MBytes).
* ``PMIX_NODE_MEM_BUFFERS`` (float) |mdash| temporary storage for raw disk
  blocks (MBytes).
* ``PMIX_NODE_MEM_CACHED`` (float) |mdash| in-memory cache for files read from
  disk, plus tmpfs and shmem (excluding ``PMIX_NODE_MEM_SWAP_CACHED``) (MBytes).
* ``PMIX_NODE_MEM_SWAP_CACHED`` (float) |mdash| memory that was swapped out and
  swapped back in but is still also present in the swapfile (MBytes).
* ``PMIX_NODE_SWAP_TOTAL`` (float) |mdash| total amount of swap space available
  (MBytes).
* ``PMIX_NODE_MEM_SWAP_FREE`` (float) |mdash| memory evicted from RAM and
  temporarily on disk (MBytes).
* ``PMIX_NODE_MEM_MAPPED`` (float) |mdash| files that have been mmapped, such as
  libraries (MBytes).
* ``PMIX_NODE_SAMPLE_TIME`` (time_t) |mdash| time when the sample was taken.
  Always included in returned node-usage data.


RETURN VALUE
------------

For the blocking form, ``PMIX_SUCCESS`` indicates that the request was processed
without error and that any results have been placed in the ``results`` array. For
the non-blocking form, a return of ``PMIX_SUCCESS`` indicates only that the request
was accepted for processing; the final status and any data are delivered to
``cbfunc``.

* ``PMIX_SUCCESS`` |mdash| the request was processed successfully.
* ``PMIX_ERR_PARTIAL_SUCCESS`` |mdash| the request covers more processes than one
  answer holds, which is 65536 on each node, or it covers other nodes as well
  as this one and the host environment returned an error for them. The results
  are those that were collected.
* ``PMIX_ERR_BAD_PARAM`` |mdash| an invalid argument was supplied |mdash| for
  example, a ``NULL`` ``monitor``, or a server attempting to use
  ``PMIX_SEND_HEARTBEAT``.
* ``PMIX_ERR_NO_PERMISSIONS`` |mdash| the request names processes whose job
  the caller's user may not access, or was relayed by a host without the requester's ``PMIX_USERID``. A request for
  every process on a node leaves out the processes the caller may not see
  instead. See `WHICH PROCESSES ARE MONITORED`_ and :doc:`/hosts/access-control`.
* ``PMIX_ERR_OUT_OF_RESOURCE`` |mdash| the caller already holds the most
  liveness monitors it may (see `LIVENESS MONITORS`_), or the most repeating
  resource-usage requests (see ``PMIX_MONITOR_RESOURCE_RATE``), or 65536
  resource-usage requests of the caller's user are waiting on the server, or
  what the caller has sent, and the server is holding, takes more than 1 GiB.
* ``PMIX_ERR_NOT_SUPPORTED`` |mdash| the request involves other nodes but the host
  environment provides no monitoring support, or the key of ``monitor`` is not a
  monitoring action.
* ``PMIX_ERR_UNREACH`` |mdash| the caller is not a server and its local PMIx server
  could not be reached.
* ``PMIX_ERR_NOT_AVAILABLE`` |mdash| the operation cannot be serviced because the
  library's progress engine has been stopped.
* ``PMIX_ERR_INIT`` |mdash| the PMIx library has not been initialized.

Any other negative value indicates an appropriate error condition. PMIx error
constants are defined in ``pmix_common.h``.


NOTES
-----

A ``PMIX_SUCCESS`` return only indicates that the request was executed without
error; it does not guarantee a non-``NULL`` ``results`` array when requesting
resource-usage statistics. For example, a request for the resource usage of
processes on a node that is not currently running any user-level processes returns
success with an empty ``results`` array because no statistics were produced.
A request with ``PMIX_MONITOR_RESOURCE_RATE`` is set up all the same: each
later sample reports whatever it finds, which may again be nothing.

Support for individual monitoring actions and directives is implementation- and
host-environment-dependent.


.. include:: /man/no-blocking-in-progress-thread.rst


.. seealso::
   :ref:`PMIx_Init(3) <man3-PMIx_Init>`,
   :ref:`PMIx_Heartbeat(3) <man3-PMIx_Heartbeat>`,
   :ref:`PMIx_Log(3) <man3-PMIx_Log>`,
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`,
   :ref:`pmix_node_pid_t(5) <man5-pmix_node_pid_t>`
