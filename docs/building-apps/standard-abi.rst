.. _building-apps-standard-abi-label:

The PMIx Standard ABI
=====================

The PMIx Standard ABI is a set of headers that a program can be
compiled against without a PMIx installation, and that run against any
PMIx library supporting the same ABI. It has two parts, each with its
own version:

* The **stable ABI** holds the definitions of a PMIx Standard version
  that the Standard marks neither provisional nor deprecated. Its
  version is that Standard's: stable ABI 5.0 is the PMIx Standard
  v5.0. A stable definition does not change.

* The **provisional ABI** holds everything else an OpenPMIx release's
  headers define: definitions the Standard does not have yet, ones the
  Standard marks provisional, and ones the Standard or OpenPMIx has
  deprecated. Its version is the MAJOR.MINOR of the release whose
  definitions it holds - the form the Standard uses for both versions.
  A release that defines nothing new keeps the number of the release
  before it; one that adds definitions takes its own. Nothing a
  release defined is removed later, or changed other than to fix a
  bug (it may be deprecated), so provisional ABI 8.0 holds everything
  7.0 does.

OpenPMIx |opmix_ver| supports stable ABI |abi_stable_ver| and
provisional ABI |abi_prov_ver|.


Getting the headers
-------------------

* An OpenPMIx installation carries them in
  ``$prefix/include/pmix/abi``, apart from the library's own headers in
  ``$prefix/include``.

* Each OpenPMIx release also publishes them on their own, as
  ``pmix-abi-<stable>-<release>.tar.gz`` (for example
  ``pmix-abi-5.0-8.0.0.tar.gz``), for building on a system that has no
  PMIx installed. The tarball holds the headers in ``include/``, a
  ``README.md``, and an example in ``example/``.

The headers are the library's own, generated from them at build time,
so they cannot drift apart.


Using them
----------

Put the headers on the include path:

.. code-block:: sh

   cc -I$prefix/include/pmix/abi -c myprog.c

By default they define both ABIs. To be held to the stable ABI, define
``PMIX_ABI_STABLE_ONLY`` to ``1``. Using anything provisional is then a
compile error:

.. code-block:: sh

   cc -DPMIX_ABI_STABLE_ONLY=1 -I$prefix/include/pmix/abi -c myprog.c

At run time, a program asks the library which ABIs it supports through
:ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>`, with the keys
``PMIX_QUERY_STABLE_ABI_VERSION`` and
``PMIX_QUERY_PROVISIONAL_ABI_VERSION``. Both may be asked before
``PMIx_Init``. A program built with ``PMIX_ABI_STABLE_ONLY`` needs a
library whose stable ABI is at least the one it was built against -
with the exceptions in `Earlier releases`_. A program that uses
provisional definitions needs a library whose provisional ABI is at
least the one it was built against.

A host - a program that calls ``PMIx_server_init`` - is held to more
than that: it must run against a library of the same major version as
the headers it was built against, whichever headers those are. See
:ref:`pmix_server_module_t(5) <man5-pmix_server_module_t-abi>`.

The releases that report an ABI:

.. list-table::
   :header-rows: 1

   * - OpenPMIx release
     - Stable ABI
     - Provisional ABI
   * - v5.0.7 - v5.0.x
     - 5.0, with the exceptions in `Earlier releases`_
     - 5.0
   * - v7.0.x
     - 5.0
     - 7.0
   * - |opmix_series|
     - |abi_stable_ver|
     - |abi_prov_ver| (see `Numbering the provisional ABI`_)
   * - every other release
     - none (reports 0.0)
     - none (reports 0.0)


Linking, or dlopen
------------------

A program that links the PMIx library needs nothing more than the
headers.

A program that ``dlopen()``\ s the library looks up each function it
calls with ``dlsym()``. ``pmix_fns.h`` declares a function-pointer type
for every ``PMIx_`` function: ``PMIx_Foo_bar`` has type
``pmix_foo_bar_fn_t``. Such a program cannot use the ``PMIX_`` macros,
because each one calls a library function - ``PMIX_INFO_FREE`` calls
``PMIx_Info_free``, for example - that it must look up and call
itself. ``example/abi-query-dlopen.c`` in the tarball shows how.

``PMIx_server_init`` and ``PMIx_tool_set_server_module`` are macros
that tell the library the size of the host's ``pmix_server_module_t``.
A host that ``dlopen``\ s the library looks up
``PMIx_server_init2`` and ``PMIx_tool_set_server_module2`` instead.


What the stable ABI includes beyond the Standard
------------------------------------------------

The Standard's macros call library functions, and some of its
structures have members whose types are not stable definitions of the
Standard. The stable ABI includes those functions and types; the
README lists them.


Earlier releases
----------------

OpenPMIx v5.0.7 and the later v5.0.x releases report stable ABI 5.0,
but differ from these headers in two ways:

* They do not export four stable functions:

  * ``PMIx_Heartbeat``, which the Standard v5.0 defines as a macro;
  * ``PMIx_Pdata_load`` and ``PMIx_Pdata_xfer``, which
    ``PMIX_PDATA_LOAD`` and ``PMIX_PDATA_XFER`` call;
  * ``PMIx_server_init2``, which ``PMIx_server_init`` calls.

* Three attributes have other strings:
  ``PMIX_JOB_CTRL_CHECKPOINT_TIMEOUT`` is ``"pmix.jctrl.ckptsig"``,
  ``PMIX_QUERY_SUPPORTED_QUALIFIERS`` is ``"pmix.qry.quals"`` and
  ``PMIX_FABRIC_COORDINATES`` is ``"pmix.fab.coord"`` (see
  :ref:`Programs built against ABI 1.0 <exceptions-abi-1-0-label>`).

OpenPMIx v7.0.x has every stable definition as these headers have
it.


Changes from ABI 1.0
--------------------

The Standard v5.0 was accompanied by a separately written set of
headers, ABI 1.0, published at https://github.com/pmix/pmix-abi. ABI
1.0 did not separate stable from provisional definitions. These
headers replace it, and differ from it in that:

* the macros call library functions instead of expanding to code;
* ``PMIX_JOB_CTRL_CHECKPOINT_TIMEOUT`` is ``"pmix.jctrl.ckpttime"``,
  ``PMIX_QUERY_SUPPORTED_QUALIFIERS`` is ``"pmix.qry.supqual"`` and
  ``PMIX_FABRIC_COORDINATES`` is ``"pmix.fab.coords"``. ABI 1.0 gave each
  the string of another attribute, which the library then read as that
  other attribute;
* ``pmix_fns.h`` types ``PMIx_server_deregister_nspace`` as returning
  ``void``, as ``pmix.h`` declares it and the Standard says;
* ``pmix_server_module_t`` has five more members at its end, and
  ``PMIx_server_init`` is a macro that tells the library the size of
  the structure the host was built with;
* ``PMIX_FABRIC_STATIC_INIT`` sets ``index`` to ``SIZE_MAX``, and
  ``PMIX_DEVICE_DIST_STATIC_INIT`` sets ``mindist`` and ``maxdist`` to
  ``UINT16_MAX``, as ``PMIx_Fabric_construct`` and
  ``PMIx_Device_distance_construct`` do. ABI 1.0, and OpenPMIx before
  v7.0, set them to ``0``, which is a real index and a real distance:
  a bug, since fixed;
* they define what the Standard v5.0 defines and ABI 1.0 left out,
  including the two ABI query keys, ``PMIX_TAG_OUTPUT`` and the other
  output attributes, ``PMIX_EVENT_BASE``, the ``PMIX_DATA_BUFFER_``
  macros, ``PMIX_CPUSET_DESTRUCT`` and ``PMIX_CPUSET_FREE``, and
  ``PMIX_PDATA_LOAD`` and ``PMIX_PDATA_XFER``;
* in stable-only mode they leave out what the Standard marks
  provisional or deprecated, or does not define. ABI 1.0 included,
  among others, the ``PMIX_*_STATIC_INIT`` macros, the storage
  definitions, ``PMIx_Data_load`` and the Standard's other provisional
  functions, ``PMIX_PROC_TERMINATED``, ``pmix_evhdlr_reg_cbfunc_t``,
  ``PMIX_DATA_BUFFER``, ``PMIX_QUERY_PARTIAL_SUCCESS`` and the
  ``PMIX_*_STATS`` types. Full mode has them all;
* ``pmix.h`` and ``pmix_fns.h`` can be included together.

Every structure has the size, alignment and member offsets it has in
ABI 1.0, apart from the longer ``pmix_server_module_t``.


How the headers are made
------------------------

``include/abi/generate_abi.py`` writes them from the library's headers
(``include/*.h`` and the ``.h.in`` templates) and from
``docs/standard/baseline.txt``, which lists every definition in the
PMIx Standard v5.0 and whether the Standard marked it provisional or
deprecated. A git clone regenerates the headers whenever one of those
changes; a release tarball ships them.

``contrib/latex2rst.py`` wrote ``baseline.txt`` from the v5.0 tag of
the LaTeX Standard (https://github.com/pmix/pmix-standard). The file's
header gives the command, which reproduces it exactly.

The generator configures the templates for no particular build - the
version numbers from ``VERSION``, no symbol visibility, and none of
the capability flags that depend on a configure option - and wraps
every definition outside the stable ABI in ``#if
!PMIX_ABI_STABLE_ONLY``. A stable definition that refers to anything
else takes it into the stable ABI too.

It stops with an error rather than guess when:

* a guard would cut across an ``#if`` block or open or close inside a
  comment;
* leaving out an enum member would change the value of a later one,
  which has no explicit value;
* a provisional enum member shares a line with a stable one, or with a
  brace of its enum.

The README's list of functions that v5.0.x does not export comes from
``include/abi/v5.0.7-exports.txt``.

A stable definition does not change, and ``make check`` holds it to
that: the generator writes a hash of each stable definition, comments
and spacing aside, to ``abi-stable.txt``, and
``test/unit/std_abi.sh`` compares it with
``include/abi/stable-5.0.txt``. A deliberate change - an erratum in
the Standard, for example - is recorded with:

.. code-block:: sh

   make -C include/abi update-stable-abi

and described in `Earlier releases`_ or `Changes from ABI 1.0`_.

When the Standard adopts new definitions, add them to
``docs/standard/baseline.txt`` and raise ``std_major`` / ``std_minor``
in ``VERSION``. The stable ABI version follows from them. A new stable
ABI starts a new ``stable-<version>.txt``.


Numbering the provisional ABI
-----------------------------

Nobody sets the provisional ABI version; the release tags do. A
release's tag, ``vX.Y.0``, fixes the definitions it shipped. In a git
clone, the generator reads the headers at each such tag from
``v7.0.0`` on (release candidates do not count), and:

* if these headers define nothing the newest such release did not,
  the provisional ABI is that release's ``X.Y``;
* if they do, it is this release's own MAJOR.MINOR.

Until a release is tagged, nothing is fixed: a branch working toward
it reports its own MAJOR.MINOR, and changes freely. A release tarball
has no tags, so ``make dist`` writes the number into the tarball's
``VERSION`` (``std_abi_provisional``).

``make check`` (``test/unit/std_abi.sh``) holds the headers to every
tagged release:

* **Nothing is removed.** A definition a release made is deprecated,
  never deleted.
* **Nothing changes, unless it is a bug fix.** For a definition that
  differs from a release's, the test prints both and a line to record
  the change with. If the change fixes a bug, add that line to
  ``include/abi/fixes.txt``, saying what was wrong. The provisional
  ABI number does not change for a bug fix. If the change is not a
  fix, it cannot be made: add a new definition instead.
* **A patch release adds nothing.** Once ``vX.Y.0`` is tagged, the
  ``vX.Y.x`` branch can add no definitions: they belong in the next
  minor or major release.

This needs the release tags. A clone without them - a CI checkout
that fetched none - has nothing to check against: the test says so,
and does not fail. The CI workflows fetch the tags.

For a release, ``make dist-abi`` writes the ABI tarball to the top of
the build tree. ``make check`` (``test/unit/std_abi.sh``) also:

* compiles each header with nothing else on the include path, in both
  modes, and checks that ``PMIX_ABI_STABLE_ONLY`` hides a provisional
  function;
* links the Standard's macros, and the address of every function the
  headers declare, against the library;
* runs the ``dlopen`` example;
* checks that each ``PMIX_<TYPE>_STATIC_INIT`` initializes its
  structure exactly as ``PMIx_<Type>_construct`` does. The pairs are
  read from the headers, and a static initializer or construct
  function without a partner fails the test.
