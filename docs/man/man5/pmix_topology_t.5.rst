.. _man5-pmix_topology_t:

pmix_topology_t
===============

.. include_body

`pmix_topology_t` |mdash| Contains the topology for a given node

SYNTAX
------

C Syntax
^^^^^^^^

.. code-block:: c

   #include <pmix_common.h>

   typedef struct {
       char *source;
       void *topology;
   } pmix_topology_t;


Python Syntax
^^^^^^^^^^^^^

A topology has no Python form. A ``PMIxClient`` object holds its own,
which ``load_topology()`` loads and ``compute_distances()`` uses. A
*value* of type ``PMIX_TOPO`` can only be ``None``, which stands for "no
topology"; any other value is ``PMIX_ERR_NOT_SUPPORTED``, and a topology
value handed back by the library is always ``None`` (see
:ref:`pmix_value_t(5) <man5-pmix_value_t>`).


DESCRIPTION
-----------

The `pmix_topology_t` structure contains a string identifying the source of
the topology and a pointer to the corresponding
implementation-specific topology description for a given node.

The ``source`` field is a string naming the implementation that generated the
topology description (e.g., ``"hwloc"``); the one :ref:`PMIx_Load_topology(3)
<man3-PMIx_Load_topology>` reports names hwloc's version (``"hwloc:2.12.2"``).
hwloc is the only implementation, so every operation on a `pmix_topology_t`
reads its topology as hwloc's whatever ``source`` says - ``NULL`` or anything
else. No operation rewrites a caller's ``source`` to say so, and releasing the
topology frees a ``source`` the caller set. A copy names ``"hwloc"``. A
``source`` set on the structure handed to :ref:`PMIx_Load_topology(3)
<man3-PMIx_Load_topology>` is likewise a request for hwloc's topology,
whatever it says.

The ``topology`` field is an opaque pointer to the implementation-specific
topology object: an ``hwloc_topology_t``.

The ``PMIX_TOPOLOGY_STATIC_INIT`` macro is provided to statically initialize a
`pmix_topology_t` structure.

A `pmix_topology_t` may be populated by
:ref:`PMIx_Load_topology(3) <man3-PMIx_Load_topology>` and is consumed by
operations such as :ref:`PMIx_Compute_distances(3) <man3-PMIx_Compute_distances>`.

STATIC INITIALIZER
------------------

A statically declared ``pmix_topology_t`` may be initialized with the
``PMIX_TOPOLOGY_STATIC_INIT`` macro, which sets both ``source`` and ``topology`` to ``NULL``:

.. code-block:: c

   pmix_topology_t topology = PMIX_TOPOLOGY_STATIC_INIT;


.. seealso::
   :ref:`PMIx_Load_topology(3) <man3-PMIx_Load_topology>`,
   :ref:`PMIx_Compute_distances(3) <man3-PMIx_Compute_distances>`,
   :ref:`pmix_cpuset_t(5) <man5-pmix_cpuset_t>`
