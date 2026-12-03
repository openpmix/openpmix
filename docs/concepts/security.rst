.. _std-chap-api-security:

Security
========

PMIx utilizes a multi-layered approach toward security that differs for client
versus tool processes. By definition, *client* processes must be preregistered
with the PMIx server library via the :ref:`PMIx_server_register_client(3)
<man3-PMIx_server_register_client>` API before they are spawned. This API
requires that the host pass the expected effective UID/GID of the client
process.

When the client attempts to connect to the PMIx server, the server shall use
available standard OS methods to determine the effective UID/GID of the process
requesting the connection. PMIx implementations shall not rely on any values
reported by the client process itself. The effective UID/GID reported by the OS
is compared to the values provided by the host during registration - if the
values fail to match, the PMIx server is required to drop the connection
request. This ensures that the PMIx server does not allow connection from a
client that doesn't at least meet some minimal security requirement.

Once the requesting client passes the initial test, the PMIx server can, at the
choice of the implementor, perform additional security checks. This may involve
a variety of methods such as exchange of a system-provided key or credential.
At the conclusion of that process, the PMIx server reports the client
connection request to the host via the :ref:`pmix_server_client_connected2_fn_t
<man5-pmix_server_module_t>` interface, if provided. The host may perform any
additional checks and operations before responding with either ``PMIX_SUCCESS``
to indicate that the connection is approved, or a PMIx error constant
indicating that the connection request is refused. In this latter case, the
PMIx server is required to drop the connection.

Tools started by the host environment are classed as a subgroup of client
processes and follow the client process procedure. However, tools that are not
started by the host environment must be handled differently as registration
information is not available prior to the connection request. In these cases,
the PMIx server library is required to use available standard OS methods to get
the effective UID/GID of the tool and report them upwards as part of invoking
the :ref:`pmix_server_tool_connection_fn_t <man5-pmix_server_module_t>`
interface, deferring initial security screening to the host. Host environments
willing to accept tool connections must therefore both explicitly enable them
via the :pmix:attr:`PMIX_SERVER_TOOL_SUPPORT` attribute, thereby confirming
acceptance of the authentication and authorization burden, and provide the
:ref:`pmix_server_tool_connection_fn_t <man5-pmix_server_module_t>` server
module function pointer.


.. _std-chap-api-security-obtain:

Obtaining Credentials
---------------------

Applications and tools often interact with the host environment in ways that
require security beyond just verifying the user's identity - e.g., access to
that user's relevant authorizations. This is particularly important when tools
connect directly to a system-level PMIx server that may be operating at a
privileged level. A variety of system management software packages provide
authorization services, but the lack of standardized interfaces makes
portability problematic.

This section defines two PMIx client-side APIs for this purpose. These are most
likely to be used by user-space applications/tools, but are not restricted to
that realm.

``PMIx_Get_credential``
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Get_credential(3) <man3-PMIx_Get_credential>`.

``PMIx_Get_credential_nb``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Get_credential_nb(3) <man3-PMIx_Get_credential>`.


.. _std-chap-api-security-attributes:

Credential Attributes
^^^^^^^^^^^^^^^^^^^^^

The following attributes are defined to support credential operations:

* :pmix:attr:`PMIX_CRED_TYPE` (char\*) |mdash| When passed in
  :ref:`PMIx_Get_credential(3) <man3-PMIx_Get_credential>`, a prioritized,
  comma-delimited list of desired credential types for use in environments
  where multiple authentication mechanisms may be available. When returned in a
  callback function, a string identifier of the credential type.

* :pmix:attr:`PMIX_CRYPTO_KEY` (pmix_byte_object_t) (deprecated) |mdash| Blob
  containing crypto key.


.. _std-chap-api-security-validate:

Validating Credentials
----------------------

Given a credential, PMIx provides two methods by which a caller can request
that the system validate it, returning any additional information (e.g.,
authorizations) conveyed within the credential.

``PMIx_Validate_credential``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Validate_credential(3) <man3-PMIx_Validate_credential>`.

``PMIx_Validate_credential_nb``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Validate_credential_nb(3) <man3-PMIx_Validate_credential>`.
