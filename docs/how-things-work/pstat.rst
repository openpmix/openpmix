Process & Resource Statistics (Monitoring)
==========================================

This document describes how PMIx answers a request for
resource-utilization statistics — per-process CPU/memory usage, node
load and memory, disk counters, and network counters — from the
``PMIx_Process_monitor`` family of APIs down through the MCA ``pstat``
(Process Statistics) framework and its components. It also covers
the *periodic* monitoring mode, in which the server keeps sampling on a
timer and streams each sample back to the requestor as a PMIx event.

For a code-oriented orientation aimed at contributors working *inside*
the framework, each ``pstat`` directory also carries an ``AGENTS.md``
(with a ``CLAUDE.md`` symlink): ``src/mca/pstat/AGENTS.md`` for the
framework as a whole, plus one each in ``plinux/``, ``pmacos/``,
``pfreebsd/``, and ``test/``. This
document explains how the pieces fit into the wider library; those explain
each piece's internals in detail.


The Problem
-----------

A resource manager, a tool such as an activity monitor, or an application
runtime often needs to know how much CPU, memory, disk, or network a set
of processes — or a whole node — is consuming. In an HPC system those
processes are spread across many nodes, and only the PMIx *server* on each
node can actually read that node's operating system. A client or tool
cannot read ``/proc`` for a process on some other node.

PMIx therefore exposes a single generic **monitoring** API and routes each
request to wherever the data lives:

* a **local** portion — processes or a node the receiving server owns — is
  satisfied by reading the local OS; and
* a **remote** portion — anything on other nodes — is handed up to the
  host resource manager, which relays it to the relevant servers.

The ``pstat`` framework owns the *local* half: reading the local operating
system and packaging the numbers as PMIx attributes. The routing decision
itself lives just above it, in ``src/common/pmix_monitor.c``.


Public API
----------

Three functions are exported from ``include/pmix.h``::

    pmix_status_t PMIx_Process_monitor(const pmix_info_t *monitor,
                                       pmix_status_t error,
                                       const pmix_info_t directives[],
                                       size_t ndirs,
                                       pmix_info_t **results,
                                       size_t *nresults);

    pmix_status_t PMIx_Process_monitor_nb(const pmix_info_t *monitor,
                                          pmix_status_t error,
                                          const pmix_info_t directives[],
                                          size_t ndirs,
                                          pmix_info_cbfunc_t cbfunc,
                                          void *cbdata);

    void PMIx_Heartbeat(void);

``PMIx_Process_monitor`` is a thin blocking wrapper: it constructs a
``pmix_cb_t``, calls ``PMIx_Process_monitor_nb``, and sleeps on the
condition variable inside the callback object until the non-blocking path
completes. Both are implemented in ``src/common/pmix_monitor.c``.

The single ``monitor`` argument is the request. Its **key** names *what
kind* of statistics are wanted; its **value** is a ``PMIX_DATA_ARRAY`` of
``pmix_info_t`` naming the *specific fields*. The ``directives`` array
qualifies the request — which processes/nodes to target, whether to sample
once or periodically, an ID handle, and so on. As with every PMIx API, new
capability is added by defining new attributes rather than new entry
points.

``PMIx_Heartbeat`` and the ``PMIX_SEND_HEARTBEAT`` monitor key are a
distinct, lighter-weight use of the same API used for liveness detection;
they are handled entirely in ``pmix_monitor.c`` and never reach the
``pstat`` framework, so they are not discussed further here.


Request Attributes
-------------------

The monitor **keys** (the ``monitor->key``) that ``pstat`` understands:

.. list-table::
   :header-rows: 1
   :widths: 40 60

   * - Monitor key
     - Meaning
   * - ``PMIX_MONITOR_PROC_RESOURCE_USAGE``
     - per-process statistics
   * - ``PMIX_MONITOR_NODE_RESOURCE_USAGE``
     - node load / memory (may nest network + disk)
   * - ``PMIX_MONITOR_DISK_RESOURCE_USAGE``
     - disk read/write/io counters
   * - ``PMIX_MONITOR_NET_RESOURCE_USAGE``
     - network byte/packet/error counters
   * - ``PMIX_MONITOR_CANCEL``
     - cancel a previously-started periodic monitor (value = its ID, or ``NULL`` for
       every one the caller started)

The **directives** that shape a request:

.. list-table::
   :header-rows: 1
   :widths: 40 60

   * - Directive
     - Effect
   * - ``PMIX_MONITOR_ID``
     - caller-supplied string handle; required to later cancel that periodic monitor
       alone
   * - ``PMIX_MONITOR_RESOURCE_RATE``
     - sample **periodically** every N seconds (uint32) instead of once
   * - ``PMIX_MONITOR_TARGET_PROCS``
     - array of ``pmix_proc_t`` restricting which processes to sample
       (each at the pid its host recorded; a wildcard rank is every local
       rank of the job)
   * - ``PMIX_MONITOR_TARGET_PIDS``
     - array of ``pmix_node_pid_t`` (node + pid) restricting the sample;
       only the pids the requester owns are sampled, and ``-1`` is every
       process the requester owns
   * - ``PMIX_MONITOR_TARGET_NODES`` / ``PMIX_MONITOR_TARGET_NODEIDS``
     - restrict to named nodes / node IDs (used for scope resolution)
   * - ``PMIX_MONITOR_LOCAL_ONLY``
     - do not forward any part of the request to the host RM

The **results** come back under one attribute per category, each a
``PMIX_DATA_ARRAY`` of the individual measurements:
``PMIX_PROC_RESOURCE_USAGE``, ``PMIX_NODE_RESOURCE_USAGE``,
``PMIX_DISK_RESOURCE_USAGE``, and ``PMIX_NETWORK_RESOURCE_USAGE``. Each
inner array is tagged with a sample time (``PMIX_PROC_SAMPLE_TIME``,
``PMIX_NODE_SAMPLE_TIME``, and so on). Because every component emits the
same attributes, a caller parses the answer identically regardless of
which component (or node) produced it.


From API to Framework
---------------------

The path from the public call to the framework is:

#. **Client / tool side.** A non-server process cannot read the OS, so
   ``PMIx_Process_monitor_nb`` packs the ``monitor``, error code, and
   directives into a ``PMIX_MONITOR_CMD`` message and sends it to its
   server. The reply is unpacked and handed to the caller's callback.

#. **Server side, entry.** A server calling the API locally, or receiving
   the command from a client (``pmix_server_monitor`` in
   ``src/server/pmix_server_control.c``), builds a ``pmix_cb_t`` carrying the
   monitor, directives, and requestor identity, and thread-shifts it onto
   the progress thread via ``PMIX_THREADSHIFT(cb, pmix_monitor_processing)``.

#. **Scope resolution.** ``pmix_monitor_processing`` walks the target
   directives to classify the request as *local*, *remote*, or *both*, by
   comparing the requested procs/nodes/pids against
   ``pmix_server_globals.clients`` and the local hostname/nodeid:

   * purely local — call ``pmix_pstat.query(...)`` and return the results
     when they arrive;
   * purely remote — call ``pmix_host_server.monitor(...)`` (the host RM);
     if the host provides no monitor entry point, return
     ``PMIX_ERR_NOT_SUPPORTED``;
   * both — call ``pmix_pstat.query`` for the local contribution and, once
     that has arrived, pass the request up to the host and *combine* the local results with
     whatever the host returns (see ``hostcb`` / ``hostprocess``).

#. **Into ``pstat``.** ``pmix_pstat.query`` is the selected component's
   ``query`` function — the boundary into the framework. It runs on the
   progress thread, works out what was asked for, and returns; the results
   come to a callback later.

The framework itself is opened and a component selected during **server**
startup, in ``pmix_server_init`` (``src/server/pmix_server.c``), right
after the ``pgpu`` framework and before the listener starts.


Inside the Framework
--------------------

``pstat`` is a **single-select** framework: exactly one component runs.

.. list-table::
   :header-rows: 1
   :widths: 20 15 65

   * - Component
     - Priority
     - Role
   * - ``plinux``
     - 80
     - Reads real statistics from the Linux ``/proc`` filesystem. Built
       only on Linux with a readable ``/proc`` and a defined ``HZ``.
   * - ``pmacos``
     - 80
     - Reads real statistics on macOS (Darwin) through the native mach,
       libproc, sysctl, and IOKit interfaces. Built only on Apple hosts;
       never coexists with ``plinux``, so the shared priority never
       collides.
   * - ``pfreebsd``
     - 80
     - Reads real statistics on FreeBSD 12 and later through
       ``sysctl(3)`` and ``getifaddrs(3)``. Built only on FreeBSD, so it
       too never competes with the other two.
   * - ``test``
     - 20
     - Returns fixed, canned values with no OS access. Always built; the
       fallback where no native reader is present and the vehicle for CI.

If no component can run, the base leaves an *unsupported* module in place
whose ``query`` returns ``PMIX_ERR_NOT_SUPPORTED``, so the monitor API
degrades cleanly and reports the capability as absent rather than
crashing.

Selection (``pstat_base_select.c``) is a textbook
``pmix_mca_base_select``: pick the highest-priority runnable component,
cache its module in the global ``pmix_pstat``, and call its ``init``.


The request object and how it is sampled
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Each request becomes a ``pmix_pstat_op_t`` (defined in
``src/mca/pstat/base/base.h``) that records the target processes, the
selected fields (four all-``bool`` "which fields?" structs —
``pmix_procstats_t``, ``pmix_ndstats_t``, ``pmix_netstats_t``,
``pmix_dkstats_t``), the optional device-ID filters, and — for a periodic
monitor — a libevent timer and interval.

A component's ``query`` fills the op (using the base parse helpers
``pmix_pstat_parse_procstats`` / ``_ndstats`` / ``_netstats`` /
``_dkstats`` to translate the requested-field array into the bool
structs) and hands it, with the component's ``collect`` function, to
``pmix_pstat_base_start()``. From there the framework's base does the work:

#. The sample waits for its turn. Each user has one sample under way at a
   time, on a thread of its own, so requests of one user do not hold up the
   server or the requests of others.

#. When its turn comes, the progress thread looks up the target processes
   with ``pmix_pstat_base_targets()`` (see below), and the user's thread
   then runs ``collect``, which reads the statistics.

#. Back on the progress thread, the results go to the caller. If a rate was
   given, the timer is started (``PMIX_PSTAT_OP_START``).

#. Each time the timer fires, another sample is taken in the same way and
   delivered with ``PMIx_Notify_event(op->eventcode, ...)`` targeted at the
   requestor. If the last sample is not finished by then, that turn is
   skipped.

One sample covers at most 65536 processes. A request that covers more is
answered with those, and with a status of ``PMIX_ERR_PARTIAL_SUCCESS``.

Which processes are sampled, and for whom
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

A process is found by its pid and read from the kernel; nothing a
process reported about itself is used.

* A process named in ``PMIX_MONITOR_TARGET_PROCS`` - or covered when no
  targets are given - is sampled at the pid its host recorded for it
  with ``PMIx_Store_internal(..., PMIX_PROC_PID, ...)``. A process with no
  recorded pid is skipped. A host that wants its processes monitored must
  therefore record their pids, as PRRTE does.
* A pid named in ``PMIX_MONITOR_TARGET_PIDS`` is sampled only if the
  requester owns it. One it does not own is left out without an error,
  the same as a pid with no process. ``-1`` means every process the
  requester owns on that node.
* The requester must be allowed to access each job it names (the same
  rule ``PMIx_Get`` applies), and "every process" covers only the jobs it
  may access. The host is not restricted for its own requests; a request
  it relays from another node (``PMIX_MONITOR_PROXY``) must carry the
  requester's ``PMIX_USERID`` and is held to that user, and is refused
  without one.
* Each process must still belong to the expected owner when it is read,
  since a recorded pid outlives its process and can be reused.

A periodic monitor ends when the process that asked for it disconnects.
On other nodes it is the host that ends it, as it does for a cancel.

A one-shot op is released once its results have been delivered; a periodic
op lives on ``pmix_pstat_base.ops`` until a ``PMIX_MONITOR_CANCEL`` naming
its ``PMIX_MONITOR_ID``, or naming none, ends it.

The framework MCA parameter ``pstat_base_use_separate_thread`` is still
accepted and has no effect.


Where the numbers come from
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The ``plinux`` component reads the kernel's ``/proc`` filesystem:

.. list-table::
   :header-rows: 1
   :widths: 30 70

   * - Category
     - Sources
   * - per-process
     - ``/proc/<pid>/stat`` (cmd, state, CPU time via ``HZ``, priority,
       thread count, processor), ``/proc/<pid>/status``
       (VmPeak/VmSize/VmRSS), ``/proc/<pid>/smaps`` (summed Pss, read only if
       ``PMIX_PROC_PSS`` is wanted)
   * - node
     - ``/proc/loadavg`` (load averages), ``/proc/meminfo`` (memory/swap)
   * - disk
     - ``/proc/diskstats`` (``sd*`` devices)
   * - network
     - ``/proc/net/dev`` (per-interface counters)

Only the fields the caller requested are read and emitted. Values that
``/proc`` reports in kB are normalized to MB. A ``PMIX_MONITOR_NODE_...``
request can nest network and disk sub-arrays inside the returned node data
array, so one call can retrieve a full node picture.

The ``pfreebsd`` component reads the same categories from the kernel's
``sysctl`` records:

.. list-table::
   :header-rows: 1
   :widths: 30 70

   * - Category
     - Sources
   * - per-process
     - ``kern.proc.pid.<pid>`` - one ``kinfo_proc`` record holding the
       owner, command name, state, CPU time, %CPU, priority, thread
       count, last processor, and virtual and resident sizes
   * - node
     - ``getloadavg(3)``, ``hw.physmem``, ``vm.stats.vm`` page counts,
       ``vfs.bufspace``, and ``vm.swap_info``
   * - disk
     - ``kern.devstat.all``, the table ``iostat(8)`` reads (``pass``
       devices left out, as ``iostat`` leaves them out)
   * - network
     - ``getifaddrs(3)``, whose counters are 64 bits wide on FreeBSD

A server that does not run as root sees another user's processes only
while ``security.bsd.see_other_uids`` is left at its default of ``1``;
with it off, such a process is reported as not found.

The ``test`` component mirrors ``plinux``'s control flow exactly but
substitutes fixed constants for the OS reads (two fabricated disks, three
fabricated interfaces, canned per-process and node figures), which makes
it both a portable fallback and a deterministic test double. To force it
during development::

    export PMIX_MCA_pstat=test


Threading
---------

``query``, the timers and the delivery of results run on the library's
progress thread. ``query`` is reached only through the thread-shift performed
by the monitor API. A component's ``collect`` function runs on the thread of
the requester's user, and so uses only the request it was given and no other
state of the library. Result arrays are assembled with the
``PMIx_Info_list_*`` builder helpers, and periodic samples are delivered with
the standard ``PMIx_Notify_event`` mechanism.


Summary
-------

* ``PMIx_Process_monitor`` / ``_nb`` are the public entry points;
  ``PMIx_Heartbeat`` is a related liveness call handled outside the
  framework.
* ``src/common/pmix_monitor.c`` splits each request into a local part
  (handled by ``pstat``) and a remote part (handed to the host RM).
* ``pstat`` is single-select: ``plinux`` reads ``/proc`` on Linux,
  ``pmacos`` the native interfaces on macOS, and ``pfreebsd`` the
  ``sysctl`` records on FreeBSD; ``test`` returns canned values
  everywhere else; an *unsupported* stub covers "no component."
* A ``pmix_pstat_op_t`` drives both one-shot collection (results returned)
  and periodic monitoring (timer-driven, results pushed as events). Either
  way the statistics are read on a thread of the requester's user.
* Results are returned as ``PMIX_*_RESOURCE_USAGE`` data arrays, uniform
  across components and nodes.
