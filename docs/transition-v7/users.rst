Running Jobs with PMIx v7
=========================

For people who run jobs. If you install PMIx or administer the system,
see :doc:`admins`.

Most jobs run under PMIx v7 exactly as before: same commands, same
output, no need to rebuild. This page covers the cases where you may
notice a difference.

.. important::

   **You do not need to recompile your application for v7.** A
   program built against any PMIx v4 or v5 release runs with the v7
   library as it is. Point its library path at the v7 installation, and run it.
   No special build of PMIx is needed: ``--enable-legacy-peers`` is
   not involved. See `Applications built with an earlier PMIx`_.


.. _label-transition-v7-no-rebuild:

Applications built with an earlier PMIx
---------------------------------------

**You do not need to rebuild.** A program built against any PMIx v4
or v5 release runs with the v7 library unchanged. Every release since
v3.1 has the same library name, ``libpmix.so.2``, and v7 keeps every
function, value, and structure layout those releases' programs use.
(That includes the library functions that the macros of v4.0 through
v4.1.2 call. v4.1.3 stopped exporting them, so a program built against
one of those releases could not start with v4.1.3, v4.2, or v5.0; it
can with v7.)

**What to do.** Make the program load the v7 library:

* set the library path to the v7 installation before you run it - on
  Linux, ``export LD_LIBRARY_PATH=<v7 prefix>/lib:$LD_LIBRARY_PATH``;
  or
* have your site install v7 in place of the earlier library.

To check, run ``ldd`` on the program: ``libpmix.so.2`` should resolve
to the v7 installation.

**No legacy support is needed.** The program now uses the v7 library,
so it connects to the v7 server as any v7 program does. Your site does
not need to build PMIx with ``--enable-legacy-peers`` (or
``--enable-legacy-clients``) for it, or turn anything on. That support
is only for processes that still *load* an earlier release's library
(see `Containers and older applications`_).

**Use the v7 launcher.** Run the job with the launcher your site
provides for v7 - for PRRTE, v5 or later. A launcher loads the PMIx
library too, and a launcher built for an earlier PMIx does not work
with v7 (see :doc:`/admin/prrte`).

**When this does not apply.** A program keeps its earlier library,
whatever the library path says, when:

* it runs in a container image that carries its own PMIx;
* it was linked statically with PMIx;
* it was linked with a fixed path to the earlier installation (an
  ``RPATH``) that the library path does not override. ``readelf -d``
  on the program shows ``RPATH`` if so (``RUNPATH`` is overridden).
  Install v7 in place of the earlier library, or rebuild.

Such a program needs a server that takes earlier releases; see the
next section.

**Rebuild in these cases:**

* the program uses one of three attributes whose string v7 corrected
  (see :ref:`label-version-numbers`);
* the program was built against PMIx v4.0.0 and waits for a debugger
  to release it. In v4.0.0 alone, the release event had a value it
  shared with another event, so the program does not see v7's.


Containers and older applications
---------------------------------

**What changed.** A container image carries its own PMIx library, and
so does a program linked with PMIx statically. A v7 server takes an
application whose PMIx library is older than v7 only if your site has
set it up to. By default it does not. (An application *built* against
an earlier release but running with the v7 library is not affected:
see `Applications built with an earlier PMIx`_.)

**What you see.** That depends on the library the application uses. When
the server does not take it, PMIx reports an error to that library in
each process, and the library decides what to do. Open MPI starts each
process as a *singleton*: it runs alone, and does not know about the
other processes in its job, so the program runs as many independent
one-process jobs. Beyond an error line from each process, nothing else
fails, and the job can look as if it is working. Another library may stop
the application with an error instead.

**What to do.**

* Ask your site whether its servers take applications of earlier
  PMIx releases. If they do not, ask for it, or
* update the PMIx inside the container to v7.

An application whose PMIx is v7 runs under servers from PMIx v3.2 on
only if that PMIx was configured ``--enable-legacy-servers``. Build
the PMIx in an image that way if the image may run on an older system.


Running tools and launchers
---------------------------

**What changed.** A tool - ``prun``, ``pterm``, a debugger, a monitor
- can reach a PMIx server only on the node it runs on. A tool on a
login node cannot reach a DVM running on compute nodes.

**What to do.** Run the tool on the node where the server it talks to
runs. For a launcher or a debugger, ssh to the node where the DVM
controller (``prte`` or ``mpirun``) is running, and start the tool
there. This is also the approach the DDT debugger recommends.

**Coming.** Launching from a login node will remain possible. The
method is being worked out: most likely ``prun`` will send its launch
request through PRRTE's own messaging rather than through PMIx.
Debuggers are not settled yet.

.. DRAFT: update when the login-node method is decided.


Other users' jobs
-----------------

**What changed.** A job's data, output, monitoring, and control
belong to the user who owns it. Another user's tool is refused, and
sees nothing of the job.

**What to do.** If you want a colleague, a group, or a monitoring
account to see your job, say so when you start it. The launcher sets
the job's access list from what you give it; for PRRTE, see the
``--rtos`` option of ``prun``. Whether tools of other users may
connect at all is the host's choice, not yours - ask your site.


Output files
------------

**What changed.** Files and directories created by ``--output
file=...`` or ``--output dir=...`` are written once, by ``prun`` or
``prterun`` on the node where it runs. They belong to you, and only you
can read them unless the job's access list names a group.

* Earlier releases also wrote them on the nodes your processes ran on.
  Look for them only where you started the job.
* With a name ending in ``:pattern``, processes given the same file name
  share the file, and it has the output of all of them. ``%h`` in the
  name is the node each process runs on.
* A job that your job spawns has the same kind of files, with its own job
  in the name, unless it names others. Before, its output went to the
  terminal.
* An existing file owned by someone else is not overwritten. The job
  runs, and PMIx reports once which file it could not open.


Temporary directory
-------------------

**Keep** ``$TMPDIR`` **short.** PMIx creates a local socket under it,
and a socket path is limited to about 100 characters. A server whose
path is too long fails to start. The default ``$TMPDIR`` on macOS is
too long: start the DVM or ``mpirun`` with a shorter one, for example
``TMPDIR=/tmp``.


Programs that exec or start helpers
-----------------------------------

**What changed.** Each process connects to its PMIx server once.

* A process that ``exec``\ s another program loses its connection.
  The new program is a new process to the server, not a member of the
  job.
* A helper process started *after* the parent called ``PMIx_Init``
  does not inherit the parent's identity, so it is not part of the job
  either.
* A helper started *before* ``PMIx_Init`` that calls ``PMIx_Init``
  itself, as the same rank, is refused: that rank already has its
  connection.

**What to do.** A wrapper script that sets things up and then
``exec``\ s the application is fine: the application is the first
program to call ``PMIx_Init``. If the wrapper itself uses PMIx, it
must not ``exec`` afterwards.


Settings that now fail
----------------------

**What changed.** PMIx no longer ignores a setting it cannot honor.
An MCA parameter naming a component that no longer exists, a user the
system does not know, or a relative path makes the process fail to
start, with a message saying which setting.

**What to do.** Check old parameter files and ``PMIX_MCA_*`` variables
in your scripts and shell start-up files. The removed and renamed
components are listed in :ref:`label-transition-v7-admin-settings`.
