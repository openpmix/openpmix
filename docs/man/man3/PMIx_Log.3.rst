.. _man3-PMIx_Log:

PMIx_Log
========

.. include_body

``PMIx_Log``, ``PMIx_Log_nb`` |mdash| Log data to a set of logging channels.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix.h>

   pmix_status_t PMIx_Log(const pmix_info_t data[], size_t ndata,
                          const pmix_info_t directives[], size_t ndirs);

   pmix_status_t PMIx_Log_nb(const pmix_info_t data[], size_t ndata,
                             const pmix_info_t directives[], size_t ndirs,
                             pmix_op_cbfunc_t cbfunc, void *cbdata);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxClient()
  # the data is a list of Python ``pmix_info_t`` dictionaries
  pydata = [{'key': PMIX_LOG_STDERR,
             'value': "log this string", 'val_type': PMIX_STRING}]
  # the directives is a list of Python ``pmix_info_t`` dictionaries
  pydirs = []
  rc = foo.log(pydata, pydirs)

  # the non-blocking form returns as soon as the request has been accepted
  # and reports the result by executing a callback on the PMIx progress
  # thread. The callback is run if and only if the call returned
  # PMIX_SUCCESS, and must not itself make a blocking PMIx call.
  def donecb(status, cbdata):
      print("log completed:", foo.error_string(status))
  rc = foo.log_nb(pydata, pydirs, donecb, "mycbdata")


INPUT PARAMETERS
----------------

* ``data``: Pointer to an array of :ref:`pmix_info_t(5) <man5-pmix_info_t>` structs. Each
  entry names a logging *channel* (via its key) and carries the message to be logged on that
  channel (via its value).
* ``ndata``: Number of elements in the ``data`` array.
* ``directives``: Pointer to an array of :ref:`pmix_info_t(5) <man5-pmix_info_t>` structs containing
  instructions on requested markups (e.g., timestamp) and routing of the logged information.
* ``ndirs``: Number of elements in the ``directives`` array.

The non-blocking form takes two additional parameters:

* ``cbfunc``: Callback function of type :ref:`pmix_op_cbfunc_t <man5-pmix_op_cbfunc_t>` to be executed once the operation is
  complete.
* ``cbdata``: Opaque pointer that is passed, unmodified, to ``cbfunc``.


DESCRIPTION
-----------

The ``PMIx_Log`` function logs data subject to the services offered by the local PMIx server library
and its host environment. The ``data`` array specifies the information that is to be logged, while
the ``directives`` array controls formatting, routing, and other output options. Examples of messages
sometimes logged via this API include timestamped progress reports and error outputs.

``PMIx_Log`` is the blocking form: it does not return until the request has been handed off to every
servicing channel (or has failed). ``PMIx_Log_nb`` is the non-blocking form: it returns immediately,
and the provided ``cbfunc`` is invoked with the final status once the request completes. Callers of
the non-blocking form **must** keep the ``data`` and ``directives`` arrays valid until ``cbfunc`` is
invoked.

.. note::

  It is strongly recommended that the ``PMIx_Log`` API not be used by applications for streaming data,
  as it is not a "performant" transport and can perturb the application since it involves the local
  PMIx server and host daemon.

  Also note that a return of ``PMIX_SUCCESS`` only denotes that the data was successfully handed to the
  appropriate system call (for local channels) or the host environment, and does not indicate receipt
  at the final destination. For example, a return of ``PMIX_SUCCESS`` from a request to send an email
  message would only indicate that the message was passed to the local email server, and not that it
  had been delivered to the specified recipient.

Channels
^^^^^^^^

Each ``data`` element specifies the logging "channel" to be used (its key) plus the message to be
output via that channel (its value). The channel is selected by the *key* of the data item; a caller
never names a component directly. Supported channels include:

* :pmix:attr:`PMIX_LOG_STDERR` |mdash| output the message on the ``stderr`` file descriptor.
* :pmix:attr:`PMIX_LOG_STDOUT` |mdash| output the message on the ``stdout`` file descriptor.
* :pmix:attr:`PMIX_LOG_SYSLOG` |mdash| output the message to syslog. Defaults to ``ERROR`` priority. Will log
  to the global syslog if available, otherwise to the local syslog.
* :pmix:attr:`PMIX_LOG_LOCAL_SYSLOG` |mdash| output the message to the local syslog. Defaults to ``ERROR``
  priority.
* :pmix:attr:`PMIX_LOG_GLOBAL_SYSLOG` |mdash| forward the message to the system "master" and output it to that
  node's syslog. Defaults to ``ERROR`` priority. The relay to the gateway node is performed by the
  *host environment*, not by PMIx |mdash| the library has no way of knowing which daemon sits on the
  gateway. A PMIx server writes the entry itself only when it is the gateway (see
  ``PMIX_SERVER_GATEWAY``); otherwise it passes the request up to its host, and reports an error if
  there is no host to take it.
* :pmix:attr:`PMIX_LOG_EMAIL` (pmix_data_array_t\*) |mdash| send the message via email, described by an array
  of :ref:`pmix_info_t(5) <man5-pmix_info_t>` using the following ``PMIX_LOG_EMAIL_*`` attributes:

  * :pmix:attr:`PMIX_LOG_EMAIL_ADDR` (char*) |mdash| comma-delimited list of recipient email addresses.
  * :pmix:attr:`PMIX_LOG_EMAIL_SENDER_ADDR` (char*) |mdash| the sender's return email address.
  * :pmix:attr:`PMIX_LOG_EMAIL_SUBJECT` (char*) |mdash| the subject line for the email.
  * :pmix:attr:`PMIX_LOG_EMAIL_MSG` (char*) |mdash| the message body to be included in the email.
  * :pmix:attr:`PMIX_LOG_EMAIL_SERVER` (char*) |mdash| hostname or IP address of the eSMTP server.
  * :pmix:attr:`PMIX_LOG_EMAIL_SRVR_PORT` (int32_t) |mdash| the port on which the email server is listening.

  When the PMIx library sends the email itself (the ``smtp`` ``plog`` component), the site's MCA
  parameters decide who it goes to and who it comes from:

  * :pmix:attr:`PMIX_LOG_EMAIL_ADDR` is required, and every address in it must be one of the addresses in the
    ``plog_smtp_to`` parameter (compared ignoring case). Otherwise the request fails with
    ``PMIX_ERR_BAD_PARAM`` (no addresses given) or ``PMIX_ERR_NO_PERMISSIONS`` (an address not in the
    list), and no email is sent.
  * :pmix:attr:`PMIX_LOG_EMAIL_SENDER_ADDR` is ignored. The email comes from the ``plog_smtp_from_addr`` address,
    and its ``From`` header names the process that made the request.
  * :pmix:attr:`PMIX_LOG_EMAIL_SERVER` and :pmix:attr:`PMIX_LOG_EMAIL_SRVR_PORT` are ignored. The mail server is set by the
    ``plog_smtp_server`` and ``plog_smtp_port`` parameters.
  * Control characters in the subject are replaced with spaces.

  The component is not used unless both ``plog_smtp_to`` and ``plog_smtp_from_addr`` are set. A host
  environment that services ``PMIX_LOG_EMAIL`` itself sets its own rules.

Additional channels defined for future use, whose availability depends on host environment support,
include:

* :pmix:attr:`PMIX_LOG_JOB_RECORD` |mdash| insert the message in the resource manager's job record. Many host
  environments maintain a database or other log that includes data on job start/end times, resources
  used, and other statistics, and may support injecting application-provided messages into that record
  for historical purposes.
* :pmix:attr:`PMIX_LOG_GLOBAL_DATASTORE` |mdash| record the message in a host-provided global datastore.

In addition to the destination channels above, a ``data`` element may carry its message content
using one of the following keys:

* :pmix:attr:`PMIX_LOG_MSG` (pmix_byte_object_t) |mdash| a message blob to be logged.
* :pmix:attr:`PMIX_LOG_KEY` (char*) / :pmix:attr:`PMIX_LOG_VAL` (char*) |mdash| the key and value of a structured
  (key/value) log message. Used together.

Channel availability
^^^^^^^^^^^^^^^^^^^^^

A requested channel may be unavailable for two distinct reasons:

* **Build configuration.** A channel is serviced by a ``plog`` framework component, and a component may
  be omitted at build time when its dependency is missing (for example, the ``smtp`` component that
  services ``PMIX_LOG_EMAIL`` requires ``libesmtp``, and the ``syslog`` component requires
  ``syslog.h``).
* **Selection criteria.** A component that is present may still be excluded at run time by the MCA
  parameters described under `MCA PARAMETERS`_ below, or the channel may only be serviceable by the
  host environment rather than by the library.

By default, a data element whose channel cannot be serviced is simply skipped. A caller that requires a
particular channel to be serviced |mdash| and wants an error if it cannot be |mdash| marks that data
element as *required* by setting the ``PMIX_INFO_REQD`` flag defined in
:ref:`pmix_info_directives_t(5) <man5-pmix_info_directives_t>`. See `RETURN VALUE`_ for the resulting
status codes.

Directives
^^^^^^^^^^

The ``directives`` array qualifies how the request is handled. Commonly used directives include:

* :pmix:attr:`PMIX_LOG_ONCE` (bool) |mdash| log the request via only the first channel that can successfully
  service it, rather than via every matching channel. Channel order is significant only in this case
  (see ``plog_base_order`` under `MCA PARAMETERS`_).
* :pmix:attr:`PMIX_LOG_GENERATE_TIMESTAMP` (bool) |mdash| generate a timestamp for the log entry.
* :pmix:attr:`PMIX_LOG_TIMESTAMP` (time_t) |mdash| use the provided timestamp for the log entry.
* :pmix:attr:`PMIX_LOG_TAG_OUTPUT` (bool) |mdash| label the output with its channel name (e.g., ``stdout``).
* :pmix:attr:`PMIX_LOG_TIMESTAMP_OUTPUT` (bool) |mdash| prefix the printed output with a timestamp.
* :pmix:attr:`PMIX_LOG_XML_OUTPUT` (bool) |mdash| emit the output in XML format.
* :pmix:attr:`PMIX_LOG_SYSLOG_PRI` (int) |mdash| set the syslog priority level for syslog channels.
* :pmix:attr:`PMIX_LOG_SOURCE` (pmix_proc_t\*) |mdash| identify the process that is the source of the log
  request. A server sets this itself for a request a client or tool sends it, naming that
  process, and drops any the request carried; it does the same with ``PMIX_LOG_TIMESTAMP``,
  using the timestamp sent with the request, if any.
* :pmix:attr:`PMIX_LOG_AGG` (bool) |mdash| aggregate log messages and suppress duplicates based on their
  key/value pairs (see ``PMIX_LOG_KEY`` / ``PMIX_LOG_VAL``). Aggregation is on by default for a
  request that carries both ``PMIX_LOG_KEY`` and ``PMIX_LOG_VAL``; set this to ``false`` to log
  every copy. The first message with a given key and value is logged, later ones are counted, and
  the count is reported periodically and when the job ends. Messages are recorded per namespace:

  * a process logging its own message may name the namespace it is recorded under with a
    ``PMIX_NSPACE`` (char*) directive, and otherwise it is recorded under the process's own
    namespace;
  * a request a PMIx server receives from a client or tool is recorded under that requester's
    namespace. The server sets any ``PMIX_NSPACE`` directive in the request to that namespace
    before logging the request or passing it to its host.

  The key and value are compared exactly; a ``*`` in either is an ordinary character. The number
  of messages recorded is bounded by the ``plog_base_max_suppressed`` MCA parameter (see
  `MCA PARAMETERS`_).

* :pmix:attr:`PMIX_LOG_TARGET` (pmix_data_array_t\* of pmix_proc_t) |mdash| the only processes a
  ``PMIX_LOG_STDOUT`` or ``PMIX_LOG_STDERR`` message logged by a PMIx server is to reach. A
  server's own output goes to every tool registered for it, and every tool that connects to the
  server is registered for it; with this directive, only the registrations of the named
  processes are served, a rank of ``PMIX_RANK_WILDCARD`` naming every process of that
  namespace. A ``PMIX_REQUESTOR`` directive in the same request goes to them with the output,
  so a tool relaying for another - a scheduler, say - knows on whose behalf it was sent; the
  target list does not. The message is not cached for a later registration. When none of the
  named processes is registered - a tool that has disconnected - or the value is not an array
  of procs, the message is written to the server's own stream and to no tool. A client or tool
  writes its own output to its own stream, and ignores the directive.

The following directives request that the launcher log specific runtime events on the requestor's
behalf using ``PMIx_Log``:

* :pmix:attr:`PMIX_LOG_JOB_EVENTS` (bool) |mdash| log the ``PMIX_EVENT_JOB_START``, ``PMIX_LAUNCH_COMPLETE``,
  and ``PMIX_EVENT_JOB_END`` events.
* :pmix:attr:`PMIX_LOG_COMPLETION` (bool) |mdash| log the ``PMIX_EVENT_JOB_END`` event for the normal or
  abnormal termination of the spawned job, including the returned status code.
* :pmix:attr:`PMIX_LOG_PROC_TERMINATION` (bool) |mdash| log the ``PMIX_EVENT_PROC_TERMINATED`` event whenever
  a process terminates, whether normally or abnormally.
* :pmix:attr:`PMIX_LOG_PROC_ABNORMAL_TERMINATION` (bool) |mdash| log the ``PMIX_EVENT_PROC_TERMINATED`` event
  only when a process terminates abnormally.

It is possible to log messages to different channels using a single call to
:ref:`PMIx_Log <man3-PMIx_Log>`. In this case, only directives applicable to a given channel are used
when outputting to that channel. For example, a request that included a ``PMIX_LOG_TIMESTAMP`` directive
and an email message would cause the email to be time-stamped; if that same request also included a
``PMIX_LOG_LOCAL_SYSLOG`` element with a ``PMIX_LOG_SYSLOG_PRI`` directive, the syslog-related directive
would apply only to the syslog channel (though the timestamp would apply to both).

Multiple instances of the same attribute may be included in the ``data`` array |mdash| e.g., to send
different emails to various recipients, or to log messages to both the local and global syslog channels.

Ordering of output within a single channel is preserved in the order the corresponding data elements are
presented. Ordering is **not** guaranteed between different channels, nor between ``PMIx_Log`` output and
other output streams (for example, a ``PMIX_LOG_STDOUT`` request and a direct ``printf`` to ``stdout``
may interleave in either order).


MCA PARAMETERS
--------------

The following MCA parameters influence the behavior of ``PMIx_Log``. The complete, authoritative list of
parameters (with current values) can be displayed with ``pmix_info``.

* ``plog_base_order=<list>``, where ``<list>`` is a comma-delimited, prioritized list of logging channel
  names. Log requests are offered to channels in the given order. Order matters only when
  ``PMIX_LOG_ONCE`` is included in the ``directives``. A channel name may carry a ``:req`` (or
  ``:required``) suffix to mark it mandatory; if a required channel has no servicing component, channel
  selection fails.

* ``plog=<list>``, where ``<list>`` is a comma-delimited list of ``plog`` components to use. Note that
  "components" differ from "channels": a single component may service multiple channels.

* ``plog_smtp_to=<list>``, a comma-delimited list of the email addresses a ``PMIX_LOG_EMAIL`` request may
  name as recipients, and ``plog_smtp_from_addr=<address>``, the address every such email is sent from.
  Both must be set for the ``smtp`` component to be used. ``plog_smtp_timeout=<seconds>`` (default 30)
  bounds how long the component waits for the mail server at each step of sending; ``0`` uses the
  RFC 5321 values, which run to several minutes.

* ``plog_base_max_suppressed=<n>`` (default 1024), the most messages recorded for ``PMIX_LOG_AGG``
  duplicate suppression, each one a namespace, ``PMIX_LOG_KEY`` and ``PMIX_LOG_VAL``. When a new
  message would exceed it, the message matched least recently is dropped, after its accumulated
  count is reported; a later copy of a dropped message is logged again as a first occurrence.
  ``0`` records nothing, which turns duplicate suppression off.

* ``pmix_log_host_only=<true|false>``. When set to ``true``, the PMIx server library passes all log
  requests to its host environment for processing (via the ``pmix_server_log2_fn_t`` server module
  entry) and does not use the ``plog`` framework to service them.

.. caution::

  Host environments that set ``pmix_log_host_only`` are responsible for preventing an infinite loopback
  of logging requests, which can occur if the host itself calls ``PMIx_Log`` |mdash| such requests would
  be returned to the host via the ``pmix_server_log2_fn_t`` server module entry.


RETURN VALUE
------------

Both forms return one of the following status codes. For ``PMIx_Log_nb``, a return of ``PMIX_SUCCESS``
indicates only that the request was accepted; the final status is delivered to ``cbfunc``.

* ``PMIX_SUCCESS`` |mdash| the request was successfully handed off to every channel that could service
  it. When required data elements are present, this also indicates that all required channels were
  serviced.

* ``PMIX_ERR_PARTIAL_SUCCESS`` |mdash| at least one, but not all, of the requested channels serviced the
  request. This is returned when some data elements could be serviced and any remaining, unserviced
  elements were not marked required.

* ``PMIX_ERR_NOT_AVAILABLE`` |mdash| none of the requested channels could service the request, or a
  channel required by the caller (via ``PMIX_INFO_REQD``) was not available. A client that receives this
  status from its server will retry the request against its own local channels before reporting the
  error.

* ``PMIX_ERR_BAD_PARAM`` |mdash| the ``data`` array was ``NULL`` or ``ndata`` was zero.

* ``PMIX_ERR_INIT`` |mdash| the PMIx library has not been initialized.


EXAMPLES
--------

Log a message to ``stderr`` and, in the same call, request that it be inserted into the syslog with a
generated timestamp:

.. code-block:: c

    #include <pmix.h>

    pmix_info_t data[2];
    pmix_info_t directive;
    pmix_status_t rc;

    /* the data array names the channels and carries the messages */
    PMIx_Info_load(&data[0], PMIX_LOG_STDERR,
                   "unable to open input file", PMIX_STRING);
    PMIx_Info_load(&data[1], PMIX_LOG_SYSLOG,
                   "job 12345: unable to open input file", PMIX_STRING);

    /* the directive array qualifies how the logging is done */
    PMIx_Info_load(&directive, PMIX_LOG_GENERATE_TIMESTAMP,
                   NULL, PMIX_BOOL);

    rc = PMIx_Log(data, 2, &directive, 1);
    if (PMIX_SUCCESS != rc && PMIX_ERR_PARTIAL_SUCCESS != rc) {
        /* not even one channel could service the request */
        fprintf(stderr, "PMIx_Log failed: %s\n", PMIx_Error_string(rc));
    }

    PMIx_Info_destruct(&data[0]);
    PMIx_Info_destruct(&data[1]);
    PMIx_Info_destruct(&directive);


AVAILABILITY
------------

.. pmix:availability::

   PMIx_Log
   PMIx_Log_nb


.. include:: /man/no-blocking-in-progress-thread.rst


.. seealso::
   :ref:`PMIx_Info_construct(3) <man3-PMIx_Info_construct>`,
   :ref:`PMIx_Info_create(3) <man3-PMIx_Info_create>`,
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`,
   :ref:`pmix_info_directives_t(5) <man5-pmix_info_directives_t>`,
   :ref:`pmix_value_t(5) <man5-pmix_value_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`
