<!--
  Copyright (c) 2026      Nanook Consulting  All rights reserved.

  $COPYRIGHT$

  Additional copyrights may follow

  $HEADER$
-->

# AGENTS.md: The PSEC `native` Component

`native` is PMIx's built-in, always-available security module. It
authenticates a connection using the operating system's own notion of the
peer's user and group — the effective `uid`/`gid` — with no external
daemon or library. Read the framework [`AGENTS.md`](../AGENTS.md) first;
this file covers only what is specific to `native`.

`native` uses the single-shot psec model: its credential (`create_cred`
+ `validate_cred`) decides every connection on its own, and it has no
handshake. The user-facing description is
[`docs/how-things-work/authentication/native.rst`](../../../../docs/how-things-work/authentication/native.rst).

## Files

| File | Contents |
|------|----------|
| `psec_native.h` | Declares the component and module symbols. |
| `psec_native_component.c` | Component struct and `component_query` (priority **10**, always available). |
| `psec_native.c` | The module: the credential and the identity rules. |
| `help-psec-native.txt` | Why a connection was refused: `unowned-peer`, `foreign-group`, `no-tcp-table`. |

## MCA parameters

None. A TCP peer the kernel cannot name is refused, whatever
`pmix_ptl_base.legacy_clients` says: a server opens a TCP listener only to
take legacy clients, and a claim names no one.

## The credential

`create_cred` (V2 protocol only) produces the peer's effective `uid_t`
and `gid_t`, and nothing more. A server reads those and **ignores
anything after them**, as every release has: a later release may append,
and must not be refused for it. (An unreleased trailer, `"PNX1"`, once
marked a peer able to run an AF_UNIX side handshake; it is gone, and a
server that sees it ignores it.)

## What `validate_cred` decides

After the `PMIX_CRED_TYPE` screen and the protocol checks (a
`PMIX_PROTOCOL_UNDEF` peer is refused explicitly):

1. **No connection** (`pr->sd < 0`, i.e. `PMIx_Validate_credential`):
   refused. The credential is only a claim.
2. **A local-transport connection** (`pr->transport->peer_identity`, the
   usock transport): the kernel's uid and gid for the far end are the
   peer's, whatever it claimed. Then `settle_identity()`, with the gid
   attested.
3. **Over TCP, the kernel names the owner** — `pmix_ptl_base_tcp_owner()`
   gives what `pmix_util_getid_tcp()` answered on ptl's search thread
   before `validate` was called (a peer that did not come through the
   listener is asked about on the spot). That function
   ([`src/util/pmix_getid.c`](../../../util/pmix_getid.c)) finds the
   peer's socket in this host's TCP table - on macOS, among the
   descriptors of the processes the server may describe, the owner being
   the user its holder runs as, so a server there that is not root finds
   only its own user's peers. That uid is the peer's uid -
   unless it is the overflow uid and `/proc/self/uid_map` has no line
   for it (`pmix_util_id_from_outside`), which is refused
   (`PMIX_ERR_INVALID_CRED`): it names no user of this namespace.
   The group is the claimed one (the kernel records none for a TCP
   socket). Then `settle_identity()`, with the gid not attested.
4. **Over TCP, the kernel cannot.** A peer at an address of this host
   (`peer_on_host`) that the table does not show (`PMIX_ERR_NOT_FOUND`) is
   refused (`unowned-peer`): its end is in the table once it has sent.
   On macOS that is also a peer of another user, to a server that is not
   root; the help text says so. A
   platform with no table (`PMIX_ERR_NOT_SUPPORTED`, and only that) is
   refused too: with legacy clients on, `no-tcp-table` is shown once per
   server, saying legacy clients are supported on Linux and macOS only;
   without them, verbose output only - there is no TCP listener to reach
   it then. On macOS, in a server taking legacy clients, the search for
   the holder is limited to `ptl_base_legacy_search_max_fds` descriptors
   (`pmix_util_tcp_search_max_fds`): past it the lookup answers
   `PMIX_ERR_RESOURCE_BUSY`, refused `PMIX_ERR_INVALID_CRED` with
   `search-limit` shown once per server. This lookup runs on ptl's
   search thread, as the later search for the holder's pid does. Any other failed lookup -
   `PMIX_ERR_OUT_OF_RESOURCE` (the server is out of descriptors or
   memory), `PMIX_ERR_BAD_PARAM`, `PMIX_ERR_NOT_FOUND` for a peer not at
   an address of this host - is no answer, and refuses the peer
   (`PMIX_ERR_INVALID_CRED`, verbose output only). A peer at an address
   not this host's never gets here:
   ptl refuses it first - a server takes peers on its own host only.

### `settle_identity()` — registered vs. claimed

`pr->info->host_registered` decides how an established identity is used:

- **Registered** (a client the host registered): the established uid and
  group must equal the registration. The credential's own claim is not
  compared: inside a user namespace it is the uid *there*, which is not
  the uid the host knows. On the local transport the group compared is
  the kernel's; over TCP it is the group the peer claimed (step 3), so
  there only the uid is the kernel's.
- **Claimed** (a tool, or a proc that connected before the host
  registered it): the established uid **replaces** `pr->info->uid`. On
  the local transport the claimed group stands if it is one of the
  process's groups (`pmix_server_process_in_group()`: the kernel's list
  that ptl recorded in `pr->kgroups` at connect, else the host's
  `PMIX_USER_GRPIDS` for the uid, else the attested gid alone), and the
  attested gid replaces it otherwise - the group database is not asked.
  Over TCP it stands if the user holds it (`pmix_psec_base_gid_held()`,
  or it is our own egid for our own uid), and is refused otherwise
  (`foreign-group`).

On success `*info` carries `PMIX_CRED_TYPE`, and `PMIX_USERID` /
`PMIX_GRPID` set to the identity settled on.

## Gotchas

- **Only a live connection has an owner.** `pmix_util_getid_tcp()`
  answers only for an `ESTABLISHED` entry that matches all four addresses
  and ports; a `TIME_WAIT`/`FIN_WAIT` entry carries no owner (Linux
  reports uid 0 for it). The unit test uses a closed connection to stand
  in for "a peer the kernel cannot see".
- **A relay's connection is the relay's.** A peer that comes over TCP
  through a process on this host that forwards connections (`socat`,
  `docker-proxy`) is reported by `pmix_util_getid_tcp()` as the relay's
  user: that is whose socket the server is connected to. Nothing in the
  connection tells a relay apart from the peer itself, so this is
  documented in `native.rst` (Limits), not handled in code.
- **There are no remote peers.** ptl refuses a TCP peer whose address
  is not this host's before native is asked, whatever mechanism it
  names. A tool where the kernel cannot name the server either may
  connect to a server of this release given its rendezvous file by name
  while it runs - see `pmix_ptl_base_check_server` in
  [`../../ptl/base/AGENTS.md`](../../ptl/base/AGENTS.md).
- **The `PMIX_PROTOCOL_UNDEF` rejection is explicit on purpose.** It does
  not rely on the `(uid_t) -1` initializers of `euid`/`egid` failing a
  comparison. Keep it explicit.
- **`test/unit/psec_credentials.c`** covers the credential's shape, both
  identity rules, and that a platform with no table refuses a TCP peer
  with and without legacy peers (`pmix_util_getid_test_no_tcp_table`); `test/unit/ptl_accept.c`
  covers a local-transport peer whose credential claims another user.
