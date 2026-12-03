ADR-0002: Ratify the changes made to the Standard document after v5.0
=====================================================================

.. pmix:adr:: 0002
   :status: ready-for-vote
   :proposed: 2026-12-03

   Adds:
      PMIx_App_construct
      PMIx_App_create
      PMIx_App_destruct
      PMIx_App_free
      PMIx_App_info_create
      PMIx_App_release
      PMIx_Argv_append_nosize
      PMIx_Argv_append_unique_nosize
      PMIx_Argv_copy
      PMIx_Argv_count
      PMIx_Argv_free
      PMIx_Argv_join
      PMIx_Argv_prepend_nosize
      PMIx_Argv_split
      PMIx_Argv_split_with_empty
      PMIx_Byte_object_construct
      PMIx_Byte_object_create
      PMIx_Byte_object_destruct
      PMIx_Byte_object_free
      PMIx_Byte_object_load
      PMIx_Check_key
      PMIx_Check_nspace
      PMIx_Check_procid
      PMIx_Check_rank
      PMIx_Check_reserved_key
      PMIx_Coord_construct
      PMIx_Coord_create
      PMIx_Coord_destruct
      PMIx_Coord_free
      PMIx_Cpuset_construct
      PMIx_Cpuset_create
      PMIx_Cpuset_destruct
      PMIx_Cpuset_free
      PMIx_Data_array_construct
      PMIx_Data_array_create
      PMIx_Data_array_destruct
      PMIx_Data_array_free
      PMIx_Data_array_init
      PMIx_Data_buffer_construct
      PMIx_Data_buffer_create
      PMIx_Data_buffer_destruct
      PMIx_Data_buffer_load
      PMIx_Data_buffer_release
      PMIx_Data_buffer_unload
      PMIx_Device_distance_construct
      PMIx_Device_distance_create
      PMIx_Device_distance_destruct
      PMIx_Device_distance_free
      PMIX_DISK_ID
      PMIX_DISK_IO_IN_PROGRESS
      PMIX_DISK_IO_MILLISEC
      PMIX_DISK_IO_WEIGHTED
      PMIX_DISK_READ_COMPLETED
      PMIX_DISK_READ_MERGED
      PMIX_DISK_READ_MILLISEC
      PMIX_DISK_READ_SECTORS
      PMIX_DISK_RESOURCE_USAGE
      PMIX_DISK_SAMPLE_TIME
      PMIX_DISK_WRITE_COMPLETED
      PMIX_DISK_WRITE_MERGED
      PMIX_DISK_WRITE_MILLISEC
      PMIX_DISK_WRITE_SECTORS
      PMIx_Endpoint_construct
      PMIx_Endpoint_create
      PMIx_Endpoint_destruct
      PMIx_Endpoint_free
      PMIx_Envar_construct
      PMIx_Envar_create
      PMIx_Envar_destruct
      PMIx_Envar_free
      PMIx_Envar_load
      PMIX_ERR_CHANGE_SIGN
      PMIX_ERR_LOST_PRECISION
      PMIx_Fabric_construct
      PMIx_Geometry_construct
      PMIx_Geometry_create
      PMIx_Geometry_destruct
      PMIx_Geometry_free
      PMIX_GROUP_ADD_MEMBERS
      PMIX_GROUP_BOOTSTRAP
      PMIX_GROUP_JOB_INFO
      PMIX_GROUP_LOCAL_CID
      PMIx_Info_construct
      PMIx_Info_create
      PMIx_Info_destruct
      PMIx_Info_free
      PMIx_Info_get_size
      PMIx_Info_is_end
      PMIx_Info_is_optional
      PMIx_Info_is_persistent
      PMIx_Info_is_qualifier
      PMIx_Info_is_required
      PMIx_Info_list_get_info
      PMIx_Info_list_prepend
      PMIx_Info_optional
      PMIx_Info_persistent
      PMIX_INFO_PERSISTENT
      PMIx_Info_processed
      PMIX_INFO_QUALIFIER
      PMIx_Info_qualifier
      PMIx_Info_required
      PMIx_Info_true
      PMIx_Info_was_processed
      PMIx_Load_key
      PMIx_Load_nspace
      PMIx_Load_procid
      PMIX_MONITOR_DISK_RESOURCE_USAGE
      PMIX_MONITOR_LOCAL_ONLY
      PMIX_MONITOR_NODE_RESOURCE_USAGE
      PMIX_MONITOR_PROC_RESOURCE_USAGE
      PMIX_MONITOR_RESOURCE_RATE
      PMIX_MONITOR_RESUSAGE_UPDATE
      PMIX_MONITOR_TARGET_DISKS
      PMIX_MONITOR_TARGET_NETS
      PMIX_MONITOR_TARGET_NODEIDS
      PMIX_MONITOR_TARGET_NODES
      PMIX_MONITOR_TARGET_PIDS
      PMIX_MONITOR_TARGET_PROCS
      PMIx_Multicluster_nspace_construct
      PMIx_Multicluster_nspace_parse
      PMIX_NET_RECVD_BYTES
      PMIX_NET_RECVD_ERRS
      PMIX_NET_RECVD_PCKTS
      PMIX_NET_SAMPLE_TIME
      PMIX_NET_SENT_BYTES
      PMIX_NET_SENT_ERRS
      PMIX_NET_SENT_PCKTS
      PMIX_NETWORK_ID
      PMIX_NETWORK_RESOURCE_USAGE
      PMIX_NODE_LOAD_AVG
      PMIX_NODE_LOAD_AVG15
      PMIX_NODE_LOAD_AVG5
      PMIX_NODE_MEM_BUFFERS
      PMIX_NODE_MEM_CACHED
      PMIX_NODE_MEM_FREE
      PMIX_NODE_MEM_MAPPED
      PMIX_NODE_MEM_SWAP_CACHED
      PMIX_NODE_MEM_SWAP_FREE
      PMIX_NODE_MEM_TOTAL
      PMIX_NODE_PID
      pmix_node_pid_t
      PMIX_NODE_RESOURCE_USAGE
      PMIX_NODE_SAMPLE_TIME
      PMIx_Nspace_invalid
      PMIx_Pdata_construct
      PMIx_Pdata_create
      PMIx_Pdata_destruct
      PMIx_Pdata_free
      PMIx_Pdata_load
      PMIx_Pdata_xfer
      PMIx_Proc_construct
      PMIX_PROC_CPU
      PMIx_Proc_create
      PMIx_Proc_destruct
      PMIx_Proc_free
      PMIx_Proc_info_construct
      PMIx_Proc_info_create
      PMIx_Proc_info_destruct
      PMIx_Proc_info_free
      PMIX_PROC_NUM_THREADS
      PMIX_PROC_OS_STATE
      PMIX_PROC_PEAK_VSIZE
      PMIX_PROC_PERCENT_CPU
      PMIX_PROC_PRIORITY
      PMIX_PROC_PSS
      PMIX_PROC_RESOURCE_USAGE
      PMIX_PROC_RSS
      PMIX_PROC_SAMPLE_TIME
      PMIX_PROC_TIME
      PMIX_PROC_VSIZE
      PMIx_Procid_invalid
      PMIx_Query_construct
      PMIx_Query_create
      PMIx_Query_destruct
      PMIx_Query_free
      PMIX_QUERY_NODE_RESOURCE_USAGE
      PMIX_QUERY_PROC_RESOURCE_USAGE
      PMIx_Query_qualifiers_create
      PMIx_Query_release
      PMIx_Rank_valid
      PMIx_Regattr_construct
      PMIx_Regattr_create
      PMIx_Regattr_destruct
      PMIx_Regattr_free
      PMIx_Regattr_load
      PMIx_Regattr_xfer
      pmix_server_log2_fn_t
      pmix_server_tool_connection2_fn_t
      PMIx_Setenv
      PMIx_Topology_construct
      PMIx_Topology_create
      PMIx_Topology_free
      PMIx_Value_construct
      PMIx_Value_create
      PMIx_Value_destruct
      PMIx_Value_free
      PMIx_Value_get_number
      PMIx_Value_get_size
      PMIx_Xfer_procid
   Deprecates:
      pmix_server_log_fn_t
      PMIX_VALUE_GET_NUMBER
      PMIX_APP_CONSTRUCT
      PMIX_APP_CREATE
      PMIX_APP_DESTRUCT
      PMIX_APP_FREE
      PMIX_APP_INFO_CREATE
      PMIX_APP_RELEASE
      PMIX_ARGV_APPEND
      PMIX_ARGV_APPEND_UNIQUE
      PMIX_ARGV_COPY
      PMIX_ARGV_COUNT
      PMIX_ARGV_FREE
      PMIX_ARGV_JOIN
      PMIX_ARGV_PREPEND
      PMIX_ARGV_SPLIT
      PMIX_BYTE_OBJECT_CONSTRUCT
      PMIX_BYTE_OBJECT_CREATE
      PMIX_BYTE_OBJECT_DESTRUCT
      PMIX_BYTE_OBJECT_FREE
      PMIX_BYTE_OBJECT_LOAD
      PMIX_CHECK_KEY
      PMIX_CHECK_NSPACE
      PMIX_CHECK_PROCID
      PMIX_CHECK_RANK
      PMIX_CHECK_RESERVED_KEY
      PMIX_COORD_CONSTRUCT
      PMIX_COORD_CREATE
      PMIX_COORD_DESTRUCT
      PMIX_COORD_FREE
      PMIX_CPUSET_CONSTRUCT
      PMIX_CPUSET_CREATE
      PMIX_CPUSET_DESTRUCT
      PMIX_CPUSET_FREE
      PMIX_DATA_ARRAY_CONSTRUCT
      PMIX_DATA_ARRAY_CREATE
      PMIX_DATA_ARRAY_DESTRUCT
      PMIX_DATA_ARRAY_FREE
      PMIX_DATA_BUFFER_CONSTRUCT
      PMIX_DATA_BUFFER_CREATE
      PMIX_DATA_BUFFER_DESTRUCT
      PMIX_DATA_BUFFER_LOAD
      PMIX_DATA_BUFFER_RELEASE
      PMIX_DATA_BUFFER_UNLOAD
      PMIX_DEVICE_DIST_CONSTRUCT
      PMIX_DEVICE_DIST_CREATE
      PMIX_DEVICE_DIST_DESTRUCT
      PMIX_DEVICE_DIST_FREE
      PMIX_ENDPOINT_CONSTRUCT
      PMIX_ENDPOINT_CREATE
      PMIX_ENDPOINT_DESTRUCT
      PMIX_ENDPOINT_FREE
      PMIX_ENVAR_CONSTRUCT
      PMIX_ENVAR_CREATE
      PMIX_ENVAR_DESTRUCT
      PMIX_ENVAR_FREE
      PMIX_ENVAR_LOAD
      PMIX_FABRIC_CONSTRUCT
      PMIX_GEOMETRY_CONSTRUCT
      PMIX_GEOMETRY_CREATE
      PMIX_GEOMETRY_DESTRUCT
      PMIX_GEOMETRY_FREE
      PMIX_INFO_CONSTRUCT
      PMIX_INFO_CREATE
      PMIX_INFO_DESTRUCT
      PMIX_INFO_FREE
      PMIX_INFO_IS_END
      PMIX_INFO_IS_OPTIONAL
      PMIX_INFO_IS_REQUIRED
      PMIX_INFO_OPTIONAL
      PMIX_INFO_PROCESSED
      PMIX_INFO_REQUIRED
      PMIX_INFO_TRUE
      PMIX_INFO_WAS_PROCESSED
      PMIX_LOAD_KEY
      PMIX_LOAD_NSPACE
      PMIX_LOAD_PROCID
      PMIX_LOG_EMAIL_MSG
      PMIX_MONITOR_FILE
      PMIX_MULTICLUSTER_NSPACE_CONSTRUCT
      PMIX_MULTICLUSTER_NSPACE_PARSE
      PMIX_NSPACE_INVALID
      PMIX_PDATA_CONSTRUCT
      PMIX_PDATA_CREATE
      PMIX_PDATA_DESTRUCT
      PMIX_PDATA_FREE
      PMIX_PDATA_LOAD
      PMIX_PDATA_RELEASE
      PMIX_PDATA_XFER
      PMIX_PROC_CONSTRUCT
      PMIX_PROC_CREATE
      PMIX_PROC_DESTRUCT
      PMIX_PROC_FREE
      PMIX_PROC_INFO_CONSTRUCT
      PMIX_PROC_INFO_CREATE
      PMIX_PROC_INFO_DESTRUCT
      PMIX_PROC_INFO_FREE
      PMIX_PROC_INFO_RELEASE
      PMIX_PROC_LOAD
      PMIX_PROC_RELEASE
      PMIX_PROCID_INVALID
      PMIX_PROCID_XFER
      PMIX_QUERY_CONSTRUCT
      PMIX_QUERY_CREATE
      PMIX_QUERY_DESTRUCT
      PMIX_QUERY_FREE
      PMIX_QUERY_QUALIFIERS_CREATE
      PMIX_QUERY_RELEASE
      PMIX_RANK_IS_VALID
      PMIX_REGATTR_CONSTRUCT
      PMIX_REGATTR_CREATE
      PMIX_REGATTR_DESTRUCT
      PMIX_REGATTR_FREE
      PMIX_REGATTR_LOAD
      PMIX_REGATTR_XFER
      PMIX_SETENV
      PMIX_SYSTEM_EVENT
      PMIX_TOPOLOGY_CONSTRUCT
      PMIX_TOPOLOGY_CREATE
      PMIX_VALUE_CONSTRUCT
      PMIX_VALUE_CREATE
      PMIX_VALUE_DESTRUCT
      PMIX_VALUE_FREE
      PMIX_VALUE_RELEASE

Context
-------

After the PMIx Standard v5.0 was published, work continued on the
LaTeX document towards a v5.1 that was never published. Its master
branch adds new functions |mdash| the PMIx_Argv, PMIx_Info, PMIx_Value
and other support functions that replace the old convenience macros,
``PMIx_Value_get_number``, the ``log2`` and ``tool_connection2``
server module functions, resource-usage reporting and more |mdash| and
deprecates the macros those functions replace. It also carries errata
and clarifications to existing text, some of them already read at
committee meetings in 2023 and 2024.

Moving the Standard into the OpenPMIx documentation (ADR-0001) takes
v5.0 as the baseline. Everything after it needs a decision.

Decision
--------

Accept into the Standard the functions, data structures, constants and
attributes listed above, and deprecate the macros listed above, as the
LaTeX document's master branch does.

Changes there that touch no symbol |mdash| errata and clarifications
|mdash| are already reflected in the man pages and the concepts
section, which describe what the library does.

The LaTeX master also adds the following, which the library does not
provide; they are left out of the Standard:

* Attributes ``PMIX_LOG_BLOB``, ``PMIX_NODE_MEM_SWAP_TOTAL``,
  ``PMIX_MONITOR_FILE_CHANGES``, ``PMIX_MONITOR_NETWORK_RESOURCE_USAGE``
  and ``PMIX_MONITOR_TARGET_FILES``.
* ``PMIx_Nodepid_construct``, ``_create``, ``_destruct`` and ``_free``
  (the library provides the same functions as ``PMIx_Node_pid_*``),
  ``PMIx_Pdata_release`` and ``PMIx_System_event``.

Consequences
------------

Applications and host environments can rely on the new support
functions as part of the Standard, and the convenience macros they
replace remain available but deprecated.

The committee may prefer to take this in parts |mdash| for example,
the items already read at its meetings first. To do that, split the
lists above into separate ADRs.
