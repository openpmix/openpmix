.. _std-chap-terms:

PMIx terms and conventions
==========================

PMIx makes widespread use of key-value *attributes* to add flexibility to
the functionality expressed in its APIs: nearly every API takes an array
of attributes that customize its behavior. This lets the behavior of an
API grow as new needs emerge without altering it or creating new variants
of it, and gives researchers a way to explore new approaches to an
operation without modifying the API itself.

In the interest of long-term backward compatibility, PMIx does not offer
large numbers of APIs that each focus on a narrow scope of functionality.
It instead relies on a smaller number of generic APIs whose behavior is
"tuned" by arrays of attributes. Most changes to PMIx therefore consist of
new attributes, together with a description of the APIs they apply to and
their effect when used with them. Every attribute is listed in
:ref:`pmix_attributes(5) <man5-pmix_attributes>`.


Terminology
-----------

.. glossary::

   session
      A set of resources assigned by the WLM and reserved for one or more
      users. A session is identified by a *session ID* that is unique
      within the scope of the governing WLMs. Historically, HPC sessions
      have consisted of a static allocation of resources |mdash| a block
      of resources assigned to a user in response to a specific request
      and managed as a unified collection. This is changing in response to
      the growing use of dynamic programming models that require
      on-the-fly allocation and release of system resources. Accordingly,
      a session in PMIx is a potentially dynamic entity, perhaps comprised
      of resources accumulated as a result of multiple allocation requests
      that are managed as a single unit by the WLM.

   job
      A set of one or more :term:`applications <application>` executed as
      a single invocation by the user within a :term:`session`, with a
      unique identifier, the *job ID*, assigned by the RM or launcher. For
      example, the command line ``mpiexec -n 1 app1 : -n 2 app2``
      generates a single MPMD job containing two applications. A user may
      execute multiple jobs within a given session, either sequentially or
      concurrently.

   namespace
      A character string assigned by the RM to a :term:`job`. All
      applications executed as part of that job share the same namespace.
      The namespace assigned to each job must be unique within the scope of
      the governing RM, and is often a string representation of the
      numerical job ID. The terms *namespace* and *job* are used
      interchangeably throughout this documentation.

   application
      A set of identical, but not necessarily unique, execution contexts
      within a :term:`job`.

   process
      For ease of presentation, an operating system process, also
      commonly referred to as a *heavyweight* process. A process is often
      comprised of multiple *lightweight threads*, commonly known simply as
      *threads*. PMIx does not, however, restrict the term to a particular
      concept or implementation.

   client
      A process that was registered with the PMIx server before being
      started, and that connects to that server via
      :ref:`PMIx_Init(3) <man3-PMIx_Init>` using its assigned namespace
      and rank. The information required to connect to the server is
      provided to the process when it starts.

   tool
      A process that may or may not have been registered with the PMIx
      server before being started, and that initializes using
      :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`.

   clone
      A process that was started directly by a PMIx :term:`client`
      (e.g., using *fork/exec*) and calls
      :ref:`PMIx_Init(3) <man3-PMIx_Init>`, thus connecting to its local
      PMIx server using the same namespace and rank as its parent process.

   rank
      The numerical location (starting from zero) of a process within a
      defined scope. Thus *job rank* is the rank of a process within its
      :term:`job` and is synonymous with its unqualified rank, while
      *application rank* is the rank of that process within its
      :term:`application`.

   peer
      Another process within the same :term:`job`.

   workflow
      An orchestrated execution plan, typically involving multiple
      :term:`jobs <job>`, carried out under the control of a *workflow
      manager*. An example workflow might first execute a computational
      job to generate the flow of liquid through a complex cavity,
      followed by a visualization job that takes the output of the first
      job as its input to produce an image.

   scheduler
      The component of the SMS responsible for scheduling resource
      allocations. It is also generally referred to as the *system
      workload manager*, and the acronym *WLM* is used interchangeably
      with *scheduler* in this documentation.

   resource manager
   RM
      Used in a generic sense for the subsystem that hosts the PMIx server
      library. This could be a vendor-supplied resource manager or a
      third-party agent such as a programming model's runtime library.

   host environment
      Used interchangeably with :term:`resource manager` for the process
      hosting the PMIx server library.

   node
      A single operating system instance. A node may encompass one or more
      physical objects.

   package
      A single object that is either soldered or connected to a printed
      circuit board via a mechanical socket. Packages may contain multiple
      chips that include (but are not limited to) processing units,
      memory, and peripheral interfaces.

   processing unit
   PU
      The electronic circuitry within a computer that executes
      instructions. Depending upon architecture and configuration
      settings, it may consist of a single hardware thread or multiple
      hardware threads collectively organized as a *core*.

   fabric
      Used in a generic sense for the networks within the system,
      regardless of speed or protocol. The term *network* is used
      interchangeably with *fabric*.

   fabric device
      An operating system fabric interface, which may be physical or
      virtual. The term *NIC* is used interchangeably with *fabric
      device*.

   fabric plane
      A collection of :term:`fabric devices <fabric device>` in a common
      logical or physical configuration. Fabric planes are often
      implemented in HPC clusters as separate overlay or physical networks
      controlled by a dedicated fabric manager.

   attribute
      A key-value pair comprised of a string key (represented by a
      :ref:`pmix_key_t(5) <man5-pmix_key_t>` structure) and an associated
      value of a PMIx data type (e.g., boolean, integer, or a more complex
      PMIx structure). Attributes are used both as directives when passed
      as qualifiers to APIs (e.g., in a
      :ref:`pmix_info_t(5) <man5-pmix_info_t>` array), and to identify
      the contents of information (e.g., to specify that the
      :ref:`pmix_value_t(5) <man5-pmix_value_t>` in a ``pmix_info_t``
      holds the :pmix:attr:`PMIX_UNIV_SIZE`). Every attribute is listed
      in :ref:`pmix_attributes(5) <man5-pmix_attributes>`.

   key
      The string component of a defined :term:`attribute`. A key is passed
      to an API (e.g., :ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>`
      or :ref:`PMIx_Get(3) <man3-PMIx_Get>`) to identify the information
      requested. In this context, the data type given in the attribute's
      definition is the type the caller should expect to receive in
      return. Not all attributes can be used as keys, as some serve solely
      as API qualifiers.

   instant on
      The PMIx goal that "all information required for setup and
      communication (including the address vector of endpoints for every
      process) is available to each process at start of execution".


Requirements language
---------------------

The man pages use the following terms:

* *shall*, *must* and *will* describe behavior that PMIx guarantees, or
  that the caller is required to observe.

* *should* and *may* describe behavior that is permitted but not
  guaranteed |mdash| typically because it depends on support from the
  :term:`host environment`. Where an attribute depends on the host, the
  API's man page lists it separately under *Requiring host environment
  support*.


Naming conventions
------------------

* PMIx constants and attributes are prefixed with ``PMIX_``.

* Structures and type definitions are prefixed with ``pmix_``.

* The string values of attributes are prefixed with ``pmix``.

* Underscores separate words in a function or variable name.

* Client APIs use lowercase letters except for the ``PMIx`` prefix and
  the first letter of the word following it |mdash| for example,
  :ref:`PMIx_Get_version(3) <man3-PMIx_Get_version>`.

* Server and tool APIs are all lowercase following the prefix |mdash|
  for example,
  :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`.

* The ``PMIx_`` prefix denotes functions.

* The ``pmix_`` prefix denotes function pointer and type definitions.

Applications must not use the ``PMIX_``, ``PMIx_``, or ``pmix_`` prefixes
for symbols in their own code, to avoid conflicts with PMIx.


Procedure conventions
---------------------

Each man page divides the arguments of an API into:

* *input parameters*, whose value the call may use but never updates,
  from the perspective of the caller, at any time during its execution;

* *output parameters*, which the call may update but whose input value
  it does not use;

* parameters listed under both, which the call may both use and update.

Many PMIx interfaces, particularly non-blocking ones, take a ``(void*)``
callback data object that is passed back to the associated callback. On
the client side, this is an opaque, client-provided context that the
client passes to a non-blocking call. When the call completes, the object
is passed back to the client without modification by the PMIx library,
allowing the client to associate a context with that callback. This is
useful when there are many outstanding non-blocking calls.

A similar model is used for the server module functions (see
:ref:`pmix_server_module_t(5) <man5-pmix_server_module_t>`). There, the
PMIx library makes an upcall into its host via a server module function,
passing a callback function pointer and callback data object. The
library expects the host to call the callback function with the
necessary arguments, passing back the original callback data object,
when it completes the operation. This lets the server-side library
associate a context with the callback, since multiple operations may be
outstanding. The host has no visibility into the contents of the
callback data object, and must not alter it in any way.
