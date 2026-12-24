.. _man5-pmix_data_array_t:

pmix_data_array_t
=================

.. include_body

`pmix_data_array_t` |mdash| Defines an array of like-typed values

SYNTAX
------

C Syntax
^^^^^^^^

.. code-block:: c

   #include <pmix_common.h>

   typedef struct pmix_data_array {
       pmix_data_type_t type;
       size_t size;
       void *array;
   } pmix_data_array_t;


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

   from pmix import *

   array = {'type': PMIX_UINT32, 'array': [1, 2, 3]}

where ``type`` is the :ref:`pmix_data_type_t(5) <man5-pmix_data_type_t>`
of the elements and ``array`` the list of them. Both must be present.
Each element is in the form the ``value`` of a :ref:`pmix_value_t(5)
<man5-pmix_value_t>` of that type takes |mdash| a plain integer for
``PMIX_UINT32``, a proc dict for ``PMIX_PROC`` |mdash| except that an
array of ``PMIX_VALUE``, ``PMIX_INFO`` or ``PMIX_APP`` holds value, info or
app dicts. A type converts as an element exactly when it converts as a
value, with three exceptions: ``PMIX_TOPO`` and ``PMIX_PROC_CPUSET``
elements cannot be loaded (``PMIX_ERR_NOT_SUPPORTED``; they come back as
``None``), and an element of a struct type cannot be ``None``
(``PMIX_ERR_BAD_PARAM``), since the array holds the struct itself. A
``None`` list is an empty array.


DESCRIPTION
-----------

The `pmix_data_array_t` structure defines an array data structure |mdash| a
contiguous block of ``size`` elements, all of the same PMIx datatype ``type``.

* ``type`` |mdash| a :ref:`pmix_data_type_t(5) <man5-pmix_data_type_t>` value
  identifying the datatype of every element stored in ``array``.
* ``size`` |mdash| the number of elements in ``array``.
* ``array`` |mdash| pointer to the contiguous block of ``size`` elements. Each
  element is of the C type corresponding to ``type`` (for example, an ``array``
  of :ref:`pmix_info_t(5) <man5-pmix_info_t>` when ``type`` is ``PMIX_INFO``).

``PMIX_DATA_ARRAY`` is itself a legal element type: when ``type`` is
``PMIX_DATA_ARRAY``, ``array`` points at a contiguous block of ``size``
`pmix_data_array_t` structures, each a complete array in its own right
(and each free to declare a different element type). The elements are
stored inline in the block |mdash| they are not pointers to arrays
elsewhere. Constructing such an array zeroes every element, so an element
the caller does not fill in is a valid empty array (``PMIX_UNDEF``,
``size`` 0) rather than uninitialized memory, and destructing the outer
array recursively releases every element.

Nesting is bounded. PMIx refuses to pack or unpack an array nested more
deeply inside other arrays than the ``bfrops_base_max_array_depth`` MCA
parameter permits |mdash| 100 levels by default, or unlimited if the
parameter is set to zero. The limit counts every form of nesting, both an
array whose element type is ``PMIX_DATA_ARRAY`` and the ordinary case of
an array reached through a `pmix_value_t`, because each level of either
costs the receiver a frame of recursion while costing the sender only a
few bytes on the wire.

The memory an unpack allocates is bounded too. One call to unpack
|mdash| `PMIx_Data_unpack`, or one the library makes as it reads a
message |mdash| may allocate at most 140 times the number of bytes still
unread in the buffer when the call begins. (The deprecated
``bfrops_base_max_unpack_expansion`` MCA parameter changes that multiple,
or removes it at zero.) Arrays are charged their size in memory, strings and byte objects
their length, and the structures a value holds by pointer, and the value
a `pmix_kval_t` holds, their size. A message unpacked one item per call
is bounded call by call: each call is limited by the bytes it starts
from, and what earlier calls allocated is not counted against it. The default admits
every well-formed message: the element that costs the most memory per byte
on the wire is a `pmix_info_t` with an empty key and no value, which
unpacks to about 138 times its packed size.

Data that expands |mdash| compressed strings, and the bitmap of a
`pmix_cpuset_t`, which is as large as the highest processor index in it
|mdash| is not charged against that multiple. It has an allowance of its
own for each call: 4 GiB less one byte, or ``bfrops_base_max_unpack_size``
when that is set.

Because that bound is a ratio, the total still grows with the message.
The ``bfrops_base_max_unpack_size`` MCA parameter caps the total: when it
is set, no one call to unpack may allocate more than that many bytes,
and as many again for data that expands, whatever the size of the message. It bounds one call, not one message: a
message read one item per call, as the library reads most of its own, is
held to it item by item. It is zero (no cap) by default, since any cap also
refuses a well-formed message that needs more |mdash| a message of a few
megabytes dense in small `pmix_info_t` structures legitimately unpacks to
over a gigabyte. A lower value saves memory at
the cost of refusing messages dense in small `pmix_info_t` structures. The
same parameter bounds the largest message a process accepts and what
compressed data may expand to. An
array whose element type is ``PMIX_DATA_ARRAY`` counts against the bound
like any other, including the empty elements that follow its first
untyped element, which are not packed.

The `pmix_data_array_t` structure is the mechanism by which a collection of
values is conveyed through a single :ref:`pmix_value_t(5) <man5-pmix_value_t>`
or :ref:`pmix_info_t(5) <man5-pmix_info_t>`: the containing structure references
a `pmix_data_array_t` (via the ``darray`` union member of a `pmix_value_t`),
which in turn points at the array of individual objects.

STATIC INITIALIZER
------------------

A statically declared ``pmix_data_array_t`` may be initialized with the
``PMIX_DATA_ARRAY_STATIC_INIT`` macro, which sets ``type`` to ``PMIX_UNDEF``, ``size`` to ``0``, and ``array`` to ``NULL``:

.. code-block:: c

   pmix_data_array_t array = PMIX_DATA_ARRAY_STATIC_INIT;


.. seealso::
   :ref:`pmix_value_t(5) <man5-pmix_value_t>`,
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`
