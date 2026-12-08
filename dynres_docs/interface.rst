Interface
=========

DPP extends the standard PMIx API mostly with attributes and constants
(``include/pmix_common.h.in``) and one function (``include/pmix.h``).

Set operations
--------------

A set operation is requested with ``PMIx_Allocation_request`` (or ``_nb``) and the directive
``PMIX_ALLOC_SETOP``. The info array contains:

``PMIX_PSETOP_TYPE`` (``uint8_t``)
   The operation: ``PMIX_PSETOP_ADD``, ``_SUB``, ``_REPLACE``, ``_MALLEABLE``, ``_GROW``,
   ``_SHRINK``, ``_UNION``, ``_DIFFERENCE``, ``_INTERSECTION``, ``_SPLIT``, ``_CANCEL``,
   ``_UPDATE`` (same values as the ``MPI_PSETOP_*`` constants).
``PMIX_PSETOP_INPUT`` / ``PMIX_PSETOP_OUTPUT`` (``char*``)
   Comma-separated names of the input (and, if given, output) PSets.
``PMIX_PSETOP_COL`` (``pmix_data_array_t`` of ``pmix_info_t``)
   Parameters of the operation, e.g. the number of processes to add or remove.
``PMIX_PSETOP_ID``
   Identifier of an operation.
``PMIX_NUM_PROCS_ADD``, ``PMIX_NUM_PROCS_SUB``, ``PMIX_NODE_LIST_SUB``, ``PMIX_SUB_HOST``, ``PMIX_SUB_HOSTFILE``, ``PMIX_PPR_SUB``
   Where processes are added or removed, used between the resource manager and PRRTE.

Status codes: ``PMIX_ERR_ALLOC_CANCELED`` (the request was canceled), ``PMIX_PSETOP_FINALIZED``
(event when an operation was finalized), ``PMIX_MONITOR_PSET_ALERT``.

Queries
-------

``PMIx_Query_info`` keys: ``PMIX_QUERY_PSETOP_TYPE``, ``PMIX_QUERY_PSETOP_INPUT``,
``PMIX_QUERY_PSETOP_OUTPUT`` (pending/executed operation of a PSet),
``PMIX_QUERY_LAUNCH_PSET`` (PSet a process was launched in), ``PMIX_QUERY_PSET_SOURCE_OP``
(operation that created a PSet), and ``PMIX_PSET_INFO``/``PMIX_PSET_MEMBERSHIPS``.

Monitoring
----------

``PMIX_MONITOR_PSET``, ``PMIX_SEND_PSET_MONITOR``, ``PMIX_MONITOR_UPDATE_INTERVAL``,
``PMIX_MONITOR_SAMPLE_INTERVAL``, ``PMIX_MONITOR_PSET_DROPS``, ``PMIX_MONITOR_PROC_NAME``,
``PMIX_MONITOR_PSET_NAME`` and the per-process metrics ``PMIX_PROC_*`` (CPU, memory, state)
implemented by the ``psensor/pset_monitor`` component.

Functions
---------

``pmix_status_t PMIx_Get_job_data(void)``
   Re-fetch the job-level data of the caller's namespace from the local server, e.g. after
   a set operation changed the job.

Python bindings
---------------

``pypmix`` exposes the same constants (as ``str``) and functions; DynRM uses it as a PMIx
tool to talk to PRRTE.
