.. _label-version-numbers:

Version Numbers and Binary Compatibility
========================================

OpenPMIx has two sets of version numbers that are likely of interest
to end users / system administrator:

* Software version number
* Shared library version numbers

Both are described below, followed by a discussion of application
binary interface (ABI) compatibility implications.

Software Version Number
-----------------------

OpenPMIx's version numbers are the union of several different values:
major, minor, release, and an optional quantifier.

* Major: The major number is the first integer in the version string
  (e.g., v1.2.3). Changes in the major number typically indicate a
  significant change in the code base and/or end-user
  functionality. The major number is always included in the version
  number.

* Minor: The minor number is the second integer in the version
  string (e.g., v1.2.3). Changes in the minor number typically
  indicate an incremental change in the code base and/or end-user
  functionality. The minor number is always included in the version
  number:

* Release: The release number is the third integer in the version
  string (e.g., v1.2.3). Changes in the release number typically
  indicate a bug fix in the code base and/or end-user
  functionality.

* Quantifier: OpenPMIx version numbers sometimes have an arbitrary
  string affixed to the end of the version number. Common strings
  include:

  * ``aX``: Indicates an alpha release. X is an integer indicating
    the number of the alpha release (e.g., v1.2.3a5 indicates the
    5th alpha release of version 1.2.3).
  * ``bX``: Indicates a beta release. X is an integer indicating
    the number of the beta release (e.g., v1.2.3b3 indicates the 3rd
    beta release of version 1.2.3).
  * ``rcX``: Indicates a release candidate. X is an integer
    indicating the number of the release candidate (e.g., v1.2.3rc4
    indicates the 4th release candidate of version 1.2.3).

Although the major, minor, and release values (and optional
quantifiers) are reported in OpenPMIx nightly snapshot tarballs, the
filenames of these snapshot tarballs follow a slightly different
convention.

Specifically, the snapshot tarball filename contains three distinct
values:

* Most recent Git tag name on the branch from which the tarball was
  created.

* An integer indicating how many Git commits have occurred since
  that Git tag.

* The Git hash of the tip of the branch.

For example, a snapshot tarball filename of
``pmix-v1.0.2-57-gb9f1fd9.tar.bz2`` indicates that this tarball was
created from the v1.0 branch, 57 Git commits after the ``v1.0.2`` tag,
specifically at Git hash gb9f1fd9.

OpenPMIx's Git master branch contains a single ``dev`` tag.  For example,
``pmix-dev-8-gf21c349.tar.bz2`` represents a snapshot tarball created
from the master branch, 8 Git commits after the "dev" tag,
specifically at Git hash gf21c349.

The exact value of the "number of Git commits past a tag" integer is
fairly meaningless; its sole purpose is to provide an easy,
human-recognizable ordering for snapshot tarballs.

Shared Library Version Number
-----------------------------

OpenPMIx uses the GNU Libtool shared library versioning scheme.

.. note:: Only official releases of OpenPMIx adhere to this versioning
          scheme. "Beta" releases, release candidates, and nightly
          tarballs, developer snapshots, and Git snapshot tarballs
          likely will all have arbitrary/meaningless shared library
          version numbers.

The GNU Libtool official documentation details how the versioning
scheme works.  The quick version is that the shared library versions
are a triple of integers: (current,revision,age), or ``c:r:a``.  This
triple is not related to the PMIx software version number.  There
are six simple rules for updating the values (taken almost verbatim
from the Libtool docs):

#. Start with version information of ``0:0:0`` for each shared library.

#. Update the version information only immediately before a public
   release of your software. More frequent updates are unnecessary,
   and only guarantee that the current interface number gets larger
   faster.

#. If the library source code has changed at all since the last
   update, then increment revision (``c:r:a`` becomes ``c:r+1:a``).

#. If any interfaces have been added, removed, or changed since the
   last update, increment current, and set revision to 0.

#. If any interfaces have been added since the last public release,
   then increment age.

#. If any interfaces have been removed since the last public release,
   then set age to 0.

Application Binary Interface (ABI) Compatibility
------------------------------------------------

PMIx keeps its public interface forever. Public APIs, macros,
structures, and attributes are not removed, and a structure's layout
is not changed. Every release since v3.1 has the same shared-library
name, ``libpmix.so.2``.

**A program built against an earlier PMIx release therefore runs
against a later one without being recompiled** - on Linux, for
example, by pointing ``LD_LIBRARY_PATH`` at the newer library, or by
installing the newer library in place of the older. The program then
uses the newer library throughout, including to connect to its server.
A program built against any v4 or v5 release and run with the v7.0
library is a v7.0 client, so the v7.0 server needs no support for
earlier releases (``--enable-legacy-peers``) to take it. That support
is for processes that load an earlier library: a container image's own
PMIx, a program linked statically, or one whose ``RPATH`` names the
earlier installation.

This has been checked for every v4.x and v5.0.x release:

* every function the public headers of each release declare is
  exported by the v7.0 library;
* so are the seventeen library functions that the macros of v4.0.0
  through v4.1.2 call. In those releases ``PMIX_INFO_LOAD``,
  ``PMIX_VALUE_LOAD``, ``PMIX_VALUE_XFER``, ``PMIX_ARGV_SPLIT``,
  ``PMIX_INFO_LIST_START``, ``PMIX_SETENV`` and others expanded to calls
  of ``pmix_value_load``, ``pmix_argv_split``, ``pmix_info_list_start``,
  ``pmix_setenv`` and the like, and those calls are compiled into the
  program. v4.1.3 replaced them with the public ``PMIx_*`` functions and
  stopped exporting the old ones, so such a program stopped with a
  ``symbol lookup error`` under v4.1.3, v4.2, and v5.0. v7.0 exports
  them again, each doing what its ``PMIx_*`` equivalent does;
* every constant in those headers - status codes, data types, and
  attribute strings - has the same value in v7.0, except the three
  attribute strings listed below and one event code in v4.0.0 (below).
  (Attributes defined in a single release and dropped since are not
  defined: the six ``PMIX_STORAGE_*`` attributes of v4.1.0, which the
  PMIx Standard removed as never used; ``PMIX_QUERY_ABI_VERSION``, in
  v4.1.3, which the v4.1 library never answered; and
  ``PMIX_SIZE_ESTIMATE``, in v4.2.3, which passes only between a server
  and its host. A program already built is unaffected; one that names
  any of them does not build against v7.0.);
* every public structure has the same size and layout in v7.0;
* the example programs of v4.0.0, v4.0.1, v4.1.0 through v4.1.3, v4.2.9,
  and v5.0.11, each built against its own release and run with the
  v7.0 library under PRRTE v5, behave as the same programs rebuilt
  against v7.0.

**v4.0.0's debugger-release event.** In v4.0.0 alone,
``PMIX_DEBUGGER_RELEASE`` had the value -57, which it shared with
``PMIX_FABRIC_UPDATE_ENDPOINTS``; v4.0.1 gave it its own value, -3. A
program built against v4.0.0 that waits for a debugger to release it
waits for -57, and does not see the event v7.0 raises. The library
cannot translate one into the other, because in a v4.0.0 program -57
may equally mean the fabric event. Rebuild such a program.

Two kinds of program are exceptions:

* **Host environments** - programs that call ``PMIx_server_init`` - must
  be built against the PMIx major release they run with. A host built
  against an earlier release's headers calls the original
  ``PMIx_server_init`` symbol, which is not told how large the host's
  ``pmix_server_module_t`` is: the library takes only the members
  through ``client_connected2``, which every such host has, so
  ``session_control``, ``resource_block`` and the members v6.1 and v7.0
  added are not called. It says so on stderr.
  A host built against the v7.0 headers passes its structure's size.
  See :doc:`/hosts/partnership` and :ref:`pmix_server_module_t(5)
  <man5-pmix_server_module_t-abi>`.
* **Programs that use PMIx's internal headers** - those installed under
  ``include/pmix/src`` - get no compatibility guarantee at all. PRRTE is
  the main such program, which is why each PRRTE series works only
  with particular PMIx series (see :doc:`/admin/prrte`).

Two things changed between v5.0 and v7.0 that a program built against
v4 or v5 can notice.

**Provisional resource-usage structures, replaced by the final
definitions.** v4.1 through v5.0 defined four structures for
resource-usage statistics, and v5.0 added functions to manage them. They were *provisional*,
as the PMIx Standard defines the term: proposed, but not yet decided
by the Standard's committee, and open to change. The committee has
since decided to represent these quantities as arrays of attributes,
and v7.0 implements that final definition. The v5.0 definitions are
kept, in ``pmix_deprecated.h``:

* the types ``pmix_proc_stats_t``, ``pmix_node_stats_t``,
  ``pmix_disk_stats_t``, and ``pmix_net_stats_t``, and their data type
  codes ``PMIX_PROC_STATS``, ``PMIX_NODE_STATS``, ``PMIX_DISK_STATS``,
  and ``PMIX_NET_STATS``, with their v5.0 values;
* the functions ``PMIx_Proc_stats_construct``, ``_destruct``,
  ``_create``, and ``_free``, and the same four for ``Node``, ``Disk``,
  and ``Net``;
* the ``PMIX_PROC_STATS_*``, ``PMIX_NODE_STATS_*``,
  ``PMIX_DISK_STATS_*``, and ``PMIX_NET_STATS_*`` macros.

So a program that uses them builds against v7.0, and one built against
v4.1 through v5.0 runs against it. The one exception to building is source that
reaches them through a ``pmix_value_t``: its data union no longer has
the ``pstats``, ``ndstats``, ``dkstats``, and ``netstats`` members.
(A program already built is unaffected; the union's size and layout
are unchanged.) Nothing behind them works: each
``PMIx_*_stats_create`` returns ``NULL``, the ``_construct``,
``_destruct``, and ``_free`` functions do nothing, and no PMIx API
produces or accepts the structures. No earlier API returned them
either; a program could only build them itself. To get resource usage in v7.0,
call ``PMIx_Process_monitor`` with ``PMIX_MONITOR_PROC_RESOURCE_USAGE``
(or the ``NODE``, ``DISK``, or ``NET`` form). The results are arrays of
attributes such as ``PMIX_PROC_RSS`` and ``PMIX_NODE_LOAD_AVG``, one for
each field of the old structures.

**Three attribute strings, changed to fix a bug.** In v4 and v5.0,
three attributes had the same string as another attribute, so the library
could not tell the two apart. v7.0 gives each its own string:

.. list-table::
   :header-rows: 1
   :widths: 40 30 30

   * - Attribute
     - v4 and v5.0 string, shared with
     - v7.0 string
   * - ``PMIX_FABRIC_COORDINATES``
     - ``pmix.fab.coord``, ``PMIX_FABRIC_DEVICE_COORDINATES``
     - ``pmix.fab.coords``
   * - ``PMIX_JOB_CTRL_CHECKPOINT_TIMEOUT``
     - ``pmix.jctrl.ckptsig``, ``PMIX_JOB_CTRL_CHECKPOINT_SIGNAL``
     - ``pmix.jctrl.ckpttime``
   * - ``PMIX_QUERY_SUPPORTED_QUALIFIERS``
     - ``pmix.qry.quals``, ``PMIX_QUERY_QUALIFIERS``
     - ``pmix.qry.supqual``

For the fabric pair, v7.0 uses the strings the PMIx Standard gives the
two attributes. A program built against v4 or v5.0 that uses one of
these three still sends the old string, which v7.0 reads as the other
attribute of the pair.
Rebuild it against v7.0 to use the new string. A program that uses the
other attribute of each pair is unaffected.

**One declaration, corrected.** From v4.2 through v6.0,
``pmix_deprecated.h`` declared ``PMIx_Fabric_construct`` as taking a
``pmix_regattr_t *``, but no library of those releases provided the
function, so a program that called it could not be linked. v6.1 and
later provide it, declared as taking the ``pmix_fabric_t *`` it
initializes. No program built against v5.0 can be affected. Source
that followed the old declaration and passed a ``pmix_regattr_t *`` no
longer compiles cleanly and should pass the ``pmix_fabric_t`` being
set up instead, or use the ``PMIX_FABRIC_CONSTRUCT`` macro, which every
release since v4.2 provides.

.. _label-v6-withdrawn:

The v6.x Series Is Withdrawn
----------------------------

**Do not use PMIx v6.0 or v6.1.** The series has been withdrawn. Its
tags remain in the Git repository, because published tags are never
removed, but they are not releases to build or deploy. Use v5.0, the
stable series, or v7.0.

The v6.1.0 release broke the binary layout of
``pmix_server_module_t``, the structure through which a host
environment supplies its functions to the PMIx server library (see
:ref:`pmix_server_module_t(5) <man5-pmix_server_module_t-abi>`). That
layout is meant to be frozen: members are only ever appended, so each
one stays at the same offset in every release. v6.1.0 broke this in two
ways:

* It inserted ``tool_connected2`` and ``log2`` ahead of
  ``session_control`` and ``resource_block``, moving those two members
  out of the slots they hold in v5.0 and v6.0. A host built against
  v6.0 and run with the v6.1 library has its ``session_control``
  function called as ``tool_connected2`` and its ``resource_block``
  function called as ``log2``, with arguments of the wrong types. The
  library also reads the memory after the host's structure as the two
  members the host never defined.
* It added members in a minor release. Hosts are entitled to run against
  any release of the major version they were built against, so a v6.0
  host could not have known about them.

v7.0 restores the v5.0 and v6.0 layout and appends the v6.1 members
after ``resource_block``.

v6.1.0 also broke programs that never supply a server module:

* It removed the provisional resource-usage structures
  (``pmix_proc_stats_t``, ``pmix_node_stats_t``, ``pmix_disk_stats_t``,
  and ``pmix_net_stats_t``), their data type codes, and the functions
  and macros that manage them, all of which v5.0 and v6.0 provided. A
  program built against v6.0 that used them does not build against
  v6.1, and does not run against its library. v7.0 provides them again,
  in ``pmix_deprecated.h``, as described above.
* It added a ``bool overwrite`` parameter to
  ``PMIx_Info_list_add_value_unique``, which v6.0 introduced with three
  parameters. v7.0 keeps the four-parameter form.

Moving off v6.x:

* **Host environments** - programs that call ``PMIx_server_init`` or
  ``PMIx_tool_set_server_module`` - must be rebuilt against the release
  they will run with, as they must for any change of major version. One
  built against v6.1 that fills ``pmix_server_module_t`` with
  positional, rather than designated, initializers must also be
  corrected, because four of its members have moved.
* **Programs that call PMIx_Info_list_add_value_unique** and were built
  against v6.0 must be updated to pass ``overwrite`` and rebuilt.
* **Programs that use values v7.0 changed** must be rebuilt: the three
  attributes in the table above, which have the same strings in v6.x as
  in v5.0, and three values v6.1 introduced and v7.0 changed - the
  string of ``PMIX_PROGRESS_THREAD_NAME`` (``pmix.evname`` in v6.1,
  ``pmix.pthrdnm`` in v7.0), and the error codes
  ``PMIX_ERR_LOST_PRECISION`` (-400 in v6.1, -202 in v7.0) and
  ``PMIX_ERR_CHANGE_SIGN`` (-401 in v6.1, -203 in v7.0).
* **Other applications, libraries, and tools** built against v6.0 or
  v6.1 run against v7.0 without being rebuilt.

Cross-Version Compatibility
---------------------------

As PMIx adoption has grown, the problem of managing application-SMS interactions between different PMIx library versions has increased in visibility. It soon became clear that use of a common library version by both SMS and application could not be guaranteed, especially in the container-based application use-case. Thus, cross-version compatibility arose as a problem.

PMIx has addressed this by utilizing a plugin-based architecture that allows both the client and server to select from a range of supported protocol levels. The resulting coordination is based on a client-driven handshake – i.e., the client selects the protocol to be used, and the server adapts to support it. The client's selection is based on a combination of environmental parameters passed to it at launch by the server, filtered against the protocols available to that particular client.

That support has limits in both directions:

* A server supports clients and tools using PMIx v2.1 or later. Those of releases before v7.0 connect over TCP, and a server takes them only when its ``ptl_base_legacy_clients`` MCA parameter, or its host's ``PMIX_SERVER_LEGACY_PEERS`` attribute, says so. Both are off by default, and only a PMIx configured ``--enable-legacy-clients`` can take them at all - by default it cannot, as clients and tools are to be updated along with their servers. A server identifies each one by the process holding its connection and the connection token in that process's environment, which it can do on Linux and macOS only; elsewhere they are refused.
* A client or tool supports servers using PMIx v3.2 or later when PMIx was configured ``--enable-legacy-servers``. By default it supports only servers of v7.0 or later, and refuses an earlier one with a message naming its version.

Connections outside those limits are refused, with a message naming the version that was found, rather than being allowed to fail later in some less obvious way. In particular:

* PMIx v1.x clients cannot connect to a current server at all: they support only the original ``usock`` transport, whose protocol no current server speaks. (The local-socket transport of v7, also named ``usock``, is a different protocol.)
* PMIx v2.0.x clients are not supported. A server does not advertise itself in the form they look for, and one that reaches a server anyway is refused at its handshake, which does not identify the buffer format it uses, so a server cannot reliably read its messages.
* A current client or tool will not connect to a server older than v3.2. Such a server accepts the connection, but cannot answer requests that current clients make during initialization.
* PMIx v4.1 is no longer maintained. Its clients and tools cannot use a server built with ``--enable-debug``: such a server has its clients use fully described buffers, and a v4.1 library built without that option builds its first request in its own default format and fails ``PMIx_Init`` with ``PMIX_ERR_PACK_MISMATCH``. They work with a server built without ``--enable-debug``.

.. note:: The cross-version guarantee only means that users of two different versions will be able to communicate requests and their responses. It does not guarantee that both sides will completely support the requests. It is possible, for example, for a server to not include support for an operation that was introduced in a newer version being used by a client. Likewise, it is possible that a bug existed in an earlier version that precludes correct completion of the request.
