.. _std-chap-intro:

Introduction
============

PMIx is an application programming interface standard that provides libraries
and programming models with portable and well-defined access to commonly needed
services in distributed and parallel computing systems. A typical example of
such a service is the portable and scalable exchange of network addresses to
establish communication channels between the processes of a parallel
application or service. As such, PMIx gives distributed system software
providers a better understanding of how programming models and libraries can
interface with and use system-level services. As a standard, PMIx provides APIs
that allow for portable access to these varied system software services and the
functionalities they offer. Although these services can be defined and
implemented directly by the system software components providing them, the
community represented by the ASC feels that the development of a shared
standard better serves the community. As a result, PMIx enables programming
languages and libraries to focus on their core competencies without having to
provide their own system-level services.


.. _std-chap-introduction-background:

Background
----------

The PMI has been used for quite some time as a means of exchanging wireup
information needed for inter-process communication. Two versions (PMI-1 and
PMI-2 ) have been released as part of the MPICH effort, with PMI-2
demonstrating better scaling properties than its PMI-1 predecessor.

PMI-1 and PMI-2 can be implemented using PMIx though PMIx is not a strict
superset of either. Since its introduction, PMIx has expanded on earlier PMI
efforts by providing an extended version of the PMI APIs which provide
necessary functionality for launching and managing parallel applications and
tools at scale.

The increase in adoption has motivated the creation of this document to
formally specify the intended behavior of the PMIx APIs.

More information about the PMIx standard and affiliated projects can be found
at the PMIx web site: https://pmix.org


.. _std-chap-intro-arch-overview:

PMIx Architecture Overview
--------------------------

The presentation of the PMIx APIs within this document makes some basic
assumptions about how these APIs are used and implemented. These assumptions
are generally made only to simplify the presentation and explain PMIx with the
expectation that most readers have similar concepts on how computing systems
are organized today. However, ultimately this document should only be assumed
to define a set of APIs.

A concept that is fundamental to PMIx is that a PMIx implementation might
operate primarily as a *messenger*, and not a *doer* |mdash| i.e., a PMIx
implementation might rely heavily or fully on other software components to
provide functionality . Since a PMIx implementation might only deliver requests
and responses to other software components, the API calls include ways to
provide arbitrary information to the backend components that actually implement
the functionality. Also, because PMIx implementations generally rely heavily on
other system software, a PMIx implementation might not be able to guarantee
that a feature is available on all platforms the implementation supports. These
aspects are discussed in detail in the remainder of this chapter.

.. _std-fig-roles:

.. figure:: /images/concepts/PMIxRoles.png
   :align: center

   PMIx-SMS Interactions

Fig. :ref:`std-fig-roles` shows a typical PMIx implementation in which the
application is built against a PMIx client library that contains the
client-side APIs, attribute definitions, and communication support for
interacting with the local PMIx server. PMIx clients are processes which are
started through the PMIx infrastructure, either by the PMIx implementation
directly or through a SMS component, and have registered as clients. A PMIx
client is created in such a way that the PMIx client library will be have
sufficient information available to authenticate with the PMIx server. The PMIx
server will have sufficient knowledge about the process which it created,
either directly or through other SMS, to authenticate the process and provide
information the process requests such as its identity and the identity of its
peers.

As clients invoke PMIx APIs, it is possible that some client requests can be
handled at the client level. Other requests might require communication with
the local PMIx server, which subsequently might request services from the host
SMS (represented here by a RM daemon). The interaction between the PMIx server
and SMS are achieved using callback functions registered during server
initialization. The host SMS can indicate its lack of support for any operation
by simply providing a *NULL* for the associated callback function, or can
create a function entry that returns *not supported* when called.

Recognizing the burden this places on SMS vendors, the PMIx community has
included interfaces by which the host SMS (containing the local PMIx service
instance) can request support from local SMS elements via the PMIx API. Once
the SMS has transferred the request to an appropriate location, a PMIx server
interface can be used to pass the request between SMS subsystems. For example,
a request for network traffic statistics can utilize the PMIx networking
abstractions to retrieve the information from the Fabric Manager. This reduces
the portability and interoperability issues between the individual subsystems
by transferring the burden of defining the interoperable interfaces from the
SMS subsystems to the PMIx community, which continues to work with those
providers to develop the necessary support.

Fig. :ref:`std-fig-roles` shows how tools can interact with the PMIx
architecture. Tools, whether standalone or embedded in job scripts, are an
exception to the normal client registration process. A process can register as
a tool, provided the PMIx client library has adequate rendezvous information to
connect to the appropriate PMIx server (either hosted on the local machine or
on a remote machine). This allows processes which were not created by the PMIx
infrastructure to request access to PMIx functionality.


.. _std-chap-intro-not-supported:

Portability of Functionality
----------------------------

It is difficult to define a portable API that will provide access to the many
and varied features underlying the operations for which PMIx provides access.
For example, the options and features provided to request the creation of new
processes varied dramatically between different systems existing at the time
PMIx was introduced. Many RMs provide rich interfaces to specify the resources
assigned to processes. As a result, PMIx is faced with the challenge of
attempting to meet the seamingly conflicting goals of creating an API which
allows access to these diverse features while being portable across a wide
range of existing software environments. In addition, the functionalities
required by different clients vary greatly. Producing a PMIx implementation
which can provide the needs of all possible clients on all of its target
systems could be so burdensome as to discourage PMIx implementations.

To help address this issue, the PMIx APIs are designed to allow resource
managers and other system management stack components to decide on support of a
particular function and allow client applications to query and adjust to the
level of support available. PMIx clients should be written to account for the
possibility that a PMIx API might return an error code indicating that the call
is not supported. The PMIx community continues to look at ways to assist SMS
implementers in their decisions on what functionality to support by
highlighting functions and attributes that are critical to basic application
execution (e.g., :ref:`PMIx_Get(3) <man3-PMIx_Get>`) for certain classes of
applications.


.. _std-chap-intro-attributes:

Attributes in PMIx
^^^^^^^^^^^^^^^^^^

An area where differences between support on different systems can be
challenging is regarding the attributes that provide information to the client
process and/or control the behavior of a PMIx API. Most PMIx API calls can
accept additional information or attributes specified in the form of key/value
pairs. These attributes provide information to the PMIx implementation that
influence the behavior of the API call. In addition to API calls being
optional, support for the individual attributes of an API call can vary between
systems or implementations.

An application can adapt to the attribute support on a particular system in one
of two ways. PMIx provides an API to enable an application to query the
attributes supported by a particular API (See
:ref:`std-chap-api-job-mgmt-queryattrs`). Through this API, the PMIx
implementation can provide detailed information about the attributes supported
on a system for each API call queried. Alternatively, the application can mark
attributes as required using a flag within the :ref:`pmix_info_t(5)
<man5-pmix_info_t>` (See :ref:`pmix_info_t(5) <man5-pmix_info_t>`). If the
required attribute is not available on the system or the desired value for the
attribute is not available, the call will return the error code for *not
supported*.

For example, the :pmix:attr:`PMIX_TIMEOUT` attribute can be used to specify the
time (in seconds) before the requested operation should time out. The intent of
this attribute is to allow the client to avoid "hanging" in a request that
takes longer than the client wishes to wait, or may never return (e.g., a
:ref:`PMIx_Fence(3) <man3-PMIx_Fence>` that a blocked participant never
enters).

The application can query the attribute support for :ref:`PMIx_Fence(3)
<man3-PMIx_Fence>` and search whether :pmix:attr:`PMIX_TIMEOUT` is listed as a
supported attribute. The application can also set the required flag in the
:ref:`pmix_info_t(5) <man5-pmix_info_t>` for that attribute when making the
:ref:`PMIx_Fence(3) <man3-PMIx_Fence>` call. This will return an error if this
attribute is not supported. If the required flag is not set, the library and
SMS host are allowed to treat the attribute as optional, ignoring it if support
is not available.

It is therefore critical that users and application implementers:

#. consider whether or not a given attribute is required, marking it
   accordingly; and

#. check the return status on all PMIx function calls to ensure support was
   present and that the request was accepted. Note that for non-blocking APIs,
   a return of ``PMIX_SUCCESS`` only indicates that the request had no obvious
   errors and is being processed – the eventual callback will return the status
   of the requested operation itself.

PMIx clients (e.g., tools, parallel programming libraries) may find that they
depend only on a small subset of interfaces and attributes to work correctly.
PMIx clients are strongly advised to define a document itemizing the PMIx
interfaces and associated attributes that are required for correct operation,
and are optional but recommended for full functionality. The PMIx standard
cannot define this list for all given PMIx clients, but such a list is valuable
to RMs desiring to support these clients.

A PMIx implementation may be able to support only a subset of the PMIx API and
attributes on a particular system due to either its own limitations or
limitations of the SMS with which it interfaces. A PMIx implemenation may also
provide additional attributes beyond those defined herein in order to allow
applications to access the full features of the underlying SMS. PMIx
implementations are strongly advised to document the PMIx interfaces and
associated attributes they support, with any annotations about behavior
limitations. The PMIx standard cannot define this support for implementations,
but such documentation is valuable to PMIx clients desiring to support a broad
range of systems.

While a PMIx library implementer, or an SMS component server, may choose to
support a particular PMIx API, they are not required to support every attribute
that might apply to it. This would pose a significant barrier to entry for an
implementer as there can be a broad range of applicable attributes to a given
API, at least some of which may rarely be used.

Note that an environment that does not include support for a particular
attribute/API pair is not "incomplete" or of lower quality than one that does
include that support. Vendors must decide where to invest their time based on
the needs of their target markets, and it is perfectly reasonable for them to
perform cost/benefit decisions when considering what functions and attributes
to support.

Attributes in this document are organized according to their primary usage,
either grouped with a specific API or included in an appropriate functional
chapter. Attributes in the PMIx Standard all start with ``"PMIX"`` in their
name, and many include a functional description as part of their name (e.g.,
the use of ``"PMIX_FABRIC_"`` at the beginning of fabric-specific attributes).
The PMIx Standard also defines an attribute that can be used to indicate that
an attribute variable has not yet been set:

* :pmix:attr:`PMIX_ATTR_UNDEF` (NULL) |mdash| A default attribute name
  signifying that the attribute field of a PMIx structure (e.g., a
  :ref:`pmix_info_t(5) <man5-pmix_info_t>`) has not yet been defined.


.. _std-chap-intro-roles:

PMIx Roles
^^^^^^^^^^

The role of a PMIx process in the PMIx universe is grouped into one of three
categories based on how it operates in the PMIx environment namely as a
*client*, *server*, or *tool*. As a result, there are three corresponding
groupings of APIs each with their own initialization and finalization
functions. If a process initializes as either a *server* or a *tool* that
process may also access all of the *client* APIs.

A process operating as a :term:`client` is connected to the PMIx server
instance within an RM when the client calls the client PMIx initialization
routine. The :term:`client` is typically started directly or indirectly (for
example, by an intermediate script) by that RM. Additionally, a :term:`client`
may be started directly by the user and then connect to an RM which is
typically referred to as a *singleton* launch. A process operating as a
*server* is responsible for starting client processes and coordinating with
other server and tool processes in the same PMIx universe. Often processes
operating as a *server* are part of the RM infrastructure. A process operating
as a *tool* is started independently (e.g., via fork/exec) or by the RM and
will connect to a PMIx *server* to interact with the processes in the PMIx
universe. An example of a *tool* process is a parallel debugger that will
connect to the server to assist with attaching to a set of client processes.

PMIx serves as a conduit between processes acting in these three different
roles. As such, an API is often described by how it interacts with processes
operating in other roles in the PMIx universe.

.. admonition:: Implementation note

   A PMIx implementation may support all or a subset of the API role groupings
   defined in the standard. A common nomenclature is defined here to aid in
   identifying levels of conformance of an implementation.

   Note that it would not make sense for an implementation to exclude the
   *client* interfaces from their implementation since they are also used by
   the *server* and *tool* roles. Therefore the *client* interfaces represent
   the minimal set of required functionality for PMIx compliance.

   A PMIx implementation that supports only the *client* APIs is said to be
   *client-role PMIx standard compliant*. Similarly, a PMIx implementation that
   only supports the *client* and *tool* APIs is said to be *client-role and
   tool-role PMIx standard compliant*. Finally, a PMIx implementation that only
   supports the *client* and *server* APIs is said to be *client-role and
   server-role PMIx standard compliant*.

   A PMIx implementation that supports all three sets of the API role groupings
   is said to be *client-role, server-role, and tool-role PMIx standard
   compliant*. These *client-role,server-role, and tool-role PMIx standard
   compliant* implementations have the advantage of being able to support a
   broad set of PMIx consumers in the different roles.


.. _std-chap-intro-abi:

Application Binary Interface (ABI)
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

An API defines how data types, data structures, and functions are represented
in source code. An ABI defines how data types, data structures, and functions
are represented in machine code for a given system making it platform-specific.
An important aspect of an ABI is the size, layout, and alignment of data
structures. A stable ABI may allow a program compiled with one implementation
of the PMIx Standard to run with a different implementation of the PMIx
Standard as long as both implementations adhere to the same ABI.

The PMIx Standard strives to maintain a stable ABI to support applications and
tools that rely on more than one implementation of the PMIx Standard. To
facilitate such interoperability the PMIx ASC maintains a set of standardized
headers that are versioned with the PMIx Standard that applications and tools
can reference (PMIx Headers for ABI Compatibility
https://github.com/pmix/pmix-abi).

In recognition that there are circumstances where the ABI needs to be modified
this section defines some guidance for making such modifications. Additions to
the PMIx interface can occur without breaking ABI compatibility. Deprecating
portions of the PMIx interface does not break ABI compatibility but serves as a
warning that the ABI may be impacted in the future. Removing portions of the
PMIx interface does break ABI compatibility. Modifications to the existing PMIx
interface do break ABI compatibility.

The PMIx ABI is comprised of the following:

* Function signatures

* Constants and their values

* Structures and their membership (including field position)

* Attributes that are required to be implemented and their string
  representation

The ASC prohibits data structure and function signature changes that break the
ABI (e.g., modifications to data structure member alignment and/or size). It is
preferred that the authors create a new data structure or function and
duplicate all impacted PMIx interfaces.

.. admonition:: Rationale

   Breaking the ABI of data structures and function signatures while using the
   same name prevents a PMIx implementation from supporting backward compatible
   and cross-version compatible PMIx libraries.

The value associated with attributes and constants are part of an API and not
part of a *Linker ABI*. The PMIx Standard defines a *Build ABI* where the value
associated with PMIx attributes and constants can be assumed based on the ABI
version.

The PMIx Standard ABI is defined by a set of ASC maintained headers. The
instantiation of the PMIx Standard ABI in binary form is platform-specific. The
PMIx Standard and PMIx implementations must take care with data structures
(e.g., :ref:`pmix_value_t(5) <man5-pmix_value_t>`) to ensure that the offset
and size of members within the structure along with the size of the structure
itself remain stable for a given platform.


.. _std-chap-intro-abi-versioning:

PMIx ABI Versioning
~~~~~~~~~~~~~~~~~~~

The PMIx Standard ABI is defined in two parts. The *PMIx Standard Stable ABI*
represents the Stable PMIx Standard elements (see the PMIx Governance
document). The *PMIx Standard Provisional ABI* represents the Provisional PMIx
Standard elements (see the PMIx Governance document).

Both the Stable ABI and Provisional ABI are versioned with two increasing
numbers:

* ``MAJOR`` incremented when the ABI changed in a backward-incompatible manner.

* ``MINOR`` incremented when functionality is added to the ABI in a
  backward-compatible manner.

The PMIx Standard ABI version numbers largely follow the Semantic Versioning
2.0.0 specification (Semantic Versioning https://semver.org/spec/v2.0.0.html).
However, a PMIx implementation may use a different version numbering technique
for the objects associated with that implementation.


.. _std-chap-intro-abi-linkervbuild:

Linker versus Build ABI
~~~~~~~~~~~~~~~~~~~~~~~

The software development community often discusses ABI in two different ways,
that of a *Linker ABI* and of a *Build ABI*.

A *Linker ABI* defines a stable set of symbols (i.e., functions) against which
a compiler will attempt to link the binary. The Linker ABI does not specify
constant values or macro definitions leaving those to individual
implementations to define. If Library A version ``1`` and Library A version
``2`` are Linker ABI compatible then a program that is compiled against Library
A version ``1`` can link against Library A version ``2``. Note that the reverse
is not necessarily true as Library A version ``2`` may define additional
symbols not included in Library A version ``1``. An indication of this
compatibility is useful when upgrading a library package on a system. Often
libraries rely on Semantic Versioning (Semantic Versioning https://semver.org/)
to signify breaks in the Linker ABI between versions of the library.

A *Build ABI* defines the full set of symbols, constants, and macros used by a
compiler to generate the resulting binary. If Library A and Library B are Build
ABI compatible then a program compiled against Library A will work when linked
with Library B.

The PMIx Standard defines a Build ABI in the PMIx Standard ABI repository (PMIx
Headers for ABI Compatibility https://github.com/pmix/pmix-abi). Any program
built against the headers defined in the PMIx Standard ABI version ``X.Y`` will
work with any PMIx implementation that is ABI compatible with version ``X.Y``.
Note that the PMIx implementation may include additional items beyond the PMIX
Standard ABI at version ``X.Y`` and still report being PMIx Standard version
``X.Y`` compliant.
