.. _std-chap-api-storage:

Storage Support Definitions
===========================

Distributed and parallel computing systems are increasingly embracing storage
hierarchies to meet the diverse data management needs of applications and other
systems software in a cost-effective manner. These hierarchies provide access
to a number of distinct storage layers, with each potentially composed of
different storage hardware (e.g., HDD, SSD, tape, PMEM), deployed at different
locations (e.g., on-node, on-switch, on-site, WAN), and designed using
different storage paradigms (e.g., file-based, object-based). Each of these
systems offers unique performance and usage characteristics that storage system
users should carefully consider to ensure the most efficient use of storage
resources.

PMIx enables users to better understand storage hierarchies by defining
attributes that formalize storage system characteristics, state, and other
parameters. These attributes can be queried by applications, I/O libraries and
middleware, and workflow systems to discover available storage resources and to
inform on which resources are most suitable for different I/O workload
requirements.

Storage support constants
-------------------------

See :ref:`pmix_storage_medium_t(5) <man5-pmix_storage_medium_t>`, :ref:`pmix_storage_accessibility_t(5) <man5-pmix_storage_accessibility_t>`, :ref:`pmix_storage_persistence_t(5) <man5-pmix_storage_persistence_t>`, :ref:`pmix_storage_access_type_t(5) <man5-pmix_storage_access_type_t>`.


.. _std-api-struct-attributes-pstrg:

Storage support attributes
--------------------------

The following attributes may be returned in response to queries (e.g.,
:ref:`PMIx_Get(3) <man3-PMIx_Get>` or :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>`) made by processes or tools.

* :pmix:attr:`PMIX_STORAGE_ID` (char\*) |mdash| An identifier for the storage
  system (e.g., lustre-fs1, daos-oss1, home-fs)

* :pmix:attr:`PMIX_STORAGE_PATH` (char\*) |mdash| Mount point path for the
  storage system (valid only for file-based storage systems)

* :pmix:attr:`PMIX_STORAGE_TYPE` (char\*) |mdash| Type of storage system (i.e.,
  "lustre", "gpfs", "daos", "ext4")

* :pmix:attr:`PMIX_STORAGE_VERSION` (char\*) |mdash| Version string for the
  storage system

* :pmix:attr:`PMIX_STORAGE_MEDIUM` (pmix_storage_medium_t) |mdash| Types of
  storage mediums utilized by the storage system (e.g., SSDs, HDDs, tape)

* :pmix:attr:`PMIX_STORAGE_ACCESSIBILITY` (pmix_storage_accessibility_t)
  |mdash| Accessibility level of the storage system (e.g., within same node,
  within same session)

* :pmix:attr:`PMIX_STORAGE_PERSISTENCE` (pmix_storage_persistence_t) |mdash|
  Persistence level of the storage system (e.g., sratch storage or achive
  storage)

* :pmix:attr:`PMIX_QUERY_STORAGE_LIST` (char\*) |mdash| Comma-delimited list of
  storage identifiers (i.e., :pmix:attr:`PMIX_STORAGE_ID` types) for available
  storage systems

* :pmix:attr:`PMIX_STORAGE_CAPACITY_LIMIT` (double) |mdash| Overall limit on
  capacity (in bytes) for the storage system

* :pmix:attr:`PMIX_STORAGE_CAPACITY_USED` (double) |mdash| Overall used
  capacity (in bytes) for the storage system

* :pmix:attr:`PMIX_STORAGE_OBJECT_LIMIT` (uint64_t) |mdash| Overall limit on
  number of objects (e.g., inodes) for the storage system

* :pmix:attr:`PMIX_STORAGE_OBJECTS_USED` (uint64_t) |mdash| Overall used number
  of objects (e.g., inodes) for the storage system

* :pmix:attr:`PMIX_STORAGE_MINIMAL_XFER_SIZE` (double) |mdash| Minimal transfer
  size (in bytes) for the storage system - this is the storage system's atomic
  unit of transfer (e.g., block size)

* :pmix:attr:`PMIX_STORAGE_SUGGESTED_XFER_SIZE` (double) |mdash| Suggested
  transfer size (in bytes) for the storage system

* :pmix:attr:`PMIX_STORAGE_BW_MAX` (double) |mdash| Maximum bandwidth (in
  bytes/sec) for storage system - provided as the theoretical maximum or the
  maximum observed bandwidth value

* :pmix:attr:`PMIX_STORAGE_BW_CUR` (double) |mdash| Observed bandwidth (in
  bytes/sec) for storage system - provided as a recently observed bandwidth
  value, with the exact measurement interval depending on the storage system
  and/or PMIx library implementation

* :pmix:attr:`PMIX_STORAGE_IOPS_MAX` (double) |mdash| Maximum IOPS (in I/O
  operations per second) for storage system - provided as the theoretical
  maximum or the maximum observed IOPS value

* :pmix:attr:`PMIX_STORAGE_IOPS_CUR` (double) |mdash| Observed IOPS (in I/O
  operations per second) for storage system - provided as a recently observed
  IOPS value, with the exact measurement interval depending on the storage
  system and/or PMIx library implementation

* :pmix:attr:`PMIX_STORAGE_ACCESS_TYPE` (pmix_storage_access_type_t) |mdash|
  Qualifier describing the type of storage access to return information for
  (e.g., for qualifying :pmix:attr:`PMIX_STORAGE_BW_CUR`,
  :pmix:attr:`PMIX_STORAGE_IOPS_CUR`, or
  :pmix:attr:`PMIX_STORAGE_SUGGESTED_XFER_SIZE` attributes)
