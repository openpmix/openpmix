.. _label-sysadmin-releases:

Choosing a Release
==================

Install only the latest release
-------------------------------

**Keep a single PMIx installation - the latest release - on each
system.** You do not need older releases alongside it.

PMIx is forward compatible. Every public API, macro, structure, and
attribute is kept forever. A program built against an earlier PMIx
release therefore builds and runs against a later one without change.
Applications, libraries, and tools do not need to be rebuilt when you
upgrade PMIx: point them at the new library, or install it in place
of the old. A program built against any PMIx v4 or v5 release then
runs as a v7 client, and **does not need PMIx built with**
``--enable-legacy-peers``. (A few exceptions are listed in
:ref:`label-version-numbers`.)

Fixes, including security fixes, are made only to the current release
series (see :doc:`/security`). Staying on the latest release is how a
system receives them.


The exception: host environments
--------------------------------

A *host environment* - the resource manager or launcher that runs the
PMIx server - must be built against the PMIx release it runs with.
**When you upgrade PMIx, rebuild the host environment, or install its
vendor's build for the new release.**

The reason: a host gives the PMIx server library a table of functions
(its ``pmix_server_module_t``). The table grows as PMIx adds
operations. A host built against the v7.0 headers tells the library
how large its table is. One built against an earlier release's headers
does not, so the library uses only the part of its table that every
earlier release had, and says on stderr which operations that leaves
out: session control, resource blocks, and the newer forms of the tool
connection, log and abort calls. Either way, the library takes the
table to be laid out as its own headers define it. See
:doc:`/hosts/partnership`.

PRRTE is a host environment, and is tied more closely still: see
:doc:`prrte`.


Mixing versions at run time
---------------------------

Clients and servers of different PMIx releases work together:

* a server accepts clients and tools from PMIx v2.1 on, **when it is
  set up to take them** (below);
* a client or tool connects to servers from PMIx v3.2 on when PMIx was
  configured ``--enable-legacy-servers``. By default it connects only to
  servers of v7.0 or later, and refuses an earlier one with a message
  naming its release.

This matters most for containers, which carry their own copy of the
PMIx client library. It does not concern an application built against
an earlier release that loads the installed library: that application
is a client of the installed release.

**A server takes clients and tools of releases before v7.0 only when
both of these hold:**

* PMIx was configured with ``--enable-legacy-clients``. It is off by
  default.
* The server is told to take them: the ``ptl_base_legacy_clients`` MCA
  parameter set to ``true`` where the host environment's servers read
  it (a parameter file, or their environment), or the host's
  ``PMIX_SERVER_LEGACY_PEERS`` attribute.

Without them, such a client does not connect, and its ``PMIx_Init``
returns an error - ``PMIX_ERR_UNREACH``, for PMIx v4.x through v6.x. What
happens then is up to the library or program that made the call. Open MPI
runs the process as a *singleton* - a process on its own, unaware of the
rest of its job; another library may stop. An application in a container
built with an older PMIx release meets this under a default v7
server. Either set the server up to take earlier releases, or update
the PMIx library in the container.

Once a server takes them, earlier releases need no change of their own,
but the server identifies each one by finding its process, which it can
do only on Linux and macOS, for processes its user may look at, and for
a client started with its rank's connection token in its environment, as
the host's ``PMIx_server_setup_fork`` puts it there (see "Clients and
Tools of Earlier Releases" in
:doc:`/how-things-work/authentication/native`). A server
tells each process it starts which security mechanisms and datastores
it has, and an earlier release fails its init, or prints an error, over
one it does not have. So the server gives earlier releases only
``native`` and the ``hash`` datastore, and gives the full lists to
releases from v7.0 on (see :doc:`/how-things-work/connections`).

Configure ``--enable-legacy-servers`` wherever applications may carry
a PMIx v7 client library to a system whose resource manager runs an
earlier release - in a container image, for example. Without it, the
default, such an application's ``PMIx_Init`` fails there. With neither
legacy option - the default - the library leaves out the TCP transport
and the wire formats of earlier releases altogether.

See :ref:`label-version-numbers` and
:ref:`label-sysadmin-authentication`.
