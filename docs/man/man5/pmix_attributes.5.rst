.. _man5-pmix_attributes:

pmix_attributes
===============

.. include_body

`pmix_attributes` |mdash| Reference list of the PMIx attributes


SYNOPSIS
--------

.. code-block:: c

   #include <pmix_common.h>


DESCRIPTION
-----------

An *attribute* is a key-value pair: a string key, named by a ``PMIX_``
macro, and a value of a PMIx data type. Attributes are passed in
:ref:`pmix_info_t(5) <man5-pmix_info_t>` arrays as directives that
qualify an operation, and are used as keys to name information |mdash|
for example, the reserved keys retrieved with
:ref:`PMIx_Get(3) <man3-PMIx_Get>`.

Each entry below gives the macro name, the string it expands to, the
data type of its value, and a short description. The list is generated
from ``pmix_common.h`` and ``pmix_deprecated.h`` when the documentation
is built, so it always matches the headers installed with this release.
The man page for each API describes which attributes it accepts and how
they change its behavior.


ATTRIBUTES
----------

.. pmix:attribute-catalog:: ../include/pmix_common.h.in
   :deprecated: ../include/pmix_deprecated.h


.. seealso::
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`,
   :ref:`pmix_key_t(5) <man5-pmix_key_t>`,
   :ref:`pmix_value_t(5) <man5-pmix_value_t>`
