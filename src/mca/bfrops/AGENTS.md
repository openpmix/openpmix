<!--
  Copyright (c) 2026      Nanook Consulting  All rights reserved.

  $COPYRIGHT$

  Additional copyrights may follow

  $HEADER$
-->

# AGENTS.md: The BFROPS Framework

This document orients AI agents and human contributors working in the
`bfrops` (PMIx **B**uffer **Op**eration**s** — the framework declares
itself as "PMIx Buffer Operations") framework. It assumes you have
already read the
top-level [`AGENTS.md`](../../../AGENTS.md) — the golden rules, prefix
conventions, thread-safety model, MCA concepts, and especially the
**Version Interoperability / wire-format stability** rules described
there all apply here and are not repeated. This file covers what is
specific to `bfrops`: what the framework is for, why it is multi-select,
how a component maps to a wire-format version, the very large body of
shared code in `base/`, and the rules you must obey to avoid silently
breaking cross-version communication. Each component subdirectory
(`v21/`, `v3/`, `v4/`, `v41/`, `v51/`, `v61/`, `v70/`) carries
its own `AGENTS.md` describing that version's deltas, and
[`base/AGENTS.md`](base/AGENTS.md) covers the shared implementation —
including the per-type operations that have to agree with each
other, the "never read outside the buffer" contract, and the defects
found in the August 2026 review of that directory. **Read
[`base/AGENTS.md`](base/AGENTS.md) before editing anything under
`base/`**, which is where essentially all of the code is.

`bfrops` is the most wire-sensitive framework in the tree. Read the
top-level interoperability section before touching anything here.

## What BFROPS does

`bfrops` is the serialization engine of PMIx. Every piece of data that
travels between a PMIx process and its server — and everything stored in
the `gds` datastore — passes through this framework. It owns the
`pmix_buffer_t` and provides, for every PMIx data type, the four core
operations:

- **pack** — serialize one or more values of a given `pmix_data_type_t`
  into a `pmix_buffer_t`.
- **unpack** — deserialize the next value(s) of a given type back out.
- **copy** — deep-copy a value of a given type from one location to
  another (registered types can be complex structures).
- **print** — render a value as a human-readable string (debug/`peek`).

Plus a handful of value-level helpers on the module: `copy_payload`
(append one buffer's payload to another), `value_xfer` / `value_load` /
`value_unload` (move data in and out of a `pmix_value_t`), `value_cmp`
(compare two `pmix_value_t`), and `data_type_string` (name a type).

The layer above (`ptl`, `gds`, the server/client op code) never calls the
module directly — it uses the `PMIX_BFROPS_*` macros in
[`bfrops.h`](bfrops.h) (`PMIX_BFROPS_PACK`, `PMIX_BFROPS_UNPACK`,
`PMIX_BFROPS_COPY`, …). Each macro dereferences the *peer's* assigned
module (`peer->nptr->compat.bfrops`) so that a message to a given peer is
always encoded with the format that peer understands.

## The single most important structural fact

`bfrops` is a **multi-select** framework: *all* available components are
opened, initialized, and kept "active" at once (see `bfrops.h` header
comment and `pmix_bfrop_base_select`). This is unlike a single-select
framework where exactly one component wins.

The reason is cross-version interoperability. **Each component is one
wire-format version.** A process may simultaneously talk to peers built
against several different PMIx releases; it therefore needs every
version's encoder available at the same time. When a peer is identified,
its version string is handed to `pmix_bfrops_base_assign_module`, which
returns the matching module; that module is cached on the peer
(`peer->nptr->compat.bfrops`) and used for all traffic to/from that peer.

Two independent axes of variation are handled:

1. **Data-type definitions / encodings differ between versions.** A newer
   PMIx defines new `pmix_data_type_t` values and occasionally changed
   how a family of types is encoded. Older peers cannot unpack a type
   they never knew, so we must not send it to them — assigning the peer's
   module guarantees we only ever pack types (and encodings) that peer
   supports.
2. **Buffer type differs** (described vs. non-described — see below).
   This is carried in the buffer metadata and negotiated at connection
   time, independent of the version component.

The community's intent (stated in `bfrops.h`) is that data-type
definitions change *rarely*, so new components should be rare. In
practice six exist, spanning PMIx 2.1 through 6.1.

## Module interface (`pmix_bfrops_module_t`)

Defined in [`bfrops.h`](bfrops.h). Every component fills in all of these
(none is left `NULL` in current components):

| Field | Signature (typedef) | Purpose |
|-------|---------------------|---------|
| `version` | `char *` | the version string, identical to the component/directory name (`"v70"`, …); this is what the handshake matches on |
| `init` | `pmix_bfrop_init_fn_t` | register this version's data-type table (see registration below) |
| `finalize` | `pmix_bfrop_finalize_fn_t` | release the registered-type array |
| `pack` | `pmix_bfrop_pack_fn_t` | `(buffer, src, num_values, type)` |
| `unpack` | `pmix_bfrop_unpack_fn_t` | `(buffer, dest, *max_num_values, type)` |
| `copy` | `pmix_bfrop_copy_fn_t` | `(**dest, *src, type)` |
| `print` | `pmix_bfrop_print_fn_t` | `(**output, prefix, src, type)` |
| `copy_payload` | `pmix_bfrop_copy_payload_fn_t` | append `src` buffer payload to `dest` |
| `value_xfer` | `pmix_bfrop_value_xfer_fn_t` | copy one `pmix_value_t` to another |
| `value_load` | `pmix_bfrop_value_load_fn_t` | load raw data into a `pmix_value_t` |
| `value_unload` | `pmix_bfrop_value_unload_fn_t` | extract raw data from a `pmix_value_t` |
| `value_cmp` | `pmix_bfrop_value_cmp_fn_t` | compare two `pmix_value_t` |
| `data_type_string` | `pmix_bfrop_data_type_string_fn_t` | debug name of a type |

The header comment on the module notes the key design principle: **a
module only needs to provide the functions that *differ* from the base**
— it does not duplicate all the code. In the base-driven components `pack`,
`unpack`, `copy`, and `print` are thin trampolines into the base driver
(`pmix_bfrops_base_pack`, …), passing the component's own registered-type
array; and `copy_payload`/`value_*` point straight at the corresponding
`pmix_bfrops_base_*` functions. What actually distinguishes one modern
version from another is the *contents of its `init` type table*, not
bespoke pack code.

## Component structure (`pmix_bfrops_base_component_t`)

Also in [`bfrops.h`](bfrops.h). Beyond the standard
`pmix_mca_base_component_t base`, a bfrops component carries:

- `int priority` — higher = newer/preferred (see the table below).
- `pmix_pointer_array_t types` — **the registered-type table**, indexed
  by `pmix_data_type_t`. Constructed in `component_open`, torn down in
  `component_close`, and populated by the module's `init`.
- `assign_module` — a `component`-level function returning this
  component's module (used by the base `assign_module` dispatcher).

Every component's struct opens with `PMIX_MCA_BASE_VERSION(bfrops)`.

## Selection, assignment, and lifecycle

Unlike most frameworks, `bfrops` is opened and selected during **every**
role's startup (client, server, and tool), in
[`src/runtime/pmix_init.c`](../../../src/runtime/pmix_init.c) — the
framework is opened, then `pmix_bfrop_base_select()` runs. Serialization
is needed by everyone.

- **`base/bfrop_base_frame.c`** declares the framework
  (`PMIX_MCA_BASE_FRAMEWORK_DECLARE(pmix, bfrops, …)`), instantiates the
  global `pmix_bfrops_globals` state, registers the MCA parameters
  (`pmix_bfrop_register`), opens all components (`pmix_bfrop_open`), and
  defines the `PMIX_CLASS_INSTANCE`s for `pmix_buffer_t`,
  `pmix_bfrop_type_info_t`, `pmix_kval_t`, and the active-module wrapper.
- **`base/bfrop_base_select.c`** (`pmix_bfrop_base_select`) queries each
  component, calls the module's `init` (rejecting the module if `init`
  fails), and inserts the surviving modules into
  `pmix_bfrops_globals.actives` in **descending priority order**. If zero
  survive it emits the `no-plugins` `show_help` topic (from
  `help-pmix-runtime.txt`) and returns `PMIX_ERR_SILENT` — `bfrops`
  requires at least one component. At verbosity >4 it prints the resolved
  priority list.
- **`base/bfrop_base_stubs.c`** holds the exported dispatchers:
  - `pmix_bfrops_base_assign_module(version)` — **the version→component
    mapping.** If `version` is `NULL` it returns the *first* active
    module, i.e. the highest-priority (newest) one — this is how a
    process picks its own native format. If `version` is non-NULL it is a
    comma-separated list of acceptable component names; the function walks
    the priority-ordered actives and returns the first whose component
    name matches one of them. Matching is by **component name string**
    (`"v70"`, `"v4"`, …), never by numeric comparison.
  - `pmix_bfrops_base_get_available_modules()` — comma-joined list of
    active component names.
  - `PMIx_Data_type_string()` — the public type-name API, which walks the
    actives calling each `data_type_string` (falling back to a built-in
    static table before the framework is initialized).

The peer's version string that feeds `assign_module` is exchanged in the
`ptl` connection handshake (a process advertises its own
`compat.bfrops->version`); see the `ptl` framework doc. Call sites that
assign a module live in `ptl_base_connection_hdlr.c`, `ptl_base_client.c`,
`pmix_server.c`, `pmix_server_switchyard.c`, `pmix_tool.c`, and
`common/pmix_data.c`.

### Priority / version table

| Component | Priority | PMIx era | Encoding family | Notes |
|-----------|----------|----------|-----------------|-------|
| `v70` | 70 | 7.0 | modern (base, flex ints) | newest; native for this build |
| `v61` | 65 | 6.1 | modern | frozen at v6.1.0's type set |
| `v51` | 60 | 5.1 | modern | |
| `v41` | 58 | 4.1 | modern | |
| `v4`  | 50 | 4.0 | modern | **flex-int break**; dropped deprecated `MODEX`/`INFO_ARRAY` |
| `v3`  | 40 | 3.x | converged, fixed-width ints | own integer packers |
| `v21` | 30 | 2.1 | converged, fixed-width ints | oldest supported; first built on the base driver |

Because `assign_module(NULL)` returns the highest priority, a fresh
build's local peer always uses `v70`. Two peers negotiate down to a
version both possess.

**Why `v70` exists.** `v61` was first shipped in v6.1.0. After that,
master went on registering new types in it (`PMIX_REGEX2`,
`PMIX_ALLOC_INHERIT`), so a v6.1 peer and a v7 peer both said `v61`
while speaking different type sets. A v6.1 peer sent one of the new types
could not unpack the message. `v70` now carries the full set, and `v61`
is back to exactly what v6.1.0 registered (`v51` plus `PMIX_NODE_PID`).
`test/unit/bfrops_versions.c` pins both sets down.

## The two families of components (read before editing any component)

The six components fall into two tiers. Knowing which tier a
component is in tells you where its wire format actually lives.

There used to be a third: the self-contained `v12` and `v20` encoders,
with their own pack/unpack/copy/print files, for v1.2 and v2.0 peers.
Both are gone. A v1.x peer cannot reach a current library at all - it
speaks only the `usock` transport, which was removed - and a v2.0 peer's
connection handshake omits its buffer type, so the server cannot read
its first message. The connection handler refuses both by version (see
[`src/mca/ptl/base/AGENTS.md`](../ptl/base/AGENTS.md)).

1. **Converged-but-fixed-width (`v21`, `v3`).** These use the shared base
   driver for the framing and for composite types, but register their
   *own* static integer packers (`pack_int`, `pack_int16/32/64`,
   `pack_sizet`) — so their integers are still fixed-width, not squashed.
   They keep `PMIX_MODEX`/`PMIX_INFO_ARRAY` (with per-component
   `pmixNN_bfrop_pack_modex` / `pack_array` handlers). `v21` introduced
   the base-driver framing; `v3` merely adds `PMIX_IOF_CHANNEL` and
   `PMIX_ENVAR`.
2. **Modern (`v4`, `v41`, `v51`, `v61`, `v70`).** These delegate integers to
   `pmix_bfrops_base_pack_general_int` — the **flexible ("squashed")
   base-7 varint** encoding — and drop the deprecated types. Adjacent
   modern versions differ *only* by which additional data types their
   `init` registers; the pack/unpack/copy/print code is 100% shared base
   code. See each component's `AGENTS.md` for the exact per-version type
   delta.

A crucial consequence: because all modern components route `pack` through
the same base functions, **two modern components produce byte-identical
output for any type both of them register.** The version boundary is
about *which types exist*, not about re-encoding shared ones. That is
exactly why you must never edit a base pack/unpack function's byte layout
(it would change the wire format of *every* version at once).

## The base: where the bulk of the code lives

`base/` is enormous (the pack/unpack/print/cmp/get_number files alone run
to thousands of lines). It contains the actual serialization logic for
every type; components are mostly registration tables over it.

### The registered-type mechanism

The heart of the driver is the per-component `types` pointer array of
`pmix_bfrop_type_info_t` (defined in [`base/base.h`](base/base.h)):

```c
typedef struct {
    pmix_object_t super;
    pmix_data_type_t odti_type;               // the type id (array index)
    char *odti_name;                          // debug name
    pmix_bfrop_internal_pack_fn_t odti_pack_fn;
    pmix_bfrop_internal_unpack_fn_t odti_unpack_fn;
    pmix_bfrop_copy_fn_t odti_copy_fn;
    pmix_bfrop_print_fn_t odti_print_fn;
} pmix_bfrop_type_info_t;
```

A component's `init` calls the `PMIX_REGISTER_TYPE(name, type, pack,
unpack, copy, print, &component.types)` macro once per supported type;
that allocates a `pmix_bfrop_type_info_t` and stores it at index `type`
in the array. The base driver (`PMIX_BFROPS_PACK_TYPE` /
`PMIX_BFROPS_UNPACK_TYPE` macros) looks up the handler by type id and
calls it, returning `PMIX_ERR_UNKNOWN_DATA_TYPE` if the slot is empty.
That "empty slot ⇒ unknown type" behavior is precisely how an older
component safely rejects a newer type.

### Base source files

| File | Contents |
|------|----------|
| `base.h` | internal API: the type-info struct, `PMIX_REGISTER_TYPE`, the pack/unpack driver macros, size/`squash` helper macros, and prototypes for every `pmix_bfrops_base_pack_*` / `_unpack_*` / `_copy_*` / `_print_*` |
| `bfrop_base_frame.c` | framework decl, MCA params, globals, class instances (`pmix_buffer_t`, `pmix_kval_t`, `pmix_bfrop_type_info_t`) |
| `bfrop_base_select.c` | build the priority-ordered `actives` list |
| `bfrop_base_stubs.c` | `assign_module`, `get_available_modules`, `PMIx_Data_type_string`, and a static fallback type-name table |
| `bfrop_base_pack.c` | the pack driver (`pmix_bfrops_base_pack` → `_pack_buffer`) plus one `pmix_bfrops_base_pack_<type>` per data type |
| `bfrop_base_unpack.c` | the mirror-image unpack driver and per-type unpackers, incl. the size-mismatch (`UNPACK_SIZE_MISMATCH`) heterogeneity handling |
| `bfrop_base_copy.c` | per-type deep-copy functions and `pmix_bfrops_base_std_copy` (the trivial fixed-size copy) |
| `bfrop_base_print.c` | per-type `print` functions rendering values to strings |
| `bfrop_base_cmp.c` | per-type comparison helpers behind `pmix_bfrops_base_value_cmp` |
| `bfrop_base_squash.c` | the **flexible integer** codec: `encode_int`/`decode_int`/`get_max_size` and the base-7 varint (`flex_pack_integer`) used by modern components |
| `bfrop_base_get_number.c` | `PMIx_Value_get_number` and its per-numeric-type range/precision `check_*` helpers |
| `bfrop_base_fns.c` | buffer helpers (`buffer_extend`, `too_small`, `count_fits`, `store`/`get_data_type`), `value_load`/`value_unload`/`value_xfer`/`value_destruct`, and a large block of **public** `PMIx_Info_list_*` / `PMIx_Value_get_size` / `PMIx_Info_get_size` utility APIs |
| `bfrop_base_macro_backers.c` | the out-of-line function bodies **backing the public inline PMIx utility macros** — `PMIx_Load_key`, `PMIx_Check_key`, the `PMIx_Argv_*` family, `PMIx_Value_*` / `PMIx_Info_*` construct/xfer/etc. |
| `bfrop_base_tma.h` | inline "TMA" (custom memory-allocator) variants of the buffer/value helpers; the non-TMA public entry points pass `tma == NULL` to use the default heap |

**A non-NULL `tma` is a gds/shmem3 segment's allocator**, and every
`tma_` copy and free must pass it all the way down, at every depth and
for every element type: a reader follows the stored pointers in another
process, so one call that falls back to the heap (`value_xfer`,
`PMIx_Data_copy_payload`, the hwloc dups) leaves the reader an address in
the server. Cpusets and topologies are stored flat through an allocator
(see `PMIX_HWLOC_FLAT_SOURCE` in `src/hwloc/AGENTS.md`); data buffers go
through `pmix_bfrops_base_tma_copy_dbuf_payload()`, which also never
writes its source, since a reader's segment is read-only. A
`PMIX_POINTER` value is stored without its pointer, and an array of them
with no elements.
`test/unit/tma_segment_copy` checks every container against a test
allocator - add a case there when a type gains pointers.

Note the last two entries: a surprising amount of the **public PMIx C
API surface** (argv utilities, info-list builders, value construct/load/
compare, `PMIx_Value_get_number`) is actually implemented here in
`bfrops/base`, because it is all fundamentally data-manipulation code.
Do not assume `bfrops/base` is purely internal wire code.

#### `PMIx_Value_get_number` and the types that are integers wearing a name

Two things about that function are decisions rather than mechanics, and
both are easy to undo by accident.

**It accepts the named integer types at both ends.** A `pmix_scope_t`, a
`pmix_proc_state_t`, a `pmix_alloc_inheritance_t` and a dozen more are
each a fixed-width unsigned integer given its own type tag and its own
member of the value union. The number in one of them is a number, and the
attribute annotations in `pmix_common.h.in` tell callers to load such an
attribute with the named type — so refusing that spelling meant refusing
the one the standard asks for, and left every host writing the same
special case. `plain_integer_type()` names the plain type underneath, at
both the source and the destination end, and the ordinary `check_*`
conversions then apply their range and precision rules to them exactly as
to anything else. **The widths there are the ones
`pmix_bfrops_base_value_load()` stores; adding a type to one and not the
other is how the two drift.** Note that a `pmix_value_t`'s union members
alias, so the source is normalized by copying the whole value and
restamping its type — nothing has to know which member held the datum.

**A named type is not unloaded into a *different* named type.** A scope is
not a proc state and an allocation directive is not a status, however
alike the integers underneath them are, so asking for one from the other
is `PMIX_ERR_BAD_PARAM`. That rule predates the family — it was
`check_rank()`'s and `check_status()`'s policy for `PMIX_PID` /
`PMIX_STATUS` / `PMIX_PROC_RANK`, stated at the tail of each of them — and
it now lives once at the top of `PMIx_Value_get_number` covering all of
them. Reading any of them as a plain integer, and building any of them
from a plain integer, stays allowed: that is what the function is for.
`PMIX_BOOL` is deliberately outside all of this — a flag is not a count.

## The buffer (`bfrops_types.h`)

The `pmix_buffer_t` is a growable byte buffer with separate `pack_ptr`
and `unpack_ptr` cursors over one `base_ptr` allocation. Its `type` field
is a `pmix_bfrop_buffer_type_t`:

- `PMIX_BFROP_BUFFER_UNDEF` (0) — freshly constructed; the first pack sets
  the real type from the owning peer.
- `PMIX_BFROP_BUFFER_NON_DESC` (1) — **non-described**: only the values
  are packed. The unpacker must know the expected type. Default in
  optimized builds.
- `PMIX_BFROP_BUFFER_FULLY_DESC` (2) — **fully described**: each item is
  preceded on the wire by its `pmix_data_type_t` (stored as a `UINT16` by
  `pmix_bfrop_store_data_type`) and the count is likewise tagged. This
  lets a buffer be unpacked without prior knowledge of its contents, at a
  size cost. Default in `PMIX_ENABLE_DEBUG` builds.

The default is chosen in `bfrop_base_frame.c` (and exposed via the
`default_type` MCA param). **Both peers must agree on the buffer type**;
mismatches yield `PMIX_ERR_PACK_MISMATCH` / `PMIX_ERR_UNPACK_FAILURE`
(see the `PMIX_BFROPS_PACK`/`UNPACK` macros). Buffer type is negotiated in
the `ptl` handshake, not carried per message. The pack/unpack drivers
branch on `buffer->type` to decide whether to emit the type tag — this is
the one place the *framing* differs at runtime within a single component.

Convenience macros here — `PMIX_LOAD_BUFFER` / `PMIX_UNLOAD_BUFFER`
(non-copying blob↔buffer transfer), `PMIX_BUFFER_IS_EMPTY`,
`PMIX_KVAL_NEW` — plus the `pmix_kval_t` key/value list item, live in
this header.

## MCA parameters (registered in `bfrop_base_frame.c`)

All under the `pmix_bfrops_base_` prefix:

| Parameter | Meaning |
|-----------|---------|
| `initial_size` | starting allocation of a new buffer (default 128 bytes) |
| `threshold_size` | size at which `buffer_extend` switches from doubling to additive growth (default 1024) |
| `max_array_depth` | how deeply data may nest before pack and unpack refuse - data arrays, and query and legacy info-array values that hold values of their own type; 0 disables the cap |
| `max_unpack_expansion` | **deprecated** (applied when set): the most one call to unpack may allocate, as a multiple of the bytes still unread when it starts; 0 disables the ratio. The default admits every well-formed message (see [`base/AGENTS.md`](base/AGENTS.md)) |
| `max_unpack_size` | **the one size limit**: a ceiling, in bytes, on what one call to unpack may allocate whatever the size of the message - per call, not per message - and on every other size read off the wire (see "One size limit" in [`base/AGENTS.md`](base/AGENTS.md)); 0 (the default) sets none; a setting below 1M fails init |
| `default_type` | default `pmix_bfrop_buffer_type_t` for new buffers (described vs. non-described) |

## Threading

`bfrops` functions are pure, synchronous transforms of their arguments —
they allocate and return; they do not thread-shift, block, or touch
shared library state beyond the read-only `actives` list (built once at
init) and the per-component `types` array (built once in `init`). They
are safe to call from any thread that owns the buffer, and are invoked
directly from progress-thread handlers throughout the library. There is
no caddy pattern here. The one concurrency rule: do not run
pack/unpack against a buffer while another thread mutates it, and do not
call framework open/close concurrently with packing (that only happens at
startup/shutdown).

## Directory layout

```
src/mca/bfrops/
├── bfrops.h                 Framework API: module & component structs, PMIX_BFROPS_* macros, version
├── bfrops_types.h           pmix_buffer_t, buffer-type constants, pmix_kval_t, load/unload macros
├── base/
│   ├── base.h               Internal API: type-info struct, REGISTER_TYPE, driver macros, all base prototypes
│   ├── bfrop_base_tma.h     Inline custom-allocator (TMA) variants of the helpers
│   ├── bfrop_base_frame.c   framework decl, MCA params, globals, class instances
│   ├── bfrop_base_select.c  build the priority-ordered actives list
│   ├── bfrop_base_stubs.c   assign_module (version→component), available-modules, type-string
│   ├── bfrop_base_pack.c    pack driver + per-type packers
│   ├── bfrop_base_unpack.c  unpack driver + per-type unpackers
│   ├── bfrop_base_copy.c    per-type deep-copy + std_copy
│   ├── bfrop_base_print.c   per-type print-to-string
│   ├── bfrop_base_cmp.c     per-type value comparison
│   ├── bfrop_base_squash.c  flexible (base-7 varint) integer codec
│   ├── bfrop_base_get_number.c  PMIx_Value_get_number + numeric range checks
│   ├── bfrop_base_fns.c     buffer helpers, value load/unload/xfer, public Info_list APIs
│   └── bfrop_base_macro_backers.c  out-of-line bodies for public PMIx_* inline macros
├── v21/  v3/                base-driver framing, own fixed-width integer packers
└── v4/  v41/  v51/  v61/  v70/  modern (flex ints), differ only by registered type set
```

## Building

The components are statically built into `libpmix` and wired through
the generated `base/static-components.h`. **`v70` is always built.
`v21` through `v61` are built only when this PMIx supports peers of
earlier releases in either direction** (`--enable-legacy-clients` or
`--enable-legacy-servers`, both off by default): each ships a
`configure.m4` that tests `$pmix_legacy_support`, and the build
defines `PMIX_ENABLE_LEGACY_SUPPORT` to match. Every peer of this release
speaks `v70`, so a build with neither direction needs no other wire
format. Code outside a component - a unit test, in particular - that
asks for one of them by name (`pmix_bfrops_base_assign_module("v41")`)
must be under that macro, or expect `NULL`. `bfrops` ships **no `show_help` text of
its own** (the only topic it uses, `no-plugins`, lives in
`help-pmix-runtime.txt`), so the regenerate-the-help-content golden rule
does not bite here. Editing a `Makefile.am` only needs a plain `make`;
adding or removing a *component directory* changes the build wiring
resolved by `configure`, so re-run `./autogen.pl && ./configure … &&
make`.

## A malformed `pmix_value_t` reaches this layer, and it is this layer's job to survive it

`bfrops/base` is where a `pmix_value_t` built by hand — by an
application, or by library code assembling directives — is first acted
on. The type tag is the only thing saying which union member is live, and
the copy/pack functions here trust it completely.

That trust is well placed for the *tag*, but not for what it points at. A
value tagged `PMIX_DATA_ARRAY` whose `data.darray` is NULL is malformed
yet trivially constructible, and it used to segfault the library:
`pmix_bfrops_base_tma_copy_darray()` read `src->type` and `src->size`
with no guard, so every `PMIX_INFO_XFER`, every `value_xfer`, and every
pack that copies first reached the fault. It now returns the same empty array
it already produced for a zero-length or NULL-elements source — "absent"
is a state this function could always express; it simply never checked
for the one spelling of it that arrives as a NULL pointer.

That was one instance of a pattern that turned out to run right through
the framework: **eighty-five (type, operation) pairs faulted** the same
way, across `PMIx_Value_string`, `PMIx_Info_string`, `PMIx_Value_compare`,
`PMIx_Value_get_size`, `PMIx_Info_get_size`, `PMIx_Value_xfer`,
`PMIx_Info_xfer`, `PMIx_Info_list_xfer` and `PMIx_Value_unload`. They
are screened now by one predicate,
`pmix_bfrops_base_value_is_null_object()`; see
[`base/AGENTS.md`](base/AGENTS.md) for where it is applied and why
`PMIX_DATA_ARRAY` is excluded from one of those applications.

Two things follow for anyone adding or editing a `copy_*` here:

- **A type check at a caller's entry point does not protect you.** The
  defect above was found *after* the caller
  (`construct_msg` in [`src/client`](../../client/AGENTS.md)) had been
  taught to validate `PMIX_GROUP_INFO`: a NULL `darray` passes an
  "is it a data array?" test and lands here anyway. Callers cannot be
  relied on, and there are hundreds of them.
- **Prefer expressing "absent" over rejecting it.** These functions run
  deep inside pack paths where an error return is often discarded or
  turns a working operation into a failed one. Where the type already has
  an empty encoding — an array with no elements, a NULL string — produce
  that. Reserve `PMIX_ERR_BAD_PARAM` for input that cannot be given any
  meaning.

Regression coverage: `test/unit/run_grpbadinfo.pl` drives
`examples/group_badinfo`, which hands `PMIx_Group_construct` a
`PMIX_GROUP_INFO` carrying a scalar and then one carrying a NULL array.
The second case is the one that exercises this file.

The same reasoning applies to what arrives from a *peer* rather than
from a caller: every count and every flexible integer is checked
against the bytes remaining before it is used. See "Nothing here may
read outside the buffer it was given" in
[`base/AGENTS.md`](base/AGENTS.md).

## Testing

| Where | What it covers |
|-------|----------------|
| [`test/unit/bfrops_darray.c`](../../../test/unit/bfrops_darray.c) | every registered data type used as a data-array element, held across construct / pack / unpack / copy |
| [`test/unit/bfrops_malformed.c`](../../../test/unit/bfrops_malformed.c) | truncated, inconsistent and malformed input; the flexible-integer encoding boundaries |
| [`test/unit/bfrops_get_number.c`](../../../test/unit/bfrops_get_number.c) | `PMIx_Value_get_number` numeric conversions, as properties over every source/destination pair |
| [`test/unit/bfrops_null_object.c`](../../../test/unit/bfrops_null_object.c) | every value-level operation against a value that names a pointer-backed type and carries no object |
| [`test/unit/nested_darray.c`](../../../test/unit/nested_darray.c) | array nesting and the `max_array_depth` cap |
| [`test/unit/bfrops_regex2.c`](../../../test/unit/bfrops_regex2.c), [`bfrops_alloc_inherit.c`](../../../test/unit/bfrops_alloc_inherit.c) | the two newest `v70` types |
| [`test/unit/bfrops_versions.c`](../../../test/unit/bfrops_versions.c) | each modern component's type set: `v61` is v6.1.0's, `v70` adds the newer types, and `v70` is native |
| [`examples/datatypes.c`](../../../examples/datatypes.c) | one value of every interesting type published by each rank and verified by every other rank |
| [`contrib/dockerswarm/run-bfrops-tests.sh`](../../../contrib/dockerswarm/AGENTS.md) | drives `datatypes` with the ranks on **different nodes**, plus the unit programs on Linux in an optimized `--enable-mca-dso` build |

The last two rows exist because of a limit that is easy to overlook: a
pack/unpack round trip inside one process is self-consistent under *any*
choice of module and *any* buffer type, so it can never fail on the two
things a peer actually decides — which module encodes
(`peer->nptr->compat.bfrops`, assigned from the handshake's version
string) and whether the buffer is described. Only a real socket between
two separate PMIx servers makes those observable. Single-process tests
cover the encoders; the swarm covers the negotiation.

## When working in this framework — the wire-format rules

These are the top-level interoperability rules applied to `bfrops`.
Violating them silently strands jobs across mixed-version deployments.

- **Never change an existing component's on-the-wire representation.** A
  new PMIx version that changes any encoding gets a **new component**
  (new version string, new priority), exactly as `v4` did when it
  switched to flexible integers. The old component stays to talk to old
  peers.
- **Never change the byte layout of a base pack/unpack function.** Modern
  components all share it; a change there rewrites the wire format of
  every version simultaneously. If you need a different encoding for a
  new type, add a *new* base pack function and register it only in the
  new component.
- **Add new data types append-only.** Give the new `pmix_data_type_t` the
  next id (never reuse one), add its `pack`/`unpack`/`copy`/`print` to the
  base, and register it **only in the newest component**. Older
  components must not learn it — their "empty slot ⇒ unknown type"
  behavior is what makes them refuse to send something the old peer
  cannot read.
- **Keep the four handlers symmetric.** A type's `unpack` must exactly
  mirror its `pack` field order; `copy`/`print` must handle the same
  structure. The size-mismatch machinery in `unpack` tolerates a peer
  that packed a differently-sized integer, but only within the flexible
  integer family.
- **The buffer type (described/non-described) is negotiated, not
  guessed.** Do not assume one; honor `buffer->type` and the peer's
  `compat.type`.
- **`version` must equal the component name.** `assign_module` matches on
  that string; a mismatch makes your component unreachable across a
  handshake.
