.. _std-chap-struct:

Data Structures and Types
=========================

This chapter defines PMIx standard data structures (along with macros for
convenient use), types, and constants. These apply to all consumers of the PMIx
interface. Where necessary for clarification, the description of, for example,
an attribute may be copied from this chapter into a section where it is used.

A PMIx implementation may define additional attributes beyond those specified
in this document.

.. admonition:: Implementation note

   Structures, types, and macros in the PMIx Standard are defined in terms of
   the C-programming language. Implementers wishing to support other languages
   should provide the equivalent definitions in a language-appropriate manner.

   If a PMIx implementation chooses to define additional attributes they should
   avoid using the ``"PMIX"`` prefix in their name or starting the attribute
   string with a ``"pmix"`` prefix. This helps the end user distinguish between
   what is defined by the PMIx standard and what is specific to that PMIx
   implementation, and avoids potential conflicts with attributes defined by
   the Standard.

.. admonition:: Advice to users

   Use of increment/decrement operations on indices inside PMIx macros is
   discouraged due to unpredictable behavior as the index may be cited more
   than once in the macro. The PMIx standard only governs the existence and
   syntax of macros - it does not specify their implementation.

   Users are also advised to use the macros and APIs for creating, loading, and
   releasing PMIx structures to avoid potential issues with release of memory.
   For example, pointing a :ref:`pmix_envar_t(5) <man5-pmix_envar_t>` element
   at a static string variable and then using :ref:`PMIX_ENVAR_DESTRUCT
   <man5-pmix_envar_t>` to clear it would generate an error as the static
   string had not been allocated.


.. _std-chap-struct-const:

Constants
---------

PMIx defines a few values that are used throughout the standard to set the size
of fixed arrays or as a means of identifying values with special meaning. The
community makes every attempt to minimize the number of such definitions. The
constants defined in this section may be used before calling any PMIx library
initialization routine. Additional constants associated with specific data
structures or types are defined in the section describing that data structure
or type.

* ``PMIX_MAX_NSLEN`` (255) |mdash| Maximum namespace string length as an
  integer.

.. admonition:: Implementation note

   Namespace arrays in PMIx defined structures must reserve a space of size
   ``PMIX_MAX_NSLEN``+1 to allow room for the ``NULL`` terminator

* ``PMIX_MAX_KEYLEN`` (511) |mdash| Maximum key string length as an integer.

.. admonition:: Implementation note

   Key arrays in PMIx defined structures must reserve a space of size
   ``PMIX_MAX_KEYLEN``+1 to allow room for the ``NULL`` terminator

* ``PMIX_APP_WILDCARD`` (UINT32_MAX) |mdash| A value to indicate that the user
  wants the data for the given key from every application that posted that key,
  or that the given value applies to all applications within the given
  namespace.

PMIx Return Status Constants
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_status_t(5) <man5-pmix_status_t>`.

Data Types
----------

This section defines various data types used by the PMIx APIs. The version of
the standard in which a particular data type was introduced is shown in the
margin.

Key Structure
^^^^^^^^^^^^^

See :ref:`pmix_key_t(5) <man5-pmix_key_t>`.

Namespace Structure
^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_nspace_t(5) <man5-pmix_nspace_t>`.

Rank Structure
^^^^^^^^^^^^^^

See :ref:`pmix_rank_t(5) <man5-pmix_rank_t>`.

Process Structure
^^^^^^^^^^^^^^^^^

See :ref:`pmix_proc_t(5) <man5-pmix_proc_t>`.

Process State Structure
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_proc_state_t(5) <man5-pmix_proc_state_t>`.

Process Information Structure
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>`.

Job State Structure
^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_job_state_t(5) <man5-pmix_job_state_t>`.

Value Structure
^^^^^^^^^^^^^^^

See :ref:`pmix_value_t(5) <man5-pmix_value_t>`.

Info Structure
^^^^^^^^^^^^^^

See :ref:`pmix_info_t(5) <man5-pmix_info_t>`.

Info Type Directives
^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_info_directives_t(5) <man5-pmix_info_directives_t>`.

Environmental Variable Structure
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_envar_t(5) <man5-pmix_envar_t>`.

Byte Object Type
^^^^^^^^^^^^^^^^

See :ref:`pmix_byte_object_t(5) <man5-pmix_byte_object_t>`.

Data Array Structure
^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`.

Argument Array Functions
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Argv_append_nosize(3) <man3-PMIx_Argv_append_nosize>`, :ref:`PMIx_Argv_prepend_nosize(3) <man3-PMIx_Argv_prepend_nosize>`, :ref:`PMIx_Argv_append_unique_nosize(3) <man3-PMIx_Argv_append_unique_nosize>`, :ref:`PMIx_Argv_free(3) <man3-PMIx_Argv_free>`, :ref:`PMIx_Argv_split(3) <man3-PMIx_Argv_split>`, :ref:`PMIx_Argv_split_with_empty(3) <man3-PMIx_Argv_split_with_empty>`, :ref:`PMIx_Argv_join(3) <man3-PMIx_Argv_join>`, :ref:`PMIx_Argv_count(3) <man3-PMIx_Argv_count>`, :ref:`PMIx_Argv_copy(3) <man3-PMIx_Argv_copy>`.

Set Environment Variable
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Setenv(3) <man3-PMIx_Setenv>`.

Generalized Data Types Used for Packing/Unpacking
-------------------------------------------------

See :ref:`pmix_data_type_t(5) <man5-pmix_data_type_t>`.

General Callback Functions
--------------------------

PMIx provides blocking and nonblocking versions of most APIs. In the
nonblocking versions, a callback is activated upon completion of the the
operation. This section describes many of those callbacks.

Release Callback Function
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_release_cbfunc_t(5) <man5-pmix_callback_functions>`.

Op Callback Function
^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_op_cbfunc_t(5) <man5-pmix_callback_functions>`.

Value Callback Function
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_value_cbfunc_t(5) <man5-pmix_callback_functions>`.

Info Callback Function
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_info_cbfunc_t(5) <man5-pmix_callback_functions>`.

Handler registration callback function
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_hdlr_reg_cbfunc_t(5) <man5-pmix_callback_functions>`.

PMIx Datatype Value String Representations
------------------------------------------

See :ref:`PMIx_Error_string(3) <man3-PMIx_Error_string>`, :ref:`PMIx_Proc_state_string(3) <man3-PMIx_Proc_state_string>`, :ref:`PMIx_Scope_string(3) <man3-PMIx_Scope_string>`, :ref:`PMIx_Persistence_string(3) <man3-PMIx_Persistence_string>`, :ref:`PMIx_Data_range_string(3) <man3-PMIx_Data_range_string>`, :ref:`PMIx_Info_directives_string(3) <man3-PMIx_Info_directives_string>`, :ref:`PMIx_Data_type_string(3) <man3-PMIx_Data_type_string>`, :ref:`PMIx_Alloc_directive_string(3) <man3-PMIx_Alloc_directive_string>`, :ref:`PMIx_IOF_channel_string(3) <man3-PMIx_IOF_channel_string>`, :ref:`PMIx_Job_state_string(3) <man3-PMIx_Job_state_string>`, :ref:`PMIx_Get_attribute_string(3) <man3-PMIx_Get_attribute_string>`, :ref:`PMIx_Get_attribute_name(3) <man3-PMIx_Get_attribute_name>`, :ref:`PMIx_Link_state_string(3) <man3-PMIx_Link_state_string>`, :ref:`PMIx_Device_type_string(3) <man3-PMIx_Device_type_string>`.
