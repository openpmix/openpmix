Event Notification
==================

PMIx events are asynchronous notices tagged with a status code: a
process failed, a job ended, a group formed, a node went down, or
anything an application or host chooses to define. This page describes
how an event travels from the process that raises it to the handlers
that receive it, and what each component along the way does with it.

The pieces
----------

* **An event** is a status code, a source process, a range, and an
  optional array of ``pmix_info_t`` describing it.
* **The raiser** is whoever called ``PMIx_Notify_event``: a client, a
  tool, a PMIx server, or the host environment (through its server).
* **The range** (``pmix_data_range_t``) says which processes the event is
  meant for. It is an upper bound: see `Who receives an event`_.
* **A handler** is a function a process registers with
  ``PMIx_Register_event_handler`` for one code, several codes, or all
  codes (a *default* handler).
* **The server's registration store** records, for each code, which of
  its clients and tools registered for it. A server sends an event only
  to processes that registered for its code.
* **The notification cache** holds recent events so a process that
  registers a handler later can still be given them.

Registering a handler
---------------------

.. code-block:: text

   application                PMIx library (client)            PMIx server            host
   -----------                ---------------------            -----------            ----
   PMIx_Register_event_handler
        |
        +--> handler placed in the local lists
        |    (first / single-code / multi-code / default / last)
        |
        +--> code new to this process, or handler has directives?
                 yes: PMIX_REGEVENTS_CMD ----------------> stored in the
                                                           registration store
                                                                |
                                                                +--> system event code not
                                                                     yet forwarded? ----------> register_events
                                                                                                (host starts
                                                                                                 forwarding it)
                                                                |
                                                                +--> cached events with
                                                                     that code replayed
                                                                     to the new registrant
        <------------------------------------------------- ack (reference id)

* The library tells its server about a code only the first time any
  handler in the process registers for it, or when a handler carries
  directives the server needs. A second handler for a code already
  registered sends nothing.
* For a *system* event code - one the host generates, such as a node
  failure - the server asks the host to forward that code
  (``register_events`` in ``pmix_server_module_t(5)``).
* A handler's **source range** (``PMIX_RANGE`` or
  ``PMIX_EVENT_CUSTOM_RANGE`` at registration) never leaves the process.
  It is applied by the receiving process, not by the server.
* A handler registered with ``PMIX_RANGE_PROC_LOCAL`` never leaves the
  process at all.
* A server limits how many registrations one connection may hold (the
  ``pmix_server_max_event_regs_per_peer`` MCA parameter, 1024 by default,
  0 for no limit). One registration may name at most 65536 affected
  processes. Either is refused with ``PMIX_ERR_OUT_OF_RESOURCE``.

Raising an event
----------------

.. code-block:: text

   raising client/tool        its PMIx server                          host              other servers
   -------------------        ---------------                          ----              -------------
   PMIx_Notify_event
     |
     +-- PROC_LOCAL? --> handled in this process only, never sent
     |
     +--> PMIX_NOTIFY_CMD --> source set from the connection
          (local handlers     stamped with the raiser's PMIX_USERID/
           run too)           PMIX_GRPID; a few events refused
                              (see below)
                                 |
                                 +--> cached (unless PMIX_EVENT_DO_NOT_CACHE)
                                 +--> sent to each local client/tool that
                                 |    registered for the code and is allowed
                                 |    to receive it (`Who receives an event`_)
                                 +--> server's own handlers run
                                 +--> range beyond this node? -----> notify_event
                                                                       |
                                                                       +--> relayed with the
                                                                            same stamp --------> PMIx_Notify_event
                                                                                                   |
                                                                                                   +--> cached, sent to
                                                                                                        their own registered,
                                                                                                        allowed processes

What the server does with a client's or tool's event, in order:

#. **Sets the source** to the process the connection belongs to. A
   client cannot name another process as the source.
#. **Stamps the identity** - ``PMIX_USERID`` and ``PMIX_GRPID`` from the
   connection, replacing any the process supplied.
#. **Refuses a few events outright**, with ``PMIX_ERR_NO_PERMISSIONS``,
   before the host is told:

   * the group events only servers raise (``PMIX_GROUP_INVITED``,
     ``PMIX_GROUP_INVITE_ACCEPTED`` and the rest of that family);
   * a ``PMIX_GROUP_LEFT`` that names any process but the sender;
   * a ``PMIX_DEBUGGER_RELEASE`` that could reach a job the raiser's user
     may not access.

   It also refuses an event with more than one
   ``PMIX_EVENT_CUSTOM_RANGE`` (``PMIX_ERR_BAD_PARAM``).
#. **Caches** the event.
#. **Sends it** to the local clients and tools that registered for the
   code, never back to the raiser.
#. **Runs its own handlers** on it.
#. **Passes it to the host** (``notify_event`` in
   ``pmix_server_module_t(5)``) unless the range is
   ``PMIX_RANGE_LOCAL``. The host decides which other servers receive it
   and hands it to each with ``PMIx_Notify_event``.

An event the host or the server raises takes the same path from step 4
on. It carries no stamp of its own, so the server adds ``PMIX_USERID``,
and ``PMIX_GRPID`` if it names none, with its own user and group when
it accepts the event. The exception is an event the server raises for a
client or tool - a group invitation, its outcome, or a member's answer to
one - which it stamps with that process's user and group. A server passes an event it raised itself up to
the host unless the range is ``PMIX_RANGE_LOCAL`` or the event carries
``PMIX_EVENT_STAYS_LOCAL``. An event the host hands down is not passed
back up.

What the range means at a server
--------------------------------

.. list-table::
   :header-rows: 1
   :widths: 26 74

   * - Range
     - Delivered to
   * - ``PMIX_RANGE_PROC_LOCAL``
     - The raising process only. No server sees it.
   * - ``PMIX_RANGE_RM``
     - The server's own handlers, and the host. No client or tool.
   * - ``PMIX_RANGE_LOCAL``
     - Registered processes on this node. Not passed to the host.
   * - ``PMIX_RANGE_NAMESPACE``
     - Registered processes in the source's job.
   * - ``PMIX_RANGE_SESSION``, ``PMIX_RANGE_GLOBAL``,
       ``PMIX_RANGE_UNDEF``
     - Every registered process on this node, and every other node the
       host relays it to. Narrowing a session range to the session is
       the host's.
   * - ``PMIX_RANGE_CUSTOM``
     - The processes named in ``PMIX_EVENT_CUSTOM_RANGE``, wherever the
       host relays it. A server that is also a tool (a launcher) also
       sends it to every tool attached to it.

In every case the server further limits delivery by the raiser's
identity, as described next.

Who receives an event
---------------------

**An event reaches a process only if the user who raised it may access
that process's job.** "May access" is the same rule that governs every
other cross-job request - see :doc:`/hosts/access-control`.

**Who raised it.** Every event a server delivers carries the
``PMIX_USERID`` of the user who raised it:

* **A client or tool connected to this server**: the user of that
  connection, stamped by the server as above.
* **Another node, relayed by the host**: the ``PMIX_USERID`` the event
  carries. That is the stamp the raiser's own server put on it; a host
  relaying an event passes it along unchanged.
* **The host itself, or this server**: the server's own user, stamped
  when the event is accepted, except for a group event the server raises
  for a client or tool, which has that process's user. A host shares the server's process, so
  this is the host's identity too.

An event from the host whose ``PMIX_USERID`` or ``PMIX_GRPID`` is not a
number, or appears twice, is refused with ``PMIX_ERR_BAD_PARAM``.

**The check.** For each process the range would otherwise reach, the
event is sent if any of these holds:

#. the raiser is root, or the server's own user;
#. the process is in the same job as the event's source;
#. the rule in :doc:`/hosts/access-control` admits the raiser for the
   process's job - its owner, a user on its access list, or a member of
   a group on its access list.

The check runs **one way**. The raiser must be allowed into the
recipient's job. The recipient needs nothing from the raiser's job: it
is only being told something.

Which groups count:

* For a raiser on this node, the groups its process had when it
  connected - the same groups used for every other request it makes.
* For a raiser on another node, the groups the host registered for that
  user (``PMIX_USER_GRPIDS``), or else only the ``PMIX_GRPID`` stamped on
  the event.

The check is made everywhere a server hands an event to a client or
tool: the live delivery above, and both replays from the cache below. A
process it refuses is simply not sent the event; nothing is reported to
the raiser. ``PMIX_DEBUGGER_RELEASE`` is the one event refused as a
whole, as described above.

Receiving an event
------------------

.. code-block:: text

   PMIx server                    receiving process
   -----------                    -----------------
   PMIX_NOTIFY_CMD ------------>  event chain built
                                    |
                                    +--> internal observers (library's own)
                                    +--> "first" handler
                                    +--> single-code handlers
                                    +--> multi-code handlers
                                    +--> default handlers (unless
                                    |    PMIX_EVENT_NON_DEFAULT)
                                    +--> "last" handler
                                    |
                                    +--> no handler took it? parked in the
                                         process's own cache for a handler
                                         registered later

The receiving process walks its handlers in that order. Each handler is
called only if:

* the event's code is one it registered for (any code, for a default
  handler);
* its source range, if it gave one, admits the event's source; and
* the processes it asked about (``PMIX_EVENT_AFFECTED_PROC(S)``), if any,
  overlap those the event names.

Each handler is given the event's status, source and info - including
the raiser's ``PMIX_USERID`` and ``PMIX_GRPID`` - and the results of the
handlers before it, and must call the completion function it was handed.
Calling it with ``PMIX_EVENT_ACTION_COMPLETE`` ends the walk. A handler
registered as one-shot is removed once it has been called. Within a
category, a handler's position is set when it registers
(``PMIX_EVENT_HDLR_PREPEND``, ``_APPEND``, ``_BEFORE``, ``_AFTER`` and the
rest; see ``PMIx_Register_event_handler(3)``).

The library's own interest in an event - a group invitation's answers,
for example - is served by *observers*, which run before the handlers
and cannot be pre-empted by an application handler ending the walk.

The server filters only on the code, the event's own range and the
raiser's identity. Everything that depends on a particular handler is
done here, in the receiving process, because only it knows what each of
its handlers asked for.

The notification cache
----------------------

A server keeps recent events so a process can still be given an event
raised before it registered for it:

* **Later registration.** When a client or tool registers for a code, the
  server replays the cached events with that code to it, once each.
* **Tool connection.** When a tool connects, the server replays to it
  the cached events whose range - or list of named processes - includes
  it.
* **Size and age.** The cache holds ``pmix_max_events`` events (512 by
  default) and drops an event after ``pmix_event_eviction_time`` seconds
  (120 by default). Events whose source is in one job other than the
  server's own may fill at most ``pmix_max_events_per_source`` entries
  (a quarter of the cache by default); a job at that limit replaces its
  own oldest entry. The events also use at most 16 MB of memory, and those
  raised by any one user at most a quarter of that; beyond it the oldest go
  first, the user's own in the second case. A larger event is delivered but
  not cached.
* **Targeted events.** An event aimed at named processes
  (``PMIX_RANGE_CUSTOM``) leaves the cache once every named process has
  been sent it - or refused it by the check above.
* **A departed tool's events.** When a self-started tool leaves, the
  events it generated are dropped from the cache of the server it was
  connected to. The outcome of a group invitation it led
  (``PMIX_GROUP_CONSTRUCT_COMPLETE`` or ``PMIX_GROUP_CONSTRUCT_ABORT``)
  is kept: the members wait on it.
* ``PMIX_EVENT_DO_NOT_CACHE`` keeps an event out of the cache.

A client keeps a small cache of its own: an event its server forwarded
that none of its handlers took, and a ``PMIX_RANGE_PROC_LOCAL`` event it
raised. A handler registered later is given those.

Where the code lives
--------------------

* ``src/event/pmix_event_registration.c`` - handler registration and the
  local handler lists.
* ``src/event/pmix_event_notification.c`` - ``PMIx_Notify_event``, the
  server's delivery to its clients and tools (``_notify_client_event``),
  the client's send to its server, the receiving process's walk of its
  handlers, and the cache.
* ``src/server/pmix_server_events.c`` - the server's registration store,
  the replay to a later registrant, the up-calls to the host, and the
  screening of a client's event
  (``pmix_server_event_recvd_from_client``).
* ``src/server/pmix_server_access.c`` - the check of who may receive an
  event (``pmix_server_event_may_reach``).
* ``src/mca/ptl/base/ptl_base_connection_hdlr.c`` - the replay to a
  newly connected tool.
* ``src/event/AGENTS.md`` and ``src/server/AGENTS.md`` - the developer
  notes for all of the above.

Tests: ``test/unit/event_chain.c`` (the handler walk and observers),
``test/unit/event_forward.c`` (a real client behind a real server),
``test/unit/server_events.c`` (the server's registration store, delivery,
cache replay and the access check), and ``test/unit/tool_relay.c`` /
``tool_evcache.c`` (tools).
