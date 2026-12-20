
Session Directories
===================

In general, servers, tools, and application processes all have access to their own ``session directory`` - a location where scratch files can be safely placed with a reasonable guarantee of automatic cleanup upon termination. Session directories provide a safe location (i.e., in a temporary file system and guaranteed not to conflict with other sessions/jobs/applications) for executables to use when creating scratch files such as shared memory backing files and rendezvous files. PMIx and PRRTE also provide a reasonable guarantee that any files and/or subdirectories created under the specified location will be automatically cleaned up at finalize and/or termination. In this case, ``reasonable`` means that we will do our best to remove all files and subdirectories, but cannot fully guarantee removal in situations outside of our control (e.g., being forcibly terminated via `SIGKILL`).

   .. note:: In general, the host (e.g., PRRTE) is responsible for creating session
   		 	 directories. In some cases, PMIx creates a limited set of session
   		 	 directories if the host does not provide them - e.g., in the case of a
   		 	 self-launched tool - for storing contact information. This is outlined
   		 	 below.

The following attributes can be used to pass session directory information to the PMIx library:

* ``PMIX_SYSTEM_TMPDIR``: temporary directory for this system (typically ``/tmp`` for Linux systems).
  The PMIx server will place tool rendezvous points and contact info in this location. In the
  absence of this attribute during ``PMIx_Init`` (or the server/tool version), the PMIx library
  will first look for the ``TMPDIR`` envar, then ``TEMP``, and finally ``TMP`` - if none of
  those are found, the library will default to the ``/tmp`` location.

* ``PMIX_SERVER_TMPDIR``: session directory where the PMIx server will place client rendezvous
  points and contact info. If not provided, the library will first look for the ``PMIX_SERVER_TMPDIR``
  envar, then ``TMPDIR``, ``TEMP``, and finally ``TMP`` - if none of those are found, the
  library will default to the ``/tmp`` location.

* ``PMIX_TMPDIR``: top-level temporary directory assigned to a session. Often equated to
  ``PMIX_SERVER_TMPDIR`` by host environments.

* ``PMIX_NSDIR``: session directory assigned to a namespace. Usually placed underneath the
  ``PMIX_SERVER_TMPDIR`` and given a name based on the namespace itself.

* ``PMIX_PROCDIR``: session directory assigned to an individual process. Usually placed underneath
  the ``PMIX_NSDIR`` assigned to the namespace of the process, and given a string name equivalent
  to the rank of the process.

* ``PMIX_LAUNCHER_RENDEZVOUS_FILE``: the full path name of a file wherein a tool shall output its
  connection information - e.g., a launcher to store contact information so that a debugger
  can attach to it.

These same attributes can be used in calls to ``PMIx_Get`` by application processes to retrieve
the session directory locations for their own use.


Client Session Directories
--------------------------

The PMIx client library does not create its own session directories as it does not publish
contact information.  Host daemons often create one or more session directory levels for use
by client application processes (e.g., for storing shared memory backing files) - the location
of those directories is passed to clients using the above attributes.

As the client library never creates session directories, it does not perform any cleanup of
the session directory tree.


Tool and Server Session Directories
-----------------------------------

The PMIx library utilizes appropriate session directory locations to store one or more
"rendezvous files" - i.e., files containing connection information. Note that the library does not
always create all levels of the session directory tree, although the process
itself can of course create directories as it sees fit. Only the directories that (a) are required
for generating the particular rendezvous file, and (b) do not already exist are created. Only
directories actually created by the library are cleaned up and removed upon finalization.
A server's ``PMIX_SERVER_TMPDIR`` is not one of them: its local socket is made there before any
rendezvous file is written, so the directory must already exist. A directory the library made is removed
only once it is empty - another server may have put its own files there.

The following rendezvous files are provided:

* if ``PMIX_LAUNCHER_RENDEZVOUS_FILE`` is given (either via an attribute to an "init" function
  or as an envar), then the specified file (including any required path elements) will be created.
  Path elements below the server's tmpdir are created one at a time, without following a symbolic
  link, and one already there is used only if the server's user owns it.

* if the server declares that it will support tool connections (i.e., the ``PMIX_SERVER_TOOL_SUPPORT``
  attribute was provided to ``PMIx_server_init``), then the following rendezvous files will be created
  in ``<PMIX_SYSTEM_TMPDIR>/pmix-user.<uid>``, a directory of the server's user's own (or, when
  something else is at that name, in ``$XDG_RUNTIME_DIR/pmix`` where that is a directory of the
  user's that no other user can write):

    * a PID file: "<hostname>/pid/<pid>"

    * a namespace file using the nspace of the server: "<hostname>/ns/<nspace>"

  each path naming one thing once, so that no file's name is longer than a host name or a
  namespace.

* if the server supports tool connections and is also designated as a "system" server (i.e., the
  ``PMIX_SERVER_SYSTEM_SUPPORT`` attribute was provided as well), then a rendezvous file named
  "pmix.sys.<hostname>" will be created in the ``PMIX_SYSTEM_TMPDIR`` location.

* if the server supports tool connections and is also designated as a "session" server (i.e., the
  ``PMIX_SERVER_SESSION_SUPPORT`` attribute was provided as well, with a ``PMIX_SESSION_RNDZ_ID`` or,
  failing that, a ``PMIX_SESSION_ID``, without which it fails to start), then a rendezvous file
  "<hostname>/session/<rendezvous ID>" will be created in the same directory. A second server of
  the same session on the node fails to start.

* a server given ``PMIX_SERVER_RNDZ_DEFER`` - one of two servers of a namespace on a node, the host
  having chosen the other - writes neither the namespace file nor the session file, leaving both to
  the other server, and writes its PID file as before. It still takes tools: a tool naming the
  namespace or the session, or nothing, reaches the other server, and one naming this server's PID
  or URI reaches this one. See :doc:`ptl`, "Two servers of one namespace on a node".

* a server that takes clients and tools of releases before v7.0 (``ptl_base_legacy_clients``)
  also writes "pmix.<hostname>.tool.<pid>" and "pmix.<hostname>.tool.<nspace>" in the same
  directory, the names such a tool searches for - each only where it fits as a name.

* if the server is designated as a "scheduler" (i.e., the ``PMIX_SERVER_SCHEDULER`` attribute
  was provided to ``PMIx_server_init``), then a rendezvous file named "pmix.sched.<hostname>" will be
  created in the ``PMIX_SYSTEM_TMPDIR`` location.

* if the server is designated as a "system controller" (i.e., the ``PMIX_SERVER_SYS_CONTROLLER`` attribute
  was provided to ``PMIx_server_init``), then a rendezvous file named "pmix.sysctrlr.<hostname>" will be
  created in the ``PMIX_SYSTEM_TMPDIR`` location.
 
   .. note:: The above rendezvous files are additive - i.e., generating any one of the files has
             no bearing on whether another file will be output. A scheduler or system
             controller, which serves tools, writes its role's file and the PID and namespace
             files as well; one that is also the system server writes the system file too. Thus,
             a single server could generate anywhere from one to five (or more) rendezvous files
             spanning several directory levels.

   .. warning:: There is a potential conflict in rendezvous file names - e.g., if multiple processes
                declare themselves to be a "session" server on the same node. The format of the
                names used by PMIx are intended to support tool connection in the absence of specific
                connection directives - i.e., they provide a means by which PMIx can search for and
                find the rendezvous file for a particular type of process without requiring the user
                to manually identify it. Thus, a tool can request connection to the "system controller"
                without necessarily knowing the PID of that process and PMIx can facilitate the
                connection. As a result, only one system server can be operating on a node at a time.
                This is also (independently) true for schedulers and system controllers.

Rendezvous files are readable only by the server's user ID unless the ``PMIX_SERVER_ALLOW_FOREIGN_TOOLS``
attribute was provided, in which case they are readable by all users. A directory the library creates
to hold one is given a matching mode (0700, or 0755 for foreign tools). A directory that already exists
is used exactly as found - its permissions are never changed - so a private ``$TMPDIR`` keeps other
users' tools out regardless of how the files in it are marked.


