.. _man3-PMIx_tool_set_server_module:

PMIx_tool_set_server_module
===========================

.. include_body

``PMIx_tool_set_server_module`` |mdash| Install a server function module so
that a tool can also act as a PMIx server.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix_tool.h>

   pmix_status_t PMIx_tool_set_server_module(pmix_server_module_t *module);

   pmix_status_t PMIx_tool_set_server_module2(pmix_server_module_t *module,
                                              size_t modsize,
                                              pmix_info_t info[], size_t ninfo);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxTool()
  # ... after a successful foo.init() ...
  # map server module entry-point names to Python callback functions
  modmap = {'clientconnected': myclientconnected,
            'iofpull': myiofpull}
  rc = foo.set_server_module(modmap)


INPUT PARAMETERS
----------------

* ``module``: Pointer to a :ref:`pmix_server_module_t(5)
  <man5-pmix_server_module_t>` structure whose fields
  point at the host-provided functions the PMIx library is to call when it
  needs the tool (acting as a server) to perform a corresponding operation.
  Any field left ``NULL`` indicates that the tool does not provide that
  particular function.
* ``modsize``: The size of the structure ``module`` points to. A tool does
  not pass this itself: ``PMIx_tool_set_server_module`` passes
  ``sizeof(pmix_server_module_t)`` (see `DESCRIPTION`_).
* ``info``: Pointer to an array of :ref:`pmix_info_t(5) <man5-pmix_info_t>`
  structures. No directives are defined yet; ``PMIx_tool_set_server_module``
  passes ``NULL``.
* ``ninfo``: Number of elements in the ``info`` array.


DESCRIPTION
-----------

Provide an entry point by which a tool can supply a server function-pointer
module. Some tools (for example, launchers and workflow orchestrators) need
to act as PMIx servers to their own child processes while simultaneously
operating as tools with respect to a higher-level server. Calling
``PMIx_tool_set_server_module`` installs the host callbacks that the PMIx
library will invoke to satisfy client requests, and marks the process as
being of *server* type in addition to its tool role.

This is a purely local, *non-blocking* operation: the provided ``module``
structure is copied into the library's internal server state and the
function returns immediately. Because the library retains its own copy of
the structure contents, the caller is not required to keep the ``module``
storage alive after the call returns; however, any objects referenced by
the module's function pointers must remain valid for as long as the tool
acts as a server.

``PMIx_tool_set_server_module`` is a macro in ``pmix_tool.h``. It calls
``PMIx_tool_set_server_module2`` with ``sizeof(pmix_server_module_t)``
|mdash| the size of the structure the tool was compiled with |mdash| and the
library reads no more of ``module`` than that: a member past it is taken to
be ``NULL``. A tool built against an earlier release's headers calls the
``PMIx_tool_set_server_module`` symbol instead, which is not told the size,
and takes only the members every such tool has |mdash| those through
``client_connected2``. Its first call in a process says so on stderr, names
the members left out, and says how to have them called: rebuild the tool
against the v7.0 headers.
``PMIX_CAP_SERVER_MODULE_SIZE`` in ``pmix_version.h`` marks a library that
provides it. See the ABI STABILITY section of
:ref:`pmix_server_module_t(5) <man5-pmix_server_module_t-abi>`.

.. important:: A host must run against a PMIx library of the same major
   version as the PMIx headers it was compiled against. The library is
   told the size of the host's ``pmix_server_module_t`` and reads no
   further than that, but it takes the members it reads to be laid out as
   its own headers define them, and expects the host's functions to
   behave as that version specifies. It cannot check either. New members
   are added to the structure only in a new major release. A host that
   runs against a library of a different major version is not supported,
   and its behavior is undefined. The ABI STABILITY section of
   :ref:`pmix_server_module_t(5) <man5-pmix_server_module_t-abi>` explains
   why, and how the structure's layout is kept stable across releases.

The module may be set only once. A second call, after a module has already
been installed, is rejected.

``PMIx_tool_set_server_module`` must be called **after**
:ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`. Marking the caller as a
server requires a peer object, which does not exist until the library has
been initialized; a call made before then returns ``PMIX_ERR_INIT``.


CALLBACK FUNCTION
-----------------

The ``pmix_server_module_t`` structure is a collection of function pointers,
each corresponding to a server operation that the host environment may be
asked to perform |mdash| for example, ``client_connected2``, ``fence_nb``,
``direct_modex``, ``spawn``, ``notify_event``, and the I/O forwarding
entry points. The full set of typedefs and their calling conventions is
defined in ``pmix_server.h``. The order of fields in this structure is part
of the PMIx ABI and never changes; new operations are only ever appended.


RETURN VALUE
------------

Returns ``PMIX_SUCCESS`` when the module has been installed successfully. On
error, a negative value corresponding to a PMIx error constant is returned,
including:

* ``PMIX_ERR_INIT`` |mdash| a server module has already been set for this
  process; the module cannot be replaced.

Any other negative value indicates an appropriate error condition. PMIx
error constants are defined in ``pmix_common.h``.


NOTES
-----

This function is available only to processes that initialized as *tools*
via :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`. A process whose sole
role is that of a PMIx server should instead supply its module through
``PMIx_server_init``.


.. seealso::
   :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`,
   :ref:`PMIx_tool_set_server(3) <man3-PMIx_tool_set_server>`,
   :ref:`PMIx_server_init(3) <man3-PMIx_server_init>`,
   :ref:`pmix_server_module_t(5) <man5-pmix_server_module_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`
