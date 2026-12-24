<!--
  Copyright (c) 2026      Nanook Consulting  All rights reserved.

  $COPYRIGHT$

  Additional copyrights may follow

  $HEADER$
-->

# AGENTS.md: `bfrops/base`

This is where essentially all of `bfrops` actually lives. Read the
framework [`AGENTS.md`](../AGENTS.md) first — it explains why `bfrops`
is multi-select, what a component is (one wire-format version), and the
interoperability rules that make editing anything here consequential.
This file covers what is true of `base/` specifically: the four
operations and the contract that binds them together, who the callers
are, and the failure modes this code has actually had.

`base/` is not a component. The eight component directories are almost
entirely registration tables; the functions they register are all
`pmix_bfrops_base_*` and are defined here. **A change to a pack or
unpack byte layout here changes the wire format of every version that
registers it, simultaneously.**

## The files

| File | Contents |
|------|----------|
| [`base.h`](base.h) | the internal API: `pmix_bfrop_type_info_t`, `PMIX_REGISTER_TYPE`, the `PMIX_BFROPS_PACK_TYPE`/`_UNPACK_TYPE` driver macros, `PMIX_SQUASH_TYPE_SIZEOF`, and a prototype for every `pmix_bfrops_base_*` |
| [`bfrop_base_frame.c`](bfrop_base_frame.c) | framework declaration, the MCA parameters, `pmix_bfrops_globals`, and the `PMIX_CLASS_INSTANCE`s for `pmix_buffer_t`, `pmix_kval_t`, `pmix_bfrop_type_info_t` |
| [`bfrop_base_select.c`](bfrop_base_select.c) | build the priority-ordered `actives` list; reject a module whose `init` fails |
| [`bfrop_base_stubs.c`](bfrop_base_stubs.c) | `assign_module` (version string → component), `get_available_modules`, `PMIx_Data_type_string` |
| [`bfrop_base_pack.c`](bfrop_base_pack.c) | the pack driver and one packer per data type |
| [`bfrop_base_unpack.c`](bfrop_base_unpack.c) | the mirror-image unpack driver and per-type unpackers |
| [`bfrop_base_copy.c`](bfrop_base_copy.c) | per-type deep copy, plus `std_copy` for the fixed-size types |
| [`bfrop_base_print.c`](bfrop_base_print.c) | per-type render-to-string |
| [`bfrop_base_cmp.c`](bfrop_base_cmp.c) | per-type comparison behind `pmix_bfrops_base_value_cmp` |
| [`bfrop_base_squash.c`](bfrop_base_squash.c) | the flexible (base-7 varint) integer codec used by every modern component |
| [`bfrop_base_get_number.c`](bfrop_base_get_number.c) | `PMIx_Value_get_number` and its per-type range/precision checks |
| [`bfrop_base_fns.c`](bfrop_base_fns.c) | buffer helpers (`buffer_extend`, `too_small`, `count_fits`, store/get data type), value load/unload/xfer, and a block of **public** `PMIx_Info_list_*` / `PMIx_Value_get_size` APIs |
| [`bfrop_base_macro_backers.c`](bfrop_base_macro_backers.c) | the out-of-line bodies behind the public inline `PMIx_*` utility macros (`PMIx_Argv_*`, `PMIx_Value_*`, `PMIx_Info_*`, `PMIx_Load_key`, …) |
| [`bfrop_base_tma.h`](bfrop_base_tma.h) | the inline TMA (custom-allocator) implementations that nearly everything above delegates to with `tma == NULL` |

The last two matter more than their names suggest: a large slice of the
**installed public API** is implemented here, not just internal wire
code. `bfrop_base_tma.h` is the single largest file in the framework and
holds the real bodies — `pmix_bfrops_base_value_xfer()` in
`bfrop_base_fns.c` is a one-line call into
`pmix_bfrops_base_tma_value_xfer()`. When you go looking for what a
value operation *does*, look in the TMA header.

## The operations that have to agree, per data type

For any `pmix_data_type_t`, the tree has to answer these questions
consistently. They are answered in different places, and every
defect the August 2026 review of this directory found was two of them
disagreeing:

| Question | Answered by |
|----------|-------------|
| How do I put one on the wire? | `pmix_bfrops_base_pack_<t>` in `bfrop_base_pack.c` |
| How do I take one off? | `pmix_bfrops_base_unpack_<t>` in `bfrop_base_unpack.c` |
| How do I deep-copy one? | `pmix_bfrops_base_tma_copy_<t>`, and the `case` for it in `pmix_bfrops_base_tma_value_xfer()` |
| How big is one **element of an array** of them? | `pmix_bfrops_base_tma_data_array_construct()` |
| How do I copy an **array** of them? | the `case` for it in `pmix_bfrops_base_tma_copy_darray()` |
| How do I release an **array** of them? | the `case` for it in `pmix_bfrops_base_tma_data_array_destruct()` |
| How do I transfer and release **one value** of them? | the `case` for it in `pmix_bfrops_base_tma_value_xfer()` and `pmix_bfrops_base_tma_value_destruct()` |
| How do I pack **one value** of them? | `pack_val()` in `bfrop_base_pack.c`, which must agree with `pmix_bfrops_base_unpack_val()` on whether the union holds the object or a pointer to it |
| How do I print one? | `pmix_bfrops_base_print_<t>`, which answers a **status** - not `pmix_asprintf`'s length - and frees what it built |

The last three are the ones that get forgotten, because nothing forces
them to be written. A type registered in `v70` with pack, unpack and
copy but no arm in `data_array_construct()` looks completely finished:
it works as a scalar value, and it packs perfectly well inside an array.
It only fails on the way *back*, because `unpack_darray()` builds its
destination with `PMIX_DATA_ARRAY_CONSTRUCT` and gets `size 0, array
NULL`, which it reports as `PMIX_ERR_NOMEM`. Eighteen registered types
were in that state.

The width mismatch is worse than the omission, because it does not fail:
`PMIX_POINTER` was allocated one byte per element by
`data_array_construct()` and copied `sizeof(char*)` bytes per element by
`copy_darray()`, so copying such an array read eight times its length.

The scalar rows are the ones the array sweeps never reached, and they
were wrong for real: `PMIX_NODE_PID` had no `value_xfer` or
`value_destruct` arm, `PMIX_DATA_BUFFER` was packed from the union where
unpack reads a pointer, and the node/pid printer answered a length. The
scalar sweep in `test_scalar_xfer_every_type` now holds those rows too:
every type with a scalar form is loaded, transferred, printed (alone and
in an array), packed, unpacked and compared. "Printed" means rendered:
the printers fall back to `Value: UNPRINTABLE` for a type they have no
`case` for, which is a string like any other, and seven types reached it
(the compressed byte objects, the data buffer, the resource unit and the
regex as values; regex2, value and app as array elements).

A registered type can also be missing from the value layer altogether.
`PMIX_INFO_DIRECTIVES`, `PMIX_DATA_TYPE` and `PMIX_IOF_CHANNEL` had a
packer, an unpacker, a copier and a printer, and `pack_val()` and
`unpack_val()` carried a value of one through their `default:` arms - but
the union had no member for any of them, so a value that arrived intact
could not be loaded, transferred (and so not stored), unloaded,
compared or printed, and `PMIx_Value_get_size()` left its payload out.
The union now has `infodirs`, `dtype` and `channel`, which leave its
size unchanged. A new scalar type needs an arm in each of
`pmix_bfrops_base_value_load()`, `pmix_bfrops_base_value_unload()` (and
its `simple[]` list), `pmix_bfrops_base_tma_value_xfer()`,
`pmix_bfrops_base_value_cmp()` and `cmp_darray()`, `print_val()` and
`pmix_bfrops_base_print_darray()`, `PMIx_Value_get_size()` and
`get_darray_size()`, and - if it is a number - `plain_integer_type()` in
`bfrop_base_get_number.c`. Limits on what is kept in memory rely on those
sizes, so a type whose elements point at something has to count what they
point at (`test_sizes_count_what_elements_hold`). `test_named_values_keep_their_contents` in
`test/unit/bfrops_darray.c` checks each of those with non-zero contents.

That sweep loads **empty** elements, so it cannot see a defect that
shows only in a field that is not zero. Two are known:

- `PMIX_DATA_TYPE` - the `type` of a registered attribute - was packed as
  `PMIX_UINT16` and unpacked as `PMIX_INT16`. In the fixed-width
  components those are the same bytes; where integers are encoded by size
  (`v4` onwards), a signed and an unsigned value are encoded differently,
  and every attribute type but zero came back wrong (3 as 65534). Unpack
  now reads what every release has always packed.
  `test_regattr_type_survives_pack` holds it with non-zero types.
- `PMIX_PROC_INFO.exit_code` is not on the wire at all - `pack_pinfo()`
  never carried it, and changing that would change the wire format - but
  `cmp_pinfo()` compares it. A proc info with a non-zero exit code
  therefore does not compare equal to itself after a pack and unpack.

`pack_val()` refuses a value of a pointer-backed type that carries no
object, because the packers dereference what they are given and the wire
has no "absent" for a proc or a device. The types whose packers already
put an absence on the wire are excepted: a data array, an nspace, and the
topology and cpuset, which go out as a NULL string ("no topology", "not
bound") and had always packed that way.

**If you add a data type, add all of them.**
[`test/unit/bfrops_darray.c`](../../../../test/unit/bfrops_darray.c)
walks the whole registered type table holding construct, pack/unpack and
copy against each other; add your type to `all_types[]` there and it is
covered.

## A payload's length is a `size_t`, but a type's count is an `int32_t`

A byte object, a `PMIX_BUFFER`, a data buffer, an endpoint and a regex2
each put a `PMIX_SIZE` length on the wire and then that many raw bytes.
The pack and unpack functions of a type take an `int32_t` count - it is
`PMIx_Data_pack()`'s count, and cannot change - and the bytes used to be
handed to the `PMIX_BYTE` packer as that count in one call. So a payload
of 2 GiB or more did not pack (a negative count: the buffer refused to
grow), and one just above a multiple of 4 GiB packed only the remainder
of its bytes under a header naming all of them - and reported success.
A host broadcasting a gathered modex as one byte object meets the first
at 2 GiB.

So every such payload goes through `pmix_bfrop_pack_bytes()` and
`pmix_bfrop_unpack_bytes()` in `bfrop_base_fns.c`, which move it in
pieces of at most `INT32_MAX` bytes. The wire is unchanged - raw bytes,
nothing between the pieces - so every release reads it as before.
**A new type with a `size_t`-length payload must use them too.**
`pmix_bfrop_bytes_piece` is the piece size; `test_payloads_in_pieces`
in [`test/unit/bfrops_malformed.c`](../../../../test/unit/bfrops_malformed.c)
lowers it to seven bytes and holds each of the five to packing the same
bytes in pieces as whole, and to coming back intact.
`test_payload_over_2gib` does it for real, but needs several times the
payload in memory, so it runs only with `BFROPS_LARGE_PAYLOAD_MIB` set
(2100 and 4196 are the two sides of the failure).

A string is the exception that stays: its length, terminator included,
is an `int32_t` on the wire, so a string of 2 GiB or more cannot be
described. `pmix_bfrops_base_pack_string()` refuses one with
`PMIX_ERR_BAD_PARAM`; it used to cast the length to 32 bits and send
whatever that wrapped to.

## Nothing here may read outside the buffer it was given

Every byte the unpacker sees came off a socket, including the count that
says how many values follow. A message can be truncated, can come from
a different version than the peer claimed, or can simply be malformed.
The contract is:

> Returning an error is fine. Returning a wrong value is tolerable.
> Reading outside the buffer is not.

Two specific things make that easy to get wrong here.

**The count and the payload are independent.** `pmix_bfrops_base_unpack`
reads a count off the wire and checks it against the number the *caller*
asked for (see below) — not against the bytes remaining. So a per-type unpacker's loop can
run more iterations than there is data for, and every one of them has to
notice for itself. `pmix_bfrops_base_unpack_general_int` did not: it
checked `pack_ptr == unpack_ptr` once, before the loop, and thereafter
handed `pmix_bfrops_base_decode_int` an `avail_size` that reached zero
and kept going.

**The count has a sign, and it must match.** `pmix_bfrops_base_unpack`
refuses a negative count off the wire (`PMIX_ERR_UNPACK_FAILURE`) and a
negative `*num_vals` from its caller (`PMIX_ERR_BAD_PARAM`).

**`*num_vals` is the number of values the caller expects, and it has
never been allowed to differ from the number packed.** The parameter is
spelled `max_num_values` in the public API, and the driver used to treat
it as a capacity: a wire count *smaller* than it - zero included - was
unpacked as far as it went and reported as `PMIX_SUCCESS` with
`*num_vals` lowered. Almost no caller read the count back, so a handler
that sized an array from a count it had just unpacked used elements that
were never written (an empty nspace, which `PMIX_CHECK_NSPACE` reads as a
wildcard), and a `cnt = 1` unpack into an uninitialized scalar succeeded
without writing it. The driver now refuses a short count -
`PMIX_ERR_UNPACK_FAILURE`, nothing unpacked, `*num_vals` set to zero - so
**a successful unpack has filled every element asked for**, and no
caller should read the count back to check. A count *larger* than asked
for is still `PMIX_ERR_UNPACK_INADEQUATE_SPACE` with the requested number
unpacked.

Two things follow. **An array has to be packed in one call** to be
unpacked in one: N one-element packs are N entries, and an unpack asking
for N refuses the first. And **an entry packed with a count of zero
cannot be unpacked at all** - asking for one is a short count, and asking
for zero is refused before the buffer is read - so a sender must not
pack an empty array that its receiver will try to unpack; guard both
sides on the count, as the command handlers do.

A zero-length *string* is a different thing: it is one value, packed
with a count of one, and it unpacks successfully to a NULL pointer.
Initialize a string destination (`char *s = NULL`) and test it, rather
than assume a success produced a non-NULL string.

**The flexible integer decoder's length is decided by the data.** A byte
with the continuation flag set means "read one more", so the decoder has
to stop at the last readable byte of a truncated value whatever that
byte's flag says. `flex_unpack_integer()` bounded its loop with
`flex_size - 1`, which is `SIZE_MAX` when the available size is zero, so
that bound never applied. It now refuses an empty region outright and
reports truncation rather than assembling a value out of whatever bytes
happened to be there.

**A length off the wire is bounded before it sizes an allocation.** The
count that says how many elements an array holds is packed by the peer.
A byte count (a blob, a string, an endpoint) is checked with
`pmix_bfrop_too_small(buffer, n)`. An element count is checked with
`pmix_bfrop_count_fits(buffer, n, type)`: the count must fit the
`int32_t` an unpack takes, and the unread part of the buffer must hold
`n` elements of `type` at their smallest packed size.

Those minimums are in `pmix_bfrop_min_packed_size()` in `bfrop_base_fns.c`. They
come from the most compact wire format (v4 and later, where every
integer can pack into one byte), so they are lower bounds for every
peer, older formats included. The rules behind them: every field of a
structured type costs at least one byte, and a string packed from a
fixed-length array (a key, an nspace) costs at least two - its length
plus the terminator. So a `pmix_info_t` is at least 4 bytes (key,
directives, value type), a `pmix_proc_t` at least 3. A type the table
does not name gets 1. **If you change how a type packs, check its entry
- a minimum that is too high rejects valid messages.**

Three types have no per-element minimum, and the byte check is only the
`int32_t` bound for them: `PMIX_UNDEF`, `PMIX_POINTER` and
`PMIX_DATA_ARRAY`.

- **An array of `PMIX_POINTER` unpacks with no elements.** A pointer
  means nothing outside the process that packed it, so the packer sends
  one sentinel byte for the whole array and no values. `unpack_darray()`
  consumes the sentinel and returns size 0 with no allocation, whatever
  count was sent. Nothing in the tree builds a pointer array to send;
  pointer-typed attributes (`PMIX_EVENT_RETURN_OBJECT`,
  `PMIX_EVENT_BASE`, `PMIX_TOPOLOGY`, ...) are hand-offs inside one
  process, packed only when an info array that holds one is forwarded.
- **An array of `PMIX_DATA_ARRAY` is bounded by the unpack budget, not
  by its bytes.** The packer writes each element as at least a type tag
  and a size up to the first element with no type, which is a one-byte
  terminator, and **packs nothing after it** - the unpacker zeroes the
  rest. So a legitimate array of any count can pack to a single byte,
  and no byte check can bound the count. The packer's habit of dropping
  everything after an untyped element cannot change either: a v6.1
  unpacker stops at that tag, and would read any elements packed after
  it as the next item. (That is the `v61`/`v70` encoding; the components
  for earlier releases write a size after every tag - see "Two encodings
  of an untyped array descriptor" below.) What bounds it is the budget below: its
  descriptors are 24 bytes each wherever they came from, and they are
  charged like any other array. That refuses a sparse array only when
  it is larger in memory than its whole message's budget - a
  four-byte message can still carry a couple of dozen empty arrays, a
  kilobyte several thousand. Before the budget its count was bounded
  only by `int32_t`, whatever the size of the message.

If you add another sparse encoding, give it a 0 in the table, and make
sure its allocation site goes through `pmix_bfrop_count_fits()` so the
budget sees it.

**One unpack gets one allocation budget.** Every check above is against
the bytes that remain - but an array's first element can hold an array
of its own, checked against the *same* remaining bytes, while the
enclosing array stays allocated. So a message could name its padding
once per level of nesting, and the memory it asked for grew with the
depth instead of with the message - each level up to 138 times the
bytes remaining, with every enclosing level still held.

So `pmix_bfrops_base_unpack()` - the one driver every unpack, through
every component, goes through - opens a budget of
`bfrops_base_max_unpack_expansion` times the bytes then unread, and
`pmix_bfrop_count_fits()` charges each array its in-memory size
(`pmix_bfrop_elem_size()` times the count) against it before the
allocation. A charge that does not fit fails the check like any other,
with a `show_help` naming the parameter. Only the outermost entry on a
thread opens a budget; an unpack that re-enters the driver is charged
against the one that started it. Outside an unpack - a handler in
`src/server` checking a count it unpacked itself - there is no budget,
and the byte check alone applies: such a handler holds one such
allocation at a time, and the byte check bounds it.

The default, 140, is the smallest that refuses nothing well-formed. In
a well-formed message each byte belongs to exactly one element, so its
arrays can cost at most the largest ratio of an element's in-memory
size to its minimum packed size - and that is `pmix_info_t`, 552 bytes
held for 4 packed, 138. Three things have to stay true for that to
hold, and `test_size_tables_every_type` in
[`test/unit/bfrops_darray.c`](../../../../test/unit/bfrops_darray.c)
checks all three over every array element type:

- `pmix_bfrop_elem_size()` names a size for exactly the types
  `data_array_construct()` can allocate. **Adding an arm to one means
  adding it to the other.**
- No type's ratio exceeds the default. A type that is large in memory
  needs an accurate minimum rather than the default 1 - which is why
  `PMIX_PROC_INFO`, `PMIX_REGATTR`, `PMIX_PROC_NSPACE` and
  `PMIX_BUFFER` have entries (the last was 144 bytes for 1 in a debug
  build).
- Every minimum really is a lower bound: an empty element packs to at
  least that many bytes.

`test_densest_valid_messages_unpack` in
[`test/unit/bfrops_malformed.c`](../../../../test/unit/bfrops_malformed.c)
is the end-to-end form of the same promise - it fails at 130.

The budget lives per thread beside the depth counters, for the same
reason they do (the buffer's layout cannot change). All of them are
declared `_Thread_local` directly: `configure` refuses a compiler
without it, so there is no shared fallback. Do not add one - a shared
budget would let two concurrent unpacks reset or exhaust each other's
and refuse valid messages.

Allocations sized by a *byte* count - a string, a byte object, an
endpoint, a data buffer, and the pointer arrays of a query's keys or a
registered attribute's description - go through
`pmix_bfrop_bytes_fit(buffer, n, esize, type)`: the buffer must hold
`n` bytes, and the budget is charged `n * esize`. A string or blob
cannot amplify - its bytes are consumed as it is read, so they can be
named only once - but a message made of a million of them is still
held in memory all at once, and a budget that left them out would not
be a bound on what one unpack holds. Charging a string its length keeps
the ratio honest: each byte of it costs at most one byte in memory, so
an info with an empty key is charged 553 for 4 and still fits the
default. **The length must be checked before the allocation, not
after** - `pmix_bfrops_base_unpack_string()` once passed the wire's
length straight to `calloc` and noticed the shortfall only when the
byte copy ran out, so a ten-byte message sized a 2 GB allocation before
it was refused.

Fixed-size allocations that no count sizes are charged too, through
`pmix_bfrop_alloc_fits(size, type)`: the `pmix_value_t` each kval
points to (`pmix_bfrops_base_unpack_kval()`), and the struct a value
holds by pointer, which `unpack_val()` charges once, before its switch,
from `held_by_pointer()`. **A new pointer member of the value union
needs an arm in `held_by_pointer()`**; `test_fixed_structs_are_charged`
in [`test/unit/bfrops_malformed.c`](../../../../test/unit/bfrops_malformed.c)
holds each arm to its struct's size, so its type list grows with it. None
of these comes near the default ratio - a kval's value is 32 bytes held
for at least 2 packed, and a value held by pointer costs its struct
against a type tag and a packed body - so charging them refuses no
well-formed message.

**A budget is one call, not one message.** It opens in
`pmix_bfrops_base_unpack()`, so a caller that reads a message an item
per call - the fence code and `gds/hash` read kvals that way, and most
handlers read their fields one call each - opens a fresh budget for
each item, sized by the bytes then left. That costs the ratio nothing:
an unpack that succeeds decoded every element it allocated, so what it
holds is already bounded by the bytes it consumed, and the ratio only
ever stops one that fails partway, which frees what it allocated. It
does mean `bfrops_base_max_unpack_size` caps each call rather than the
message, and the docs and the parameter's help say so. Nor does a large
message ever bring a refusal closer: each call's budget grows with the
bytes left, and the last item of a message still gets 140 times its
own size (`test_modex_under_default_limits`, which can be run at a
million processes through `BFROPS_MODEX_PROCS`, `_ENTRIES` and
`_BYTES`).

### One size limit

`bfrops_base_max_unpack_size` is the only size parameter, and it is
optional: memory already follows what is received without it - a
message is allocated as its bytes arrive (`recv_grow` in
`ptl_base_sendrecv.c`), decompression grows its output as it goes, and
an unpack is held to a multiple of the bytes still unread, but for what
compressed strings and cpusets expand to (the last row below). A site sets
it only to put a hard ceiling on top. It is read in bytes, so it is
documented everywhere with an `M` or `G` suffix (`512M`, `32G`), and
`pmix_bfrop_register()` refuses a setting from 1 to 1M - 1 with the
`size-limit-too-small` topic and fails the framework's registration,
and with it init: such a value is almost always MBytes given bare, the
unit of the `ptl_base_max_msg_size` it replaces, and would refuse
ordinary startup messages. `test/unit/bfrops_size_floor.c` covers it.

Every bound on a size read off the wire follows it through
`pmix_bfrop_size_limit(own)`, which returns the smaller of it (when it
is set) and `own`, the path's own bound:

| Bound | `own` | Checked in |
|-------|-------|------------|
| one call to unpack allocates | none: the ratio below | `pmix_bfrop_unpack_budget_open()` |
| a client/server message | 4 GiB less one, what the header can carry - or the deprecated `ptl_base_max_msg_size` when set | `pmix_ptl_base_recv_handler()` |
| what a compressed blob claims | 4 GiB less one, what its prefix can carry - or the deprecated `pcompress_base_max_size` | `pmix_compress_base_outbuf_start()` |
| what one unpack decompresses in all, with the bitmaps of the cpusets in it | the same as a blob | `pmix_bfrop_unpack_budget_open()` |

So with nothing set, every path takes as much as its format can carry,
and one setting bounds them all - one number for an admin to size, and
no way for the transport to accept a message its own unpack is certain
to refuse.

- **The deprecated parameters still apply.** `ptl_base_max_msg_size`,
  `pcompress_base_max_size` and `bfrops_base_max_unpack_expansion` are
  registered as before, and a value a site sets is honored - the smaller
  bound wins. `pmix_bfrop_size_param_deprecated()`, called right after
  each registration, says once per process that it is deprecated; a
  parameter at its default says nothing. PMIx's own synonym deprecation
  cannot do this: it maps an old name to a new one with the same
  meaning, and these do not have one.
- **The limit is per call, and a message is checked whole.** A message
  larger than the limit is refused on arrival even though, read one item
  per call, each call would have fitted. Sized as
  `docs/transition-v7/admins.rst` advises - twice the largest modex - no
  message reaches it.
- **Read it when checking, not when registering.** The frameworks
  register in an order that is not this file's to choose, so a bound
  derived at registration could read the ceiling before bfrops had set
  it. `pmix_bfrop_size_limit()` reads `pmix_bfrops_globals` each time.

`test_msg_limit_follows_ceiling` in
[`test/unit/ptl_frame.c`](../../../../test/unit/ptl_frame.c), the
ceiling cases of `test_max_size` in
[`test/unit/compress_block.c`](../../../../test/unit/compress_block.c),
and `case_ceiling_drop_lost` in
[`test/unit/ptl_accept.c`](../../../../test/unit/ptl_accept.c) hold
each path to it.

**The ratio bounds amplification, not the total.** At the default, a
large message can still unpack to many times its size. `bfrops_base_max_unpack_size` caps the budget at a fixed number
of bytes whatever the message; the budget is then the smaller of the
two, and either may be set without the other. It is 0 (no cap) by
default, because a cap is a statement about how large a well-formed
message may be: a 12 MiB message of small info structures unpacks to
over a gigabyte, and the host's own buffers passed to
`PMIx_Data_unpack()` are not bounded by any message limit at all. `test_size_cap_bounds_the_total` in
[`test/unit/bfrops_malformed.c`](../../../../test/unit/bfrops_malformed.c)
holds arrays, strings and blobs to it, with the ratio on and off.

Every handler in `src/server`, `src/client`, `src/tool` and
`src/common` that sizes an array from a wire count calls the same
helper before the `_CREATE`; see `src/server/AGENTS.md`.

Separately, **every allocation sized from the wire needs its NULL
check**. Twelve of them did not have one, and the pattern was uniform:
allocate, then `m = <the wire-supplied count>`, then unpack into the
pointer. When the allocator declines, the unpacker must return an
error rather than write through NULL.

[`test/unit/bfrops_malformed.c`](../../../../test/unit/bfrops_malformed.c)
covers this, including a stage that truncates a well-formed message at
every possible offset and a fuzz stage that pushes random bytes through
every unpacker. Add to it rather than to a scratch program. Note that
both defects above were found by that fuzz stage, not by reading -
which is the argument for keeping it.

## The two places unpack does not hand back the type it was given

`pmix_bfrops_base_unpack_val()` expands a `PMIX_COMPRESSED_STRING` and
returns a `PMIX_STRING`, and turns a legacy `PMIX_INFO_ARRAY` into a
`PMIX_DATA_ARRAY` of `PMIX_INFO` (see the end of this section). Both are
deliberate and are the only such transformations in the framework, so
they are worth knowing before you read the switch and assume a typo.

The reason is that PMIx publishes no way to expand one: there is no
`PMIx_Value_decompress`, so a compressed string that survives
deserialization reaches the application through `PMIx_Get` as bytes it
cannot read, and reaches the datastore in a form nothing can match
against. `unpack_val` is the single point every value arriving from
anywhere passes through exactly once, which makes it the only place the
expansion can be done once rather than at each of the many consumers —
the same argument as putting the NULL screen inside
`PMIx_Value_get_number()` rather than at its thirty-odd callers.

Three things follow:

- **This is live compatibility code, not legacy cleanup.** Every
  released PMIx compresses large string values on the way out, so peers
  will keep sending them regardless of what this release chooses to
  send. The arm must stay.
- **It is not a wire-format change.** The bytes are identical; only the
  in-memory result differs, and `PMIX_COMPRESSED_STRING` remains
  registered in every component.
- **Only scalar values are affected.** An *array* of
  `PMIX_COMPRESSED_STRING` goes through `unpack_darray` to the per-type
  unpacker (`unpack_bo`) and never reaches `unpack_val`, so array
  elements keep their declared type. If that ever needs to change, it is
  a separate decision — `data_array_construct()` sizes the block as
  `pmix_byte_object_t`.

**The expansion is charged against one bound per unpack.**
The size limit bounds a single compressed blob, but a message
can carry any number of them and each can expand a thousandfold, so a
message of a few megabytes could decompress to many times that bound.
So the unpack budget (see "One unpack gets one allocation budget"
above) carries a second allowance: the size limit's worth of
decompressed output for the whole unpack (`pmix_bfrop_size_limit()` of
the deprecated `pcompress_base_max_size`, see "One size limit"). Each string is charged the
length its blob claims - the quantity the per-blob bound applies to,
so a lone blob at exactly the limit still expands - before anything is
allocated; the decompressor then holds the blob to that length
exactly. A refusal is `PMIX_ERR_UNPACK_FAILURE` with the
`bfrops:decompress_budget` `show_help`. The bitmap of a received cpuset
is charged here too (`pmix_hwloc_unpack_cpuset`): it is as large as the
highest index in a short list makes it. The allowance is per unpack,
not cumulative: the same blobs unpacked one call at a time all expand.
It is not tied to `bfrops_base_max_unpack_expansion`, and setting that
to 0 does not lift it. `test_max_size_per_message` in
[`test/unit/compress_block.c`](../../../../test/unit/compress_block.c)
covers both directions, and fails against a library without the
charge.

A failure to expand is `PMIX_ERR_UNPACK_FAILURE`, not a fallback to
handing back the compressed bytes under a `PMIX_STRING` tag. Same
reasoning as the compressed-bucket path in
[`gds_base_fns.c`](../../gds/base/gds_base_fns.c): if the sender says
these bytes are compressed and we cannot expand them, we have no string
— not the original one.

Coverage: `test/unit/compress_block.c` packs a hand-built
`PMIX_COMPRESSED_STRING` value and asserts the unpack yields a matching
`PMIX_STRING`. It fails against a library without the arm.

**The legacy info array.** A 2.x `pmix_value_t` could hold a
`PMIX_INFO_ARRAY` (type 44) through a `pmix_info_array_t` pointer, and a
v2.1 or v2.2 peer can still send one. The type left the public header
with v3 and the union has no member for it, so `unpack_val` delivers it
as the `PMIX_DATA_ARRAY` of `PMIX_INFO` that holds the same entries. It
unpacks through the peer's registered handler, so only `v21` and `v3`
accept it; the newer formats never registered type 44 and refuse it as
an unknown type. Nothing converts the other way: a 2.1 peer already
understands `PMIX_DATA_ARRAY`. Coverage: the info-array cases in
`test/unit/bfrops_malformed.c`, which build the value with the
component's own packer.

**A query in a value.** `PMIX_QUERY` has no member in the union either,
but its struct fits, so `unpack_val` writes the `pmix_query_t` itself
into `val->data`. `pmix_bfrops_base_tma_value_destruct()` has an arm for
it, which releases its keys and qualifiers. It is the only type that
arrives in the union without a member there and owns memory; one added
later needs its arm too.

**A value refused early is empty.** `pmix_bfrops_base_unpack_val()`
clears `val->data` before anything can fail, because the type is already
set and the destructor goes by the type. `value_load` and `value_xfer`
do the same for a type they do not support.

**No string array holds a NULL before its end.** `argv_free` stops at the
first NULL. An app's argv and env, a query's keys and an attribute's
description are all read by `unpack_argv()`, which refuses one. Read a
new string array with it.

Coverage for the three: `test_query_value_is_released`,
`test_refused_value_holds_nothing` and `test_null_in_string_array` in
`test/unit/bfrops_malformed.c`.

## Defects found in the August 2026 review

Recorded because each is a shape that will recur, not for history's
sake.

- **`flex_unpack_integer()` did not stop at the end of the buffer**
  (`bfrop_base_squash.c`). `flex_size - 1` underflowed for a zero-length
  source, and the caller
  (`pmix_bfrops_base_unpack_general_int`) produced zero-length sources
  whenever the count exceeded the values in the message. Both ends
  fixed: the decoder refuses an empty region and signals truncation, and
  the loop bound no longer wraps.
- **A typeless array desynchronized the stream** (`bfrop_base_pack.c` /
  `bfrop_base_unpack.c`). `pack_darray()` wrote a `PMIX_UNDEF` type tag
  *and* a size; `unpack_darray()` treated the tag as a terminator and
  never read the size. Everything after it in the message was misread.
  Reached in ordinary use: copying a value whose `darray` pointer was
  NULL produces exactly such a descriptor. The packer now emits the
  marker the unpacker reads - but only for `v61` and `v70`; see the
  next section for why the earlier components differ.

### Two encodings of an untyped array descriptor

Every release before v6.1 writes an untyped descriptor as its type tag
*and* its size, reads the size back, and goes on to the next
descriptor. v6.1.0 changed the shared base functions to read the tag
alone and stop, and the fix above made the packer match - which was
right for a peer of this release and wrong for every earlier one,
because the base functions are registered by every component. A peer
of v5.0 that sent such a descriptor had its size read as whatever came
next, and a NULL array sent to it took its size from the next field.

So there are two entry points, selected by component:

| Encoding | Entry points | Registered by |
|----------|--------------|---------------|
| tag and size, every descriptor | `pmix_bfrops_base_[un]pack_darray_sized()` | `v21`, `v3`, `v4`, `v41`, `v51` |
| tag alone, ends the array | `pmix_bfrops_base_[un]pack_darray()` | `v61`, `v70` |

The sized encoding has no way to say "no array", so a NULL array goes
out as an empty untyped descriptor. `v61` keeps the terminated form
because that is what a v6.1.0 peer reads. Neither reader can tell the
other's untyped descriptor apart from the start of the next field, so
the choice must follow the component, never the data.
`check_untyped_descriptor_layout()` in
[`test/unit/bfrops_darray.c`](../../../../test/unit/bfrops_darray.c)
checks each component's bytes against values packed one at a time.
- **`copy_darray()` freed the element block twice** for
  `PMIX_PROC_CPUSET` (`bfrop_base_tma.h`). It called
  `pmix_hwloc_release_cpuset()`, which frees the block, and then
  `pmix_tma_free()` on the same pointer. Reached by any
  `PMIx_Value_xfer` / `PMIX_INFO_XFER` of a cpuset array whose elements
  are not valid hwloc objects — which includes every array
  `PMIx_Data_array_create()` hands back.
- **An unpacked `PMIX_DATA_BUFFER` could not be read**
  (`bfrop_base_unpack.c`). `unpack_dbuf()` restored `base_ptr` and
  `bytes_used` but left `pack_ptr`, `unpack_ptr` and `bytes_allocated`
  untouched, so the caller got a buffer holding the payload and no way
  to reach it.
- **Eighteen registered types could not back a data array**
  (`bfrop_base_tma.h`). See the six-operations table above.
- **`PMIX_POINTER` arrays were allocated one byte per element and copied
  eight** (`bfrop_base_tma.h`) — the copy ran eight times the block's
  length.
- **`copy_darray()` cast `pmix_data_buffer_t*` to `pmix_buffer_t*`.**
  They are not layout-compatible: `pmix_buffer_t` leads with a
  `pmix_object_t` and a type field. Use `PMIx_Data_copy_payload()` for
  the public struct and `pmix_bfrops_base_tma_copy_payload()` for the
  internal one; never cast between them.
- **`buffer_extend()` used its `realloc` result before checking it**
  (`bfrop_base_tma.h`) — `memset` through NULL on allocation failure,
  plus a leak of the old block.
- **`pack_kval()` dereferenced a NULL `value` pointer**
  (`bfrop_base_pack.c`). `pmix_kval_t.value` is a pointer and can
  legitimately be NULL; it now sends an undefined value in its place so
  the stream stays symmetric.
- **Unpacked strings were not guaranteed to be terminated**
  (`bfrop_base_unpack.c`). The packer includes the terminator in the
  length it writes; a peer need not. Everything downstream treats the
  result as a C string, so the invariant is now enforced on arrival
  rather than assumed.
- **`PMIX_NODE_PID` was missing from `basic_type_string()`**
  (`bfrop_base_stubs.c`), so `PMIx_Data_type_string()` called before the
  framework is initialized reported it as "NOT INITIALIZED".

### And a second cluster, all in `bfrop_base_get_number.c`

`PMIx_Value_get_number()` is two thousand lines of one
`check_<source>()` per source type, each with one arm per destination
type. Every arm is a near-copy of its neighbour, which is why five
separate defects lived in it at once and why none of them was visible
on review:

- **Three sign checks read the wrong union member.** `check_int16()`,
  `check_int32()` and `check_int64()` all tested
  `value->data.integer` instead of their own type's member. Because the
  union aliases, `data.integer` for a negative `int16_t` is a *positive*
  32-bit number, so the check never fired and every negative int16 was
  accepted into every unsigned destination, wrapping silently. The
  int64 case needed only a value with zeroes in its low word.
- **`check_int32()`'s narrow-destination arms read `data.int16`** — the
  `PMIX_INT8` and `PMIX_UINT8` range checks *and* their stores. So an
  `int32` of 65536 converted to `uint8` as 0, reporting success.
- **Thirteen `PMIX_PROC_RANK` arms stored the answer and then fell
  through** with no `return PMIX_SUCCESS`, so *every* conversion to a
  rank wrote the correct value and reported `PMIX_ERR_BAD_PARAM`.
- **`PMIX_PID` was not a source type at all.** There was no
  `check_pid()`, and the dispatcher's `PMIX_PID` branch had no `else`,
  so every conversion out of a pid returned `PMIX_ERR_BAD_PARAM`.
- **Neither argument was screened.** The dispatcher reads `value->type`
  as its first act and every arm that matches writes through `dest`, so
  a NULL for either was a segfault — and the NULL that actually arrives
  is the value: callers pass the `value` member of a `pmix_kval_t`,
  which is a pointer that is legitimately NULL off the wire. Three call
  sites in `src/client`'s `get_data()` carried this as a known gap for
  four sweeps before it was closed **here**, which is the point worth
  keeping: there are thirty-odd callers in the tree and every one was
  equally affected, so a screen at any of them was the wrong place for
  it. This is the same rule as "put the screen in the `_tma_` inline,
  not in the `PMIx_` wrapper" below.
- **Range constants.** `check_int64()` bounded `PMIX_PID` and
  `PMIX_STATUS` — both *signed* 32-bit — by `UINT32_MAX` and did not
  check the negative side at all. `check_float()` bounded `PMIX_UINT`
  by `42949670295.0`, a digit too many. Both float and double bounded
  `PMIX_UINT8` by `256.0` rather than `255.0`, so exactly 256 converted
  to 0. And `check_double()` used the float-derived `4294967040.0` for
  `PMIX_UINT32`, refusing values a double represents exactly.

**Refusing a valid conversion is as much a defect as accepting an
invalid one**, and it is the half that a test written from the arms
outward will not catch. `test/unit/bfrops_get_number.c` therefore
asserts both directions over every (source, destination) pair rather
than enumerating cases; the thirteen missing returns showed up only
under the second property.

One thing in that file is policy rather than oversight, and is stated in
`check_rank()`: **a PMIx structured value (`PMIX_PID`, `PMIX_STATUS`,
`PMIX_PROC_RANK`) is not unloaded into another structured type**, even
where the underlying C types would permit it. Plain numeric → structured
is allowed; structured → structured is not. The test encodes that
exception; do not "fix" it without changing the policy first.

### And a third: an absent object is not an absent value

A `pmix_value_t` may be tagged with a type whose payload lives behind a
pointer and carry no object at all. That is malformed, and it is the
single easiest malformed value in PMIx to produce — it takes nothing
more than setting the type before the data:

```c
pmix_value_t v;
PMIX_VALUE_CONSTRUCT(&v);
v.type = PMIX_PROC_INFO;      // and nothing else
```

Every operation here trusts the type tag — it has to, since the tag is
the only thing that says which union member is live — and then
dereferences what it points at. Each therefore has to screen the
pointer for itself, and each is a separate sixty-arm switch, which is
why none of them did. Eighty-five (type, operation) pairs segfaulted:
`PMIx_Value_string`, `PMIx_Info_string`, `PMIx_Value_compare`,
`PMIx_Value_get_size`, `PMIx_Info_get_size`, `PMIx_Value_xfer`,
`PMIx_Info_xfer`, `PMIx_Info_list_xfer` and `PMIx_Value_unload`, across
every pointer-backed type.

The screen is now one predicate,
`pmix_bfrops_base_value_is_null_object()` in `bfrop_base_fns.c`, applied
at each of those operations. **Add the call, not another caller-side
check**: there are hundreds of callers and the value usually comes from
an application rather than from library code.

Two details worth keeping:

- `print_val()` needed its own copy of the screen even though the
  dispatcher `pmix_bfrops_base_print()` already screens `src`. That
  dispatcher receives the *value*; `print_val()` reaches past it and
  hands each per-type printer the union *member*, so the dispatcher's
  check never applies to what the printer actually dereferences.
- `PMIX_DATA_ARRAY` is deliberately excluded from the `value_xfer`
  screen. `copy_darray()` already answers a NULL source with an *empty
  array descriptor* rather than a NULL, and callers dereference that
  result — the group code among them. Zeroing the destination instead
  would reintroduce the crash one layer up.

`pmix_bfrops_base_value_unload()` had a related but distinct gap. It
documents that "simple" types are copied into storage the *caller*
supplies, and rejects a NULL `*data` for those — but the list it checks
against was missing `PMIX_JOB_STATE`, so that one type reached a
`memcpy` through a NULL destination instead of returning
`PMIX_ERR_BAD_PARAM`.

### And a fourth: the public helpers this directory owns

A large slice of the **installed** PMIx C API is implemented here — the
whole `PMIx_Argv_*` family, the `PMIx_Info_list_*` builders, and the
construct/create/load/free helpers for every PMIx struct. It is also
the part of the API applications call most casually, and every one of
those entry points is a thin trampoline into a `pmix_bfrops_base_tma_*`
inline that got its arguments from a caller nobody screened.

Ten of them faulted on an obvious mistake: `PMIx_Argv_append_nosize()`
and its two siblings on a NULL string or a NULL array pointer;
`PMIx_Load_procid()`, `PMIx_Check_procid()`, `PMIx_Procid_invalid()`,
`PMIx_Multicluster_nspace_parse()` and `PMIx_Pdata_load()` on a NULL
argument; `PMIx_Value_true()` on a NULL value; and
`PMIx_Info_list_release()` and `PMIx_Info_list_insert()` on a NULL
list.

`PMIx_Info_list_release(NULL)` is the one that stands out, because a
release that faults on NULL is a footgun and every other release in
this file — `PMIx_Info_free`, `PMIx_Data_array_free`, `PMIx_Argv_free`
— already tolerated one. A caller whose `PMIx_Info_list_start()` failed
holds exactly that NULL. Every `PMIx_Info_list_*` entry point is now
screened for a NULL list.

#### The info list carries its own status

`PMIx_Info_list_start()` returns a `pmix_ilist_t` — a `pmix_list_t` with
a `pmix_status_t` on it — and every add, prepend, insert and xfer records
the **first** failure it hits there. `PMIx_Info_list_convert()` reports
that status, ahead of anything the conversion itself can say and ahead of
`PMIX_ERR_EMPTY` — a list left empty because its only add failed is a
failure, not an empty list. There is deliberately no separate accessor
for it: the conversion is the one place every caller already looks, and
adding a second way to ask would be public API with nothing to call it.

The reason is the caller who assembles a large list in one function. The
PRRTE daemon's namespace registration adds sixty-eight keys and used to
test three of them, on the reasonable argument that forty checks would
treble the length of an already very long function to report a condition
under which the daemon is failing everywhere at once. The accumulator is
what makes that argument unnecessary rather than merely defensible: one
test, at the end, where the caller is already looking.

It also closes the gap that the forty checks would **not** have closed.
`PMIx_Info_list_add()` used to call `PMIX_INFO_LOAD`, which is
`(void) PMIx_Info_load(...)`, and append the entry regardless — so a
value that failed to load went onto the list under a report of success,
and no amount of caller-side checking could see it. The adds now test the
load, release the entry and report. That in turn required
`pmix_bfrops_base_value_load()` to stop returning `void`: it discarded
the status of every deep copy it makes and had a silent `default:`, which
is the same failure one layer down. It returns `pmix_status_t` now (the
framework interface version is bumped for it).

The handle is opaque on purpose. It is `void *` in every signature,
including the `pnet`/`pgpu` `collect_inventory` hooks, which used to take
a `pmix_list_t *` — see [`src/server/AGENTS.md`](../../../server/AGENTS.md)
for what a collector did with that.

`PMIx_Multicluster_nspace_parse()` had two further problems that a NULL
check would not have caught: it cleared only the *cluster* half of its
output while writing the nspace half element by element without ever
terminating it, so whatever the caller's buffer held before showed
through; and its copy loop tested the length bound *after* indexing, so
the last iteration read one past the end of the buffer that bound was
protecting.

**Put the screen in the `_tma_` inline, not in the `PMIx_` wrapper.**
The wrappers are one line each and the internal callers go straight to
the inline, so a check in the wrapper protects only half the callers.

### And a fifth, which only Linux and only one process at a time showed

A `pmix_value_t` keeps its payload in a **24-byte union**, and the type
tag saying which member is live comes off the wire. Six registered types
have no member there at all — `PMIX_VALUE`, `PMIX_INFO`, `PMIX_PDATA`,
`PMIX_APP`, `PMIX_KVAL`, `PMIX_BUFFER` — because they are data-array
element types rather than things a scalar value can hold. Their C
representation is *larger than the whole union*: `pmix_pdata_t` is 808
bytes.

`unpack_val()` hands `&val->data` to the per-type unpacker for anything
its switch does not name, and each of those six unpackers writes a
structure larger than the whole union — into a value that
`unpack_kval()`, `unpack_info()` and `unpack_pdata()` have just
`calloc`'d. `pack_val()` had the mirror of it, reading a whole structure
out of a 24-byte union.

Both directions now refuse those six types, and a `_Static_assert` per
type keeps the list honest against the union's size in both directions —
so if the union grows, or a type that fits stops fitting, the build
fails here instead of at run time.

The legacy `PMIX_MODEX` type is on the same list. It left the public
header with v3, but `v21` and `v3` still register it, and no release
ever gave `pmix_value_t` a member for it — it is only an array element
type. Base code names it `PMIX_BFROP_LEGACY_MODEX` (in `base.h`), since
the public constant no longer exists. It has no `_Static_assert`,
because its struct is private to those two components.

**Two things about how it was found are worth more than the defect.**

It needed *Linux*: `bfrops_darray` and `bfrops_helpers` also segfaulted
there while passing on macOS, because two `copy_darray()` arms allocated
with `pmix_tma_malloc()` and then wrote an element only where the source
had one — leaving the rest as whatever the allocator returned, which the
destructor then freed. A fresh page reads as zero often enough on macOS
for that to look correct. Those arms use `pmix_tma_calloc()` now. **If a
copy arm writes conditionally, it must allocate zeroed.**

And it needed the fuzzer to run *in one process*. A harness that forks
per input loses the corrupted heap along with the child; the scratch
version of the fuzzer did exactly that and saw nothing for hours. Run
the inputs in-process and let glibc's allocator notice.

## A known inconsistency, deliberately not "fixed"

**`PMIX_REGEX` has two incompatible readings as an array element
type.** `pmix_bfrops_base_pack_regex()` and `_unpack_regex()` stride the
block as `char *` — one regex string per element. `data_array_destruct()`
strides it as `pmix_byte_object_t`. Those are different widths, so one
of the two walks off the end of any array with more than one element.

For a *scalar* value the two readings coincide, because `bo.bytes` is
the first member of the union — which is why `PMIX_REGEX` values work
correctly everywhere else and why this went unnoticed. (A scalar value is
not unpacked through the registered element function at all:
`pmix_bfrops_base_unpack_val()` has a `PMIX_REGEX` arm that calls
`pmix_preg_base_unpack_sized()`, because the element function has
nowhere to put `bo.size` and every value copy goes by it. The arm still
checks the type registry first, so `v21` and `v3`, which never had the
type, refuse it as they always did.) It diverges only
for arrays, and arrays of `PMIX_REGEX` are not constructible today
(`data_array_construct()` has no arm for the type, so it returns an
empty descriptor), so nothing currently reaches the divergence.

`PMIX_REGEX` was therefore left out of `data_array_construct()` on
purpose. Adding an arm for it without first settling which stride is
correct — and fixing pack, unpack, copy and destruct together — converts
a clean "unsupported" into a heap error. If you resolve it, resolve all
four.

## MCA parameters

Registered in `bfrop_base_frame.c`, all under `pmix_bfrops_base_`:

| Parameter | Meaning |
|-----------|---------|
| `initial_size` | starting allocation of a new buffer |
| `threshold_size` | size at which `buffer_extend` stops doubling and grows additively |
| `max_array_depth` | how deeply data may nest before pack and unpack refuse; 0 disables the cap. A level is a data array (charged in `pmix_bfrops_base_[un]pack_darray()`), or a value whose type nests without one - `PMIX_QUERY` and the legacy `PMIX_INFO_ARRAY` (charged in `pmix_bfrops_base_[un]pack_val()`, listed in `value_type_nests()`). A new value type whose unpacker reaches the info or value unpackers must be added to that list in both files. Each nesting level is a couple of bytes of message and one stack frame to unpack, so this cap is what bounds unpack's stack depth — see the depth tests in [`test/unit/nested_darray.c`](../../../../test/unit/nested_darray.c) |
| `max_unpack_expansion` | **deprecated**, applied when set: the most one call to unpack may allocate, as a multiple of the bytes still unread when it starts; 0 disables the ratio. The default (140) admits every well-formed message - see "One unpack gets one allocation budget" above |
| `max_unpack_size` | **the one size limit** (see "One size limit" above): a ceiling, in bytes, on what one call to unpack may allocate whatever the size of the message - per call, not per message - and on every other size read off the wire; 0 (the default) sets none, and a setting below 1M fails init. Either it or the ratio applies without the other |
| `default_type` | described vs. non-described for new buffers; described is the default in `PMIX_ENABLE_DEBUG` builds |

## Threading

Nothing here thread-shifts, blocks, or touches shared state beyond the
`actives` list and the per-component `types` array, both built once at
init. These are pure transforms of their arguments and are called
directly from progress-thread handlers throughout the library. There is
no caddy pattern. The one rule: the caller owns the buffer, and must not
let two threads mutate it at once.

## Testing

| Where | What it covers |
|-------|----------------|
| [`test/unit/bfrops_darray.c`](../../../../test/unit/bfrops_darray.c) | every registered type as a data-array element, held across construct / pack / unpack / copy; the typeless-array marker; nested data buffers |
| [`test/unit/bfrops_malformed.c`](../../../../test/unit/bfrops_malformed.c) | truncated and inconsistent input; flexible-integer boundaries |
| [`test/unit/bfrops_get_number.c`](../../../../test/unit/bfrops_get_number.c) | `PMIx_Value_get_number` as two properties over every (source, destination) pair |
| [`test/unit/bfrops_null_object.c`](../../../../test/unit/bfrops_null_object.c) | every pointer-backed type through every value-level operation with no object attached |
| [`test/unit/bfrops_helpers.c`](../../../../test/unit/bfrops_helpers.c) | the public `PMIx_Argv_*` / `PMIx_Info_list_*` / construct-create-load-free helpers on degenerate input, and on ordinary input so the guards did not cost anything |
| [`test/unit/nested_darray.c`](../../../../test/unit/nested_darray.c) | array nesting and the depth cap |
| [`test/unit/bfrops_regex2.c`](../../../../test/unit/bfrops_regex2.c) | `PMIX_REGEX2` pack/unpack/copy/print/compare |
| [`test/unit/bfrops_alloc_inherit.c`](../../../../test/unit/bfrops_alloc_inherit.c) | `PMIX_ALLOC_INHERIT` |
| [`contrib/dockerswarm/run-bfrops-tests.sh`](../../../../contrib/dockerswarm/AGENTS.md) | the half a single process cannot reach — the peer's module and the negotiated buffer type — by moving every data type between ranks on different nodes |

The last row is the one that is easy to dismiss and should not be. A
round trip inside one process is self-consistent under any choice of
module and any buffer type, so it cannot fail on either. Only a real
socket between two servers makes those choices observable.
