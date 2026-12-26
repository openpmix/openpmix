<!--
  Copyright (c) 2026      Nanook Consulting  All rights reserved.

  $COPYRIGHT$

  Additional copyrights may follow

  $HEADER$
-->

# AGENTS.md: The `src/hwloc` Topology Layer

This document orients AI agents and human contributors working in
`src/hwloc`. It assumes you have already read the top-level
[`AGENTS.md`](../../AGENTS.md) — the golden rules (prefix conventions,
`pmix_config.h`-first include order, constant-on-the-left comparisons,
brace-everything, `#if` not `#ifdef` for logical macros, warning-free
under `--enable-devel-check`), the copyright-header requirement, the
**Version Interoperability / wire-format stability** rules, and the
**Backward Compatibility** rules (deprecated symbols live forever). All
of that applies here and is not repeated. This file covers what is
specific to `src/hwloc`: what this layer is, the topology-provenance
model it is built around, how the shared-memory / XML topology handoff
works, and the recurring pitfalls unique to wrapping hwloc.

## What this directory is

`src/hwloc` is **not** an MCA framework. There is no framework header, no
components, no selection logic — just three files compiled straight into
`libpmix` via [`Makefile.include`](Makefile.include) (the `sources +=` /
`headers +=` lists):

| File | Contents |
|------|----------|
| `pmix_hwloc.h` | the public-to-the-library API (all `pmix_hwloc_*` prototypes), plus four `pmix_ploc_base_*` ABI-preservation shims |
| `pmix_hwloc.c` | topology acquisition/sharing, cpuset & locality computation, device-distance computation, MCA params, finalize |
| `pmix_hwloc_datatype.c` | the `bfrops` datatype handlers for `pmix_cpuset_t` and `pmix_topology_t` (pack/unpack/copy/print/destruct/release/size) |

### Historical note: this *was* the `ploc` framework

Everything here used to be an MCA framework named `ploc` (PMIx LOCality)
with an `hwloc` component. That framework was collapsed into this plain
directory — there is **no `src/mca/ploc/` any more**. Three artifacts of
that history survive and you must respect them:

1. **`help-ploc.txt`** — the `show_help` file keeps the old name. It is
   referenced by string literal (`pmix_show_help("help-ploc.txt", …)`) in
   `pmix_hwloc.c`. Its content is compiled into the library; a plain
   `make` in a git clone regenerates it (top-level guide).
2. **The `pmix_ploc_base_*` shims** at the bottom of `pmix_hwloc.h` /
   `pmix_hwloc_datatype.c` (`_destruct_cpuset`, `_release_cpuset`,
   `_destruct_topology`, `_release_topology`). They exist **only** to
   preserve the exported symbol names (the `/**** PRESERVE ABI ****/`
   block). Each is a one-line forwarder to its `pmix_hwloc_*` twin. Do
   not delete them and do not add logic to them.
3. MCA parameter names are still registered under the `hwloc` component:
   `pmix_mca_base_var_register("pmix", "pmix", "hwloc", "hole_kind", …)`.
   **The registered name is `pmix_hwloc_hole_kind`** — framework *and*
   component — so the environment variable is
   `PMIX_MCA_pmix_hwloc_hole_kind` and the launcher form is
   `--pmixmca pmix_hwloc_hole_kind <value>`. Likewise
   `pmix_hwloc_verbose`, `pmix_hwloc_topo_file`, `pmix_hwloc_test_cpuset`,
   `pmix_hwloc_max_cpu_index`.
   An earlier revision of this file gave the shorter
   `PMIX_MCA_hwloc_hole_kind`, which does not exist — and an unrecognized
   MCA parameter is accepted **in silence**, leaving you on the default
   path while you believe you have changed it. That is not hypothetical:
   the dockerswarm XML-fallback case was written against the wrong name
   and passed while still running on shmem. Confirm a name with
   `pmix_info --all | grep <param>` rather than reading it off a doc.

## The single most important concept: the `source` string

Both public objects carry a provenance string:

```c
typedef struct { char *source; void *bitmap;   } pmix_cpuset_t;
typedef struct { char *source; void *topology;  } pmix_topology_t;
```

`source` names *which locality provider produced this object*. hwloc is
the only provider there is, so **every cpuset and topology is hwloc's,
whatever its `source` says** - `NULL`, `"hwloc"`, a versioned
`"hwloc:2.12.2"`, or another name - and no routine alters the caller's
`source` to say so. A copy names `"hwloc"`. The one exception is the
library's own flat form (`PMIX_HWLOC_FLAT_SOURCE`, below), whose payload
is a string, not an hwloc object. Every datatype routine and every query
that reads a caller's object asks one question, `pmix_hwloc_source_ok()` in
`pmix_hwloc.h`, which is false only for the flat form (`get_devices` and
`levelzero_hierarchy` are only ever handed `pmix_globals.topology`, never
flat, and do not ask):

```c
if (!pmix_hwloc_source_ok(cpuset->source)) {
    return PMIX_ERR_TAKE_NEXT_OPTION;   /* the flat form: not a bitmap */
}
```

Use it in any new entry point; never test for `"hwloc"` by hand. The
`ploc` design this replaced let a caller walk providers until one
claimed the object, and a copy that refused a source made
`PMIx_Value_xfer` hand back the caller's own struct, so two values freed
one. The same goes for a source a caller requests from
`pmix_hwloc_load_topology` - any request is served, its version not
compared - and for the prefix of a cpuset string, which
`pmix_hwloc_parse_cpuset_string` reads past whatever it says (to the last
colon, since a list holds none). Only `pmix_hwloc_locality_payload` still
tests a spelling: it strips an optional `"hwloc:"` from a locality string,
which otherwise has no prefix. The spellings in use:

- `"hwloc"` — bare, used when the version is unknown (XML-adopted,
  externally-provided, unpacked, copied).
- `"hwloc:<HWLOC_VERSION>"` — versioned, used for self-discovered and
  shmem-adopted topologies (`pmix_asprintf(&source, "hwloc:%s",
  HWLOC_VERSION)`).

`pmix_hwloc_generate_cpuset_string` prepends the `hwloc:` tag to its string
form (`"hwloc:0-3"`), the form `PMIX_CPUSET` carries; an unbound cpuset
(NULL bitmap) has no string, and the answer is success with NULL.

**Every list string is screened with `pmix_hwloc_cpulist_ok()` before
`hwloc_bitmap_list_sscanf`.** hwloc sizes the bitmap by the largest index it
is given, so each number in the list must be no larger than
`pmix_hwloc_max_cpu_index` (default 65535). It also sets a range's bits each
time the range is named, so a list may name no more processors in all than
there are indices up to that limit; hwloc names each one once. Every
place a list is parsed calls it: `pmix_hwloc_parse_cpuset_string`, the
rebuild of a flat cpuset in `pmix_hwloc_tma_copy_cpuset`, the token loop in
`pmix_hwloc_get_relative_locality`, and `pmix_hwloc_unpack_cpuset`, through
`pmix_hwloc_cpulist_size()`. The screen walks the
string the way hwloc does (`strtoul` base 0, one separator character after
each number), so a hex or signed number is bounded too; an open-ended `"N-"`
range bounds only `N`. A new parse site calls it as well.
`test_cpuset_index_limit` in `test/unit/hwloc_datatype.c` covers it.

**A received cpuset's bitmap is charged to its unpack.** One index at the
limit is a bitmap of 8 KiB from a list of five characters, and a message
can hold an array of them. So `pmix_hwloc_unpack_cpuset` gets the bitmap's
size from `pmix_hwloc_cpulist_size()` and charges it with
`pmix_bfrop_decompress_charge()` before allocating it. That is the allowance
for data that expands, not the one that is a multiple of the message's
bytes, which a well-formed cpuset could exceed. `test_cpuset_array_limit`
covers it.

**The locality strings do not.** `pmix_hwloc_generate_locality_string`
returns bare tokens — a real one off a 4-core Mac is
`"SK0:L20:L13:CR3:HT3:NM0"`, no tag — and that is what a host
environment stores as `PMIX_LOCALITY_STRING`. Note the ordering: the depth
loop walks the topology top-down (`SK`, `L3`, `L2`, `L1`, `CR`, `HT`) and the
**NUMA token is appended last**, because in hwloc 2.x NUMA nodes live at a
special negative depth (`HWLOC_TYPE_DEPTH_NUMANODE`) and are handled by a
separate call after the loop. Do not assume `NM` comes first. (The
`HWLOC_OBJ_NUMANODE` case inside the depth loop is consequently dead but
harmless — `hwloc_get_depth_type` never returns it for a positive depth.)
There is no room for a provider tag: the
token separator is itself `:`, so a leading `hwloc:` is indistinguishable
from a token unless you know to look for it. `get_relative_locality`
therefore accepts *either* spelling and identifies an unprefixed string by
its leading two-letter type code (`pmix_hwloc_locality_payload`). Requiring
the tag is what broke the documented use of `PMIx_Get_relative_locality` —
see item 8 below.

## Topology provenance model (`pmix_globals.topology`)

There is one process-wide cached topology: `pmix_globals.topology` (a
`pmix_topology_t`), guarded by `pmix_globals.external_topology`. The
whole point of `pmix_hwloc_setup_topology()` (server/tool startup) and
`pmix_hwloc_load_topology()` (client, and lazy fallback) is to populate
that cache from the **cheapest available source**, in this priority
order:

1. **Externally provided** (`PMIX_TOPOLOGY2`, or deprecated
   `PMIX_TOPOLOGY`, passed as an info to setup). Sets
   `external_topology = true`; the topology pointer is *borrowed*, not
   owned — `pmix_hwloc_finalize()` must **not** destroy it.
2. **hwloc shared-memory segment** (`PMIX_HWLOC_SHMEM_FILE` / `_ADDR` /
   `_SIZE` fetched from the server via GDS, then
   `hwloc_shmem_topology_adopt`). This is the "instant on"/no-copy path:
   every client mmaps the *same* physical pages the server wrote. (There
   used to be a `topo_in_shmem` flag set here; it gated the finalize-time
   cleanup of a segment only the *server* ever creates, so it made that
   cleanup unreachable — see item 9.) The file is opened with
   `O_NONBLOCK | O_NOFOLLOW` and adopted only if `fstat` says it is a
   regular file, owned by our euid or by root, with no group or other
   write bit, with exactly one link, and at least `_SIZE` bytes long;
   otherwise the client goes on to discover its own topology, as it
   does when the open fails. `test/unit/hwloc_adopt.c` has a real client
   meet a FIFO, a symlink and a short file at the name, and a real
   segment that is adopted with its owner's bits only and passed over
   when group- or world-writable or reached through a second link (those
   cases need `/proc/self/maps` to find a hole, so they run on Linux and
   skip on macOS).

   **The adopter trusts the segment completely.**
   `hwloc_shmem_topology_adopt()` checks the header and the ABI version
   and then follows every pointer stored in the mapping as it finds them,
   for as long as the topology is in use. So it is safe only while nobody
   less privileged than the adopter can write the file. That is what the
   owner, write-bit and link checks enforce on the reading side; on the
   writing side the server creates the file `0600`, exclusively, and
   *unmaps it once written* (inside `hwloc_shmem_topology_write()`), so
   the server itself never reads the segment back. Keep both halves.

   **Keep the segment `0600`; do not make it world-readable.** That
   means a client of a server running as another user (root) cannot open
   it and falls back to the XML, and that is deliberate.
   `hwloc__topology_dup()` copies writer-side pointers into the segment
   verbatim: the `binding_hooks` function pointers (the writer's libhwloc
   code addresses), `topology->tma` (a stack address in
   `hwloc_shmem_topology_write()`), and each object's `userdata` plus the
   `userdata_*_cb` callbacks (the host's heap and code addresses, when it
   hands us a topology it has decorated - PRRTE does). A readable
   segment publishes the writer's address-space layout to every reader.
3. **XML string** — `PMIX_HWLOC_XML_V2`, then `PMIX_HWLOC_XML_V1`
   (`hwloc_topology_set_xmlbuffer` + load). The v1 fallback exists to
   talk to peers built against hwloc 1.x.
4. **MCA `topo_file`** — an XML file named by
   `PMIX_MCA_pmix_hwloc_topo_file` (testing; again the doubled name).
5. **Self-discovery** — `hwloc_topology_init` + `set_flags` +
   `hwloc_topology_load`.

`pmix_hwloc_setup_topology()` is a thin wrapper around the real
`setup_topology()`, guarded by the file-scope `setup_done`/`setup_result`
latch so the work runs **exactly once** per init/finalize cycle. The
latch remembers the **answer**, not merely that it ran, and that
distinction matters: acquisition is allowed to fail without being fatal
(see below), so a latch that replayed `PMIX_SUCCESS` told every later
caller there was a topology to read. `pmix_hwloc_load_topology()` is
exactly such a caller — it falls back to setup and, on success, hands the
cache to `PMIx_Load_topology`, which then reported success while
returning a NULL topology.

**`pmix_hwloc_finalize()` resets the latch, and empties the cache even
when the topology is the host's.** The latch used to be a static local
to the wrapper, so it outlived the cache it described: the second
`PMIx_Init` in a process found it set, did not acquire, and
`PMIx_Load_topology` handed back a NULL topology as success. And a
host-provided topology's pointer used to be left in the cache at
finalize (not destroyed, correctly, but not cleared either), where the
next cycle's acquisition would find it and adopt it as current whether
or not the host still had it. Both are covered by
[`test/unit/hwloc_cycle.c`](../../test/unit/hwloc_cycle.c).

After acquiring the topology it
optionally *shares* it: exports v2 + v1 XML into
`pmix_server_globals.gdata` (so clients can fetch it) and, unless
`hole_kind == VMEM_HOLE_NONE`, writes it to a shmem segment in the
session dir and advertises the file/addr/size keys.

The segment file (`create_shmem_file()`, `shmem_file_is_ours()`,
`shmem_file_discard()`):

- **A name of the server's own:** `hwloc.<pid>.<random>.sm`, created
  exclusively relative to a descriptor on the tmpdir, never following a
  link. A name already there is never removed or reused - another is
  tried, up to eight times - so servers sharing a tmpdir each keep their
  own file, and nothing anyone else put there is touched.
- **Storage before the write:** `reserve_blocks()` allocates the whole
  length (`posix_fallocate`, else zeros through `pwrite`) before
  `hwloc_shmem_topology_write()`, which sizes the file and writes it
  through a shared mapping. A page the filesystem has no room for when
  that mapping first touches it is a SIGBUS, not an error, and the
  free-space check (`enough_space()`) runs before the file exists.
- **Readable by its owner only (0600).** Clients of the server's own
  user - or root - open it; any other client's open fails and it reads
  the XML. It is not made readable to them: see "Keep the segment
  `0600`" below. Sharing the topology in memory is an optimization, not
  a requirement.
- **Checked by identity:** before it is advertised, and before it is
  removed at finalize, the name must still lead to the file created
  (device and inode against the held descriptor). Otherwise it is not
  advertised, and whatever is at the name is left alone.
- `test/unit/hwloc_share.c` runs two servers in one tmpdir (Linux: it
  needs a VM hole; as root it runs them as another user, and checks
  that a root server's file cannot be opened by another user); `test/unit/rndz_stale.c` moves the
  tmpdir away and plants a decoy at the file's old name. All of the
`PMIX_HWLOC_*`/`PMIX_LOCAL_TOPO` keys it publishes are **deprecated keys
kept for older RMs** — see [`pmix_deprecated.h`](../../include/pmix_deprecated.h);
they are intentionally still emitted.

### Shared memory and the VM hole

Adopting a topology at a fixed virtual address requires the server and
every client to have the *same* address range free. `set_flags` +
`pmix_vmem_find_hole(hole_kind, …)` locate that range; `hole_kind` is set
from the `PMIX_MCA_pmix_hwloc_hole_kind` param (`none|begin|biggest|libs|
heap|stack`, default `biggest` — note the doubled `pmix_hwloc`, per the
warning above). If a hole can't be found or the backing store
lacks space (`enough_space()`, then `reserve_blocks()`), the code
**degrades gracefully to XML** — none of these are fatal. The two
`help-ploc.txt` topics (`target full`, `sys call fail`) are shown only at
`hwloc` verbosity above 1.

## The datatype handlers (`pmix_hwloc_datatype.c`)

These are registered into `bfrops` for `PMIX_PROC_CPUSET` (`pmix_cpuset_t`)
and `PMIX_TOPO` (`pmix_topology_t`); see
[`src/mca/bfrops`](../mca/bfrops/AGENTS.md). They are reached through the
`bfrops` driver and through the `data_array` destruct path in
`bfrop_base_tma.h`. Key facts:

- **cpuset is packed as its `hwloc_bitmap_list_asprintf` string.** A NULL
  bitmap (unbound process) packs as a NULL string. Symmetric on unpack.
- **"absent" is expressed as an empty object, not a NULL pointer.** Both
  packers handle a NULL `src` by writing a NULL string, but **a caller
  can never reach that branch**: `pmix_bfrops_base_pack()` rejects
  `NULL == src && 0 < num_vals` with `PMIX_ERR_BAD_PARAM` before
  dispatching to the type handler. So a caller saying "I have no
  topology, use yours" has to pass a zeroed `pmix_topology_t` — which is
  why `pmix_hwloc_pack_topology()` treats `NULL == src->topology` the
  same as `NULL == src`. `PMIx_Compute_distances_nb` passed the NULL
  pointer and its whole ask-the-server fallback failed with BAD_PARAM
  rather than sending; see
  [`src/client/AGENTS.md`](../client/AGENTS.md). `pack_cpuset` already
  handled the equivalent (`NULL == src->bitmap`). Keep both symmetric,
  and keep the wire form identical between the two spellings.
  **This applies to every handler, not just the packers.** `copy` and
  `print` both reach into the inner pointer through hwloc, and hwloc does
  not screen it: `hwloc_topology_dup()` reads its source's root object
  before it validates anything, and `hwloc_get_root_obj()` does not check
  at all. An empty topology copies to an empty topology and prints as
  "nothing"; it is not a bad parameter, because it is the only way the
  value can be expressed.
- **topology is packed as an XML string only.** hwloc 2.3+ embeds the
  `hwloc_topology_support` flags in the exported XML, and the unpacker
  recovers them by loading with `HWLOC_TOPOLOGY_FLAG_IMPORT_SUPPORT`
  (guarded by `#if HWLOC_API_VERSION >= 0x00020300`, since PMIx's floor is
  2.1). PMIx used to hand-serialize the three support sub-structs
  (`discovery`, `cpubind`, `membind`) as raw `PMIX_BYTE` blobs of
  `sizeof(struct ...)`; because those structs grow across hwloc releases,
  that made the wire format depend on the builder's hwloc ABI and could
  desync the buffer between peers on different hwloc versions. That
  serialization has been removed — do not reintroduce it.
- **the unpacked topology does NOT assert `IS_THISSYSTEM`.** A
  deserialized `PMIX_TOPO` is a *foreign* topology used only for
  structural queries (distances, copy, print, vendor check); the flag is
  reserved for the topology PMIx actually binds against, which is
  established in `pmix_hwloc.c`. This is what lets the print handler
  distinguish a real local machine from a support-less import.
- **`get_*_size` reports the storage the object carries BEYOND its struct.**
  The callers — `PMIx_Value_get_size` and the `data_array` size walker in
  [`bfrop_base_fns.c`](../mca/bfrops/base/bfrop_base_fns.c) — add
  `sizeof(pmix_topology_t)` / `sizeof(pmix_cpuset_t)` themselves (and
  `PMIx_Value_get_size` adds `sizeof(pmix_value_t)` on top, so the number a
  caller sees is larger than what this layer returns). A topology reports
  `hwloc_shmem_topology_get_length`; a cpuset reports the length of its
  list-format string, i.e. exactly what `pack_cpuset` writes. Anything that
  ignores its argument is wrong by construction — see item 10 below.
- **`destruct` frees the innards; `release(ptr, sz)` loops destruct over
  an array and then frees the array block itself.** Both
  `pmix_hwloc_release_cpuset` and `pmix_hwloc_release_topology` end with a
  `free()` of the passed array — keep them symmetric.
- **`copy` uses `hwloc_topology_dup` / `hwloc_bitmap_dup`.** A duplicated
  topology is a full independent copy that its owner must
  `hwloc_topology_destroy`.
- **A copy through an allocator stores the flat form.**
  `pmix_hwloc_tma_copy_cpuset` / `_tma_copy_topology` with a non-NULL
  `pmix_tma_t` - which only `gds/shmem3` builds, for its segments - cannot
  dup: hwloc allocates bitmaps and topologies itself. They store a cpuset
  as its list string (NULL when not bound) and a topology as its XML
  export (NULL when empty), from the allocator, under the source
  `PMIX_HWLOC_FLAT_SOURCE` ("pmix.flat") - the forms pack sends, and it
  accepts what pack accepts. A copy without an allocator rebuilds a live
  object from either form; `pmix_hwloc_copy_cpuset` / `_copy_topology`
  are that copy. `pmix_hwloc_source_ok()` is false for the flat source,
  so pack, print, compare, size, the queries and the plain destructors
  refuse a flat object instead of reading a string as hwloc's; a flat object is released with
  `pmix_hwloc_tma_destruct_*` and its allocator. **The rebuild is
  unpack's**: both load through `load_imported_xml()`, so a topology read
  from a segment has unpack's flags and I/O filter - no `IS_THISSYSTEM`,
  `IMPORT_SUPPORT` from 2.3 - and is the topology its reader got when it
  fetched the value from its server. Do not make the rebuild a
  `hwloc_topology_dup` look-alike; `test/unit/tma_segment_copy` compares
  it against pack-then-unpack.

## Callers (who depends on this layer)

- **`src/server/pmix_server.c` / `pmix_server_setup.c` / `pmix_server_ops.c`**
  — setup at server init; locality-string generation for clients; cpuset
  parse; distances.
- **`src/client/pmix_client.c` / `pmix_client_topology.c`** — load on
  demand; `PMIx_Get_cpuset`, `PMIx_Get_relative_locality`,
  `PMIx_Compute_distances`, `PMIx_Load_topology`, `PMIx_Parse_cpuset_string`.
- **`src/tool/pmix_tool.c`** — setup at tool init.
- **`src/mca/bfrops/base`** — the datatype handlers, via the registered
  type table and the `data_array` free path (`bfrop_base_tma.h`).
- **`src/mca/pgpu/{amd,intel,nvd}` and `pnet/{nvd,opa}`** — detect vendor
  PCI devices in the topology at component-open time, through
  `pmix_hwloc_check_vendor_baseclass(topo, vendorID, baseclass)` where a
  whole class family is meant (any GPU of a vendor: base class `0x03`,
  and for AMD also `0x12`, where an MI350 reports itself) and
  `pmix_hwloc_check_vendor(topo, vendorID, class)` where the subclass is
  itself the question (`pnet` telling `0x0207` from `0x0208`). Reaching
  for the exact form by default is how `pgpu/amd` came to check for a
  subclass its GPUs do not report.

## Threading

These functions are **synchronous transforms**, not thread-shifting
entry points — there is no caddy pattern here. They read and write
`pmix_globals.topology` (and, in setup, `pmix_server_globals.gdata`)
directly, on the assumption that they are called from the setup/teardown
path or from a progress-thread handler that already owns that state. Do
**not** call the acquisition routines (`setup`/`load`) concurrently; the
`setup_done`/`external_topology` guards are plain booleans with no
locking. The pure computational helpers (`generate_locality_string`,
`get_relative_locality`, `compute_distances`, the datatype handlers)
operate only on their arguments and are safe to call from any thread that
owns those arguments.

## Building

All three files are statically compiled into `libpmix`. There is **no
`configure.m4`** in this directory; whether hwloc is available at all is
decided by [`config/pmix_setup_hwloc.m4`](../../config/pmix_setup_hwloc.m4),
which enforces a **minimum hwloc of 2.1.0** (the code assumes 2.x APIs
throughout — `hwloc_shmem_*`, component blacklisting, `osdev.type`, etc.,
with no version `#if` guards). Editing `Makefile.include` only needs a
plain `make`, and so does touching `help-ploc.txt` in a git clone
(top-level guide). Because the environment always has hwloc on the dev machines,
`--enable-test-build` is not needed to compile-check this directory, but
a normal build does exercise it.

## An empty topology cache is a normal state

`pmix_globals.topology.topology` is **not** guaranteed non-NULL once the
library is up, and code in this directory that hands it to hwloc has to
say so rather than assume otherwise — hwloc dereferences whatever it is
given. Three ways it is legitimately empty:

- **A plain tool never acquires one.** `pmix_tool_init` calls
  `pmix_hwloc_setup_topology()` only inside its
  `PMIX_PEER_IS_LAUNCHER || PMIX_PEER_IS_SCHEDULER` branch, so an ordinary
  tool — a debugger, a query client — comes up with an empty cache and
  stays that way. `PMIx_Get_cpuset` is not restricted by role.
- **A server may fail to acquire one and carry on.**
  [`pmix_server.c`](../server/pmix_server.c) treats a failed setup as
  fatal *only* if it was asked to share the topology; otherwise it logs
  and continues, straight on into opening the `pnet` and `pgpu`
  components.
- **A client before `PMIx_Init` finishes**, which is the case
  `pmix_hwloc_load_topology()` exists to close.

Two consequences that are load-bearing:

- **A failure path must clear the cache, not just destroy the topology.**
  `hwloc_topology_destroy()` frees the object; leaving the pointer behind
  means the server walks freed memory and `pmix_hwloc_finalize()`
  destroys it a second time. Every failure exit in `setup_topology()` and
  in `load_xml()` goes through a `discard:` label for this reason — do
  not add a bare `return` after a destroy. `load_xml()`'s matters even
  though its caller falls through to the next acquisition method, which
  normally overwrites the pointer: it only overwrites it if *its*
  `hwloc_topology_init` succeeds.
- **Screen the cache before handing it to hwloc.**
  `pmix_hwloc_get_cpuset` and `pmix_hwloc_generate_locality_string` both
  do; `PMIx_Compute_distances`'s path screens the caller's structure
  instead (see below).

## Pitfalls specific to this directory

- **Screen `topo->topology`, not just `topo`.** A `pmix_topology_t` is a
  caller-supplied structure and `PMIx_Compute_distances` passes a
  non-NULL one straight through, so "the outer pointer is not NULL" says
  nothing about the inner one. `pmix_hwloc_get_devices`,
  `pmix_hwloc_levelzero_hierarchy` and `check_vendor` all screen both;
  `pmix_hwloc_compute_distances` screened only the outer one and reached
  `hwloc_topology_get_depth(NULL)`.
- **An OS device is not guaranteed to have a name.** hwloc's XML importer
  accepts `<object type="OSDev" .../>` with no `name` attribute, and a
  topology reaches this layer *as XML from somewhere else* — the local
  server's export, another node's, an unpacked `PMIX_TOPO` off the wire —
  so this is caller-supplied data, not a shape hwloc's own discovery
  produces. `pmix_hwloc_get_devices()` reports the name as `osname` and
  builds a GPU's or block device's uuid out of it, so it screens for it
  at candidate collection: a nameless device is skipped, and a named
  sibling on the same PCI function still gets to name the function.
  `osdev_named()` and `osdev_is_render_node()` already guarded it; the
  build loop did not, and `strdup(NULL)` is a segfault.
  `test/topologies/unnamed-osdev.xml` is the fixture.
- **An adopted topology cannot be re-written to shared memory.**
  `hwloc_shmem_topology_write()` on a topology obtained from
  `hwloc_shmem_topology_adopt()` reports a length like any other and then
  takes **SIGBUS** on the write (measured against hwloc 2.12).
  `hwloc_topology_export_xmlbuffer()` — v1 and v2 — works fine on one, as
  does `hwloc_shmem_topology_get_length()`. So a process that adopted its
  topology and was told to share it shares the **XML only**; that is what
  the `adopted` flag in `setup_topology()` is for. Sharing nothing at all
  (which is what that path used to do) is not a harmless simplification:
  every client then falls through to running `hwloc_topology_load()` for
  itself, which is the entire cost the sharing exists to avoid.
- **A locality string is text, and only its first token is vouched for.**
  `pmix_hwloc_locality_payload()` claims a string on its `hwloc:` prefix
  or on its leading two-letter type code; everything after that is
  whatever the caller or the host environment's `PMIX_LOCALITY_STRING`
  happened to contain. `pmix_hwloc_get_relative_locality` therefore
  checks for two shapes it used to mishandle. `PMIx_Argv_split`
  **drops empty fields**, so a payload that is empty or all separators
  (`"hwloc:"`, `"hwloc:::"`) splits to *nothing* and yields a NULL array
  rather than an empty one — so the array is checked for NULL before
  `set1[0]` is read. And the bitmap is read from offset 2 of each token,
  so a token shorter than its two-letter code is skipped rather than
  read. Two processes with no tokens in common share the node and
  nothing else, which is the honest answer for both.
- **A device uuid names the node the device is on, not the node reading
  the topology.** `pmix_hwloc_get_devices()` takes the hostname as a
  *required* parameter and `build_device_uuid()` uses it — neither reads
  `pmix_globals.hostname`, and a `NULL` is `PMIX_ERR_BAD_PARAM` rather
  than a convenience default. The reason is that the interesting caller
  reads someone else's topology: PRRTE's mapper runs on the head node and
  enumerates every compute node's devices, and while it read the global
  it stamped the head node's hostname onto every device in the job. The
  uuid travels *instead of* an ordinal precisely so a process can compute
  the same string locally from `PMIX_DEVICE_DISTANCES` and correlate the
  two, and that correlation then worked on exactly one node. Nothing
  detects it: the string is well-formed, unique, and consistently wrong.
  `pmix_hwloc_compute_distances()` is the one caller entitled to pass
  `pmix_globals.hostname`, because it measures against a cpuset of *this*
  machine's PUs and so can only ever be reading the local topology.
- **A GPU need not have an OS device.** PCI class `0x0302`, a 3D
  controller, is a GPU with no display function — what NVIDIA's
  data-center parts report. Without the NVIDIA backend, and on a driver
  that makes no DRM render node, hwloc reports such a card as a PCI
  function and nothing else: `test/topologies/slingshot.xml`, a real HPE
  Cray EX235n from hwloc 2.10.0, has four A100s like that. The OS-device
  walk in `pmix_hwloc_get_devices()` cannot find them, so a second pass
  over the PCI functions adds any `0x0302` function no OS device claimed,
  as a GPU. With no OS device to name it, it is named by its **bus id**
  (`osname` = `busid`, e.g. `0000:c1:00.0`), which `osdev_named()` already
  accepted for every device and which GPU runtimes accept when asked by
  bus (`cudaDeviceGetByPCIBusId`); its uuid is the ordinary GPU form with
  the bus id in the name's place (`gpu://<node>::0000:c1:00.0`), built by
  `build_device_uuid()` so there is still one grammar. `vendor_id`,
  `vendor` and `selector` are `NULL`: there is nothing to read them from,
  so a caller that must name the device to a runtime — PRRTE's mapper,
  `pgpu` — sees exactly that, and refuses or declines for the right
  reason rather than finding "no GPU". The display decoy is untouched: a
  VGA function (`0x0300`) with no render node or backend is still not a
  GPU, and `0x0380` functions still need an OS device. Because
  `pmix_hwloc_compute_distances()` enumerates through the same function,
  `PMIX_DEVICE_DISTANCES` reports these GPUs too, under the same names —
  deliberately, since the enumeration and the distances must agree.
  Covered by `test_3d_controllers`.
- **A caller's bus id is compared by value, not as text.** `osdev_named()`
  accepts a device's PCI bus id as one of its names, and the tools a
  caller copies one from print it differently: `lspci -D` and hwloc give
  the domain four hex digits (`0000:06:00.0`), `nvidia-smi` eight
  (`00000000:06:00.0`). It used to `strcasecmp` the caller's string
  against hwloc's rendering, so a bus id taken from `nvidia-smi` named
  nothing. `busid_named()` parses the four fields instead - domain
  required, each field plain hex of at most its width, so a sign, a `0x`
  or a trailing suffix is not taken for a number - and compares them with
  the function's. The bus id PMIx *reports* (`busid`, a GPU's `osname`
  and uuid) is still rendered four-wide, and a uuid is still matched as
  text: it is meant to be copied back exactly. Covered by
  `test_device_distances` in
  [`test/unit/hwloc_devices.c`](../../test/unit/hwloc_devices.c).
- **A network interface answers to its hardware address.**
  `osdev_named()` matches a caller's name against a network OS device's
  `Address` info, so `00:1b:21:63:5f:cd` names the port without the
  `ipv4://` its uuid wraps it in. It cannot be mistaken for a bus id
  (`busid_named()` requires a `.` as the third separator), but it is not
  always unique: Azure's accelerated networking gives the synthetic
  interface and its VF one MAC, so the address names both, and as a
  `PMIX_DEVICE_DIST_ORIGIN` it is refused as ambiguous.
  `test/topologies/test-topo.xml` has that pair; `test_mac_names` covers
  it.
- **`pmix_hwloc_device_names()` is the one place that says what a device
  directive may hold.** `PMIX_DEVICE_ID` and `PMIX_DEVICE_DIST_ORIGIN`
  accept a string, a `pmix_device_t`, or a data array of them (the
  assignment form `PMIx_Get` returns), and both
  `pmix_hwloc_compute_distances()` and the client's relay
  (`pmix_hwloc_device_ids_to_strings()`) go through it, so the two
  cannot drift. Three choices in it are load-bearing:
  - **A device is resolved by its osname first.** A uuid embeds the node
    name its *producer* used - PRRTE's mapper builds an assignment's
    uuids from `node->name` - while `compute_distances` builds the local
    ones from `pmix_globals.hostname`, and the two need not agree (a
    fully qualified name against a short one). The osname is what this
    node's own enumeration calls the device, which is also how `pnet` and
    `pgpu` resolve an assignment. `test_device_struct_inputs` runs with
    exactly that mismatch (`TESTHOST` against `"testhost"`).
  - **An empty array is an error, not "no device named".** The latter
    widens the request to every device on the node.
  - **The device's `type` is not consulted.** The name already
    identifies one device, and filtering by type could select a different
    OS device on the same function than the string form would.
  The relay converts because every server before v7.0 reads both keys as
  `value.data.string` with no type check, so a structured value sent to
  one would be misread rather than refused.
- **A device's vendor identity is usually absent, and that is not a
  failure.** `pmix_hwloc_device_t.vendor_id` carries the vendor's own name
  for the device — NVIDIA's `GPU-<uuid>` and its AMD and Level Zero
  equivalents — and hwloc records it only from the matching vendor backend
  (`NVIDIAUUID`, `AMDUUID`, `LevelZeroUUID`). An hwloc built without them
  describes the same GPUs with no way to name any of them, so `NULL` is
  the common answer and callers decide what it means.
  Two properties worth knowing: the identity is harvested across the
  whole PCI **function**, not read off the OS device that names it (with
  CUDA and NVML both loaded the function is named `cuda0` while the uuid
  sits on `nvml0`, so reading only the named device reports "no identity"
  on exactly the machines that have one); and *whether* a topology has
  identities is structural — an absent info attribute changes an object's
  info count, which `hwloc_topology_diff_build()` calls "too complex" —
  while the *values* are per-node and must be read from that node's own
  topology.
- **An NVIDIA GPU's identity can be read from the driver instead.**
  `pmix_hwloc_add_driver_identities()` walks the NVIDIA display-class PCI
  functions that carry no identity, reads the `GPU UUID` line of
  `<root>/driver/nvidia/gpus/<busid>/information` (`root` is `/proc`
  unless a test says otherwise), and records it on the **function** as
  `NVIDIAUUID` - the key and value NVML would have written. That is why
  `vendor_id_of()` and `osdev_named()` read the PCI object as well as its
  OS devices, and why a GPU with no OS device at all can now come back
  with an identity and a selector. Three rules govern it:
  - **Discovered topologies only.** The identity is this node's, so it is
    recorded by whoever just *sensed* the machine - `setup_topology()`'s
    discovery branch here, and `prte_hwloc_base_get_topology()` in PRRTE,
    whose topology PMIx is handed rather than discovering - and never on
    a topology read from a file, a buffer or another node, which would
    stamp this node's GPUs onto someone else's description. It runs before
    the topology is exported, so the identity travels with the XML.
  - **NVML wins.** A function that already carries an identity on itself
    or any of its OS devices is skipped, so the value is never recorded
    twice and never contradicts NVML.
  - **Only a well-formed identity is recorded.** The driver prints the
    `GPU-<uuid>` shape with every digit a `?` until the GPU is
    initialized, and such a value names nothing to CUDA; anything that is
    not `GPU-` plus hex digits and dashes is ignored and the GPU stays
    unnamed, as it was.
  Covered by `test_driver_identities` against `drm-4gpu`, `nvml-4gpu`
  and `slingshot`, with a fake procfs tree written under `TMPDIR`.
- **A NIC's identity is its name, and it is never missing.** For a
  network or OpenFabrics device `pmix_hwloc_device_t.selector` is the OS
  device name, because that is what every fabric library's
  device-selection variable accepts — `UCX_NET_DEVICES`, `NCCL_IB_HCA`,
  `FI_VERBS_DEVICE_NAME`. There is no vendor backend to be absent and
  nothing to translate, so unlike a GPU's it is always set. What *is* a decision is
  which of a function's OS devices supplies that name: one HCA presents
  both an OpenFabrics device (`mlx5_0`) and a network interface (`ib0`)
  on one PCI function, and `osdev_preferred()` takes the OpenFabrics one
  because the interface name is accepted by none of those variables.
  Left to hwloc's iteration order it was a coin flip. A Slingshot NIC is
  the same choice between two *network* devices: hwloc 2.14 and later
  report the interface (`hsn0`) and the CXI device (`cxi0`) on one
  function, both with subtype `Slingshot`, and `FI_CXI_DEVICE_NAME`
  refuses anything but `cxiN`. `osdev_is_cxi()` tells them apart by the
  `CassiniVersion` / `NID` infos hwloc records only on the CXI device,
  not by name; an older hwloc has no CXI device and the interface still
  names the function. Covered by `test_slingshot_names` against
  `test/topologies/rdma-fabrics.xml`, a synthetic node carrying one
  device of each RDMA fabric the `pnet` components handle.
  `pci_vendor` / `pci_class` come back alongside for the same reason: a
  NIC carries no vendor attribute and its name says nothing about who
  made it, so the PCI pair — the same one a component hands
  `pmix_hwloc_check_vendor()` — is the only way for a `pnet` component to
  pick its own hardware out of a process's assignment.
- **`selector` is not `vendor_id`, and the difference is Intel.**
  `pmix_hwloc_device_t.selector` is what to write in the vendor's
  device-selection variable, which for NVIDIA is the identity again
  (CUDA accepts NVML's `GPU-<uuid>` as hwloc records it), for AMD is the
  identity re-spelled (ROCm wants `GPU-` and the 16-digit unique id, and
  hwloc writes the id as bare hex or inside an AMD SMI UUID; a value in
  neither form makes ROCm show no GPU at all, so `amd_selector()` decodes
  both and declines what it cannot), and for Intel is not: the mask
  variable takes Level Zero device *ordinals*, so the selector is the
  ordinal the driver itself reported (`LevelZeroDriverDeviceIndex`).
  Three consequences. An ordinal says where a device sat in one
  enumeration, not which device it is, so it must never leak into
  anything that reports device *identity*. It is only meaningful
  alongside the hierarchy model that enumeration ran under — hence
  `pmix_hwloc_levelzero_hierarchy()`, whose "cannot tell" answer means
  "the models do not differ here" rather than a failure. And Intel's
  selector names **every** Level Zero root device on the card's PCI
  function, not one: under `FLAT` the card's tiles *are* the root
  devices, so one card is two ordinals, and reporting one of them would
  quietly hand a process half a GPU.
- **Check `source` with `pmix_hwloc_source_ok()`, never by spelling.**
  Every cpuset and topology is hwloc's whatever its `source` says, except
  the flat form; `PMIX_ERR_TAKE_NEXT_OPTION` is the answer for that one
  alone. Leave the caller's `source` as it is.
- **Borrowed vs. owned topology.** If `external_topology` is set, the
  topology belongs to the caller — never `hwloc_topology_destroy` it. The
  self-discovered / XML / shmem-adopted topology is owned by the library
  and destroyed in `pmix_hwloc_finalize()`. `source` is heap-allocated
  for the owned cache and must be freed there; the static
  `"hwloc:" HWLOC_VERSION` string handed back by `pmix_hwloc_load_topology`
  to callers who did not specify a source is **read-only — callers must
  not free it** (`pmix_hwloc_load_source`).
- **`PMIx_Load_topology` lends the cache; it does not copy it — and a
  caller's destruct of the lent handle must be a no-op on the topology.**
  The man page tells callers not to destruct the result, but released
  applications do (MPICH's `MPI_Finalize` does in builds that predate
  its own fix, through `PMIX_TOPOLOGY_DESTRUCT`), and that was harmless until
  `pmix_hwloc_finalize()` started destroying the cache. After that the
  hwloc object was destroyed twice — hwloc's `hwloc_components_fini`
  assertion — and on master the destruct `free()`d the static source
  first ([openpmix#4456](https://github.com/openpmix/openpmix/issues/4456)).
  So `pmix_hwloc_destruct_topology` clears a handle whose topology
  `pmix_hwloc_topology_is_lent()` recognizes without destroying it, and
  never frees `pmix_hwloc_load_source`. "Lent" means the current cache
  **or the one `pmix_hwloc_finalize()` last released**, because the
  caller's destruct can come after `PMIx_Finalize`, when the cache is
  empty. Three things follow:
  - **A refcount does not fit here**, though it looks like it should. A
    loan is never returned under the documented contract — Open MPI's
    `common_ofi.c` loads on every call and never destructs — so a count
    taken per loan never reaches zero, and finalize could never destroy
    the cache.
  - **A copy is still the caller's.** `hwloc_topology_dup` gives a
    different pointer, which the check does not match, so
    `PMIx_Data_copy`'d and unpacked topologies are destroyed as before.
  - **Reuse of a released address leaks rather than double-destroys.** If
    hwloc later hands that address to a topology somebody owns,
    destructing it is skipped. That is the safe way round, and is why
    the record is a `uintptr_t` that is only compared.

  Covered by
  [`test/unit/hwloc_lent_topology.c`](../../test/unit/hwloc_lent_topology.c),
  which destructs lent handles before and after finalize and across a
  second cycle.
- **Freeing hwloc objects with hwloc, PMIx allocations with PMIx.** XML
  buffers from `hwloc_topology_export_xmlbuffer` must be released with
  `hwloc_free_xmlbuffer` (not `free`); bitmaps with `hwloc_bitmap_free`;
  topologies with `hwloc_topology_destroy`. Strings built with
  `pmix_asprintf` use `free`.
- **Never hand-serialize hwloc structs by `sizeof`.** The
  `hwloc_topology_*_support` structs (and others) are hwloc-ABI
  quantities that grow across releases, so packing `sizeof(struct ...)`
  raw bytes makes the wire format depend on the builder's hwloc version
  and desyncs the buffer between mismatched peers. The topology support
  flags now ride inside the XML via `IMPORT_SUPPORT` instead (see the
  datatype section). If you ever need to ship another hwloc-derived value,
  serialize its *semantic content* (a string, a fixed-width field), never
  its in-memory struct.
- **Feature-test hwloc with `HWLOC_API_VERSION`, not `#ifdef`.** Flags
  like `HWLOC_TOPOLOGY_FLAG_IMPORT_SUPPORT` are enum values, not macros,
  so `#ifdef HWLOC_TOPOLOGY_FLAG_...` is always false and would silently
  disable the feature. Gate version-dependent code on
  `#if HWLOC_API_VERSION >= 0x000NNN00` (e.g. `0x00020300` for the 2.3
  support-import machinery, including the `misc`/`imported_support`
  member that does not exist in older headers).
- **hwloc may be parsing XML with its own minimalistic scanner, not
  libxml2.** Which one it uses is decided when hwloc is built, and a
  distro hwloc built without libxml2 - the one CI runs against - gets
  the hand-rolled fallback. It parses what hwloc itself exports and
  little else; notably it does not understand XML **comments**, so one
  `<!-- -->` in a topology file makes `hwloc_topology_load()` fail with
  "Failed to parse XML input with the minimalistic parser". Any hand-
  written topology XML - a test fixture, a bug reproducer - therefore
  has to stay within what that scanner accepts, and the failure only
  shows on a machine whose hwloc lacks libxml2. See
  [`test/topologies/Makefile.am`](../../test/topologies/Makefile.am).
- **`hwloc_topology_set_xmlbuffer` wants the NUL-inclusive length.**
  hwloc's `export_xmlbuffer` reports (and `set_xmlbuffer` expects) a
  length that *includes* the terminating NUL, so always pass
  `strlen(xml) + 1` — both `load_xml` and `pmix_hwloc_unpack_topology` do.
- **A topology's XML passes `pmix_hwloc_xml_ok()` before
  `hwloc_topology_set_xmlbuffer`.** It holds the text to limits far above
  what a real topology has, so that what a load costs is bounded: elements
  nested at most `PMIX_HWLOC_XML_MAX_DEPTH` (256) deep, an `nbobjs` that is
  a plain number up to `PMIX_HWLOC_XML_MAX_OBJS` (65535), an `os_index` on
  every PU and NUMA node that is a plain number up to
  `pmix_hwloc_max_cpu_index`, and a length that fits hwloc's `int`. The
  `os_index` of any other object is not checked: PCI devices and bridges can
  be in the millions. It also requires the sets hwloc writes: a `cpuset` on
  every object but Misc, Bridge, PCIDev and OSDev, a `nodeset` on a NUMA node
  or memory-side cache, a `complete_` set with each, and no `nodeset` without
  a `cpuset`. An attribute counts as there only if both of hwloc's readers see
  it: the built-in one stops at the first name, spacing or character reference
  it does not know and leaves out the rest of the element's attributes. The
  check reads the text once, before either of hwloc's readers does, so it also
  refuses what they could take differently than it did: comments, CDATA,
  processing instructions, entity declarations, a single quote around a value,
  and an encoding other than UTF-8. hwloc writes none of these; the two
  headers it does write, `<?xml ...?>` and `<!DOCTYPE topology SYSTEM
  "hwloc2.dtd">`, pass, and no other form of DOCTYPE does.
  `load_imported_xml()` and `load_xml()` are the two callers, and a new import
  of XML from another process calls it too. A file named by
  `pmix_hwloc_topo_file` is the site's own and is not checked.
  `test_topology_xml_limits` in `test/unit/hwloc_datatype.c` covers the check
  and unpack; `test/unit/hwloc_adopt.c` covers a client's `load_xml()`.
- **Never call `hwloc_get_common_ancestor_obj()` on an I/O object.** It
  climbs by comparing `depth`, and bridges, PCI devices and OS devices all
  carry fixed *negative* special depths rather than a place in that order.
  Given two PCI devices at different PCIe nesting - a GPU behind a switch
  and an HCA on a root port - it lifts one side onto its host bridge's
  parent and then walks the other past the root: **SIGSEGV**, measured
  against hwloc 2.12 on `test/topologies/multi-rc.xml`. It is safe between
  two objects of the CPU tree (a PU and a device's locality, which is how
  the process-relative distance uses it). For anything involving an I/O
  object use `common_ancestor()` in `pmix_hwloc.c`, which walks parent
  links.
- **How a distance is built.** `mindist`/`maxdist` are
  `(CPU-tree part) * PMIX_HWLOC_DIST_IO_SPAN + (I/O hops)`. The CPU-tree
  part is the historical measure (from a PU: inverted depth of the common
  ancestor with the device's locality; from a device: links between the
  two localities); the I/O hops count the path from the device's PCI
  function up to its locality, or, device to device, up to where the two
  meet. The span is larger than any real PCIe depth, so the I/O part only
  breaks ties the CPU tree leaves and cannot reorder anything it decided.
  The consequence worth remembering: **from a CPU, two NICs the same depth
  under two host bridges of one package tie**, because the package is
  equally close to both. Only `PMIX_DEVICE_DIST_ORIGIN` - measuring from
  the GPU - can tell them apart, and that was the reason for adding it.
- **A fabric device's uuid does not require its GUIDs.** `build_device_uuid()`
  uses `fab://<NodeGUID>::<SysImageGUID>` when both are present and the
  NodeGUID is non-zero; `fab://<NodeGUID>::<SysImageGUID>::<host>::<osname>`
  when they are present but zero (EFA reports exactly that - see
  item 30); and `fab://<host>::<osname>` when either is absent. The middle
  form keeps the two GUID fields **first** on purpose: Open MPI's OFI
  provider selection `sscanf`s them back out and compares them with what
  hwloc reports, and a zero-GUID device it matches today must stay
  matched. A network interface with no recognizable hardware address
  likewise falls back to `net://<host>::<osname>`. Refusing a uuid drops
  the device - and its whole PCI function, if it was the OS device chosen
  to name that function - from every enumeration, so no device type may
  make one mandatory.
- **Device distances depend on the cpuset covering something below the
  machine.** `compute_distances` returns `PMIX_ERR_NOT_AVAILABLE` when
  the only object covering the cpuset is the whole machine (common in
  odd containers), and `PMIX_ERR_NOT_FOUND` when no matching devices
  exist — neither is a hard failure.
- **`compute_distances` has one exit path, `cleanup:`.** It builds two heap
  things — the `dists` list and the `devids` argv from `PMIX_DEVICE_ID` — and
  the function has a dozen error returns scattered through a doubly-nested
  loop. Every one of them must reach `cleanup:` (set `rc`, `goto cleanup`).
  Adding a bare `return` there is how `devids` came to leak on *every* call,
  success included (item 12).
- **Render into `char string[PMIX_HWLOC_MAX_STRING]` and pass
  `sizeof(string)`.** The print handler formats object names, attributes and
  cpusets into one fixed stack buffer. Never hand a length constant that is
  not the buffer's own size — the two silently drifted apart once and a
  machine wide enough to need the full length wrote past the end of the
  buffer (item 11).
- **`hwloc_bitmap_weight()` returns `-1` on an infinitely-set bitmap**, not a
  count. Any bitmap that has been through `hwloc_bitmap_fill()` is infinite.
  Assigning that to a `size_t` yields `SIZE_MAX` and every arithmetic use
  downstream overflows.

## Auditing history (recently fixed — kept as landmarks)

The following defects were found and fixed while first auditing this
directory. They are recorded so the reasoning behind the current code is
not lost and so a future refactor does not silently reintroduce them:

1. **Array leak in `pmix_hwloc_release_topology`** — it destructed each
   element but did not free the array block, unlike its
   `pmix_hwloc_release_cpuset` sibling. Now it does; keep them symmetric.
2. **Container/source leak in `pmix_hwloc_load_topology`** — the
   "found in storage" branch took ownership of the `popptr()` container
   but never freed the emptied struct or its source. It now adopts the
   source directly and frees the container.
3. **Unguarded `strrchr` in `enough_space`** — the parent-directory
   computation dereferenced the `strrchr` result without a NULL check;
   it now returns `PMIX_ERR_BAD_PARAM` when no separator is present.
4. **`pmix_hwloc_get_topology_size` did no validation** — it now guards a
   NULL `ptr`/`ptr->topology` and applies the same `source` check the
   other datatype handlers use.
5. **`pmix_hwloc_parse_cpuset_string` wrote through its `const char *`
   input** — it temporarily NUL-terminated the caller's string to compare
   the `hwloc:` prefix, which is undefined behavior and crashes on a
   read-only string literal. It now compares in place without mutating.
6. **`pack_cpuset` / `print_cpuset` misread `hwloc_bitmap_list_asprintf`**
   — that function returns the character count (`-1` only on error), *not*
   `0` on success as its header comment claims, so the `0 != rc` checks
   treated every bound (non-empty) cpuset as a failure. They now test for
   a negative return.
7. **`generate_cpuset_string` / `generate_locality_string` read
   `cpuset->source` without a NULL check** — both compared the source with
   `strncasecmp` before validating it, so a cpuset carrying a bitmap but no
   source segfaulted. `generate_locality_string` did not check the `cpuset`
   pointer itself either. Both are reached through the public
   `PMIx_server_generate_*_string` APIs, so they have to screen whatever
   the host environment passes. They now
   return `PMIX_ERR_BAD_PARAM`, matching what `pmix_hwloc_compute_distances`
   already did, and set the output string to NULL on every failure path
   (the `TAKE_NEXT_OPTION` path previously left the caller's pointer
   untouched). Covered by `test_cpuset_string_bad_source` in the unit test.

8. **`get_relative_locality` demanded a prefix the generator never wrote**
   — `pmix_hwloc_generate_locality_string` emits a bare
   `SK0:L20:CR0:HT0` with no `hwloc:` tag, and a host environment stores
   that verbatim as `PMIX_LOCALITY_STRING`. But
   `pmix_hwloc_get_relative_locality` tested for an `hwloc:` prefix and
   returned `PMIX_ERR_TAKE_NEXT_OPTION` without it — so the usage
   [`include/pmix.h`](../../include/pmix.h) documents for
   `PMIx_Get_relative_locality` ("String returned by the
   `PMIx_server_generate_locality_string` API") yielded no locality at all,
   and every consumer saw unrelated processes. It now accepts either
   spelling via `pmix_hwloc_locality_payload`, which claims an unprefixed
   string only when it starts with one of our type codes so another
   provider's string is still passed on. That helper also NULL-checks, which
   the old `strncasecmp` did not. Found by the dockerswarm Python harness
   (`contrib/dockerswarm/run-python.sh`); the unit test had missed it for
   years by using hand-written `"hwloc:NM0:SK0:CR0:HT0"` literals instead of
   the generator's output — **when testing a consumer, feed it the
   producer's real output, not a literal you wrote to match.**

A second audit (July 2026) of the same directory found these:

9. **`pmix_hwloc_finalize` never reclaimed the shmem segment it created.**
   The cleanup block was gated on a `topo_in_shmem` flag that was set *only*
   on the ADOPT path — the client. But a client never sets `shmemfile` or
   `shmemfd`; the process that owns those is the **server** that *wrote* the
   segment in `setup_topology`, and it never takes the adopt path. So the
   block was unreachable for the only process it applied to: the descriptor
   and the path string leaked at every server finalize, and removal of the
   backing file was left entirely to session-dir teardown. The cleanup is now
   unconditional and runs before the external-topology early-out; the flag,
   having no remaining reader, is gone.
10. **`pmix_hwloc_get_cpuset_size` ignored its argument and returned
    `SIZE_MAX`.** It measured `hwloc_bitmap_weight()` of a *filled* bitmap —
    which is infinitely set, so hwloc returns `-1` — and cast that to
    `size_t`. `PMIx_Value_get_size` then added `sizeof(pmix_cpuset_t)` and
    wrapped; the `data_array` walker in `bfrops` accumulated `SIZE_MAX` per
    element. It now reports the length of the cpuset's list-format string,
    which is what actually goes on the wire.
11. **The topology print handler passed a length larger than its buffer.**
    `print_hwloc_obj` declared `char string[1024]` and then passed
    `PMIX_HWLOC_MAX_STRING` (2048) as the length to
    `hwloc_bitmap_snprintf`. A machine with enough PUs for the machine-level
    cpuset to render past 1024 characters overwrote `tmp`/`tmp2`/`pfx` and
    the frame beyond. The buffer is now `PMIX_HWLOC_MAX_STRING` and every
    call takes `sizeof(string)`. Covered by `test_topology_print_wide`,
    which builds a 4096-PU synthetic topology; it segfaults against the old
    code.
12. **`compute_distances` leaked its `devids` argv on every path** — the
    array built from `PMIX_DEVICE_ID` info was freed nowhere, success
    included, and several error returns also skipped the `dists` list. The
    function now has a single `cleanup:` exit that releases both.
13. **Missing NULL screening on public entry points.**
    `PMIx_Parse_cpuset_string` passes its arguments straight through, so a
    NULL string reached `strchr` and crashed; `PMIx_Get_cpuset`,
    `PMIx_Compute_distances` and `pmix_hwloc_check_vendor` dereferenced
    caller-supplied pointers unchecked. A failed
    `pmix_hwloc_parse_cpuset_string` also left a half-built bitmap and source
    on the caller's struct, which the caller had no reason to destruct.

    **Two entry points were missed by that sweep and fixed later** — worth
    knowing, because between them they define the shape of the problem:

    - `pmix_hwloc_load_topology()` read `topo->source` as its first act, so
      `PMIx_Load_topology(NULL)` segfaulted. It sits directly between the
      two functions that *were* hardened, which is exactly why it was easy
      to skip: the screen is per-function, and reading the neighbours does
      not tell you about the one in the middle. When auditing this file
      for NULL screening, work from the list of public `PMIx_*` entry
      points in [`src/client/pmix_client_topology.c`](../client/pmix_client_topology.c)
      (which validate nothing themselves — the screening contract lives
      here), not from the functions that look related.
    - `pmix_hwloc_get_relative_locality()` wrote `*loc` on every path that
      got past its input checks, so a NULL OUT parameter was a store to
      address zero. Note what it takes to *reach* that store: both
      locality strings must be well-formed enough to survive
      `pmix_hwloc_locality_payload()`. A test built from junk strings
      returns early and looks like it passes.

    Both are covered by `test_topology_bad_params()` in
    [`test/unit/client_api.c`](../../test/unit/client_api.c).
14. **`setup_topology` did `strdup(topo->source)` on a host-provided
    `PMIX_TOPOLOGY2`.** A host is not required to label the topology it hands
    over, and `strdup(NULL)` is undefined. It now falls back to the
    unversioned `"hwloc"` spelling, as the deprecated `PMIX_TOPOLOGY` path
    already did, and skips an entry with no topology at all.
15. **`generate_cpuset_string` did not check
    `hwloc_bitmap_list_asprintf`** — the same misread corrected in
    `pack_cpuset`/`print_cpuset` (item 6), left behind in the third caller.
    On failure the output pointer was uninitialized.

16. **`compute_distances` could not produce a distance *range*.** It
    measured `hwloc_get_common_ancestor_obj(topo, obj, tgt)` inside the
    loop over PUs — but `obj` is the single lowest object covering the
    *whole* cpuset and `tgt` is the device, so neither varies with the
    loop index. Every iteration computed the same value, the PU was
    fetched and then ignored, and `mindist == maxdist` came back for every
    device on every machine.
    [`pmix_device_distance_t(5)`](../../docs/man/man5/pmix_device_distance_t.5.rst)
    is explicit that the pair exists "to support cases where the process
    may be bound to more than one location, and those locations are at
    different distances from the device" — a case the implementation could
    not express. The ancestor is now taken between **this PU** and the
    device. `obj` still serves its other purpose: proving the cpuset
    covers something below the machine (the `PMIX_ERR_NOT_AVAILABLE`
    early-out). Additionally, when no PU in the topology intersects the
    cpuset nothing was measured and the result was `mindist = UINT16_MAX,
    maxdist = 0` — simultaneously "unknown" and "as close as possible",
    and `min > max` besides; both fields now report the documented
    `UINT16_MAX` sentinel. Covered by `test_compute_distances_range`,
    which drives `test/topologies/test-topo.xml` (two packages, real
    NICs) and fails against the old code.

A third audit (August 2026) added these:

17. **A failed acquisition left a freed topology in the cache.** Four exits
    in `setup_topology()` and three in `load_xml()` called
    `hwloc_topology_destroy()` and returned without clearing
    `pmix_globals.topology.topology`, and one more (a
    `hwloc_topology_set_xml()` that fails) returned without destroying at
    all, leaving an initialized-but-unloaded topology behind. Because a
    server treats a failed acquisition as non-fatal unless it was asked to
    share, it then carried straight on to open the `pnet` and `pgpu`
    components against that pointer, and `pmix_hwloc_finalize()` destroyed
    it a second time — hwloc catches that one itself, with an assertion
    failure in `hwloc_components_fini`. Reproducible with
    `PMIX_MCA_pmix_hwloc_topo_file` pointing at a document that is
    well-formed XML but carries no machine: `set_xml()` accepts it and
    `load()` rejects it, which is the one shape that reaches the
    destroy-and-return path rather than failing earlier. Covered by
    [`test/unit/hwloc_setup_fail.c`](../../test/unit/hwloc_setup_fail.c),
    which needs a binary of its own because acquisition runs once per
    process.
18. **The one-shot latch recorded that acquisition had run, not what it
    answered**, so every later call returned `PMIX_SUCCESS` — and
    `PMIx_Load_topology` reported success while handing back a NULL
    topology. Same test.
19. **`pmix_hwloc_get_devices()` crashed on an OS device with no name**
    (`strdup(NULL)`), and `pmix_hwloc_compute_distances()` dereferenced a
    caller's `topo->topology` without screening it. See the pitfalls above
    for both; covered by `test_unnamed_osdev` in
    [`test/unit/hwloc_devices.c`](../../test/unit/hwloc_devices.c) and by
    `test_compute_distances_bad_params`.
20. **`pmix_hwloc_get_relative_locality` did not handle a NULL argv or
    tokens shorter than their two-letter code.** See the pitfall above;
    covered by `test_relative_locality`.
21. **A topology adopted from shared memory ignored `share`.** See the
    pitfall above.
22. **The deprecated `PMIX_TOPOLOGY` arm did not screen a NULL pointer**,
    while the `PMIX_TOPOLOGY2` arm beside it does (item 14). Taking it
    latched `external_topology` against a topology we then discovered for
    ourselves, so `pmix_hwloc_finalize()` declined to release it and the
    `strdup("hwloc")` source was overwritten unfreed.
23. **`pmix_hwloc_generate_locality_string` did not check
    `hwloc_bitmap_list_asprintf`** — the fourth and last caller carrying
    the misread corrected in items 6 and 15; on failure `tmp` was
    indeterminate and was both printed and freed.
24. **`(info, 0)` was not read as "no directives".**
    `pmix_hwloc_compute_distances` keyed its default device-type set on
    `NULL == info` alone, so a caller passing a non-NULL array with
    `ninfo == 0` got "every type there is" — block and DMA devices
    included — where `(NULL, 0)` got the curated set. Every other PMIx
    entry point reads the two spellings the same way.
25. **The `PMIX_TOPO` handlers other than the packers did not accept the
    empty topology.** `pmix_hwloc_copy_topology` and
    `pmix_hwloc_print_topology` dereferenced `src->topology` through hwloc,
    so a `pmix_value_t` carrying the documented "no topology, use yours"
    value segfaulted on `PMIx_Value_xfer` and on `PMIx_Value_string`. See
    the datatype section above.
26. **`pmix_hwloc_pack_topology` released hwloc's XML buffer with `free()`.**
    hwloc dispatches the export to whichever XML backend it was built with,
    and the libxml one allocates through libxml2
    (`xmlDocDumpFormatMemoryEnc`) and releases with `xmlFree`. The rule was
    already written down in the pitfalls below and already followed by the
    exporters in `pmix_hwloc.c`; this one call site was the exception.
27. **`pmix_hwloc_unpack_cpuset` ignored the parse status** of
    `hwloc_bitmap_list_sscanf`, so a bitmap string that did not survive the
    wire produced a half-filled bitmap indistinguishable from a real
    binding. `pmix_hwloc_parse_cpuset_string` screens the same call.
    `pack_cpuset`'s NULL-source arm likewise returned `PMIX_SUCCESS` while
    discarding the pack status, which would leave the buffer a field short
    and desync the peer that reads it.
28. **Both value comparators handed the renderers the wrong pointer.** In
    [`bfrop_base_cmp.c`](../mca/bfrops/base/bfrop_base_cmp.c), `cmp_topo`
    called `pmix_hwloc_print_topology(t1->topology)` — the inner
    `hwloc_topology_t` — where the function takes a `pmix_topology_t *`,
    and `cmp_cpuset` did the identical thing with `cs1->bitmap`. Both
    members are `void *`, so both converted **silently**, and each
    renderer then read its `source` field out of the head of
    `struct hwloc_topology` / `struct hwloc_bitmap_s` — a pointer
    assembled from the unsigned counters that live there — and handed it
    to `strncasecmp`. Reachable from `PMIx_Value_compare` on any two
    `PMIX_TOPO` or `PMIX_PROC_CPUSET` values whose sources match, which
    is what comparing one to itself does.

    **This is the shape to grep for in this directory's callers.** Both
    public objects are `{char *source; void *thing;}`, and every entry
    point here takes the *struct*; passing the inner `void *` instead is
    the one mistake C will not diagnose, and the resulting garbage
    pointer is read by the very first line of the function. The two
    comparators were the only sites, and are covered by
    `test_topology_value_compare` and `test_cpuset_value_compare`.
29. **Shmem address and size were `uint64_t`** where one becomes a `void *`
    and the other is hwloc's `size_t` length, and `popsize()` returned
    `UINT64_MAX` as its sentinel from a `size_t` function. Both are now
    `size_t`/`SIZE_MAX`, and the three fetched values are checked for the
    sentinel before an adopt is attempted.
30. **A fabric device without usable GUIDs was dropped or duplicated.**
    `build_device_uuid()` refused a uuid to any OpenFabrics device lacking
    either GUID, which removed it from every enumeration - and because the
    OpenFabrics device is preferred to name a PCI function, an HCA with a
    NodeGUID but no SysImageGUID took its IPoIB interface with it. A device
    exposing its GUIDs as zeros, which real EFA does (a `c7gn.16xlarge` on
    kernel 6.5 reports `0000:0000:0000:0000` for both), got
    `fab://0000:0000:0000:0000::0000:0000:0000:0000` - the same uuid as every
    other EFA device on the node, so naming one by uuid named them all. See
    the pitfall above for the forms that replaced both. Covered by
    `test_fabric_uuids` in
    [`test/unit/hwloc_devices.c`](../../test/unit/hwloc_devices.c).
31. **Naming several devices returned only the first.**
    `pmix_hwloc_compute_distances` passed `devids[0]` to the enumerator and
    then "filtered the rest" out of a result that could only ever contain
    the first. It now enumerates once per name and reports a device named
    twice (`mlx5_0` and `ib0`) once. Covered by `test_named_devices`.

Not a defect, but worth knowing before you "fix" it:

- **`hwloc_get_type_depth(..., HWLOC_OBJ_PU)` is cast to `unsigned`.** If
  PU is absent it returns `HWLOC_TYPE_DEPTH_UNKNOWN` (-1); the cast makes
  `width` zero and the loop simply does not run. Safe, but not obviously
  so.
- **An `info` array that names a device but no `PMIX_DEVICE_TYPE` still
  searches every device type.** `pmix_hwloc_compute_distances` applies its
  curated default (network, OpenFabrics, GPU, coprocessor) whenever the
  caller named neither a type nor a device - including when the only
  directives are unrelated ones, such as `PMIX_DEVICE_DIST_ORIGIN` alone;
  a caller who passed `PMIX_DEVICE_ID` gets the full set including block
  and DMA. That looks like the same inconsistency as item 24 and is not:
  [`PMIx_Compute_distances(3)`](../../docs/man/man3/PMIx_Compute_distances.3.rst)
  documents `PMIX_DEVICE_ID` as an independent selector, so narrowing the
  type set behind a caller who named a block device by name would make
  their device vanish. Leave it.
- **A cpuset spanning the topology's top-level children yields
  `PMIX_ERR_NOT_AVAILABLE`.** `dsearch` looks for a *single* object at
  each depth that completely covers the cpuset, so a binding spanning two
  packages finds none at depth 1 and `obj` stays NULL. That is the
  documented "nothing useful can be done" case, not the range case — a
  range needs multiple locations *under* one covering object.

Three unit tests cover this directory, all wired into `make check`, and
they split by what they need to stand up:

| Test | Covers |
|---|---|
| [`test/unit/hwloc_datatype.c`](../../test/unit/hwloc_datatype.c) | items 5–8, 10–16, 19 (distances), 20, 23–28 — round-trips, prints and measures topologies and cpusets through the public API |
| [`test/unit/hwloc_devices.c`](../../test/unit/hwloc_devices.c) | device enumeration and item 19 (naming) — a pure function of a topology plus a type, so no server and no real hardware; items 30–31 and both distance modes against `test/topologies/multi-rc.xml` (two packages, four PCIe root complexes, every GUID shape) |
| [`test/unit/hwloc_setup_fail.c`](../../test/unit/hwloc_setup_fail.c) | items 17 and 18 — what a *failed* acquisition leaves behind. Its own binary, because acquisition runs once per process |

Three items are **not** covered, and it is worth knowing which:

- **21** (an adopted topology honouring `share`) needs a real server whose
  segment a second process adopts, then that second process serving clients
  of its own. That is the handoff row of the multi-node table below.
- **22** (a NULL under the deprecated `PMIX_TOPOLOGY` key) needs the info
  array `PMIx_server_init` was called with, and acquisition runs once per
  process — so it needs a binary of its own, as item 17's did.
- **29** (the shmem address/size widths) only shows on a build where a
  pointer is narrower than 64 bits, which is not a configuration these
  tests run in.

Extend them when you touch this directory.

**What the unit test structurally cannot reach** — and where the multi-node
harness comes in:

| Not testable in one process | Covered by |
|---|---|
| the topology **handoff** (a launched client adopts the segment/XML its local server published; it never discovers its own) | [`examples/topology.c`](../../examples/topology.c) via `contrib/dockerswarm/run-topology.sh` |
| `PMIX_LOCALITY_STRING` **as the host stores it**, fed to `PMIx_Get_relative_locality` | same |
| the **multi-node answer** — on one host every peer is a node-mate, so a run cannot distinguish a correct result from "everything is local" | same (the exerciser fails itself if it finds no off-node peer) |
| the **XML fallback** when no VM hole is available (`hwloc_hole_kind=none`) | `run-topology.sh` runs the whole suite a second time with shmem disabled |
| the shmem segment actually being **reclaimed** at daemon teardown | `run-topology.sh` checks for a surviving `hwloc.<pid>.<random>.sm` |
| a process **re-sharing a topology it adopted** — the XML must be published even though the segment cannot be (item 21) | not yet exercised; would need a second-level server between the daemon and its clients |

Item 8 is the cautionary tale for all of this: the unit test had hand-written
`"hwloc:NM0:SK0:CR0:HT0"` literals that matched what the *consumer* wanted
rather than what the *producer* emits, so it passed for years against a
producer/consumer format mismatch that left every process reporting no shared
locality with its own node-mates. **When testing a consumer, feed it the
producer's real output, not a literal you wrote to match.**
`test_locality_generator_to_consumer` and `examples/topology.c` both do that
now.

If you find a genuine bug here, fix it in the source as a standalone,
signed-off commit per the contribution rules — never bend a test to make
buggy behavior pass.
