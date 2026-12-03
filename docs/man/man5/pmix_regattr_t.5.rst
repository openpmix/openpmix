.. _man5-pmix_regattr_t:

pmix_regattr_t
==============

.. include_body

`pmix_regattr_t` |mdash| Registers attribute support for a PMIx function

SYNTAX
------

C Syntax
^^^^^^^^

.. code-block:: c

   #include <pmix_common.h>

   typedef struct pmix_regattr_t {
       char *name;
       pmix_key_t string;
       pmix_data_type_t type;
       char **description;
   } pmix_regattr_t;


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

   from pmix import *

   attr = {'name': "PMIX_JOB_SIZE", 'key': PMIX_JOB_SIZE,
           'type': PMIX_UINT32, 'description': ["Number of processes in the job"]}

where ``name`` is the attribute's name (``None`` for NULL), ``key`` its
string key (see :ref:`pmix_key_t(5) <man5-pmix_key_t>`), ``type`` its
:ref:`pmix_data_type_t(5) <man5-pmix_data_type_t>` and ``description`` a
list of strings. All four must be present. ``key`` may be ``None`` on
input, which leaves it empty; it then comes back as ``''``.


DESCRIPTION
-----------

The `pmix_regattr_t` structure is used to register attribute support for a PMIx
function.

The fields are:

``name``
   The actual name of the attribute |mdash| e.g., ``"PMIX_MAX_PROCS"``. Must be a
   ``NULL``-terminated string composed of standard alphanumeric values supported
   by common utilities such as ``strcmp``.

``string``
   The literal string value of the attribute |mdash| e.g., ``"pmix.max.size"``
   for the ``PMIX_MAX_PROCS`` attribute. Must be a ``NULL``-terminated string
   composed of standard alphanumeric values.

``type``
   A PMIx data type (:ref:`pmix_data_type_t <man5-pmix_data_type_t>`) identifying
   the type of data associated with this attribute.

``description``
   A ``NULL``-terminated array of strings describing the attribute, optionally
   including a human-readable description of the range of accepted values |mdash|
   e.g., ``"ALL POSITIVE INTEGERS"``, or a comma-delimited list of enum value
   names.

Although not strictly required, both PMIx library implementers and host
environments are strongly encouraged to provide both human-readable and
machine-parsable descriptions of supported attributes when registering them.

DESCRIPTIVE VALUE ATTRIBUTES
----------------------------

Beyond the free-form ``description`` field, the following keys provide a
standardized, machine-parsable vocabulary for describing the range of values an
attribute accepts:

* :pmix:attr:`PMIX_MAX_VALUE` (varies) |mdash| the maximum valid value for the associated
  attribute. The value carries the attribute's own declared data type.
* :pmix:attr:`PMIX_MIN_VALUE` (varies) |mdash| the minimum valid value for the associated
  attribute. The value carries the attribute's own declared data type.
* :pmix:attr:`PMIX_ENUM_VALUE` (char*) |mdash| the accepted values for the associated
  attribute. Numerical values shall be presented in a form convertible to the
  attribute's declared data type; named values (i.e., those defined by constant
  names via a typical C-language ``enum`` declaration) must be provided as their
  numerical equivalent.

STATIC INITIALIZER
------------------

A statically declared ``pmix_regattr_t`` may be initialized with the
``PMIX_REGATTR_STATIC_INIT`` macro, which sets ``name`` and ``description`` to ``NULL``, clears the ``string`` key, and sets ``type`` to ``PMIX_UNDEF``:

.. code-block:: c

   pmix_regattr_t attr = PMIX_REGATTR_STATIC_INIT;


AVAILABILITY
------------

.. pmix:availability::

   pmix_regattr_t


.. seealso::
   :ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>`,
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`,
   :ref:`pmix_data_type_t(5) <man5-pmix_data_type_t>`
