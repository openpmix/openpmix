.. _std-chap-api-fabric:

Fabric Support Definitions
==========================

As the drive for performance continues, interest has grown in scheduling
algorithms that take into account network locality of the allocated resources
and in optimizing collective communication patterns by structuring them to
follow fabric topology. In addition, concerns over the time required to
initiate execution of parallel applications and enable communication across
them have grown as the size of those applications extends into the hundreds of
thousands of individual processes spanning tens of thousands of nodes.

PMIx supports the communication part of these efforts by defining data types
and attributes by which fabric endpoints and coordinates for processes and
devices can be obtained from the host environment. When used in conjunction
with other PMIx methods described in Chapter :ref:`std-chap-api-server`, this
results in the ability of a process to obtain the fabric endpoint and
coordinate of all other processes without incurring additional overhead
associated with a global exchange of that information. This includes:

* Defining several interfaces specifically intended to support WLMs by
  providing access to information of potential use to scheduling algorithms -
  e.g., information on communication costs between different points on the
  fabric.

* Supporting hierarchical collective operations by providing the fabric
  coordinates for all devices on participating nodes as well as a list of the
  peers sharing each fabric switch. This enables one, for example, to aggregate
  the contribution from all processes on a node, then again across all nodes on
  a common switch, and finally across all switches based on detailed knowledge
  of the fabric location of each participant.

* Enabling the ":term:`instant on`" paradigm to mitigate the scalable launch
  problem by providing each process with a rich set of information about the
  environment and the application, including everything required for
  communication between peers within the application, at time of process start
  of execution.

Meeting these needs in the case where only a single fabric device exists on
each node is relatively straightforward - PMIx and the host environment provide
a single endpoint for each process plus a coordinate for the device on each
node, and there is no uncertainty regarding the endpoint each process will use.
Extending this to the multiple device per node case is more difficult as the
choice of endpoint by any given process cannot be known in advance, and
questions arise regarding reachability between devices on different nodes.
Resolving these ambiguities without requiring a global operation requires that
PMIx provide both (a) an endpoint for each application process on each of its
local devices; and (b) the fabric coordinates of all remote and local devices
on participating nodes. It also requires that each process open all of its
assigned endpoints as the endpoint selected for contact by a remote peer cannot
be known in advance.

While these steps ensure the ability of a process to connect to a remote peer,
it leaves unanswered the question of selecting the *preferred* device for that
communication. If multiple devices are present on a node, then the application
can benefit from having each process utilize its "closest" fabric device (i.e.,
the device that minimizes the communication distance between the process'
location and that device) for messaging operations. In some cases, messaging
libraries prefer to also retain the ability to use non-nearest devices,
prioritizing the devices based on distance to support multi-device operations
(e.g., for large message transmission in parallel).

PMIx supports this requirement by providing the array of process-to-device
distance information for each process and local fabric device at start of
execution. Both minimum and maximum distances are provided since a single
process can occupy multiple processor locations. In addition, since processes
can relocate themselves by changing their processor bindings, PMIx provides an
API that allows the process to dynamically request an update to its distance
array.

However, while these measures assist a process in selecting its own best
endpoint, they do not resolve the uncertainty over the choice of preferred
device by a remote peer. There are two methods by which this ambiguity can be
resolved:

#. A process can select a remote endpoint to use based on its own preferred
   device and reachability of the peer's remote devices. Once the initial
   connection has been made, the two processes can exchange information and
   mutually determine their desired communication path going forward.

#. The application can use knowledge of both the local and remote distance
   arrays to compute the best communication path and establish that connection.
   In some instances (e.g., a homogeneous system), a PMIx server may provide
   distance information for both local and remote devices. Alternatively, when
   this isn't available, an application can opt to collect the information
   using the :pmix:attr:`PMIX_COLLECT_GENERATED_JOB_INFO` with the
   :ref:`PMIx_Fence(3) <man3-PMIx_Fence>` API, or can obtain it on a one
   peer-at-a-time basis using the :ref:`PMIx_Get(3) <man3-PMIx_Get>` API on
   systems where the host environment supports the *Direct Modex* operation.

Information on fabric coordinates, endpoints, and device distances are provided
as *reserved keys* as detailed in Chapter :ref:`std-chap-api-rsvd-keys` - i.e.,
they are to be available at client start of execution and are subject to the
retrieval rules of Section :ref:`std-chap-api-rsvd-keys-retrules`. Examples for
retrieving fabric-related information include retrieval of:

* An array of information on fabric devices for a node by passing
  :pmix:attr:`PMIX_FABRIC_DEVICES` as the key to :ref:`PMIx_Get(3)
  <man3-PMIx_Get>` along with the :pmix:attr:`PMIX_HOSTNAME` of the node as a
  directive

* An array of information on a specific fabric device by passing
  :pmix:attr:`PMIX_FABRIC_DEVICE` as the key to :ref:`PMIx_Get(3)
  <man3-PMIx_Get>` along with the :pmix:attr:`PMIX_DEVICE_ID` of the device as
  a directive

* An array of information on a specific fabric device by passing
  :pmix:attr:`PMIX_FABRIC_DEVICE` as the key to :ref:`PMIx_Get(3)
  <man3-PMIx_Get>` along with both :pmix:attr:`PMIX_FABRIC_DEVICE_NAME` of the
  device and the :pmix:attr:`PMIX_HOSTNAME` of the node as directives

When requesting data on a device, returned data must include at least the
following attributes:

* :pmix:attr:`PMIX_HOSTNAME` (char\*) |mdash| The :pmix:attr:`PMIX_NODEID` may
  be returned in its place, or in addition to the hostname.

* :pmix:attr:`PMIX_DEVICE_ID` (string) |mdash| System-wide UUID or node-local
  OS name of a particular device.

* :pmix:attr:`PMIX_FABRIC_DEVICE_NAME` (string) |mdash| The operating system
  name associated with the device. This may be a logical fabric interface name
  (e.g. "eth0" or "eno1") or an absolute filename.

* :pmix:attr:`PMIX_FABRIC_DEVICE_VENDOR` (string) |mdash| Indicates the name of
  the vendor that distributes the device.

* :pmix:attr:`PMIX_FABRIC_DEVICE_BUS_TYPE` (string) |mdash| The type of bus to
  which the device is attached (e.g., "PCI", "GEN-Z").

* :pmix:attr:`PMIX_FABRIC_DEVICE_PCI_DEVID` (string) |mdash| This item should
  be included if the device bus type is PCI - the equivalent should be provided
  for any other bus type.

The returned array may optionally contain one or more of the following in
addition to the above list:

* :pmix:attr:`PMIX_FABRIC_DEVICE_INDEX` (uint32_t) |mdash| Index of the device
  within an associated communication cost matrix.

* :pmix:attr:`PMIX_FABRIC_DEVICE_VENDORID` (string) |mdash| This is a
  vendor-provided identifier for the device or product.

* :pmix:attr:`PMIX_FABRIC_DEVICE_DRIVER` (string) |mdash| The name of the
  driver associated with the device.

* :pmix:attr:`PMIX_FABRIC_DEVICE_FIRMWARE` (string) |mdash| The device’s
  firmware version.

* :pmix:attr:`PMIX_FABRIC_DEVICE_ADDRESS` (string) |mdash| The primary
  link-level address associated with the device, such as a MAC address. If
  multiple addresses are available, only one will be reported.

* :pmix:attr:`PMIX_FABRIC_DEVICE_COORDINATES` (pmix_geometry_t) |mdash| The
  :ref:`pmix_geometry_t(5) <man5-pmix_geometry_t>` fabric coordinates for the
  device, including values for all supported coordinate views.

* :pmix:attr:`PMIX_FABRIC_DEVICE_MTU` (size_t) |mdash| The maximum transfer
  unit of link level frames or packets, in bytes.

* :pmix:attr:`PMIX_FABRIC_DEVICE_SPEED` (size_t) |mdash| The active link data
  rate, given in bits per second.

* :pmix:attr:`PMIX_FABRIC_DEVICE_STATE` (pmix_link_state_t) |mdash| The last
  available physical port state for the specified device. Possible values are
  ``PMIX_LINK_STATE_UNKNOWN``, ``PMIX_LINK_DOWN``, and ``PMIX_LINK_UP``, to
  indicate if the port state is unknown or not applicable (unknown), inactive
  (down), or active (up).

* :pmix:attr:`PMIX_FABRIC_DEVICE_TYPE` (string) |mdash| Specifies the type of
  fabric interface currently active on the device, such as Ethernet or
  InfiniBand.

The remainder of this chapter details the events, data types, attributes, and
APIs associated with fabric-related operations.


.. _std-api-sched-consts:

Fabric Support Events
---------------------

The following events are defined for use in fabric-related operations.

* ``PMIX_FABRIC_UPDATE_PENDING`` (-176) |mdash| The PMIx server library has
  been alerted to a change in the fabric that requires updating of one or more
  registered :ref:`pmix_fabric_t(5) <man5-pmix_fabric_t>` objects.

* ``PMIX_FABRIC_UPDATED`` (-175) |mdash| The PMIx server library has completed
  updating the entries of all affected :ref:`pmix_fabric_t(5)
  <man5-pmix_fabric_t>` objects registered with the library. Access to the
  entries of those objects may now resume.

* ``PMIX_FABRIC_UPDATE_ENDPOINTS`` (-113) |mdash| Endpoint assignments have
  been updated, usually in response to migration or restart of a process.
  Clients should use :ref:`PMIx_Get(3) <man3-PMIx_Get>` to update any
  internally cached connections.

Fabric Support Datatypes
------------------------

Several datatype definitions have been created to support fabric-related
operations and information.

Fabric Endpoint Structure
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_endpoint_t(5) <man5-pmix_endpoint_t>`.

Fabric endpoint support macros
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIX_ENDPOINT_STATIC_INIT <man5-pmix_endpoint_t>`.

Fabric endpoint support functions
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Endpoint_construct(3) <man3-PMIx_Endpoint_construct>`, :ref:`PMIx_Endpoint_destruct(3) <man3-PMIx_Endpoint_destruct>`, :ref:`PMIx_Endpoint_create(3) <man3-PMIx_Endpoint_create>`, :ref:`PMIx_Endpoint_free(3) <man3-PMIx_Endpoint_free>`.

Fabric Coordinate Structure
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_coord_t(5) <man5-pmix_coord_t>`.

Fabric coordinate support macros
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIX_COORD_STATIC_INIT <man5-pmix_coord_t>`.

Fabric coordinate support functions
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Coord_construct(3) <man3-PMIx_Coord_construct>`, :ref:`PMIx_Coord_destruct(3) <man3-PMIx_Coord_destruct>`, :ref:`PMIx_Coord_create(3) <man3-PMIx_Coord_create>`, :ref:`PMIx_Coord_free(3) <man3-PMIx_Coord_free>`.

Fabric Geometry Structure
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_geometry_t(5) <man5-pmix_geometry_t>`.

Fabric geometry support macros
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIX_GEOMETRY_STATIC_INIT <man5-pmix_geometry_t>`.

Fabric geometry support functions
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Geometry_construct(3) <man3-PMIx_Geometry_construct>`, :ref:`PMIx_Geometry_destruct(3) <man3-PMIx_Geometry_destruct>`, :ref:`PMIx_Geometry_create(3) <man3-PMIx_Geometry_create>`, :ref:`PMIx_Geometry_free(3) <man3-PMIx_Geometry_free>`.

Fabric Coordinate Views
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_coord_view_t(5) <man5-pmix_coord_view_t>`.

Fabric Link State
^^^^^^^^^^^^^^^^^

See :ref:`pmix_link_state_t(5) <man5-pmix_link_state_t>`.

Fabric Operation Constants
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_fabric_operation_t(5) <man5-pmix_fabric_operation_t>`.

Fabric registration structure
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_fabric_t(5) <man5-pmix_fabric_t>`.


.. _std-api-fabric-attrs:

Fabric Support Attributes
-------------------------

The following attribute is used by the PMIx server library supporting the
system's WLM to indicate that it wants access to the fabric support functions:

* :pmix:attr:`PMIX_SERVER_SCHEDULER` (bool) |mdash| Server is supporting system
  scheduler and desires access to appropriate WLM-supporting features.
  Indicates that the library is to be initialized for scheduler support.

The following attributes may be returned in response to fabric-specific APIs or
queries (e.g., :ref:`PMIx_Get(3) <man3-PMIx_Get>` or :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>`). These attributes are not related to a specific *data
realm* (as described in Section :ref:`std-api-struct-attributes-retrieval`) -
the :ref:`PMIx_Get(3) <man3-PMIx_Get>` function shall therefore ignore the
value in its ``proc`` process identifier argument when retrieving these values.

* :pmix:attr:`PMIX_FABRIC_COST_MATRIX` (pointer) |mdash| Pointer to a
  two-dimensional square array of point-to-point relative communication costs
  expressed as ``uint16_t`` values.

* :pmix:attr:`PMIX_FABRIC_GROUPS` (string) |mdash| A string delineating the
  group membership of nodes in the overall system, where each fabric group
  consists of the group number followed by a colon and a comma-delimited list
  of nodes in that group, with the groups delimited by semi-colons (e.g.,
  ``0:node000,node002,node004,node006; 1:node001,node003, node005,node007``)

* :pmix:attr:`PMIX_FABRIC_PLANE` (string) |mdash| ID string of a fabric plane
  (e.g., CIDR for Ethernet). When used as a modifier in a request for
  information, specifies the plane whose information is to be returned. When
  used directly as a key in a request, returns a :ref:`pmix_data_array_t(5)
  <man5-pmix_data_array_t>` of string identifiers for all fabric planes in the
  overall system.

* :pmix:attr:`PMIX_FABRIC_SWITCH` (string) |mdash| ID string of a fabric
  switch. When used as a modifier in a request for information, specifies the
  switch whose information is to be returned. When used directly as a key in a
  request, returns a :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` of
  string identifiers for all fabric switches in the overall system.

The following attributes may be returned in response to queries (e.g.,
:ref:`PMIx_Get(3) <man3-PMIx_Get>` or :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>`). A qualifier (e.g., :pmix:attr:`PMIX_FABRIC_INDEX`)
identifying the fabric whose value is being referenced must be provided for
queries on systems supporting more than one fabric when values for the
non-default fabric are requested. These attributes are not related to a
specific *data realm* (as described in Section
:ref:`std-api-struct-attributes-retrieval`) - the :ref:`PMIx_Get(3)
<man3-PMIx_Get>` function shall therefore ignore the value in its ``proc``
process identifier argument when retrieving these values.

* :pmix:attr:`PMIX_FABRIC_VENDOR` (string) |mdash| Name of the vendor (e.g.,
  Amazon, Mellanox, HPE, Intel) for the specified fabric.

* :pmix:attr:`PMIX_FABRIC_IDENTIFIER` (string) |mdash| An identifier for the
  specified fabric (e.g., MgmtEthernet, Slingshot-11, OmniPath-1).

* :pmix:attr:`PMIX_FABRIC_INDEX` (size_t) |mdash| The index of the fabric as
  returned in :ref:`pmix_fabric_t(5) <man5-pmix_fabric_t>`.

* :pmix:attr:`PMIX_FABRIC_NUM_DEVICES` (size_t) |mdash| Total number of fabric
  devices in the overall system - corresponds to the number of rows or columns
  in the cost matrix.

* :pmix:attr:`PMIX_FABRIC_DIMS` (uint32_t) |mdash| Number of dimensions in the
  specified fabric plane/view. If no plane is specified in a request, then the
  dimensions of all planes in the overall system will be returned as a
  :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` containing an array of
  ``uint32_t`` values. Default is to provide dimensions in *logical* view.

* :pmix:attr:`PMIX_FABRIC_SHAPE` (pmix_data_array_t\*) |mdash| The size of each
  dimension in the specified fabric plane/view, returned in a
  :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` containing an array of
  ``uint32_t`` values. The size is defined as the number of elements present in
  that dimension - e.g., the number of devices in one dimension of a physical
  view of a fabric plane. If no plane is specified, then the shape of each
  plane in the overall system will be returned in a :ref:`pmix_data_array_t(5)
  <man5-pmix_data_array_t>` array where each element is itself a two-element
  array containing the :pmix:attr:`PMIX_FABRIC_PLANE` followed by that plane's
  fabric shape. Default is to provide the shape in *logical* view.

* :pmix:attr:`PMIX_FABRIC_SHAPE_STRING` (string) |mdash| Network shape
  expressed as a string (e.g., ``"10x12x2"``). If no plane is specified, then
  the shape of each plane in the overall system will be returned in a
  :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` array where each element
  is itself a two-element array containing the :pmix:attr:`PMIX_FABRIC_PLANE`
  followed by that plane's fabric shape string. Default is to provide the shape
  in *logical* view.

The following attributes are related to the *node realm* (as described in
Section :ref:`std-chap-api-rsvd-keys-nrealm`) and are retrieved according to
those rules.

* :pmix:attr:`PMIX_FABRIC_DEVICES` (pmix_data_array_t) |mdash| Array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` containing information for all
  devices on the specified node. Each element of the array will contain a
  :pmix:attr:`PMIX_FABRIC_DEVICE` entry, which in turn will contain an array of
  information on a given device.

* :pmix:attr:`PMIX_FABRIC_COORDINATES` (pmix_data_array_t) |mdash| Array of
  :ref:`pmix_geometry_t(5) <man5-pmix_geometry_t>` fabric coordinates for
  devices on the specified node. The array will contain the coordinates of all
  devices on the node, including values for all supported coordinate views. The
  information for devices on the local node shall be provided if the node is
  not specified in the request.

* :pmix:attr:`PMIX_FABRIC_DEVICE` (pmix_data_array_t) |mdash| An array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` describing a particular fabric
  device using one or more of the attributes defined below. The first element
  in the array shall be the :pmix:attr:`PMIX_DEVICE_ID` of the device.

* :pmix:attr:`PMIX_FABRIC_DEVICE_INDEX` (uint32_t) |mdash| Index of the device
  within an associated communication cost matrix.

* :pmix:attr:`PMIX_FABRIC_DEVICE_NAME` (string) |mdash| The operating system
  name associated with the device. This may be a logical fabric interface name
  (e.g. "eth0" or "eno1") or an absolute filename.

* :pmix:attr:`PMIX_FABRIC_DEVICE_VENDOR` (string) |mdash| Indicates the name of
  the vendor that distributes the device.

* :pmix:attr:`PMIX_FABRIC_DEVICE_BUS_TYPE` (string) |mdash| The type of bus to
  which the device is attached (e.g., "PCI", "GEN-Z").

* :pmix:attr:`PMIX_FABRIC_DEVICE_VENDORID` (string) |mdash| This is a
  vendor-provided identifier for the device or product.

* :pmix:attr:`PMIX_FABRIC_DEVICE_DRIVER` (string) |mdash| The name of the
  driver associated with the device.

* :pmix:attr:`PMIX_FABRIC_DEVICE_FIRMWARE` (string) |mdash| The device’s
  firmware version.

* :pmix:attr:`PMIX_FABRIC_DEVICE_ADDRESS` (string) |mdash| The primary
  link-level address associated with the device, such as a MAC address. If
  multiple addresses are available, only one will be reported.

* :pmix:attr:`PMIX_FABRIC_DEVICE_COORDINATES` (pmix_geometry_t) |mdash| The
  :ref:`pmix_geometry_t(5) <man5-pmix_geometry_t>` fabric coordinates for the
  device, including values for all supported coordinate views.

* :pmix:attr:`PMIX_FABRIC_DEVICE_MTU` (size_t) |mdash| The maximum transfer
  unit of link level frames or packets, in bytes.

* :pmix:attr:`PMIX_FABRIC_DEVICE_SPEED` (size_t) |mdash| The active link data
  rate, given in bits per second.

* :pmix:attr:`PMIX_FABRIC_DEVICE_STATE` (pmix_link_state_t) |mdash| The last
  available physical port state for the specified device. Possible values are
  ``PMIX_LINK_STATE_UNKNOWN``, ``PMIX_LINK_DOWN``, and ``PMIX_LINK_UP``, to
  indicate if the port state is unknown or not applicable (unknown), inactive
  (down), or active (up).

* :pmix:attr:`PMIX_FABRIC_DEVICE_TYPE` (string) |mdash| Specifies the type of
  fabric interface currently active on the device, such as Ethernet or
  InfiniBand.

* :pmix:attr:`PMIX_FABRIC_DEVICE_PCI_DEVID` (string) |mdash| A node-level
  unique identifier for a PCI device. Provided only if the device is located on
  a PCI bus. The identifier is constructed as a four-part tuple delimited by
  colons comprised of the PCI 16-bit domain, 8-bit bus, 8-bit device, and 8-bit
  function IDs, each expressed in zero-extended hexadecimal form. Thus, an
  example identifier might be "abc1:0f:23:01". The combination of node
  identifier (:pmix:attr:`PMIX_HOSTNAME` or :pmix:attr:`PMIX_NODEID`) and
  :pmix:attr:`PMIX_FABRIC_DEVICE_PCI_DEVID` shall be unique within the overall
  system.

The following attributes are related to the *process realm* (as described in
Section :ref:`std-chap-api-rsvd-keys-prealm`) and are retrieved according to
those rules.

* :pmix:attr:`PMIX_FABRIC_ENDPT` (pmix_data_array_t) |mdash| Fabric endpoints
  for a specified process. As multiple endpoints may be assigned to a given
  process (e.g., in the case where multiple devices are associated with a
  package to which the process is bound), the returned values will be provided
  in a :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` of
  :ref:`pmix_endpoint_t(5) <man5-pmix_endpoint_t>` elements.

The following attributes are related to the *job realm* (as described in
Section :ref:`std-chap-api-rsvd-keys-jrealm`) and are retrieved according to
those rules. Note that distances to fabric devices are retrieved using the
:pmix:attr:`PMIX_DEVICE_DISTANCES` key with the appropriate
:ref:`pmix_device_type_t(5) <man5-pmix_device_type_t>` qualifier.

* :pmix:attr:`PMIX_SWITCH_PEERS` (pmix_data_array_t) |mdash| Peer ranks that
  share the same switch as the process specified in the call to
  :ref:`PMIx_Get(3) <man3-PMIx_Get>`. Returns a :ref:`pmix_data_array_t(5)
  <man5-pmix_data_array_t>` array of :ref:`pmix_info_t(5) <man5-pmix_info_t>`
  results, each element containing the :pmix:attr:`PMIX_SWITCH_PEERS` key with
  a three-element :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` containing the
  :pmix:attr:`PMIX_DEVICE_ID` of the local fabric device, the
  :pmix:attr:`PMIX_FABRIC_SWITCH` identifying the switch to which it is
  connected, and a comma-delimited string of peer ranks sharing the switch to
  which that device is connected.

Fabric Support Functions
------------------------

The following APIs allow the WLM to request specific services from the fabric
subsystem via the PMIx library.

.. admonition:: Advice to host environments

   Due to their high cost in terms of execution, memory consumption, and
   interactions with other SMS components (e.g., a fabric manager), it is
   strongly advised that the underlying implementation of these APIs be
   restricted to a single PMIx server in a system that is supporting the SMS
   component responsible for the scheduling of allocations (i.e., the system
   :term:`scheduler`). The :pmix:attr:`PMIX_SERVER_SCHEDULER` attribute can be
   used for this purpose to control the execution path. Clients, tools, and
   other servers utilizing these functions are advised to have their requests
   forwarded to the server supporting the scheduler using the
   :ref:`pmix_server_fabric_fn_t <man5-pmix_server_module_t>` server module
   function, as needed.

``PMIx_Fabric_register``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Fabric_register(3) <man3-PMIx_Fabric_register>`.

``PMIx_Fabric_register_nb``
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Fabric_register_nb(3) <man3-PMIx_Fabric_register>`.

``PMIx_Fabric_update``
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Fabric_update(3) <man3-PMIx_Fabric_update>`.

``PMIx_Fabric_update_nb``
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Fabric_update_nb(3) <man3-PMIx_Fabric_update>`.

``PMIx_Fabric_deregister``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Fabric_deregister(3) <man3-PMIx_Fabric_deregister>`.

``PMIx_Fabric_deregister_nb``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Fabric_deregister_nb(3) <man3-PMIx_Fabric_deregister>`.
