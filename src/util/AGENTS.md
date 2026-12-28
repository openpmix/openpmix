# AGENTS.md: `src/util` — the PMIx low-level utility layer

This document orients AI agents and human contributors working in
`src/util`. It assumes you have already read the top-level
[`AGENTS.md`](../../AGENTS.md) — the golden rules (prefix conventions,
`pmix_config.h`-first include order, constant-on-the-left comparisons,
brace-everything, `#define` logical macros to 0/1, warning-free under
`--enable-devel-check`), the thread-safety / progress-thread / caddy
model, and the copyright-header and contribution rules all apply here and
are not repeated. This file covers what is specific to `src/util`.

## What this directory is

`src/util` is the **grab-bag of low-level, mostly self-contained helper
code** that the rest of PMIx builds on: argv/string/environment munging,
path and filesystem helpers, the output/verbose subsystem, the
`show_help` machinery, the command-line parser, network/interface
utilities, the TMA-aware hash datastore helper, the MCA parameter-file
parser, shared-memory/virtual-memory helpers, an RNG, and profiling.

Unlike `src/mca/*`, **this is not an MCA framework** — there are no
components, no selection logic, no `configure.m4`. Everything here
compiles into the convenience library `libpmix_util.la`, which is
absorbed into `libpmix`. A change here therefore takes effect with a plain top-level
`make` from an already-configured tree; you only need
`autogen.pl`/`configure` if you add or remove a source file (adding a
file only needs `make`, which regenerates the `Makefile`).

Most functions here are **pure-ish leaf utilities** that do not touch
shared library state and do not thread-shift, so they are safe to call
from anywhere (including inside the library). The notable stateful
exceptions — which keep process-global state and rely on the caller
serializing (in practice, the progress thread) — are `pmix_output`,
`pmix_show_help`, `pmix_keyval_parse`, and `pmix_if` (the discovered
interface list).

## File map

| File | Purpose | Testable? |
|------|---------|-----------|
| `pmix_argv.{c,h}` | argv-array helpers *not* in the public `PMIx_Argv_*` set (append-unique, join-range, delete, insert, copy-strip). The core `PMIx_Argv_*` primitives live in `src/mca/bfrops/base`. | pure |
| `pmix_environ.{c,h}` | environ-array merge/get/unset, `$TMPDIR`/`$HOME` resolution, envar harvesting | pure (some touch `environ`/`getpwuid`) |
| `pmix_string_copy.{c,h}` / `pmix_strnlen.h` | always-NUL-terminating bounded copy; `pmix_getline`; `PMIX_STRNLEN` | pure |
| `pmix_basename.{c,h}` | OS-independent `basename`/`dirname` (fresh allocations) | pure |
| `pmix_parse_options.{c,h}` | numeric range-string expansion (`"1,3-5"` → argv) | pure |
| `pmix_keyval_parse.{c,h}` | line parser for the `key = value` / `-mca` / `-x` MCA parameter files | needs a temp file + callback |
| `pmix_cmd_line.{c,h}` | the `getopt_long`-based CLI parser used by `src/tools` | partial (see `util_cmd_line`) |
| `pmix_output.{c,h}` | the generalized output/verbose stream subsystem (≤64 streams) | partial |
| `pmix_show_help.{c,h}` + `pmix_show_help_content.c` + `convert-help.py` | help-message lookup/aggregation; content compiled from `help-*.txt` | partial |
| `pmix_printf.{c,h}` | portable `asprintf`/`snprintf` wrappers | pure |
| `pmix_error.{c,h}` | `PMIx_Error_string` / `PMIx_Error_code` over the event-strings table | pure |
| `pmix_name_fns.{c,h}` | `[nspace,rank]` printing (rotating TSD buffers); proc compare | pure |
| `pmix_net.{c,h}` | IP address parsing/classification, CIDR→netmask | pure |
| `pmix_if.{c,h}` | discovered-interface list + lookups; the `a.b.c.d/mask` tuple parser | tuple parser is pure; list lookups need fixtures |
| `pmix_hash.{c,h}` | TMA-aware key/value datastore used by `gds` (store/fetch/remove, keyindex, qualifiers) | needs `PMIx_server_init` |
| `pmix_path.{c,h}` / `pmix_os_path.{c,h}` / `pmix_os_dirpath.{c,h}` / `pmix_getcwd.{c,h}` | path search/resolution, path assembly, dir-tree create/destroy, cwd | `os_path` pure; rest need a tmpdir |
| `pmix_fd.{c,h}` | fd read/write, cloexec, type predicates, peer name, mass-close | needs pipes/sockets |
| `pmix_few.{c,h}` | fork/exec/waitpid a child | needs a child |
| `pmix_getid.{c,h}` | peer uid/gid over an AF_UNIX socket (`SO_PEERCRED`/`getpeereid`); owner of a local TCP peer (the kernel's TCP table) | needs a socketpair / a loopback connection |
| `pmix_idname.{c,h}` | a `PMIX_USERID`/`PMIX_GRPID` given as a number or a name, resolved to the number (`getpwnam_r`/`getgrnam_r`); callers are the points where either attribute enters the library - see `src/server/AGENTS.md` | the numeric paths are pure; names need the process's own passwd/group entries |
| `pmix_shmem.{c,h}` / `pmix_vmem.{c,h}` | mmap-backed shared-memory segment; `/proc/self/maps` hole finder (Linux) | `pad_to_page` pure; the hole scan runs anywhere against a synthetic map; rest need mmap |
| `pmix_pty.{c,h}` / `pmix_tty.{c,h}` | openpty/forkpty wrappers; termios/winsize helpers | need real pty/tty |
| `pmix_alfg.{c,h}` | additive lagged-Fibonacci RNG (from Open MPI's `opal_rand`) | pure/deterministic |
| `pmix_random_bytes.{c,h}` | bytes from the OS's secure random source (`arc4random_buf`, else `getrandom`, else `/dev/urandom`) - `pmix_alfg` is a deterministic generator, and is not such a source | `test/unit/ptl_token` (through setup_fork's token) |
| `pmix_timings.{c,h}` | optional profiling (`--enable-pmix-timing`, off by default) | needs `--enable-pmix-timing` |
| `pmix_context_fns.{c,h}` | process-launch cwd/exe resolution helpers | needs a fixture |

## Subsystems that deserve a closer look

### `pmix_output` — the verbose/output engine

A fixed array of up to `PMIX_OUTPUT_MAX_STREAMS` (64) stream descriptors,
each able to fan a message out to stdout/stderr/syslog/a file. The
`pmix_output_verbose(level, id, ...)` macro is the hot entry point;
guard expensive verbose output behind it. `make_string` (static) is where
a formatted line gets its prefix/suffix and trailing newline assembled —
subtle indexing, so read it before touching.

**Writing is what a second thread may do; changing the table is not.**
Every line is rendered on the stack and delivered with one `write()`, so
the `ptl` listener thread and the progress thread can both write without
a lock — which is just as well, since there is no lock anywhere in the
file. Everything that *changes* the table (`init`, `open`, `reopen`,
`close`, `finalize`, `set_output_file_info`) is startup/shutdown work and
must be serialized by the caller; two concurrent `pmix_output_open()`
calls can settle on the same free slot. The header used to promise
serialization the code has never implemented; it now states this.

Four things about a stream's lifetime are easy to get wrong, and were.

- **A disabled stream is still an open stream.** `pmix_output_switch()`
  is documented as discarding output without closing anything, but
  `pmix_output_close()` and `free_descriptor()` both refused to act on a
  stream whose `ldi_enabled` was false — so a stream that had been
  switched off, or opened with `lds_is_debugging` in a build that is not
  `--enable-debug`, could never be closed: its `strdup`'ed prefix,
  suffix, syslog identity and file suffix were stranded, its file stayed
  open, and its slot stayed `ldi_used` forever. Sixty-four of those
  exhaust `pmix_output_open()`. The guards now test `ldi_used` alone;
  `test_output_close_disabled_reclaims_slot` in
  [`test/unit/util/util_output.c`](../../test/unit/util/util_output.c)
  pins it.
- **Two streams may name the same file, and each needs its own
  descriptor.** `open_file()` deliberately does not open a file a second
  time — the second open carries `O_TRUNC` and the two independent
  offsets would overwrite each other — so it looks for a stream already
  holding that file. It used to *alias* that stream's descriptor, which
  made the first close take the file away from everyone else still
  pointed at it: those streams then wrote into whatever descriptor the
  OS handed out next, and closed it a second time on their own way out.
  It now `dup()`s, so the file description (and its offset) is shared
  while each stream owns what it closes. The scan also `break`ed on the
  first stream whose file *differs* from ours instead of moving on to
  the next, so a matching stream further down the table was never found.
  `PMIX_OUTPUT_REDIRECT=file` is all it takes to have several file
  streams at once.
- **A file that will not open yet is not a failure.** The header
  promises that output to a stream whose session directory does not
  exist is counted as lost and that the open is retried on every later
  write. The failure path used to mark the slot *unused* instead, which
  silenced the stream permanently and handed its id to the next
  `pmix_output_open()` while the original holder was still using it.
- **`free_descriptor()` must reset `ldi_fd`.** The slot outlives the
  stream and gets reissued, and one arm of `do_open()` did not set the
  descriptor either, so a recycled slot could start life pointed at a
  descriptor that had been closed.
- **A stream's file is created with `pmix_os_dirpath_create_file()`.**
  A new stream gets a fresh file, mode 0600, replacing anything left at
  the name; an appending stream opens with `pmix_os_dirpath_open_file()`
  and uses the file only if it is a regular file owned by this user with
  one link. Neither follows a symbolic link at the name.
  `test_output_file_not_through_link` in `util_output.c` covers both.

**The syslog support was dead in every build ever shipped.** All of it
was compiled behind `HAVE_SYSLOG`, and nothing in this tree defines that
macro — `configure` probes for the *header* (`HAVE_SYSLOG_H`, via the
`AC_CHECK_HEADERS` list in `config/pmix.m4`) and never for the function.
So `USE_SYSLOG` was always 0, a stream that asked for syslog was given no
destination at all, and `PMIX_OUTPUT_REDIRECT=syslog` — which also turns
stdout, stderr and file output off — silently discarded every line the
library produced. The guards now key off `HAVE_SYSLOG_H`, which is what
the `#include <syslog.h>` at the top of the file is guarded on and what
POSIX ties `openlog`/`syslog`/`closelog` to; `parse_verbose()` in
`src/mca/base/pmix_mca_base_open.c` carried the same guard and is fixed
with it, so `pmix mca base verbose = syslog` stops reporting that syslog
is unavailable on a system that has it. This is the recurring shape from
`pmix_getid`: **the macro guarding a declaration and the macro guarding
its use must be the same one, and a guard nothing defines gets no
compiler coverage** — that block had never been compiled by anyone.

Five environment variables, read once in `pmix_output_init()`, override
what every stream does: `PMIX_OUTPUT_REDIRECT` (`syslog` or `file`),
`PMIX_OUTPUT_SYSLOG_PRI`, `PMIX_OUTPUT_SYSLOG_IDENT`,
`PMIX_OUTPUT_SUFFIX` and `PMIX_OUTPUT_STDERR_FD`. They exist because this
subsystem comes up before the MCA parameter system does; they are now
documented in the header.

Two smaller contracts worth knowing: `pmix_output_open()` answers either
a handle or a *negative PMIx status*, so a caller storing the result has
to tell them apart before using it; and `pmix_output_reopen_all()` does
not reopen anything despite its name — it re-reads
`PMIX_OUTPUT_STDERR_FD` and rebuilds the `[hostname:pid]` prefix of the
default verbose stream, which is the part a restart invalidates. It used
to rebuild only the *template* and not the descriptor's own copy, so even
that did nothing. A stream someone else opened keeps the prefix its
opener gave it, and only that opener can rebuild it.

### `pmix_show_help` — help text is compiled *into the library*

Help content does **not** come from the `help-*.txt` files at runtime.
`convert-help.py` scans every `help-*.txt` in the tree and generates
`pmix_show_help_content.c` (a big static table) which is compiled into
`libpmix`. Which `help-*.txt` files exist, and what a topic says, is
read at build time, not run time.

**In a git clone the converter runs on every `make`.** Configure sets
the `PMIX_DEVEL_BUILD` automake conditional when the source tree has a
`.git` (a directory, or the file a worktree has), and the
`Makefile.am` rule then depends on a `FORCE` target instead of on the
converter script: its true prerequisites are every `help-*.txt` and
every source file that calls `pmix_show_help*()`, which is the whole
tree. The converter compares what it generated with what is already
on disk and writes only on a difference, so an unchanged tree leaves
the timestamp alone and nothing recompiles. **Keep that comparison** —
without it every `make` recompiles this file and relinks `libpmix`.

This matters for more than stale strings: under `--enable-devel-check`
the generator runs with `--purge`, which makes a help topic that **no
code references** a hard build error. When generation ran only on a
change to the converter, a change that removed the last caller of a
topic compiled and tested clean for as long as the stale generated file
survived, and broke the build for whoever regenerated it next — which
on a fresh clone was CI. Now it fails your own next `make`.

**A tarball does not regenerate it.** The generated file is
distributed, there may be no Python, and the rule depends only on the
converter there. `make clean` and `make distclean` leave it alone in a
tarball (it is a `CLEANFILES` entry only under `PMIX_DEVEL_BUILD`), and
only `make maintainer-clean` removes it. To pick up a help-text edit in
an unpacked tarball, `rm src/util/pmix_show_help_content.c && make`.

**Every call has to name a topic that exists, and every topic has to be
shown by some call.** A missing topic does not fail: the lookup finds nothing
and the user gets the "Sorry! ... I couldn't find that topic" placeholder in
place of the diagnostic. `convert-help.py --check-only` (run by `make check`)
fails on both - `check_citation_topics()` for a call naming a topic its help
file lacks, `purge()` for a topic no call shows - so adding a call means
adding its topic, and removing the last call to a topic means removing it.

**Each call has to pass as many arguments as its topic has conversions.**
The topic text *is* the format string, so the compiler never sees it, and a
call that passes too few reads whatever is in the registers or on the stack
- with a `%s` among them, it dereferences it. `convert-help.py --check-only`
(run by `make check`, and as part of `--purge` generation) counts each
`pmix_show_help()`/`pmix_show_help_string()` call whose file and topic are
literals against the topic's `printf` conversions, and fails on any
difference. A topic that pulls in other text with `#include` is not counted.
When you change a topic's conversions, change every call that shows it.

`pmix_show_help` also aggregates duplicate notices (fired from a libevent
timer) and can thread-shift delivery through the log path; the global
`abd_tuples` list is manipulated without locking and assumes
progress-thread-only callers. **A test is such a caller too.** Every
notice a test renders is delivered through `pmix_log_local_op()`, which
runs `pmix_help_check_dups()` on the progress thread, so a test that calls
it (or `pmix_show_help_purge_nspace()`) from `main()` races its own
output on that list. `util_show_help.c` did, and failed a few runs in a
hundred — a lost append read as "not a duplicate", or a bad free inside
`pmix_show_help_finalize()`. It now thread-shifts those cases.

**The header describes a system that no longer exists**, or rather it
did: it walked the reader through opening a file in `$pkgdatadir` and
told an MCA component to install its own helpfile there. Nothing opens
anything at run time, so following it produced a file PMIx never reads.
It now says what actually happens, including the regenerate step and the
`--purge` trap above, and `pmix_show_help_add_data()` — documented as
adding a *search directory* — now says what it takes, which is a
compiled-in table that it borrows rather than copies.

**The aggregation state is process-global and outlives a finalize**, the
same shape as `pmix_keyval_parse`'s `env_str` below. `pmix_show_help_init()`
can run again in the same process — `pmix_rte_init()` calls it, several
tools call it directly, and `pmix_show_help_finalize()` clears the
initialized flag — so a `show_help_timer_set` left standing meant the
aggregation timer was never armed again for the rest of the process.
Finalize now deletes the timer and resets the flag and the timestamp.

**Finalize is also the only place the promised termination flush can
happen.** `pmix_help_check_dups()` documents that accumulated duplicates
are displayed unconditionally at termination, but the summary only ever
ran off a five-second timer, and finalize destructed the list without
looking at it — so a job that ended sooner, which is most of them, was
never told about the other N processes at all. It now flushes, and it
clears `pmix_show_help_initialized` *first* so the notice takes
`local_delivery()`'s direct-to-stderr path: `pmix_rte_finalize()` has
already paused the progress thread by the time this runs, so anything
thread-shifted onto the event base here would neither run nor be
released. `test_duplicates_flushed_at_finalize` in
[`test/unit/util/util_show_help.c`](../../test/unit/util/util_show_help.c)
covers it, and has to fork before the test's own `PMIx_Init` — a child of
an already-initialized process only adjusts a reference count and never
reaches `pmix_rte_finalize()` at all.

**Suppression is keyed on the job, and a job's entries die with it.**
The tuple list is `(nspace, filename, topic)`, not `(filename, topic)`.
Aggregation exists to stop *one job's* message storm, and a PMIx server
runs many jobs — a persistent DVM runs them in parallel and one after
another for weeks — so a list keyed on the message alone meant the first
job to trip a diagnostic was the only job ever told about it, and every
later one got a bare counter or silence. That is the explanation of why a
job died being withheld from the user whose job died, and no existing
control reached it: `PMIX_AGGREGATE_HELP` turns aggregation off for a job
that asks, but a job cannot ask to be told about a message some job that
finished last Tuesday already consumed.

The nspace travels as a `PMIX_NSPACE` *directive*, not in the source
proc, because `plog/stdfd` routes by source — naming the job a message is
*about* there would deliver a daemon's diagnostic into that job's output
stream. It is compared with `strcmp`, not `match()`, whose `*` handling
would let one job's suppression reach another's. A caller naming no job
gets its own, which is what every message PMIx raises on its own behalf
wants.

`PMIx_server_deregister_nspace()` then calls
`pmix_show_help_purge_nspace()`, which flushes that job's held-back
duplicates and frees its entries. Both halves are load-bearing: without
the flush, what the job accumulated is never reported, since the timer is
the only other thing that would say it and a job that ends sooner ends
first; without the free, per-job keying turns a bounded list into one
that grows for the life of the server. It runs *ahead* of the GDS and
event teardown in `_deregister_nspace` so a notice raised by the flush
still has somewhere to go.

**The notice attached to the first summary named a parameter that does
not exist.** It advertised MCA parameter `base_help_aggregate`, inherited
from Open MPI's show_help and registered nowhere here — grep found it
only in the string advertising it — so a user who followed it got no
change and no complaint, and the aggregation read as unavoidable rather
than adjustable. It now names `PMIX_AGGREGATE_HELP`.

**A message can pull in another one**, with a line of the form
`#include#FILE#TOPIC` or `#include#PROJECT#FILE#TOPIC`, parsed from the
right. No `help-*.txt` in the tree uses it yet, which is why both copies
of the parser — the local-array branch and the registered-array branch,
which were the same twenty lines twice — dereferenced whatever
`strrchr()` returned. A line with too few fields, `#include` on its own
being the easy one to write, is a NULL dereference, and a topic that
includes itself recursed until the stack ran out. The parse is now one
`parse_include()` used by both, which refuses a line it cannot read, and
the recursion carries a depth bound. Both cases are in `util_show_help.c`,
which drives them through `pmix_show_help_add_data()` — registering a
table of your own is the only way to reach this parser from a test, and
the malformed cases die on a signal rather than failing an assertion when
the guards are removed.

**`pmix_show_help_string()` is not a pure lookup.** When the topic does
not exist it displays the "couldn't find that help reference" notice
itself and *then* returns `NULL`, so a caller that reports the miss again
reports it twice. Anything that stores a `strdup`ed filename or topic on
`abd_tuples` has to check it: `match()` hands both straight to `strcmp()`,
and the list outlives the call that built it, so an entry carrying a
`NULL` is a segfault on the next lookup rather than on this one.

### `pmix_cmd_line` — the CLI parser

The user- and caller-facing description - the option macros, the shorts
string, the command-line rules, the result accessors and the directive
matchers - is `docs/how-things-work/cmd_line.rst`. Keep it in step with
any change to what the parser accepts; what follows is the implementation's
traps.

A `getopt_long` wrapper that copies argv (getopt reorders in place),
walks options, and stashes results in a `pmix_cli_result_t` (a list of
`pmix_cli_item_t` plus a `tail` of positionals). Each stored value also
carries the position at which it was given (`opt->seq[n]`, `-1` if the
value was added by the caller after the parse rather than by the parser),
because the grouped view cannot express the interleaving of two repeated
options — see `pmix_cmd_line_get_nth_seq` and `pmix_cmd_line_get_ordered`.
The stamping is done by the parser around the store call, not inside
`check_store`, so it keeps working when a caller supplies a store
function of its own.

The parser is intricate and
carries several special cases (`-v` repeat counting, `--` separator,
MCA-param option pairs, the `-np` shortcut, optional `-h` argument). One
quirk that bit `src/tools` is worth remembering: a bare invocation
(`argc == 1`) returns early with `tail == NULL` (it must *not* fall
through the `done:` copy, which would leave the program name in the
tail).

**Any arm that claims a token getopt did not consume must first check
that the token is there.** Several options are declared to getopt as
taking one argument and then take a second from `argv[optind]` on the
parser's own account — the MCA pair, `--prepend-env`/`--append-env`, the
`-np` shortcut, `--show-version`'s trailing tokens. `argv[optind]` at the
end of the array is the `NULL` that terminates it, and an arm that stored
that `NULL` as a value and stepped `optind` past it left `optind ==
argc + 1`, which the loop's end test — an equality against `argc` — did
not catch. The next iteration then read past the end of the copied array
and dereferenced what it found. The end test is now `>=`, and each of
those arms reports `not-enough-arguments` instead; `is_option_token()` is
what tells a real value from the next option. Regression cases are the
`two-token:` group in
[`test/unit/util/util_cmd_line.c`](../../test/unit/util/util_cmd_line.c),
and they die on a signal rather than failing an assertion.

**A lone `-` is not an option.** It conventionally names stdin, and getopt
agrees: it stops at a bare `-` without consuming it. The loop asked only
whether the token began with a dash, so it called getopt anyway, got the
"no more options" answer, and the arms below then reasoned about
`argv[optind - 1]` — the token *before* the dash — and reported an option
that had been given its argument as though it were missing one. A bare
`-` now ends the option list and goes to the tail, which is what
`is_option_token()` has always said it should. Regression cases are the
`bare dash:` group.

**An optional argument arrives two ways.** getopt reports the argument of
`-h` in `optarg` when it was written attached (`-htopic`,
`--help=topic`) and leaves it at `argv[optind]` when it was the next
token (`--help topic`). Only the second was ever looked at, so
`--help=version` was refused as an unrecognized option while
`--help version` worked. Both spellings are the same request; answer them
in one place.

**One parse at a time, on the tool's main thread.** `getopt_long` keeps
its state in the process-global `optind`/`optarg`/`opterr`/`optopt`, which
this parser resets on entry — so two concurrent parses corrupt each
other, no matter which `pmix_cli_result_t` each is filling. Every caller
today parses once, at startup, before any progress thread exists.

The inline helpers in the header are used by tools outside this tree
(the header is installed), and two of them have to remember that
`PMIx_Argv_split()` drops empty fields: a string that is nothing but
separators splits to **nothing at all**, not to a one-element array. So
`pmix_convert_string_to_time(":")` and `pmix_check_cli_option("-", ...)`
both had a `NULL` array to walk. Screen the count before indexing.

**The first token that is not an option ends the option list**, and the
short-option string is prefixed with `'+'` to make getopt agree with
that. Without it getopt permutes non-options to the end of argv as it
goes, so by the time the loop looked at `argv[optind]` to decide it had
reached one, they had already been moved past it: the tail began *after*
the token it should have begun with, and a lone positional was dropped
altogether while the option beyond it was parsed as though it were the
tool's. Two things depend on the `'+'`, so do not remove it — the tail
boundary, and the option-name recovery that reads `argv[optind-1]` to
see which spelling the user typed, which is only meaningful while argv
is still in the order they typed it in.

The cost is deliberate: an option placed *after* the first non-option is
no longer the tool's, it goes to the tail. That is what a launcher
needs, since the tokens after the executable are the *application's*
flags and must not be eaten. Regression cases are
`test_parse_positional_first` / `test_parse_positional_after_options` in
[`test/unit/util/util_cmd_line.c`](../../test/unit/util/util_cmd_line.c).

### Matching an input against option names

Two helpers in `pmix_cmd_line.h` decide whether a word a user typed names
an option, and consumers well outside this tree — every `--map-by`,
`--bind-to` and `--output` directive PRRTE parses — depend on them
getting that exactly right.

**`pmix_check_cli_option(input, name)` accepts the name or an
abbreviation of it, and nothing else.** An abbreviation is a leading
part of the name: never empty, never longer than the name, and for a
hyphenated name each segment is abbreviated on its own terms. The
comparison used to run only as far as the shorter of the two strings,
which let any input that *began* with a name match it — `packagefoo`
was `package`, `--map-by device=gpu,ndev=2` was `gpu` with the rest
silently thrown away, and an empty input matched whatever it was tested
against first. Both sides are cut at the first `=`, so the value never
takes part.

**Use `pmix_cli_match()` wherever the input could be one of several
options.** Asked one option at a time, a caller's if/else chain resolves
an abbreviation that fits two options by whichever it tests first —
silently. `pmix_cli_match()` takes the whole set as a
`pmix_cli_choice_t` table and applies, in order: a name given in full is
that choice (so `pe` is `pe` and not `pe-list`); otherwise the input
must abbreviate exactly one choice; choices sharing a `tag` are
spellings of one thing and are never ambiguous with each other. Each
choice also says whether it takes a value, because the name comparison
cannot see one — `span=false` used to match `span` and turn SPAN *on*.
`pmix_cli_match_list()` names the choices an input matched, for the
error message after an ambiguous one, or every choice for a NULL input.
Tests are `test_check_cli_option` and `test_cli_match` in
[`test/unit/util/util_cmd_line.c`](../../test/unit/util/util_cmd_line.c).
Advertised by `PMIX_CAP_CLI_MATCH`.

### `pmix_parse_options` — the port-range expander

Two functions that turn `"1,3-5"` into an argv. Their only callers are
the `ptl` and `pnet/tcp` port-range parameters, which is what makes
them worth care: **the strings they read come straight from an MCA
parameter or a host-supplied info key**, so every malformed input is a
user typo rather than a library bug, and none of it may take the
process down or be silently reinterpreted.

- **`strtol()` cannot tell you it failed, and its answer here was
  narrowed to an `int`.** It answers 0 for a string with no digits in
  it, and saturates at `LONG_MAX` for one that is too big — and
  `LONG_MAX` narrowed to `int` is `-1`, which this parser reads as the
  *wildcard*. So `ptl_base_ipv4_ports=4294967295` discarded whatever the
  caller had already collected and replaced it with "any port", and
  `ptl_base_ipv4_ports=abc` quietly became port 0. Both are now reported
  and skipped, by `parse_whole_int()`, which insists on digits, on
  nothing but whitespace after them, and on a value an `int` can hold.
  Pinned by `util_parse_options.c`.
- **The expansion can produce nothing at all, and its callers index
  element 0.** `"-"` splits to no tokens (`PMIx_Argv_split` drops empty
  fields), and a malformed element is now skipped, so `*output` is
  legitimately `NULL` on return. Four sites in `src/mca/ptl/base` read
  `ports[0]` to see whether the user had asked for the wildcard, which
  meant `PMIX_MCA_ptl_base_ipv4_ports=-` **segfaulted every PMIx client
  inside `PMIx_Init`**. `pnet/tcp` got this right by asking
  `PMIx_Argv_count()` first. If you call this function, the answer may
  be empty — the regression is the `setenv` at the top of
  [`test/unit/ptl_uri.c`](../../test/unit/ptl_uri.c), which dies on a
  signal rather than failing a case.
- Both functions return `void`, so an allocation failure is invisible
  to the caller and a malformed element can only be *reported*, not
  returned. `pmix_util_get_ranges()` — installed API with no in-tree
  caller — builds two parallel arrays a pair at a time, so an
  allocation failure between the two would leave them different
  lengths, and there is no way to say so. Do not add a caller that
  needs to know.

### `pmix_hash` — the TMA-aware datastore helper

Backs the `gds` framework. Stores `pmix_dstor_t` values per rank in a
`pmix_hash_table_t`, keyed by an integer *keyindex* (`pmix_hash_lookup_key`
auto-registers unknown string keys). Values can carry **qualifiers**
(a `pmix_qual_t[]` in a side pointer-array). All allocation goes through
the table's **TMA** (`pmix_tma_*` off `pmix_obj_get_tma`) so the same code
serves both the normal-heap and shared-memory (`gds/shmem3`) cases —
never call raw libc `malloc`/`free` on data that lives in a hash table.
When constructing the qualifier array, remember the count of *actual*
qualifiers (`PMIX_INFO_IS_QUALIFIER`) can be smaller than `nquals`: index
the destination array by the compacted counter, not the loop variable
(this was the bug fixed in July 2026 — see below).

**Non-reserved keys are reference counted.** Each `pmix_dstor_t` and
each qualifier entry that names a key in the process-global index holds
one reference to it (`key_hold()` / `key_drop()` in `pmix_hash.c`), and
the key's entry is freed when the count reaches zero. That is what keeps
a persistent DVM's dictionary from growing with every job's keys. Three
rules follow:

- **Anything that keeps a key index must hold a reference.** Today that
  is only stored values and qualifiers. A new holder that skips it will
  find its key freed under it - or replaced by another key.
- **Freed numbers are reused.** The next key registered takes the number
  a released key gave back, so the index stays as large as the most keys
  alive at once, however many jobs come and go. That is safe only while
  every holder is counted: an uncounted holder would read whatever key
  was given its number next. Index numbers never leave the process.
- **Only the progress thread touches the global index.** That is why the
  free needs no lock: the application-thread lookups read `dict_by_id`
  (the fixed reserved snapshot) or a `gds/shmem3` segment's own index.
  Only the global index is counted - a table with no TMA uses it, and a
  segment's index goes away with the segment.

**A rank with many values has an index of them.** The values of a rank
are in a pointer array, and finding one there means looking at each. From
64 values up, `pmix_hash.c` keeps an index beside the array - chains by key
number and qualifiers, in `key_index_t` - and finds a value through that.
It gives the same answer as the walk: the lowest slot whose key and
qualifiers match (`find_value()`). A store, a move and a removal act on the
value with exactly the given qualifiers; a fetch takes that one if there is
one, and otherwise a value that has others as well. What to know when
changing it:

- It is on this process's own heap and never in a segment, so the layout
  other processes read is what it was, and a reader walks as before. A
  table on the heap keeps an index for each rank that needs one. For a
  segment there is one, for the rank being filled, and only between
  `pmix_hash_fill_begin()` and `pmix_hash_fill_end()`. Call them around a
  loop that stores many values, and leave no path out of it without the
  second.
- Every removal of a value goes through `drop_entry()`, which takes it out
  of the index too. An entry removed any other way stays in the chains.
- An index that cannot be allocated is not an error: the walk still works.

Four invariants in here are easy to break and hard to see broken.

- **A wildcard removal with a `NULL` key must empty the table, not just
  release what is in it.** `pmix_hash_remove_data()` releases every
  `proc_data` it walks, and the table it walked them through still holds
  a pointer to each one; the per-rank path removes its entry first, and
  the wildcard path has to do the same. It cannot do it inside the loop
  without invalidating the iteration, so it sweeps afterwards with
  `pmix_hash_table_remove_all()`. Take that sweep away and the very next
  `pmix_hash_fetch()` on the table dereferences a freed `proc_data` —
  `test_remove_wildcard_empties_the_table` in
  [`test/unit/util/util_hash.c`](../../test/unit/util/util_hash.c) dies
  on a signal, not on an assertion. The reason nobody has hit it is that
  the only caller of that combination is `gds/hash`'s job destructor,
  which destructs the table on the next line.
- **Copy the new value before releasing the old one.** An update that
  released first and then failed to copy left the entry in the table
  under its key with a `NULL` value, and nothing downstream expects
  that: `make_copy()` hands the stored value straight to
  `PMIx_Value_xfer()`, which reads `src->type` without looking. The
  failed store returns an error the caller sees, and the process then
  dies on the *next* fetch of that key, somewhere else entirely.
- **`pmix_pointer_array_add()` answers a negative status, and
  `qualindex` is unsigned.** Assigning the failure straight through
  gives the entry an index the qualifier array can never be asked for —
  `pmix_pointer_array_get_item()` bounds-checks and answers `NULL` — so
  the value is stored, is never findable again, and the store reports
  success. Check the `int` before narrowing it.
- **Every allocation in here goes through the TMA, and the TMA can
  fail.** Under `gds/shmem3` that allocator is a fixed-size shared
  segment, so an exhausted one is an ordinary outcome rather than the
  end of the process. The registration branch of `lookup_key()` is worth
  a second look on this point: an entry whose key string did not copy is
  worse than no entry at all, because `add_to_lookup()` declines to index
  a `NULL` string, so the key ends up registered under an id that nothing
  can find by name — every later reference to it mints another one — and
  `make_copy()` loads that string as the key it reports to the
  application.

### `pmix_string_copy` and `pmix_getline`

`pmix_string_copy()` is the always-terminating bounded copy, and it does
what its header says: at most `dest_len` bytes are written, the last of
them a `\0`, with no right-padding. Its `assert()` on a `dest_len` over
128K is a bozo check for a programmer error, not a contract a caller may
lean on — `-DNDEBUG` removes it, and `pmix_getcwd` sits close enough to
that bound to be worth knowing about (see its section above).

`pmix_getline()` reads a line of any length, a character at a time up to
its newline, and returns it whole with the newline stripped. It used to be
one `fgets()` into a 1024-byte stack buffer, so a longer line came back in
pieces - the next call returning the tail, which a caller reading
successive lines took for the next line. Every PMIx caller reads a short
file PMIx wrote, but the header is installed and the host reads its own
configuration files with it, and that is where the limit bit.

Its second argument, `failed`, is what makes it usable for those files.
`NULL` comes back at the end of the stream, and also on a read error, a
NUL byte and a failed allocation; `failed` (which may be `NULL`) tells
them apart. A caller reading a whole file must check it once its loop
ends, or a read that stops halfway is taken for a file that ends there.
The PMIx callers pass `NULL`: for the rendezvous files they read, any
`NULL` already means the writer had not finished.

A NUL byte is a failure rather than the end of the line because the line
is handed back as a C string: the rest of it would silently vanish. That
is also why the read goes a character at a time - `fgets()` cannot say
how much it read, so it cannot see a NUL at all.

A returned line is **not** necessarily newline-terminated in the file:
the newline is stripped when present, and is absent for a final line
without one. These cases, the long line, and the read error are pinned by
[`test/unit/util/util_string_copy.c`](../../test/unit/util/util_string_copy.c).

### `pmix_basename` — two implementations, one of them invisible

`pmix_dirname()` has two bodies behind a configure-time `#if`. Where
`dirname(3)` exists — which is everywhere PMIx is actually built — it
strdups the input, hands it to libgen, and strdups the answer back. The
`#else` is a hand-rolled walk that no ordinary build ever compiles.

Two consequences worth keeping in mind:

- **The branch you can read is not the branch you are running,** and a
  divergence between them is invisible to a build that only checks that
  the code compiles. They *did* diverge: the fallback answered `"."` for
  a path that is nothing but separators (`"/"`, `"//"`) where libgen
  answers the root. `util_basename.c` now pins the whole answer table for
  whichever branch is compiled, so a future edit to either one has to
  keep them agreeing. If you change one body, run the corpus against the
  other by hand before you believe it.
- **Two of the answers are not the same on every platform, and pinning
  them made the test fail on Linux while passing on macOS.** POSIX says
  a pathname beginning with *exactly* two slashes may be interpreted in
  an implementation-defined manner, so `dirname("//")` and
  `dirname("//foo")` are `"//"` under glibc and `"/"` under the macOS
  and BSD libgen — both conforming, and the only two inputs in the whole
  corpus that differ. Those two rows carry an alternate accepted answer;
  everything else is a single required one, which is the point of having
  a table at all. Do not widen any other row to make a platform happy
  without first checking that POSIX actually leaves it open.
- **`dirname(3)` is not reentrant on every platform.** glibc rewrites the
  buffer you hand it, but macOS and the older BSDs return a pointer into
  internal static storage, so two threads inside `pmix_dirname()` at once
  can each strdup the other's answer. Nothing in the tree does that
  today, and the reason is worth preserving rather than rediscovering:
  the `ptl` caller (`write_rndz_file`) is reachable only from
  `pmix_ptl_base_setup_listener`, which runs once while the process is
  still initializing, and the remaining callers (`pmix_iof`, `pmix_path`)
  run on the progress thread. **Do not add a `pmix_dirname()` call on a
  thread that can run concurrently with the progress thread** without
  first replacing the libgen branch — the `#else` body is already a
  correct, reentrant implementation of the same function.

### `pmix_argv` — copies must not write through the original

Everything in this file that is named "copy" or "insert" takes its input
by value, and two of them used to cheat:

- `pmix_argv_copy_strip()` marked the end of a quoted element by punching
  a temporary NUL into the *caller's* string and putting the quote back
  afterwards. That faults outright on an argv whose elements are string
  literals — an entirely ordinary thing to hand a function that promises
  a copy — and it is not safe against a second thread reading the same
  array. It now measures the surviving span and copies that out.
  `test_copy_strip_readonly_source` in `util_argv.c` is the regression:
  it dies on a signal, not with a failed assertion, if this comes back.
- `pmix_argv_insert()` and `pmix_argv_insert_element()` grew the target
  and shifted its suffix *before* strdup'ing the source in. A failed
  strdup then left a NULL in the middle of the array — which terminates
  it, so every element past the hole is at once lost to the caller and
  leaked — and the functions reported `PMIX_SUCCESS` anyway. Both now
  copy first and only touch the target once the copies are in hand, so
  the failure is reported with the target untouched. Keep that order.

Note also that `pmix_argv_append_unique_idx()` is documented as the
public `PMIx_Argv_append_unique_nosize()` plus an index out-parameter,
and callers are entitled to that: it screens `NULL` inputs the same way
rather than handing a `NULL` arg to `strcmp`.

### `pmix_environ` — harvesting, and the array you must not realloc

- **An include/exclude entry is a NAME, unless it ends in `*`.** The
  matcher used to treat every entry as a prefix, so `"PATH"` also took
  `PATHFINDER`; it now matches exactly unless a trailing `*` says
  otherwise, which is what the documented `"OMPI_*,OPAL_*"` convention
  has always meant. The cost of that correctness is that a list written
  as a bare prefix silently stops matching *anything*, and there was one:
  `src/mca/pmdl/base` harvests the local MCA params with `"PMIX_MCA_"`,
  which as an exact name is the name of no variable at all, so no MCA
  param reached a spawned child. If you add an include list, decide which
  of the two you mean and spell it. Both directions are pinned by
  `test_harvest_exact_vs_wildcard` in
  [`test/unit/util/util_environ.c`](../../test/unit/util/util_environ.c).
- **`ilist` belongs to the caller, so nothing on it can be assumed.**
  `pmix_util_harvest_envars` walks a list it did not build: entries may
  be of any type, and a `PMIX_ENVAR` entry need not carry a value, since
  `PMIx_Envar_load()` leaves the value untouched when handed `NULL`.
  Screen the type *and* the pointers before comparing.
- **`pmix_environ_merge_inplace()` must never be given `environ`.** It
  extends the array with `PMIx_Argv_append_nosize()`, which reallocs, and
  `environ` may not be realloc'd — the process aborts. This was enforced
  by a bare `assert()`, which `-DNDEBUG` removes from precisely the build
  that needs it; it is now a real check returning `PMIX_ERR_BAD_PARAM`.
  `test_merge_inplace_refuses_environ` aborts the test binary if the
  check is removed, so the hazard is not theoretical.
- **`pmix_home_directory()` consults `$HOME` only for the calling user**,
  and takes an empty one as unset. With no `$HOME` it uses the passwd
  entry, and with neither it answers `NULL`, which a caller must handle.
  Any other uid goes straight to `getpwuid()`. Ask about yourself with
  `geteuid()`, `(uid_t)-1`, or `UINT_MAX` — all three are accepted, and
  the last is what the code historically tested, which coincides with
  `(uid_t)-1` only while `uid_t` is exactly as wide as an `int`. See the
  `pmix_context_fns` note below for what happened to the one caller that
  spelled it `-1`. `getpwuid()` is not reentrant.

### `pmix_context_fns` — moving the process to where an app runs

Two helpers that `pmix_pfexec` calls to place a child: one `chdir()`s to
the app's working directory, the other resolves its executable to a full
path. Three things about them are easy to get wrong.

- **Both out-parameters are owned in and owned out.** Each takes a
  `char **`, frees what it finds there, and writes back a fresh
  allocation. A caller must own the string it passes and must free what
  comes back — and neither may be handed a string literal.
- **`chdir()` moves the process, not a thread, and this runs in the
  parent.** `pmix_pfexec`'s `setup_path()` calls these *before* the fork,
  so honoring an app's `cwd` changes the **server's** working directory
  for everything that follows. `pmix_util_check_context_app()` depends on
  exactly that: a relative executable is checked with `access()`, which
  resolves against the process's current directory and not against the
  `cwd` argument, which is only used as the base for the `PATH` search of
  a *naked* filename.
- **Ask `pmix_home_directory()` by `geteuid()`, never by a sentinel.**
  When the app's directory is unreachable and the user did not choose it,
  these fall back to `$HOME`. That call used to pass `-1`, and both
  spellings do take the `getenv("HOME")` shortcut — but they part company
  the moment `$HOME` is unset, which is when the fallback matters:
  `pmix_home_directory()` then looks up the passwd entry, and there is no
  passwd entry for `(uid_t)-1`. The fallback therefore never fired in the
  one case it exists for, and the caller was handed back the name of a
  directory the process is not in and cannot reach. `getpwuid()` is also
  not reentrant, so like `pmix_dirname()` these must not be called on a
  thread that runs concurrently with the progress thread.
  `test_check_cwd_home_fallback_no_HOME` in
  [`test/unit/util/util_context_fns.c`](../../test/unit/util/util_context_fns.c)
  pins it by unsetting `$HOME`.

### `pmix_getcwd` — $PWD is not authoritative

The name and the ticket reference in the header suggest a function that
prefers `$PWD` — historically it did, comparing the two by `stat()` so a
`$PWD` that named the same directory through a symlink could be handed
back. The `stat()` went away years ago and the comparison is now a
`strcmp`, which means `$PWD` is used only when it is character-for-
character what `getcwd()` already said: **the answer is always the
`getcwd()` value.** Do not "restore" the `$PWD` preference without
deciding deliberately that a caller should be told a directory the
process is not in.

The length test is `>=`, not `>`: `size` counts the terminating NUL, so a
buffer exactly as long as the path is a truncation. A truncation is not
an empty answer — the caller gets as much of the *basename* as fits and
`PMIX_ERR_OUT_OF_RESOURCE`, so a short buffer yields a plausible-looking
relative name rather than an obvious failure. Both boundaries, and the
`$PWD` behavior, are pinned by
[`test/unit/util/util_getcwd.c`](../../test/unit/util/util_getcwd.c).

One contract seam worth knowing: this function accepts any `size` up to
`INT_MAX`, but hands it to `pmix_string_copy()`, which `assert()`s at
`PMIX_MAX_SIZE_ALLOWED_BY_PMIX_STRING_COPY` (128K). A caller with a
buffer between those two bounds would abort rather than be served. No
caller is close — the only one in the tree uses `PMIX_PATH_MAX` — but
do not widen the documented range on the strength of the bozo check
alone.

### `pmix_getid` — the local socket's peer identity

`pmix_util_getid()` is what the `usock` transport's `peer_identity`
answers with (`src/mca/ptl/usock/ptl_usock.c`): the uid and gid of the
process at the far end of a local connection, which the connection
handler and `psec/native` take in place of what the peer claims. PRRTE
does not call it. `pmix_getid.h` is in the installed `headers` list and
the symbol is `PMIX_EXPORT`ed, so it is API as well.

**Every route through it is conditionally compiled, and this platform
selects exactly one.** There are four: `getsockopt(SO_PEERCRED)` filling
`struct sockpeercred` (OpenBSD) or `struct ucred` with either `uid`/`gid`
or `cr_uid`/`cr_gid` members, and `getpeereid()`. Which one you can read
is not which one your users compile. Pick the shape in a single `#if`
chain at the top of the file and let the body test one macro — when the
declarations sat behind a bare `defined(SO_PEERCRED)` and the code
reading them behind the full condition, a platform that defines
`SO_PEERCRED` but whose `AC_CHECK_MEMBERS` probe did not fire got no
fallback at all: it failed to build, on an incomplete `struct ucred` and
on two variables nothing used. Compile-check every arm before believing
it — forcing the guards by hand for one `make pmix_getid.lo` is enough,
and a stand-in `struct ucred` in the same prologue covers the shapes this
platform has no header for.

Two things a caller must know, neither of which this function can fix:

- **Only a connected AF_UNIX socket gives a meaningful answer.** A pipe
  or a closed descriptor is `ENOTSOCK` and comes back as
  `PMIX_ERR_INVALID_CRED`, which is what you want. A *TCP* socket is
  worse than that: Linux answers `SO_PEERCRED` on one with success and an
  overflow uid, so the function reports `PMIX_SUCCESS` over credentials
  that identify nobody. Call it only on a descriptor connected over a
  Unix socket.
- **The out-parameters are written only on `PMIX_SUCCESS`.** Every error
  return leaves them exactly as the caller had them.

[`test/unit/util/util_getid.c`](../../test/unit/util/util_getid.c) covers
it over a `socketpair()`, and skips its cases on a platform that answers
`PMIX_ERR_NOT_SUPPORTED`.

**The overflow id.** The kernel reports any id not mapped into the
reader's user namespace as the overflow id
(`pmix_util_overflow_uid()`/`pmix_util_overflow_gid()`, read once from
`/proc/sys/kernel/overflowuid`/`overflowgid`, else 65534). Where the
namespace's map is not the identity (`pmix_util_id_map_is_identity()`:
one line, `0 0 4294967295`, or no map file at all), that number may stand
for anyone from outside, even when a subordinate-id range gives it a map
entry and `pmix_util_id_to_parent()` translates it.
`pmix_ptl_base_judge_server` therefore matches no identity to it there.
`pmix_util_id_from_outside()` answers the narrower question a server
asks of a peer: the overflow id with no line in the map file, which can
only be an id from outside. Where the map covers the overflow id it
answers false, since a process of the namespace may run as it.

### `pmix_util_getid_tcp` — who owns the far end of a local TCP connection

This one has a caller, and it is the one that matters: `psec/native`
authenticates every connection with it (see
[`src/mca/psec/native/AGENTS.md`](../mca/psec/native/AGENTS.md)). A TCP
socket carries no credentials, so the peer's socket is looked up in the
kernel's own table by the connection's four values — its address and
port are our peer address, its remote address and port are ours — and
the table says which uid created it. There is one route per platform,
each compiled only there: Linux asks `sock_diag` netlink for that one
socket and falls back to scanning `/proc/net/tcp{,6}`; FreeBSD (12 and
later) reads the `net.inet.tcp.pcblist` sysctl (`read_pcblist()`).
macOS has a table too, `net.inet.tcp.pcblist64`, but does not use it:
on macOS 27 (and perhaps earlier) it shows a process that is not root only that process's
own connections, so a peer's socket - always held by another process -
is never in it. `lookup_libproc()` instead lists every pid
(`proc_listpids(PROC_ALL_PIDS)`), matches each socket
`proc_pidfdinfo(PROC_PIDFDSOCKETINFO)` describes against the
connection's four values (`pid_holds_tuple()`), and reports the holder's
uid (`PROC_PIDT_SHORTBSDINFO`, `pbsi_uid`) - not the socket's, which
`proc_pidfdinfo()` gives as 0 (`soi_stat.vst_uid`). A process that is
not root can describe only its own user's processes, so another user's
peer is `PMIX_ERR_NOT_FOUND`; holders of more than one uid name none.
A non-root reader on FreeBSD sees
other users' connections only while `security.bsd.see_other_uids` is 1,
the default; with it off another user's peer is `PMIX_ERR_NOT_FOUND`.
Anything else answers `PMIX_ERR_NOT_SUPPORTED`. A unit test can set
`pmix_util_getid_test_no_tcp_table` to have every lookup answer that, as
on a platform with no table - for a server and a tool alike.

Five rules, each of which a plausible "simplification" breaks:

- **Running out is not "no table".** Where the process could not ask -
  `socket`, `open`, `sendto` or `recv` failing with `EMFILE`, `ENFILE`,
  `ENOMEM` or `ENOBUFS` on the Linux routes (`lookup_failed()`), or a
  pcblist that outgrew the buffer on every one of `read_pcblist()`'s five
  tries on FreeBSD - the
  answer is `PMIX_ERR_OUT_OF_RESOURCE`, never `PMIX_ERR_NOT_SUPPORTED`,
  and the `/proc` fallback does not paper over it. Callers report the
  two differently: `psec/native` refuses on both, but shows `no-tcp-table`
  for `NOT_SUPPORTED`, and a tool's `pmix_ptl_base_check_server` accepts
  a server its rendezvous file vouches for only on `NOT_SUPPORTED`
  (`server-unidentified` otherwise). Read as "no table", a process that
  ran out of descriptors would have taken that file's word.
  `test_tcp_out_of_descriptors` pins it.

- **Only an `ESTABLISHED` entry is an answer.** A `TIME_WAIT`/`FIN_WAIT`
  entry carries no owner, and Linux reports uid 0 for it. A connection
  whose peer has closed answers `PMIX_ERR_NOT_FOUND`;
  `test_tcp_peer_gone` pins it. So does one whose passive end has not
  yet taken the final ACK of the handshake, which a caller looking the
  moment its connect completes can see; `pmix_ptl_base_check_server`
  retries briefly for that (`ptl_check_server`).
- **All four values must match what comes back.** Linux's exact lookup
  falls back to a *listening* socket when no connection matches.
- **A v4-mapped pair is IPv4.** A dual-stack listener holds an IPv4 peer
  as `::ffff:a.b.c.d`, while the peer's own socket may be `AF_INET`; the
  lookup unwraps the pair and, on the `/proc` route, searches both
  tables.
- **`sock_diag`'s `ENOENT` is confirmed in `/proc/net`.** The kernel
  answers "no such connection" and "no TCP diag handler registered" with
  the same `-ENOENT` (a kernel with `CONFIG_INET_TCP_DIAG=m` and module
  loading disabled), so a miss is looked up in `/proc/net/tcp{,6}` before
  it is believed. Taking it at its word refused every TCP peer and server
  on such a kernel as unowned.

`pmix_util_getid_test_owner`, when not `(uid_t) -1`, replaces the uid a
successful lookup reports, so one test process can stand in for peers of
several users (`ptl_accept.c`'s waiting-tool cap cases). It does not
change what `pmix_util_getpid_tcp()` searches.

Nearly every case in the test connects the process to itself, where the
right answer and a lookup of the wrong end of the connection are the
same number. `test_tcp_child_holds` hands the far end to a child, the
case macOS's table does not show a process that is not root. `test_tcp_other_user` is the one that tells them apart — a child
drops to another uid before creating its socket — and it needs root, so
it runs in the Linux container rather than on a developer's Mac. To
exercise the `/proc` route on Linux, configure with
`ac_cv_header_linux_inet_diag_h=no`.

### `pmix_util_proc_start` — when a process started

`pmix_util_proc_start(pid, &start)` answers an opaque `uint64_t` that
tells a process from another that had the same pid: field 22 of
`/proc/<pid>/stat` on Linux (clock ticks since boot, counted from the
last `)` because the command name may hold spaces and parentheses), and
the start `timeval` in the `KERN_PROC_PID` sysctl's `kinfo_proc` on macOS
(`kp_proc.p_starttime`) and FreeBSD (`ki_start`), in microseconds.
That sysctl answers for any user's process, unlike `proc_pidinfo()`. A
missing process is `PMIX_ERR_NOT_FOUND` - the sysctl succeeds with length
0 for one. Elsewhere it is `PMIX_ERR_NOT_SUPPORTED`. Exec keeps the value.
It is compiled in every build, though only a legacy client's connection
token is bound to it with the pid (`ptl_base_token.c`). `pmix_util_proc_start_test_shift` is added to
every answer, so a test can make a process look like another with its
pid. The FreeBSD branch is not compiled by any build we run here.

### `pmix_util_getpid_tcp` and `pmix_util_proc_getenv` — legacy peers only

Both are compiled only under `PMIX_ENABLE_LEGACY_CLIENTS`. They exist so
a server can identify a TCP peer of a release before v7.0, which carries
no connection token and whose pid is only what it claims (see "Legacy
peers are identified by their process" in
[`src/mca/ptl/base/AGENTS.md`](../mca/ptl/base/AGENTS.md)).

`pmix_util_getpid_tcp(sd, claimed, &pid)` finds the process holding the
far end of a TCP connection. It asks the TCP table for the owner (and,
on Linux, the socket's inode, through the same `tcp_owner()` as
`pmix_util_getid_tcp`), then searches that owner's processes, `claimed`
first:

- **Linux** looks for `socket:[<inode>]` among `/proc/<pid>/fd`,
  passing over any process whose `/proc/<pid>` another uid owns
  (`may_hold()`) - except that a server running as root also looks at
  those root owns, which is how the kernel shows a non-dumpable process.
- **macOS** needs no second search: the owner lookup (`lookup_libproc()`)
  already matched every socket `proc_pidfdinfo(PROC_PIDFDSOCKETINFO)`
  describes against the connection's ports and addresses,
  `TSI_S_ESTABLISHED` only (`pid_holds_tuple()`), and names the holder
  through `tcp_owner()`'s `holder` out-parameter. A holder running
  set-user-id (`pbsi_uid != pbsi_ruid`) names neither an owner nor a
  pid: its euid is not the user that handed it the socket.
- **Elsewhere** it answers `PMIX_ERR_NOT_SUPPORTED`.
  `PMIX_UTIL_HAVE_GETPID_TCP` says which at compile time; the tests that
  need a legacy peer taken skip where it is 0.

`pmix_util_getpid_test_denied`, set by a test alone, makes
`pmix_util_getpid_tcp` answer `PMIX_ERR_NO_PERMISSIONS` - a peer of a user
a server not run as root may not look at (`ptl_legacy_ack.c`).

**The search is limited.** `pmix_util_tcp_search_max_fds` (0, no limit,
by default; only a server taking legacy peers sets it, from
`ptl_base_legacy_search_max_fds`, while its search thread runs) bounds
the descriptors one call looks at: `pid_holds_inode()` and `pid_holds_tuple()` spend one per descriptor
(`spend_fd()`) from a count each public call starts afresh
(`search_budget()`), and answer `PMIX_ERR_RESOURCE_BUSY` when it runs
out - not `PMIX_ERR_OUT_OF_RESOURCE`, which the connection handler does
not report, since it says nothing about the next peer. On macOS
`pmix_util_getid_tcp()` is that search too, so the limit applies to it.
These functions are called from the server's legacy search thread and - `pmix_util_getid_tcp`,
on macOS a full scan - from a client or tool checking its server's owner
over TCP (`check_peer`, `wait_listed` in `ptl_base_fns.c`), which the
limit never applies to. They keep no state but the test hooks, which
only a test sets.

`pmix_util_pid_holds_tcp(sd, pid)` asks again, after the fact, whether
`pid` holds the connection - one process, cheaply. The connection
handler calls it after reading the environment, in case the holder ended
and another process took its pid in between.

**A socket held by several processes names none of them** - a fork after
the connect leaves both holding it. Unless one of them is `claimed`, the
answer is `PMIX_ERR_NOT_FOUND`: picking one would be a guess. A claimed
holder is taken without looking for others: whichever holder is named,
its own start environment must hold the rank's token.

`pmix_util_proc_getenv(pid, name, &value)` reads one variable from the
environment `pid` was **started** with - `/proc/<pid>/environ` on Linux,
`KERN_PROCARGS2` on macOS - not its current environment, which no other
process can read. The buffer is wiped before it is freed, since it holds
everything else in that environment. A name is matched whole: `A` does
not find `AB=`. Two platform limits, neither fixable here:

- Both see only processes the caller may inspect: its own uid's, or any
  as root.
- **macOS withholds the environment of a platform binary** (`/bin/sleep`,
  say) and answers `PMIX_ERR_NOT_FOUND` for every name. A user's own
  binary is answered. `util_getid.c` therefore re-execs itself to get a
  child with a known environment, rather than using a system program.

`pmix_util_proc_getenv_test_current` makes a call for the caller's own
pid answer from its current environment, so a unit test that sends its
own connect-ack can put the token there after it starts.

### `pmix_error` — two lookups over a table you do not write

`PMIx_Error_string()` and `PMIx_Error_code()` are a linear scan each over
`pmix_event_strings[]`, which is **generated** into the *build* tree
(`$(builddir)/src/include/pmix_event_strings.{c,h}`) by
[`contrib/construct_event_strings.py`](../../contrib/construct_event_strings.py).
You will not find that table in the source tree, and you must not edit it.
Four things about how it is built decide how these two functions behave.

- **The table is fed by three headers, in order**: `include/pmix_common.h.in`,
  then `include/pmix_deprecated.h`, then **`src/util/pmix_error.h`** — which
  is why this directory's own header carries a `/**** PMIX ERROR CONSTANTS ****/`
  banner. That banner is not decoration: the harvester skips everything before
  it and stops at the first line mentioning `PMIX_INTERNAL_ERR_DONE`,
  `PMIX_ERR_SYS_BASE`, or `PMIX_EXTERNAL_ERR_BASE`. **An internal status added
  outside that window gets no name**, and `PMIX_ERROR_LOG` then prints
  `"ERROR STRING NOT FOUND"` for it. `PMIX_INTERNAL_ERR_BASE` sits above the
  banner and `PMIX_INTERNAL_ERR_DONE` below it precisely so the two range
  markers stay out of the table.
- **Scan order is what makes a renamed status print under its current name.**
  A deprecation rename is the one case where two constants legitimately share
  a value (see the top-level `AGENTS.md`), and there are several: `-11`, `-3`,
  `-58`, `-145`, `-231`, `-232`. `PMIx_Error_string()` returns the *first*
  match, and the current spelling is first only because `pmix_common.h.in` is
  harvested before `pmix_deprecated.h`. Reorder the harvest and every error
  message naming one of those codes silently changes.
  `test_error_string_prefers_current_name` pins it.
- **`PMIX_EVENT_INDEX_BOUNDARY` is the count of real entries, and the array is
  one longer than that.** The generator appends a terminator
  (`.index = UINT32_MAX, .name = "", .code = -1`) that both loops must stop
  short of — a scan that ran one entry too far would answer `PMIX_ERROR` for
  the empty name and `""` for a code of `-1`.
  `test_error_code_empty_name` is the guard.
- **`INT32_MIN` is the only "not recognized" answer `PMIx_Error_code()` can
  give**, because every real status is itself negative; callers must test for
  that sentinel rather than for negativity. A `NULL` name is answered the same
  way rather than handed to `strcasecmp` — this is an installed public entry
  point, so it screens its argument.

Both functions are pure reads of a `const` table with static storage duration:
reentrant, safe on any thread, and safe to call from inside the library. The
returned string belongs to the library and must never be freed.

### `pmix_name_fns` — asking whether a proc is among many

A list of procs can be as long as a job is large, and two such lists
compared proc by proc cost the product of their lengths. `pmix_proc_set_t`
holds one of them so that each proc of the other is one lookup.
`pmix_proc_set_has()` finds the same proc. `pmix_proc_set_match()` answers
as `PMIX_CHECK_PROCID` would for each, wildcard ranks and empty namespaces
included, and gives the first that matches; a set made for it has four
entries for each proc. The set keeps the address of each namespace, not a
copy, so what it was given has to stay in place until
`pmix_proc_set_fini()`.

### `pmix_name_fns` — printing a name costs two buffers, not one

Every `PMIX_NAME_PRINT`/`PMIX_RANK_PRINT` answer comes out of a ring of
16 buffers held in thread-specific storage, so the result is never freed
and stays valid only until the ring wraps. What is easy to miss is that
`print_args()` renders the rank by calling `pmix_util_print_rank()`,
which takes a buffer of its own — so a *name* print spends two, and the
real budget for one statement is about eight, not sixteen. Nothing in
the tree uses more than two per statement, and overrunning it does not
crash; it silently makes an earlier answer read as a later one.

The TSD key is created once behind an atomic latch, and
`pmix_name_fns_finalize()` clears that latch because
`pmix_tsd_keys_destruct()` deletes the key outright. The two must stay
adjacent, in that order, at the point in `pmix_rte_finalize` where this
is the only thread left — see
[`src/runtime/AGENTS.md`](../runtime/AGENTS.md) for why they used to run
further up and what broke.

**The rank is unsigned, and 45 of its reserved values have no name.**
`PMIX_RANK_VALID` is `UINT32_MAX-50`, so everything from there up is
reserved, and `pmix_util_print_rank()` names only five of them
(`UNDEF`, `WILDCARD`, `LOCAL_NODE`, `LOCAL_PEERS`, `INVALID`). The rest
fall through to the numeric branch, which therefore has to render values
above `INT32_MAX` — it cast to `long` and used `%ld`, which is exact on
a 64-bit platform and implementation-defined where `long` is 32 bits, so
the same rank printed positive on one machine and negative on another.
`test_print_rank_above_int32` in
[`test/unit/util/util_name_fns.c`](../../test/unit/util/util_name_fns.c)
pins it, and note that it *cannot* fail on a 64-bit build — it is there
for the 32-bit ones.

### `pmix_net` / `pmix_if` — network helpers

`pmix_net` is *almost* pure address math (CIDR→netmask in *network*
order, localhost/link-local/public classification, `isaddr`) — see the
two pieces of state it does keep, below. `pmix_if` owns the
discovered-interface list (populated by the `src/mca/pif/*` components —
this file only *consumes* it) and the `a.b.c.d[/mask]` tuple parser
`pmix_iftupletoaddr`, which returns masks in **host** order. Mind that
byte-order difference if you ever mix the two.

Three different things in here are called a "mask" and only two of them
are the same kind of number. `pmix_iftupletoaddr()` hands back a real
32-bit **bit mask** in host order; `pmix_ifindextomask()` hands back the
interface's **CIDR prefix length**, which is also what
`pmix_net_samenetwork()` expects as its third argument. Do not feed one
to the other.

**The list is built once and read without a lock.** `pmix_pif_base_open()`
constructs `pmix_if_list`, the discovery components append to it, and
nothing mutates it again until `pmix_pif_base_close()` drains and
destructs it. Every lookup in `pmix_if.c` is an unlocked walk that is safe
only because of that; if a future component ever refreshes the list at
run time, all of them become races at once.

**An empty list answers with its sentinel, not with `NULL`.**
`pmix_list_get_first()` returns `&list->pmix_list_sentinel` when there is
nothing on the list, so a `NULL` test on its result never fires — the
caller then reads its own struct fields off a `pmix_list_item_t` embedded
in the `pmix_list_t`, which is a read past the end of that object.
`pmix_ifbegin()` did exactly this and handed the `ptl` listener a garbage
starting index on any node where discovery found nothing (a container in
its own network namespace, a platform no `pif` component can read).
Terminate on `pmix_list_get_end()`, the way every other lookup in the file
does. `test_ifbegin_empty` in
[`test/unit/util/util_if.c`](../../test/unit/util/util_if.c) pins it.

**An entry answers only for its own address family, and the list mixes
families in every build.** A kernel index carries one `pmix_if_list` entry
per address, so an interface with both an IPv4 and an IPv6 address is two
entries. Reading a `sockaddr_in` out of an AF_INET6 entry yields that
entry's flow label, and reading a `sockaddr_in6` out of an AF_INET entry
yields the zero padding behind the address — so an all-zero query compares
equal to an unrelated entry of the other family. That is how
`pmix_ifaddrtoname()` answered `"lo"` for `0.0.0.0` and for `::`, and
`pmix_ifislocal()` is a thin wrapper over it, so the same confusion calls a
remote node local. Screen `sa_family` before comparing, as
`pmix_ifaddrtokindex()` and `pmix_ifmatches()` already do. Note this is
**not** avoided by an IPv6-disabled build: `PMIX_ENABLE_IPV6` is 0 by
default, but the `pif` IPv6 components are gated on the OS rather than on
that flag, so they populate the list regardless — all `PMIX_ENABLE_IPV6`
turns off is the IPv6 arm of `pmix_ifgetaliases()`.

**`strtol()` answering 0 is not the same as reading a 0.** `/0` is legal
CIDR meaning "match everything", so once `pmix_iftupletoaddr()` started
accepting it, a suffix with no digits in it at all (`"10.0.0.0/"`,
`"10.0.0.0/abc"`) was quietly accepted as that instead of being reported.
In `pmix_ifmatches()` the resulting mask matches no interface, so an
`if_include` entry with a typo silently selected nothing *and* suppressed
the `invalid-net-mask` warning that used to fire. Check the `endptr`.

**`pmix_net_init()` runs before the MCA parameters have values.** It is
called from `pmix_init_util()`; `pmix_register_params()` — which is what
gives `pmix_net_private_ipv4` anything but its `NULL` initializer — runs
later, from `pmix_rte_init()` or from each tool's own startup. So the
private-network table cannot be built in `pmix_net_init()`: parsing there
saw `NULL`, `PMIx_Argv_split(NULL, ...)` answered `NULL`, and the table
stayed empty, which `pmix_net_addr_isipv4public()` reads as *no network is
private* — every RFC1918 address came back public and the MCA parameter
was inert in every build. Worse, the malformed-entry `show_help` in that
parse had never once fired. The parse now lives in
`pmix_net_setup_private_ipv4()`, called from `pmix_register_params()` at
the point the value exists. **If you add state here that comes from an MCA
parameter, it cannot be initialized in `pmix_net_init()` either.**
`test_isipv4public` in
[`test/unit/util/util_net.c`](../../test/unit/util/util_net.c) supplies
the list through the environment, so it also pins that the *user's* value
is the one consulted.

**`PMIX_ENABLE_IPV6` is not a statement about what addresses you will be
handed.** It is 0 by default, but the `pif` IPv6 discovery components are
gated on the OS, not on that flag, so `AF_INET6` addresses are entirely
ordinary in a default build. `pmix_net_addr_isipv6linklocal()` had its
`case AF_INET6:` behind that flag and so fell through to the `default:`
arm for every IPv6 address — answering `false` *and* printing "unhandled
sa_family" on stream 0 — while `pmix_net_islocalhost()` and
`pmix_net_samenetwork()` next to it handle `AF_INET6` unconditionally.
Family tests in this file are unconditional; keep them that way.

**An IPv4-mapped address is an IPv4 address.** `IN6_IS_ADDR_LOOPBACK`
matches only `::1`, so `::ffff:127.0.0.1` — the shape a dual-stack socket
reports for an ordinary IPv4 loopback peer — read as *not* localhost.
`pmix_net_islocalhost()` now unwraps the low 32 bits of a v4-mapped
address and applies the same 127.0.0.0/8 test the `AF_INET` arm does.

**`pmix_net_get_hostname()` is per-thread, and never `NULL`.** Its answer
lives in a `NI_MAXHOST + 1` buffer held in thread-specific storage, so the
two callers that reach it from different threads (the `ptl` listener
thread's accept handler, and the connect path) do not collide; the answer
is valid until that thread's next call and must not be freed. Anything it
cannot render — an unsupported family, a failed conversion, no memory for
the buffer — comes back as the file-static `"UNKNOWN"`, because a caller
about to print the answer should not have to check it. The `#else` arm
below has to honor that too, and used to return `NULL`. The TSD key is
created fresh by every `pmix_net_init()` and deleted outright by
`pmix_tsd_keys_destruct()` at finalize, so unlike `pmix_name_fns` this
file needs no latch to clear.

Four properties that are contracts rather than defects, so that the next
reader does not re-litigate them:

- **Neither resolver call in `pmix_net` resolves anything.**
  `pmix_net_isaddr()` passes `AI_NUMERICHOST` to `getaddrinfo()` and
  `pmix_net_get_hostname()` passes `NI_NUMERICHOST` to `getnameinfo()`,
  so despite the names neither performs a DNS lookup and neither can
  block on one. That is *not* true of `pmix_if` (see above) — do not
  carry an assumption from one file to the other.
- **`private_ipv4` is written only at init and finalize.**
  `pmix_net_addr_isipv4public()` walks it with no lock, which is safe
  because the only writers are `pmix_net_setup_private_ipv4()` (from
  `pmix_register_params()`) and `pmix_net_finalize()`. It has no in-tree
  caller, but `pmix_net.h` is installed, so an external one must not
  classify addresses concurrently with a library init or finalize.
- **`getaddrinfo()` blocks in `pmix_if`, and only `pmix_ifaddrtoname()`
  can be told not to call it.** `pif_do_not_resolve` short-circuits it
  (and therefore `pmix_ifislocal()`); `pmix_ifaddrtokindex()` resolves
  regardless. Both are installed API with no in-tree caller — the
  in-tree consumers (`ptl_base_listener`, `pnet/tcp`) use only the
  index/kernel-index lookups, at init — so nothing here runs a DNS
  timeout on the progress thread today. Do not add such a call to a
  progress-thread path.
- **Neither file screens its arguments.** A `NULL` name reaches
  `strncmp`, a `NULL` tuple reaches `strchr`, and a non-positive `length`
  reaches `memset`/`pmix_strncpy`. That is a departure from the screening
  the rest of this directory does on installed entry points; it is left
  alone because no caller in PMIx or PRRTE passes any of those, and the
  header does not promise otherwise.

**Both files carry a `#if HAVE_STRUCT_SOCKADDR_IN` `#else` arm, and
neither of them compiled.** This is the usual trap: **no configuration
anyone builds selects those arms, so they get no compiler coverage at
all.** `pmix_if.c`'s has to define *every* one of the 21 entry points
`pmix_if.h` declares — seven were simply missing, which is a link failure
rather than the graceful degradation the fallback exists for.
`pmix_net.c`'s defined all eight but named their parameters without
reading them, which is nine `-Werror=unused-parameter` errors in a tree
that builds `-Wextra -Werror`; `PMIX_HIDE_UNUSED_PARAMS` is how the rest
of the tree says "deliberately unread". Force the guard false for one
`make pmix_if.lo` / `make pmix_net.lo` before believing an edit there is
good — and note that `-UHAVE_STRUCT_SOCKADDR_IN` on the command line does
**not** do it, because `pmix_config.h` defines the macro again from
inside the file. Edit the `#ifdef` to `#if 0` for the one compile.

### `pmix_path` — searching for an executable without scribbling on the search

Resolves a filename against a search path (`pmix_path_find`,
`pmix_path_findv`, `pmix_find_absolute_path`) and answers two questions
about the filesystem (`pmix_path_nfs`, `pmix_path_df`). The searching
half is reached from `pmix_pfexec` and `pmix_context_fns` when a spawn
request has to be turned into an executable, and from `src/mca/base`
when a parameter file has to be found.

**Nothing here may write into what it was given, and two things did.**
This is the same rule `pmix_argv` records, and it was broken in the two
places it matters most:

- `pmix_path_find()` marked the end of a `"$VAR/rest"` prefix by
  punching a temporary NUL into `pathv[i]` and putting it back. Its
  callers pass arrays of string literals as a matter of course, which
  faults outright, and it races anything else reading the same array.
  It now copies the name out. `test_path_find_does_not_write_through_pathv`
  in [`test/unit/util/util_path.c`](../../test/unit/util/util_path.c)
  dies on a signal, not on an assertion, if this returns.
- `path_env_load()` walked the `$PATH` string the same way — and the
  string it is handed is normally the one `getenv()` returned, which
  POSIX says a program must not modify. Any other thread reading `PATH`
  in that window, or a child forked in it, saw a truncated one. It now
  splits a copy. Note this half is **not** observable from a
  single-threaded test, since the value is put back before the function
  returns; the assertion in `util_path.c` only catches a variant that
  forgets to restore.

**The two filesystem questions are each answered by an arm this platform
does not compile**, which is the recurring trap in this directory:

- `pmix_path_nfs()` reads the mount table, so it exists only where
  `<mntent.h>` does. **On macOS and the BSDs it answers `false`
  unconditionally**, whatever the file is really on — which the header
  had never said. It has no in-tree caller; do not add one that needs
  the answer to be right off Linux.
- `pmix_path_df()`'s `HAVE_STATVFS` arm did not compile *at all*. The
  sign test on `f_bavail` was written as a cast inside the comparison,
  and `statvfs`'s `f_bavail` is unsigned, so it is
  `-Werror=type-limits` on every platform that selects that arm — i.e.
  the ones without a `struct statfs`, NetBSD among them.
  The test now goes through a signed variable, which is correct for the
  BSD `statfs` case it exists for and silent for the unsigned ones.
  That arm also multiplied `f_bavail` by the wrong number: `statfs`
  counts it in `f_bsize` blocks, but POSIX `statvfs` counts it in
  `f_frsize` ones, and `f_bsize` there is the *preferred I/O size* —
  many times larger on some filesystems, so the caller was told it had
  far more room than it does. Force both arms by hand before believing
  an edit to this function; a stub `<mntent.h>` in the same style as
  `pcompress`'s test-build shims is enough for the first.

### `pmix_os_path` — a NULL that callers kept forgetting to read

One variadic function that concatenates its `char *` arguments with the
path separator between them. It is pure: no globals, no syscalls, no
look at the filesystem. Whether the name it builds refers to anything is
the caller's question, asked afterwards.

**It fails, and the failure is a `NULL` return.** Two ways: the assembled
name would exceed `PMIX_PATH_MAX` (`PATH_MAX + 1`, so 1025 bytes on Linux
and macOS), or the allocation failed. Neither is exotic - the usual
caller is walking a directory tree, and every level of nesting lengthens
the name - and five call sites across `src/include`, `src/mca/ptl`,
`src/mca/pmdl` and `src/tools` used the answer without asking. One of
them handed it to `strcmp()`. **If you call this, screen the result**;
`__pmix_attribute_warn_unused_result__` makes the compiler insist you use
it, which is not the same thing.

**The length is tested against an estimate, not against the answer.** The
estimate allows one separator per element, which is an upper bound
because an element that already begins with a separator does not get
one. It used to count that separator twice - once while measuring and
again in the `num_elements` term - which pushed a name that fits over the
limit and had it refused. `test_length_boundary` in
[`test/unit/util/util_os_path.c`](../../test/unit/util/util_os_path.c)
pins both sides of that boundary; note that the accepted case asserts the
*length* of what came back, since asserting merely that it is non-NULL
would pass against a library with any bound at all above 1024.

Two smaller things the header now states and the code has always done:
the empty argument list answers `"."` **plus a separator** for a relative
path, not `"."`; and the argument list must end in `NULL`, which
`__pmix_attribute_sentinel__` makes a compiler diagnostic rather than the
segfault the header threatens.

### `pmix_os_dirpath` — the session directories, held by descriptor

Creates and recursively destroys directory trees. Its callers are the
`ptl` rendezvous/session directories and the `pmix_iof` per-rank output
directories, which means the paths that reach it have **fixed names
under a shared root** (`/tmp` by default). The code does not assume what
is at a name, or that a name still refers to the same object on the next
call. The whole file is written that way, and it is why the code looks
more roundabout than "stat then chmod" or "readdir then unlink".

- **Act through a descriptor, never through a re-resolved path.**
  `dirpath_check_existing()` opens the final component
  (`O_DIRECTORY | O_NOFOLLOW`) and does its `fstat` on that descriptor,
  and `pmix_os_dirpath_create_under()` does its `fchmod` through the
  descriptor its walk ends on, so the object inspected is the object
  modified.
  `dirpath_destroy_at()` walks with `fstatat`/`openat`/`unlinkat`
  relative to a descriptor it already holds, so the entry it classifies
  is the entry it removes. `O_NOFOLLOW` and
  `AT_SYMLINK_NOFOLLOW` keep a symlink an entry to be unlinked rather
  than a path to be followed. If you add an operation here, add it in
  that style. `pmix_os_dirpath_destroy()` holds the directory's
  *parent* open for the same reason: the base is opened and finally
  removed relative to it, and only if the parent still holds the
  directory that was emptied (a `st_dev`/`st_ino` check). A
  subdirectory gets the same identity check between `fstatat()` and
  the `openat()` it recurses through, since `O_NOFOLLOW` declines a
  symlink at that name but not a different directory. The walk stays on
  the directory's file system: a subdirectory on another device, or one
  that will not go when empty because something is mounted on it
  (`EBUSY`), is not descended into, and is left with everything above it.
  `pmix_os_dirpath_destroy_at()` is the same with nothing resolved by
  path: the caller holds the parent, names the directory within it, and
  may pass the `struct stat` it recorded when it made the directory, so
  a different directory now at the name is left alone, and the one made
  is looked for under whatever name it has in that parent now. Hold a
  descriptor on the directory until the call returns, or the identity
  can pass to a new directory once a cleaner has removed it. Its callback is
  asked about each entry relative to a descriptor too. Use it to remove
  a directory you made: the path form re-resolves the parent at removal
  time, and so misses a directory whose parent was renamed meanwhile.
- **A trailing separator defeats `O_NOFOLLOW`.** `open("link/",
  O_DIRECTORY | O_NOFOLLOW)` opens the link's *target* on both Linux and
  macOS, because the separator makes the kernel resolve the final
  component as a directory. So the whole-path entry points - create,
  destroy, `is_empty` - strip trailing separators before they open
  anything (`dirpath_strip_trailing_seps()`). The `_under` pair needs no
  such step: `PMIx_Argv_split()` already drops the empty field a
  trailing separator leaves. A new whole-path entry point needs it.
- **Destroy reports what it did not do.** An entry `fstatat()` cannot
  classify (a directory readable but not searchable), an emptied
  subdirectory or base that cannot be removed, and a base that fails the
  identity check after the walk all come back as `PMIX_ERROR`. The
  exceptions are in `dirpath_rmdir_error_is_benign()`: `ENOENT` (someone
  else removed it), and `ENOTEMPTY`/`EEXIST` *only when there is a
  callback*, since only a callback can have chosen to keep something.
  Without one, a directory
  still holding something was not destroyed. No caller in this tree or
  in PRRTE's `session_dir.c` checks the return today; the header is
  installed, so the answer is still owed.
- **Permission is not tested, deliberately.** Asking whether a directory
  is writable and then acting on the answer is itself a check/use race
  that no spelling of `access()`/`faccessat()` can close. Whether the
  caller can put a file there is settled by the caller creating one.
  `pmix_os_dirpath_access()` is the fossil of that decision: it is a
  no-op that always answers `PMIX_SUCCESS`, kept because it is installed
  API that PRRTE may still link against. Do not give it a body.
- **The plain single-path entry points protect only the *final*
  component against a symlink.** `mkdir(2)` does not follow a
  symlink at the last component but does follow one at every component
  before it, and the tree-building loop accepts `EEXIST` on an
  intermediate component without asking what it is - by design, since an
  intermediate need only be traversable. So these entry points resolve
  every component above the leaf in the ordinary way. That is why
  `pmix_os_dirpath_create_under()` and
  `_open_file_under()` exist, and why they take the caller's prefix and
  the composed tail as *separate arguments* rather than one path: only
  the tail can be walked with `O_NOFOLLOW` at every step. Which of the
  three entry points a caller wants is decided in
  [Composing a path PMIx will then open](#composing-a-path-pmix-will-then-open)
  below - and **do not "fix" the plain ones halfway**: a partial walk
  that still ends in a path-based `mkdir` buys nothing, and one that
  refuses a symlink at every component refuses macOS outright.

Four contracts the callers depend on:

- **`PMIX_ERR_EXISTS` is a success.** `pmix_os_dirpath_create()` answers
  it when the final directory was already there. Every in-tree caller
  tests for it alongside `PMIX_SUCCESS`; what the distinction buys them is knowing whether
  *they* are the ones who must remove it afterwards. A caller that tests
  only `PMIX_SUCCESS != rc` treats an ordinary rerun as a failure. That
  holds when another process makes the final directory while the tree is
  being built, too: the walk answers `PMIX_ERR_EXISTS` then, not success,
  so two processes racing to make one directory do not both take it for
  theirs.
  `PMIX_ERR_SILENT` means the user has already been shown a message and
  must not be shown another.
- **An existing directory keeps its mode.** The `mode` argument
  applies only to directories `pmix_os_dirpath_create()` makes. One
  that is already there was named from outside PMIx - `$TMPDIR`, the
  system tmpdir, a user's output directory - so it is checked (a real
  directory, not a file) and then used as found, even if
  it lacks some of the requested bits. Who may look into a directory
  is its owner's call, not the library's; a foreign tool that cannot
  reach the file is the consequence of that choice, and the listener
  says so at ptl verbosity 2. The `_under`
  walk still `fchmod`s its final component, because that one is a
  name PMIx composed and the walk has checked is ours.
  `test_create_existing_mode_untouched` covers it.
- **A symlink at the final component is followed if it is ours or
  root's, and refused otherwise.** The whole path came from outside, so
  a link at its end is the caller's naming as much as a directory is:
  `TMPDIR=/tmp` on macOS, where `/tmp` is root's link into `/private`,
  or a user's link to a scratch filesystem. Refusing every link failed
  `PMIx_server_init` for every such `TMPDIR`, since `write_rndz_file()`
  hands the tmpdir itself to `pmix_os_dirpath_create()`. What is still
  refused is a link owned by another user; `dir-symlink-owner` says so.
  The link is recognized with `lstat()`, never by errno: an
  `O_DIRECTORY | O_NOFOLLOW` open of one fails with `ENOTDIR` on Linux
  and macOS and `EMLINK` on FreeBSD, so the user was told "Not a
  directory" or "Too many links" about a link to a directory. Callers that compose the final name themselves
  and need to refuse every link still have to check it themselves, as
  PRRTE's `session_dir.c` does. `test_create_on_symlink` covers it,
  and `test/unit/rndz_stale.c` starts a server through a linked
  tmpdir.
- **The `tmp` buffer in `dirpath_create()` is sized exactly, not
  generously.** It is `strlen(path) + 1`, and the `strcat` chain fits
  only because every separator it writes was a separator in the input:
  `PMIx_Argv_split()` drops empty fields, so repeated separators
  collapse and no component is empty. Those same two facts are what make
  the `tmp[strlen(tmp) - 1]` read safe from the second iteration on. An
  edit that stops splitting on `path_sep[0]`, or that starts keeping
  empty fields, overruns the buffer and reads before it.
- **An empty path is not a path.** `mkdir("")` answers `ENOENT`, which
  is the same errno that means "the parents are missing, go build the
  tree" - and an empty path splits to no components at all, so the
  build loop never runs and the function used to report that it had
  created a tree while doing nothing. The screen for it sits next to the
  `NULL` screen; a `NULL` from `PMIx_Argv_split()` now therefore means
  out of memory, and is reported as such rather than walked past.

**This file reaches into two other subsystems, and that is a wart, not a
pattern to copy.** `pmix_os_dirpath_destroy()` includes
`src/mca/ptl/base/base.h` and `src/server/pmix_server_ops.h` so it can
decline to remove the system tmpdir unless PMIx created it - a policy
decision living in a leaf utility. No PMIx code reaches that guard any
more - the ptl removes what it made with `pmix_os_dirpath_destroy_at()`
- but a host's own call can. It used to go further and `free()`
`pmix_ptl_base.system_tmpdir` on its way out, which aliased its own
`path` argument and survived only because nothing read `path` again
afterwards. Keep the release with the owner.

### `pmix_fd` — descriptor helpers, three of them with no caller

`pmix_fd_read`/`pmix_fd_write`/`pmix_fd_set_cloexec`/`pmix_fd_is_*` are
used across the tree. `pmix_fd_get_peer_name()`,
`pmix_fd_dup2()` and `pmix_close_open_file_descriptors()` are **called
from nowhere in PMIx and nowhere in PRRTE** — but `pmix_fd.h` is an
installed header, so they are still API. Judge them as API, not as dead
code; the alternative is to retire them deliberately, which is a
separate decision.

- **A descriptor the library opens for itself is close-on-exec.**
  `PMIX_O_CLOEXEC` (in `open()`'s flags) and `PMIX_SOCK_CLOEXEC` (in
  `socket()`'s type) are the platform's flags where it has them and 0
  where it does not; follow the call with `pmix_fd_set_cloexec()` when
  they are 0. `pmix_fd_fopen_cloexec(path, mode)` is `fopen` for modes
  `r`, `w` and `a` (each with an optional `+`) with the descriptor
  close-on-exec - fopen's `"e"` is not portable, and macOS ignores it.
  The short-lived files this directory reads or appends to use it or
  the flag: the MCA parameter files (`pmix_keyval_parse`), the timing
  output (`pmix_timings`), `/proc/self/maps` (`pmix_vmem`), the
  `/proc/self/{uid,gid}_map` and overflow-id files (`pmix_getid`), the
  files `pmix_path` opens to find a mount, the shmem segment memfds, the
  `pmix_runas` socketpair, and every descriptor `pmix_os_dirpath`
  opens - the directories of a walk and the files its open helpers
  return. `test/unit/ptl_search.c`'s `test_cloexec` checks an exec'd
  child has none of the helpers' descriptors.
- **`pmix_fd_read()` and `pmix_fd_write()` must be given a *blocking*
  fd.** They handle `EAGAIN` by retrying immediately, which on a
  non-blocking descriptor is a spin loop that burns a core until the
  peer moves. Every caller today hands them an ordinary pipe
  (`pmix_pfexec`'s keepalive pipe, the `ptl` listener's `--report-uri`
  pipe), none of which is `O_NONBLOCK`. Also note `pmix_fd_read()`
  reports a short read as `PMIX_ERR_TIMEOUT` — that is EOF, not a
  timeout, and `pmix_pfexec` depends on the distinction to tell "the
  child reached execve" from "the child sent us a failure record".
- **`pmix_fd_get_peer_name()` answers out of one file-static buffer.**
  The result is valid only until the next call and two threads calling
  at once will overwrite each other. It never returns `NULL`: a peer it
  cannot name — `getpeername()` failed, or the family is not one it
  renders — reads as `"Unknown"`, because a caller that is about to
  print the answer should not have to check it. `inet_ntop()` can fail
  too, and used to leak that `NULL` straight out.
- **`pmix_close_open_file_descriptors()` has two routes and only one of
  them is testable.** Where the OS lists the process's descriptors
  (`/dev/fd`, `/proc/self/fd`) it closes exactly those; everywhere else
  it falls back to closing every fd below a bound. Two things about that
  bound, because getting it wrong fails *silently* — the function
  reports nothing, and the descriptors simply travel into the exec'd
  image:
  - `sysconf(_SC_OPEN_MAX)` returns a `long`, and the comment in the
    code records that some systems answer with a number in the billions.
    Clamp it against `pmix_maxfd` **while it is still a long**. Narrowing
    first can land on a negative `int`, and then the closing loop does
    not execute at all.
  - `strtol()` sets `errno` on failure and never clears it on success,
    so the scan has to zero `errno` before each call. It did not, and a
    stale `EINVAL`/`ERANGE` from anything earlier in the process
    abandoned the listing on the first entry.

  [`test/unit/util/util_fd.c`](../../test/unit/util/util_fd.c) runs the
  mass close in a forked child — in-process it would take the harness's
  own descriptors down — and checks that the protected fd and
  stdin/stdout/stderr survive. It reaches only the directory-scan route,
  since both Linux and macOS have one; the fallback has to be verified
  by hand by pointing the `opendir()` at a path that does not exist.

### `pmix_few` — the only place in this tree that forks by hand

One function, one caller: `src/tools/wrapper/pmixcc.c` runs the real
compiler through it. Everything else that starts a process goes through
`pmix_pfexec`. Three things follow from that.

- **The child must leave through `_exit()`, never `exit()`.** It shares
  the parent's stdio buffers, so `exit()` flushes whatever the parent had
  written and not yet flushed — the output appears twice — and it runs
  atexit handlers the parent registered, which in a threaded process can
  deadlock on a lock some other thread held at fork time. This is the same
  post-fork discipline `pmix_pfexec`'s `do_child()` follows, and for the
  same reason. `test_child_does_not_flush_our_stdio` in
  [`test/unit/util/util_few.c`](../../test/unit/util/util_few.c) is the
  regression; it has to run inside a child of its own with stdout on a
  pipe, since a line-buffered terminal hides the whole effect.
- **`status` is written only on `PMIX_SUCCESS`.** On any other return
  there was no child to wait for, so the caller's variable is whatever it
  already held. `pmixcc` decoded it unconditionally, off an uninitialized
  stack slot, which means a compiler that never started could hand the
  build system any exit code at all — zero included. Initialize it, and
  check the return code before reaching for a `WIF*` macro.
- **`status` is a wait status, not an errno.** Why a launch *failed* is
  in `errno`; `pmixcc` was passing the wait status to `strerror()`. If
  the exec itself is what failed, that is a different thing again — the
  child ran, so the call succeeded, and errno comes back as the child's
  exit status (truncated to 8 bits, as every exit status is).

Two notes on the guard. The body is compiled behind
`HAVE_FORK && HAVE_EXECVE && HAVE_WAITPID` but calls `execvp`, which
configure does not probe for separately. POSIX gives you the whole
`exec*` family together, so the proxy holds; it is worth knowing it *is*
a proxy before adding a fourth call here.

And the `#else` arm — the one no machine anyone builds on has ever
compiled — did not compile. It returns `PMIX_ERR_NOT_SUPPORTED` without
reading either parameter, and this tree builds `-Wextra -Werror`, so
both came out as errors. That is the same shape as the `pmix_pty.c`
stubs recorded below: **a conditionally-compiled arm no configuration
here selects gets no compiler coverage at all.** If you touch one,
compile it by hand — forcing the guard false for one `make` of that
object is enough.

### Composing a path PMIx will then open

Several places here build a name out of PMIx's own naming scheme and
then create something at it — a rendezvous file, a
per-rank `stdout`, a session directory. Two rules keep those from landing
somewhere other than where the caller asked, and both are about the
difference between naming a thing and holding it.

**`O_NOFOLLOW` applies to the last component of a path and nothing
else.** Every component before it is resolved in the ordinary way,
symlinks included. So adding `O_NOFOLLOW` to a plain `open()` says
nothing at all about the directories the name was reached through. That
gives three entry points rather than one, and which you want depends on
who composed which part of the name:

| the name is | use |
|---|---|
| entirely from outside PMIx | `pmix_os_dirpath_create()` — the whole path is taken as given |
| a caller's directory + a leaf PMIx composes | `pmix_os_dirpath_open_file()` |
| a caller's directory + directories PMIx composes | `pmix_os_dirpath_create_under()` / `_open_file_under()` |

- **The prefix is taken as given.** `$TMPDIR`, `PMIX_NSDIR`, a
  user-named output directory — somebody chose those, and PMIx is in no
  position to second-guess them. They are resolved normally, which they
  have to be: on macOS `/tmp`, `/var` and `/etc` are *all* root-owned
  symlinks into `/private`, so the default PMIx temporary directory
  reaches its contents through one. A blanket "decline a symlink at any
  component" walk therefore declines the platform; it was tried, and
  that is what it did — while also declining the legitimate reclaim of a
  stale segment file, which is how the mistake surfaced.
- **"Taken as given" is not "assumed to exist".** These helpers *open* the
  prefix; nothing in them creates it, and one of the three kinds of prefix
  above is routinely named into thin air — a user-supplied output
  directory. `$TMPDIR` and `PMIX_NSDIR` are there by the time anything
  composes under them, so the omission is invisible from those call sites;
  `--output file=/tmp/out/%h/rank-%R:pattern` with no `/tmp/out` yet is a
  job that silently produces no output at all. A caller whose prefix may
  not exist has to create it first, with `pmix_os_dirpath_create()` — the
  whole-path entry point, which is right for it precisely because that
  path came from outside.
- **What PMIx composes below the prefix gets walked.** Those names are
  the library's own, so nothing else should have put anything at them.
  Each is created with `mkdirat()` and opened with `O_NOFOLLOW` against
  the descriptor of its parent, so the directory each one lands in is the
  one just checked. The test is **how many components PMIx composes**,
  not whether it composes any: a single one is already covered, since
  `mkdir(2)` does not follow a link at the last component of the name it
  is given and `dirpath_check_existing()` then opens that component
  `O_NOFOLLOW`. It is the *second* composed level that nothing sees.
  - `write_rndz_file()` does **not** need the `_under` pair. Its
    directory is `pmix_server_globals.tmpdir`, which is
    `PMIX_SERVER_TMPDIR` or `$TMPDIR` or `/tmp` verbatim — PMIx composes
    only the basename beneath it.
  - `pmix_iof`'s `PMIX_IOF_OUTPUT_TO_DIRECTORY` sink does: the caller
    names a directory and PMIx builds `<nspace>/rank.N` under it.
  - So does its `PMIX_IOF_OUTPUT_TO_FILE` sink, which is easy to miss.
    `process_pattern()` copies everything that is not a conversion
    verbatim, **separators included**, so `file:%h/%n/rank-%R` has PMIx
    composing two directory levels out of the hostname and the
    namespace. `pattern_literal_head()` there is what finds the dividing
    line: the last separator before the first conversion, since nothing
    ahead of that is transformed and the offset is therefore the same in
    the pattern and in its expansion.
- **A composed directory that is already there has to be ours.** The
  `_under` walk uses an existing component only if it is owned by the
  effective uid, and otherwise shows `dir-owner` and refuses it
  (`PMIX_ERR_SILENT` from `create_under`, `EPERM` from
  `open_file_under`). The names are PMIx's own, so an existing one should
  have been made by an earlier rank or an earlier run of the same user,
  and that is the only case the walk accepts. A component the walk
  itself created is not checked. The mode is deliberately not examined:
  PRRTE also refuses a group-writable session directory, but these are
  output directories, and a user opening their own output up to their
  group is ordinary. **The root is not examined, and neither is anything
  handed to `pmix_os_dirpath_create()`**: those are the caller's, and a
  shared group directory or the system tmpdir is an ordinary thing to be
  given. Open MPI applies its owner test to every existing directory,
  which works there only because all its callers are session
  directories; do not copy that here. `test_under_existing_component_ours`
  in `util_os_dirpath.c` covers it; the other-owner case needs root to
  build and skips otherwise.
- **Where the name is created fresh, use `pmix_os_dirpath_create_file()`.**
  It opens `O_CREAT | O_EXCL` through `pmix_os_dirpath_open_file()`,
  which declines *anything* already at the name rather than only a
  symlink — and then reclaims it, because a name that carries a pid may
  hold a file left over from an earlier run, since pids get reused, and
  that has to be reclaimed or the operation cannot succeed at all. By
  default the reclaim is `unlink()`, which removes the name it is given
  and never follows it onward; a caller that has to decide first passes
  a callback, the way `write_rndz_file()` in
  [`ptl_base_listener.c`](../mca/ptl/base/ptl_base_listener.c) checks
  whether a live server still owns its rendezvous file. The retry happens
  **once**: a name occupied again after being cleared belongs to a
  process creating it right now. That loop used to be written out by hand
  at each call site. A change that only declines breaks startup;
  `test/unit/util/util_os_dirpath.c` covers the helper.

**Once you hold a descriptor, act on it rather than on the name.**
`chmod()` follows a symlink at the final component and `lchown()`
deliberately does not, so a pair of them applied to the same path act on
two different objects — which is what `pmix_shmem` once did to a
segment's file, when segments were files. Open once and use `fchmod()`/`fstat()`, the way
`pmix_os_dirpath_create_under()` does in
[`pmix_os_dirpath.c`](pmix_os_dirpath.c).

**And when you come back to a file later, check it is the one you made.**
A descriptor opened by name is only as good as the name, and the
`O_NOFOLLOW` behind it covers the last component and nothing above it.
`lchown()` on a path likewise declines only a symlink at the last
component: the directories above it are resolved normally, and a hard
link is not a symlink at all, so a name alone does not establish that it
still leads to the file that was created. `pmix_shmem_segment_create()`
therefore accepts the read-only descriptor it opens on a new segment,
through `/proc/self/fd`, only if it reached the device and inode of the
memfd it made.
A caller-side ownership check ("still owned by our euid") is not a
substitute: it identifies the file's owner, not the file.

### `pmix_shmem` — a segment is a sealed memfd

`pmix_shmem_segment_create()` makes a segment with
`memfd_create(MFD_CLOEXEC | MFD_ALLOW_SEALING)` and `ftruncate`s it to
the full size. Three things follow, and each is a contract:

- **A created segment reads as zero.** A memfd is always new, so every
  page of a fresh segment reads as zero. `gds/shmem3`'s bump allocator
  relies on it to hand out zeroed storage without writing a byte (see
  `tma_carve()` and
  [`src/mca/gds/shmem3/AGENTS.md`](../mca/gds/shmem3/AGENTS.md)), which
  is what keeps building a segment from faulting in its whole — heavily
  over-estimated — extent up front.
- **A segment has no name anyone can open.** The name given to the
  create is only the memfd's label (its last component, up to
  `PMIX_SHMEM_MEMFD_NAME_MAX`), kept in `shmem->backing_path` for the
  caller to tell segments apart by. Nothing is made in any directory, so
  nothing left by an earlier run can be found under it, and nothing a
  host removes can take a segment away.
- **Until the seal, no one but a privileged process can open it for
  writing.** A memfd starts out mode `0666` or `0777`, and
  `/proc/<pid>/fd/N` of any process holding one of its descriptors opens
  it again with the access that mode grants, for whoever may read that
  process's descriptor table - a forked child of the server that has
  become another user, say, if it is dumpable. So the create `fchmod`s
  the memfd to `0400` before it does anything else with it, and fails
  if it cannot. The owner's own read-only reopen through `/proc/self/fd`
  still works; open descriptors are unaffected.
- **The only writable mapping is the creator's attach.** The header is
  stamped with `pwrite()`, not through a mapping: a writable shared
  mapping is inherited by a child another thread forks while it exists,
  and the attach's is the one marked `MADV_DONTFORK`. It is mapped
  `PROT_NONE`, marked, and only then made writable
  (`writable_dontfork()`), so it is never writable in a child - nor is
  the one the seal puts back when sealing fails.
- **A child can still hold the seal up, briefly.** One that another
  thread forks between the attach's `mmap()` and its mark inherits the
  mapping. It is `PROT_NONE`, but the kernel counts any shared mapping
  made through a writable descriptor, so it answers the seal with `EBUSY`
  until that child execs or exits. PRRTE forks on worker threads while
  the progress thread builds segments, so this happens. `add_seals()`
  therefore tries again on `EBUSY`, for up to a second. Any other errno
  fails at once, and a failure is printed with its errno, except from
  `pmix_shmem_probe()`.
- **Where a sealable memfd cannot be made, there are no segments.**
  Without `memfd_create()` and the seals (`PMIX_HAVE_MEMFD` is 0, as on
  macOS) the create returns `PMIX_ERR_NOT_SUPPORTED`, and so does a
  kernel that refuses the memfd, or a `/proc` that cannot reopen it.
  `pmix_shmem_probe()` makes, maps and seals a one-page segment, so a
  caller can find this out before it relies on segments; `gds/shmem3`
  does so in its `init`.

**What holds a segment** is descriptors and mappings:

- `shmem->wfd`, the creator's writable descriptor, from the create until
  the seal;
- `shmem->fd`, a read-only descriptor made by reopening the memfd
  through `/proc/self/fd` - the creator's until it seals the segment; a
  reader's from the moment it is given one until its attach maps the
  segment;
- `shmem->reader`, a `pmix_fd_holder_t` the seal moves the creator's
  read-only descriptor into, for the segment's life: what is handed to
  readers. A message carrying it takes a reference on the holder rather
  than a duplicate, so the descriptor outlives the handle for as long as
  such a message does;
- every mapping.

The memory goes back when the last of them goes. Consequences:

- **Only the creator writes, and only until it seals.**
  `shmem->creator` marks its handle, and its attach maps read-write from
  `wfd`. `pmix_shmem_segment_seal()` then ends all writing: it replaces
  the creator's mapping, in place (`MAP_FIXED`), with a read-only one
  made from the read-only `fd`; adds `F_SEAL_WRITE | F_SEAL_SHRINK |
  F_SEAL_GROW | F_SEAL_SEAL` through `wfd`; closes `wfd`; and sets
  `shmem->sealed`. The order is the kernel's: `F_SEAL_WRITE` is refused
  while a writable shared mapping exists, and a shared mapping made
  through a writable descriptor counts as one even when it is
  read-only. A kernel before 6.7 also refuses a read-only shared mapping
  of a write-sealed memfd through a writable descriptor, which is why
  readers are handed the read-only one and never `wfd`.
- **A segment can be cut to what it holds before it is sealed.**
  `pmix_shmem_segment_trim()` gives back the address space past the data
  kept - to the reservation, if the segment was mapped over one - shortens
  the file, and sets `shmem->size` to the new footprint. After the seal
  the kernel refuses to resize it.
- **After the seal no one can write the segment** - not the creator,
  not a process that reopens the memfd for writing (its owner can, and
  root can), whatever modes it changes. Every write, writable mapping,
  resize and seal change is refused by the kernel. So a caller must
  never store into a sealed segment; it faults.
- **Only a sealed segment is handed out.**
  `pmix_shmem_segment_reader()` returns the holder of a sealed segment's
  read-only descriptor and `NULL` for any other, and that is what a
  caller sends (`pmix_shmem_segment_reader_fd()` gives the descriptor
  itself).
- **Every other handle maps `PROT_READ`** from the read-only `fd`, so no
  mapping it makes can be writable and `mprotect` cannot make one so.
- **An attach by a reader closes the descriptor it mapped from**, once
  the mapping is made. A failed attach keeps it, so the caller can try
  another address; the creator keeps both of its descriptors until the
  seal.
- **A reader with no descriptor gets `PMIX_ERR_FILE_OPEN_FAILURE`** and
  must get the data another way; `gds/shmem3` falls back to another GDS
  module.
- **A create on an unattached handle lets go of what it held** - a slot
  in `gds/shmem3` keeps its handle across a failed attempt - and a create
  on an attached handle is refused.
- **Detach only unmaps.** The descriptors go with the handle.
- There is no shared reference count: readers once kept one in the
  header, which made every reader open the segment for writing. The
  field stays in `pmix_shmem_header_t`, unused, so the layout does not
  move.

[`test/unit/util/util_shmem.c`](../../test/unit/util/util_shmem.c) holds
the segment to all of this, and skips where `pmix_shmem_probe()` fails.

**Two fields of the handle are inputs to `pmix_shmem_segment_attach()`**,
and a process attaching to somebody else's segment fills them in itself:
`fd`, and `size` — where `size` is the mapped *footprint*, the
number the creator's handle carried once it had trimmed and sealed the
segment, not the number it asked to store. `gds/shmem3` puts the creator's `shmem->size` on the wire for
that reason. Passing the smaller number maps a page short of the end of
the data region, which nothing here can detect.

`pmix_shmem_segment_protect_data()` changes nothing for a reader, whose
mapping is read-only already.

A handle whose attach failed reads `NULL` in both address fields. That
is worth relying on rather than re-deriving: the failure path used to
store `MAP_FAILED` and `MAP_FAILED` plus a page — the second of which
wraps to a small non-NULL address — so the `NULL == hdr_address` screen
that `note_slot_in_use()` in `gds/shmem3` performs would not have caught
either one.

### `pmix_vmem` — reserving an address before you need it

`pmix_vmem_find_hole()` answers "where could I map something?", which is
only useful if you map it immediately, and useless if the process that
has to map at the *same* address is a different one that will get there
later. `pmix_vmem_reserve()` / `_reserve_at()` / `_restore()` /
`_release()` exist for that second case: claim the range now, with an
inaccessible `PROT_NONE` anonymous mapping that commits nothing, and map
over it later with `MAP_FIXED` — which cannot fail for want of the
address, because you have been holding it.

Two rules for a caller:

- **Give the range back with `pmix_vmem_restore()`, not `munmap()`,** when
  you are done with something you mapped inside it. Unmapping punches a
  hole in the reservation and hands the address to whatever asks next.
  `pmix_shmem_segment_detach()` does this for you when the segment was
  attached with `PMIX_SHMEM_MAP_OVER_RESERVATION`.
- **Ask `pmix_shmem_utils_segment_footprint()` where a segment ends.** It
  is not the size you asked for — a segment carries a page-aligned header
  ahead of its data — so placing segments back to back by the requested
  size overlaps each with the next.

`pmix_gds_shmem3` is the caller, and
[its AGENTS.md](../mca/gds/shmem3/AGENTS.md) explains the whole design
under "The address-space arena". Note also `VMEM_HOLE_BIGGEST_OFFSET`,
which exists because the midpoint that `use_hole()` picks is the same
midpoint hwloc and Open MPI pick — see the comment on `use_hole_offset()`
for why the top of the hole is a worse answer than either.

The `_scattered` variants exist because determinism cuts both ways:
computing the same answer from the same map is what lets two processes
agree without talking, and is also what makes two *unrelated* callers
collide. A scatter value derived from something that differs between
them (for `shmem3`, the namespace) displaces the result within a window
around the chosen placement, without giving up the agreement. Tested in
[`test/unit/util/util_vmem.c`](../../test/unit/util/util_vmem.c) — which
is where it has to be tested, since ASLR separates real processes well
enough to hide whether the scatter works at all.

**The whole answer comes out of a text scan of `/proc/self/maps`, and
every defect this file has had lives in that scan rather than in the
arithmetic.** Three of them, all of which reported a "hole" over a range
that is mapped:

- **A bracketed tag that is neither `[heap]` nor `[stack]` used to
  swallow the entry after it.** `parse_map_line()` replaced the entry's
  newline with a NUL — for a tag string nothing reads — and
  `find_hole()` decides whether it has the whole entry by looking for
  that newline, so it read the *next* entry as this one's tail and
  never accounted for it. The gap after such a tag was then measured
  past a mapping that is there. Nothing outside the stack normally
  carries a tag, which is why this survived; a named anonymous VMA
  (`[anon:…]`, `prctl(PR_SET_VMA_ANON_NAME)`) is enough to hit it, and
  so is a `[vdso]` that a kernel places below the stack rather than
  above.
- **An entry the parser could not read used to reset `prevend` to 0.**
  `begin` and `end` are zeroed per iteration, and the loop carried them
  forward regardless of whether the parse succeeded, so the next entry's
  gap was measured from address 0 — a hole spanning everything below it,
  all of it occupied. The parse result is now carried in a `parsed` flag
  and such an entry is skipped whole.
- **`default: assert(0)` in the hole-kind switch.** `VMEM_HOLE_NONE` and
  `VMEM_HOLE_CUSTOM` are in the installed enum and have no search behind
  them, so naming either one aborted the process in a debug build and
  fell through to a plain `PMIX_ERROR` in a release one. The kind is now
  screened before anything is opened, and the answer is
  `PMIX_ERR_BAD_PARAM`.

Two properties of the scan that look like bugs and are not:
`prevend` starts at 0, so **the span below the first mapping is itself a
candidate hole** (which is what `VMEM_HOLE_BEGIN` names explicitly); and
the scan stops at `[stack]`, so a gap above it is never a candidate
however large — the VMAs up there are special and one of them is above
the userspace limit.

**`pmix_vmem_find_hole_in_map()` is how any of this is testable.** It
takes the path of a map to scan instead of `/proc/self/maps`, and it
exists because everything above is a property of the map the scan is
handed: a live `/proc/self/maps` is neither reproducible nor steerable,
and on a host without `/proc` the scan cannot be reached at all — which
is how `util_vmem.c` came to skip itself entirely on the developer
platform while the three defects above sat in it. The synthetic-map
cases run everywhere. **Add a case there rather than reasoning about a
map you cannot construct**, and note the geometry has to be chosen so
the wrong answer *wins*: a first draft of the unparseable-entry case
passed against the unfixed library because the bogus hole was beaten by
a real one later in the map.

Finally, the placement helpers take `size_t *` for the address they
answer, not `unsigned long *`. Those are the same type on every platform
PMIx is built on today and different types on any ILP32 one, where the
mismatch is a `-Werror=incompatible-pointer-types` build failure rather
than anything subtle. `find_hole()` hands them the caller's `size_t *`
straight through; keep them agreeing.

### `pmix_timings` — a whole subsystem behind one configure switch

Everything in `pmix_timings.c` below its opening `#if PMIX_ENABLE_TIMING`
— 600 of its 645 lines — is compiled only under `--enable-pmix-timing`
(note the spelling: `--enable-timing` is not an option and is silently
ignored). Nothing in PMIx or PRRTE uses any of it: the `PMIX_TIMING_*`
macros in the header are the intended entry points and have no in-tree
caller, so **the only thing exercising this code is a developer adding
macros by hand while chasing a latency question**.

That is the whole context for reading this file. It is the recurring
trap in this directory in its purest form — see `pmix_few`, `pmix_pty`,
`pmix_net` above — and it had gone further than any of them: **the
enabled arm did not compile at all.** `nodename`, the file-static that
prefixes every line of output with the node's name, was declared `NULL`
and assigned by nothing, anywhere, ever. gcc can see that, so all four
`pmix_asprintf()` calls that pass it to a `%s` were
`-Werror=format-overflow` errors, and `--enable-pmix-timing` failed to
build. Had it built, every line would have named the node `(null)`.

So: **compile this arm by hand before believing an edit to it.** Forcing
the guard is not enough on its own — `src/runtime/pmix_rte.h` and
`src/runtime/pmix_params.c` carry the same `#if`, and the parameters
live there — so edit `#if PMIX_ENABLE_TIMING` to `#if 1` in all four, or
better, flip `PMIX_ENABLE_TIMING` in the build tree's generated
`pmix_config.h` and rebuild, which also lets
[`test/unit/util/util_timings.c`](../../test/unit/util/util_timings.c)
actually run. That test has a case per defect below, and its
unmatched-stop case **dies on a signal** rather than failing an
assertion when the screen it covers is removed.

Four things about the code the compiler could not have told you:

- **An interval id of -1 is an ordinary outcome, and it indexes an
  array.** `PMIX_TIMING_MSTOP` on a handler with no measurement running
  records `current_id`, which is -1, and both consumers index the
  descriptor array by `ev->id`. `pmix_timing_deltas()` screened for a
  negative id; `pmix_timing_report()` did not, and when no interval had
  ever been described the array was not allocated at all — so an
  unmatched stop was a read through `((struct interval_descr *)
  NULL)[-1]`. The screen now lives in `_prepare_descriptions()`, which
  marks such an event unusable, and in the report loop, which skips one.
- **Nothing may be taken off `t->events`.** Every event lives inside a
  block of `PMIX_TIMING_BUFSIZE` that `pmix_timing_event_alloc()`
  allocated, and the only pointer to that block is its first event —
  which is on the list, carrying `fib`, and is how
  `pmix_timing_release()` finds the block to free. So
  `pmix_list_remove_item()` on a malformed event leaked its entire block
  whenever the event happened to be a block's first, one time in
  `PMIX_TIMING_BUFSIZE`. Mark an event unusable; do not unlink it.
- **A parameter that two files define is a parameter that does nothing.**
  `src/runtime/pmix_params.c` registers the `timing_overhead` MCA
  parameter against `pmix_timing_overhead`, and `pmix_timings.c` defined
  a *file-static* of the same name, initialized `false`, which shadowed
  it for the only two places that read it. The parameter was inert and
  the overhead accounting it exists to switch never ran, in any build.
  This is the same shape as `pmix_net_private_ipv4` above, with a
  different mechanism. The declaration now lives in `pmix_timings.h`, so
  a static definition following it is a compiler error rather than a
  silent second variable.
- **The installed header must declare what its macros use.**
  `PMIX_TIMING_REPORT`/`_DELTAS` expand to a use of `pmix_timing_output`,
  which was declared only in `src/runtime/pmix_rte.h` — not an installed
  header — so those two macros did not compile outside this tree at all.
  The same header spelled `__FUNCTION__`, a GNU extension, in eight
  macros, so a consumer compiling `-pedantic` could not use any of them;
  C11 spells it `__func__`. `pmix_timing_sync_file` was declared in
  `pmix_rte.h` and defined nowhere, which made any use of it a link
  error; it is gone. And `PMIX_TIMING_ID(n, r)` named `pmix_timing_id()`,
  a function that has never existed — the real one is `pmix_init_id()`.

Two smaller invariants worth keeping: `snprintf` answers what it *would*
have written, so both output loops advance by the number of bytes that
actually fit rather than by `strlen(line)` — otherwise a line longer than
`PMIX_TIMING_OUTBUF_SIZE` (which only an `assert()` stands against, and
`-DNDEBUG` removes that) walks the append cursor past the end of the
buffer, and the remaining capacity goes negative and converts to an
enormous `size_t`. And `hnp_offs` is a clock-offset correction that
nothing ever sets; it is left in place because it is what a
cross-node timing comparison would need, but read it as 0.

### `pmix_pty` — a helper that must not take a terminal for itself

Two thin wrappers: `pmix_openpty()` over `openpty(3)` and `pmix_forkpty()`
over `forkpty(3)`, each failing with -1 where the platform lacks the call.
One caller: `pmix_pfexec`'s `setup_prefork()` calls `pmix_openpty()` so
a spawned child's stdout is a pty rather than a pipe, and falls back to
a pipe when it fails (PRRTE's `iof_base_setup.c` does the same thing
with the same call).
`pmix_forkpty()` has no caller; `pmix_pty.h` is installed, so judge it as
API.

**This file used to carry its own openpty, and it is gone on purpose.**
`pmix_ptymopen()`/`pmix_ptysopen()` and a scan of the BSD `/dev/ptyXY`
devices built one for platforms without `openpty(3)`. Every platform
this library supports has it, so none of that code was ever compiled
here, and nothing in PMIx or PRRTE called the two helpers directly. A
platform without `openpty(3)` now gets a pipe, which every caller
already falls back to. **Do not bring a hand-rolled pty open back.**

**The pty here is a pipe with a terminal on the end of it, and nothing
more.** The child does not `setsid()` and does not want a controlling
terminal — `pmix_pfexec` turns echo off and `dup2`s the slave onto
stdout. What it wants is line-discipline behavior, not a session.

**That makes the controlling-terminal rule the one thing to get right in
this file.** Opening a terminal device from a session leader that has no
controlling terminal *makes it one*, unless the open carries `O_NOCTTY`.
A PMIx server started as a daemon is precisely a session leader with no
controlling terminal. So opening a pty slave without `O_NOCTTY` — on
behalf of a child, in the parent, before any fork — hands the
**server's** controlling terminal to a pty the child is about to be
given, and closing the last master descriptor then sends `SIGHUP` to the
server's foreground process group. `openpty(3)` gets this right, and the
probe child in [`test/unit/util/util_pty.c`](../../test/unit/util/util_pty.c)
checks it — the removed fallback once got it wrong, and with the
`O_NOCTTY` missing the probe was killed by the hangup before it could
report anything, which is why that test distinguishes "died on a signal"
as an outcome of its own. If a future caller genuinely wants the pty to
be a controlling terminal, that belongs in the child after `setsid()`,
which is what `forkpty()` already does.

**An installed header has to bring its own types.** `pmix_pty.h`
declares two functions taking a `struct winsize *` and included only
`<termios.h>`, which is not where that type comes from: glibc keeps it
in `<sys/ioctl.h>` and leaks it out of `<termios.h>` only under some
feature-test settings, while macOS leaks it unconditionally. So any
consumer that had not already included `<sys/ioctl.h>` itself built on
macOS and failed on Linux with "declared inside parameter list". The
header includes `<sys/ioctl.h>` itself now, the way `pmix_tty.h` always
has.

**`HAVE_OPENPTY` and `HAVE_FORKPTY` select the arms**, and this
platform compiles only one of each. Compile the other by hand before
believing an edit here — an `#undef` of both after the includes and
`make pmix_pty.lo` in `src/util` is enough; `util_pty.c` has an arm of
its own for "no pty". `--disable-pty-support` (`PMIX_ENABLE_PTY_SUPPORT`)
does not reach this file: it is `pmix_pfexec`'s decision whether to ask
for a pty at all, and it used to be duplicated here as a second set of
stubs with `void *` in place of the termios types.

### `pmix_tty` — verifying a set that the driver only half made

Five wrappers over `tcgetattr`/`tcsetattr` and the winsize ioctls.
`pmix_tty.h` is installed, and nothing in PMIx or PRRTE calls any of
them, so — like the three uncalled entry points in
[`pmix_fd`](#pmix_fd--descriptor-helpers-three-of-them-with-no-caller)
— judge them as API rather than as code with a known caller.

They hold no state, allocate nothing and take no locks, which makes them
reentrant and usable between `fork` and `exec`. What is not atomic is a
read-modify-write of one terminal: `pmix_settermios()` reads the current
settings so it can put them back and `pmix_setraw()` reads them so it
can hand them to the caller, so two threads driving the same terminal
each undo the other. That is a caller's problem to serialize, and it is
written down in the header rather than fixed here — a leaf utility has
no handle to lock on.

**The whole difficulty in this file is that `tcsetattr(3)` reports
success when *any* part of the request was applied.** A caller cannot
act on that, so `pmix_settermios()` reads the settings back and requires
them to match. Two things about that check have been wrong, in opposite
directions, and both are easy to reintroduce:

- **It used to answer `PMIX_SUCCESS` when `tcsetattr` failed outright.**
  The failure arm restored the old settings and preserved `errno`, and
  then fell out of the `if` into the function's trailing
  `return PMIX_SUCCESS`. So a `pmix_setraw()` that did nothing at all
  reported that the terminal was raw, and the caller reads echoed,
  line-buffered input forever with nothing about the descriptor it holds
  to say why.
- **It compared `c_lflag` in full, and part of `c_lflag` is not a
  setting.** `FLUSHO` and `PENDIN` are status the driver maintains for
  itself — `PENDIN` means queued input has yet to be retyped, which is
  exactly what re-enabling canonical mode produces — and `EXTPROC` can be
  turned on from the master end of a pty without the slave's caller
  asking. So `pmix_setraw()` followed by a restore of the settings it
  handed back failed with `EINVAL` on macOS, having applied them
  perfectly. `PMIX_TTY_LFLAG_STATUS` is the mask that keeps those bits
  out of the comparison; do not "simplify" it away. Note that this is
  the *second* pass at the same check — an earlier one replaced a
  whole-struct `memcmp` with per-field compares for the same class of
  reason, and did not go far enough.

The function is now all-or-nothing: every failure arm, including a
read-back that does not match, puts the terminal back the way it was
found before reporting. Keep it that way — a caller told "no" while the
terminal sits in a state neither of you chose has nothing it can do.

**Making `tcsetattr` fail on demand is the hard part of testing this,
and POSIX gives exactly one portable lever.** `tcsetattr` on a process's
*controlling* terminal from a process group that is both in the
background and **orphaned** fails with `EIO`, and no `SIGTTOU` is
delivered. (Merely being in the background is not enough, and ignoring
`SIGTTOU` makes it *succeed* rather than fail — the ignore/block case is
explicitly permitted to perform the operation.) Building that position
takes three processes, and
[`test/unit/util/util_tty.c`](../../test/unit/util/util_tty.c) does:
a session leader that acquires the pty as its controlling terminal, a
child that moves itself into its own process group, and a grandchild
left orphaned when that child exits. **The session leader has to stay
alive until the verdict is in** — when the controlling process dies the
terminal is disassociated from the session and, on BSD-derived systems,
the slave is revoked out from under the probe, which shows up as
`tcgetattr` failing for no visible reason.

`pmix_setraw()` clears the line discipline — canonical mode, echo,
signals, extended input, input and output post-processing — and asks for
one character at a time with a blocking read. It deliberately does not
touch `c_cflag`: no `CS8`, no parity clearing. That is
[TLPI]'s `ttySetRaw()` rather than `cfmakeraw(3)`, and it is the right
shape here, because the control modes mean nothing on a pty. A caller
that wants a character size or parity asks for it itself.

[TLPI]: https://man7.org/tlpi/

**The `#else`/`HAVE_TERMIO_H` arm below `HAVE_TERMIOS_H` is inert.**
`<termio.h>` is the SVR4 header for `struct termio` and the `TCGETA`
family; it declares neither `struct termios` nor `tcgetattr`/`tcsetattr`,
so on a platform that really lacked `<termios.h>` this file would not
compile with or without it. The same three-line idiom appears in
`pmix_pty.{c,h}` and `src/common/pmix_pfexec.c`, so it is left alone
here — retiring it is a tree-wide change that should also drop the
`configure` probe, not a per-file edit.

### `pmix_printf` — two implementations, only one of which you compile

Four `PMIX_EXPORT` wrappers over `asprintf`/`snprintf`. On any platform
built this decade they are pass-throughs, and every real defect this file
has ever had lives in the fallbacks nobody compiles.

There are **three** arms, selected independently by `configure`:

| Guard | What is compiled |
|---|---|
| `HAVE_VASPRINTF` | `pmix_vasprintf` is one call to `vasprintf(3)` |
| `HAVE_VSNPRINTF` | `pmix_vsnprintf` is one call to `vsnprintf(3)`; and, if `vasprintf` is missing, `guess_strlen` sizes the result with a `vsnprintf(NULL, 0, …)` probe |
| neither | `guess_strlen` sizes the result by **walking the format itself** |

Both macros really are set by `configure` (unlike some `HAVE_*` spellings
in this tree — see `pmix_output`'s `HAVE_SYSLOG` and `pmix_getid`'s
`SO_PEERCRED`), so the guards are honest. They just never select the
interesting arm here.

**The invariant `guess_strlen` has to hold is not "estimate the length".
It is "bound the length *and* consume exactly the arguments the format
names".** Those are one obligation, not two, and getting either half
wrong is a memory error:

- Under-count and `vsprintf` — which has no bound argument — runs off the
  end of the buffer the caller just allocated from that count. A field
  width alone does this: `%200d` needs 200 bytes and mentions its size
  nowhere in the argument list.
- Fail to consume an argument and every conversion *after* it reads the
  wrong `va_list` slot. The usual ending is a `%s` reading an integer as
  a `char *`.

So an unrecognized conversion cannot be skipped over: not knowing what it
emits and not knowing what it consumes are the same ignorance. The walk
returns **-1** for anything it cannot bound (an unrecognized conversion,
or `%ls` with no precision) and `pmix_vasprintf` fails with `EINVAL`
rather than allocating. Every conversion, flag, width, precision and
length modifier C99 defines is recognized; over-estimating is deliberate
and the bounds are worst-case (`%Lf` of `LDBL_MAX` is ~4932 digits).

Two traps specific to sizing a float by arithmetic, both of which cost
this file an infinite loop before: `while (0 != x) x /= 10.0` never
terminates for an infinity **or** a NaN, and narrowing the `double` a
`%f` argument actually is into a `float` first *manufactures* an infinity
out of any ordinary value above `FLT_MAX` — `pmix_asprintf("%f", 1.0e300)`
was enough to hang the process. Do not reintroduce a divide-down loop;
the bounds are constants for a reason.

`pmix_vsnprintf` delegates to the platform `vsnprintf` where there is
one, rather than routing through `pmix_vasprintf`. It used to do the
latter, which put a `malloc`/`free` pair and a full-length format on
every line the library prints, and made `pmix_snprintf` fail outright
under exactly the memory pressure its callers are usually reporting.
Several in-tree callers (`pmix_output`, `pmix_name_fns`) ignore the
return value and read the buffer regardless, so the fallback arm writes a
terminator even when it fails — the header promises the output is always
null-terminated, and that promise has to survive the error path.

**Compiler coverage.** Nothing in a normal build compiles the fallbacks,
and `-U HAVE_VASPRINTF` on the command line does not help — `pmix_config.h`
defines it again from inside the file. Edit the `#if` lines to `#if 1` /
`#if 0` for the one compile. All four combinations (live, `vsnprintf`
probe, hand walk, and the `memcpy`-instead-of-`va_copy` arm) do compile
warning-free; keep it that way when you touch them.

**Testing them is the same trick.** `test/unit/util/util_printf.c` cross-
checks `pmix_asprintf` against the platform's own `snprintf` for a matrix
of conversions and asserts the return value equals `strlen` of what came
back. That is deliberately implementation-agnostic: on a normal build it
confirms the pass-throughs pass through, and on a platform that selects
the hand walk `make check` exercises the walk with no changes. To
exercise it *here*, force the guards as above, rebuild `libpmix` (not
just the test — remove `<builddir>/src/util/pmix_printf.lo` first), and
run `util_printf`.

### `pmix_keyval_parse` — the MCA parameter file

**Who could have written it decides whether it is read.** A parameter
file sets any parameter, so `pmix_util_keyval_parse()` opens it
non-blocking (a FIFO at the name cannot hold up the open), checks the
descriptor it opened and the directory holding it (`paramfile_unsound()`),
and passes over - with a message, returning `PMIX_ERR_NOT_FOUND` as for a
missing file - anything somebody else could have written: not a regular
file, owned by neither root, nor us, nor a *code owner*, writable by
others, or writable by a group we are not in (`our_group()` asks the kernel - `getegid()`,
`getgroups()` - so it needs no NSS lookup and works however early it is
called). A sticky directory leaves the file to its owner. A symlink is
followed, and the directory of its target is checked too. **A process
running as root admits no group write**, since root's groups can hold
ordinary users. This used to be checked only for root, and only on the
file. `pmix_util_keyval_parse_stream()` takes a stream its caller opened
and checked (`pmdl/ompi`), and applies none of this.

**A code owner** (`code_owner()`) owns the file holding the libpmix this
process has mapped - the executable, in a static build - or a directory
above it. Each could have replaced the library before we started, so
their files admit nobody new; this is what lets a shared install made by
one account be used by others, and root run a build tree another account
checked out (the `mlnx` CI job, `sudo make check`). It applies to root
too. **The path must be the mapped file's, never one the environment can
steer**: on Linux it comes from `/proc/self/maps` (glibc's `dladdr()`
reports `argv[0]` for a symbol in the main program), elsewhere from an
absolute `dladdr()` name and its `realpath()`, both walked. Never fall
back to `pmix_pinstall_dirs` - its values follow the environment. If the
path cannot be had the set is empty and the rule is root-or-us. Owners
only: the mode and group of those directories add nobody. Worked out
once, lazily, under `keyval_mutex`, and only when a file owned by
somebody else needs it.

One `FILE*` read a line at a time, under `keyval_mutex`. A line is a
`#`/`//`/block comment, a `name = value` pair, or one or more `-mca name
value` / `-x NAME[=VALUE]` directives; only the first two forms are
documented (see [`docs/mca.rst`](../../docs/mca.rst)), and the rest are
kept because a file in the wild may use them.

**This used to be a flex scanner (`src/util/keyval/keyval_lex.l`), and
it was removed in September 2026** — with it went PMIx's only build-time
dependency on flex. Nothing in the format needs a scanner: there is no
nesting and no lookahead past the end of a line. What the scanner's
longest-match and trailing-context rules *did* produce was four silent
misreadings, each now pinned by a case in
[`test/unit/util/util_keyval.c`](../../test/unit/util/util_keyval.c):

- **A malformed name resumed parsing in the middle of its own line**, so
  `a:b = 1` and `a+b = 1` quietly set the parameter `b`. A typo in a
  name set some *other* parameter rather than being reported. A
  malformed line is now dropped whole.
- **A CRLF file left the carriage return on the end of every value** —
  a parameter file edited on Windows set `mca_base_component_path` to a
  path list with a `\r` on it. The line terminator is now stripped as
  LF or CRLF.
- **A quoted `-mca` value that ended a line was truncated** at the first
  space inside the quotes, because the flex rule required whitespace
  after the closing quote.
- **A bare `-x NAME` as the last line of a file with no closing newline
  lost its last character**, from the rule's trailing context.

Two properties worth keeping. The name and value handed to the callback
point into the parser's line buffer, which is reused on the next line, so
a callback that keeps either one must copy it. And both character classes
(`is_white`, `is_key_char`) are spelled out rather than handed to
`isspace()`/`isalnum()`, so what a parameter file means cannot depend on
the locale the process happens to be running in.

The remaining file-static state is the lock and `env_str`,
which is where the `-x FOO=bar` directives of *every* file parsed so far
pile up. They are not delivered as they are read — they are accumulated
into one `;`-separated string and handed over as a single pair named
`mca_base_env_list_internal` by `pmix_util_keyval_save_internal_envars()`,
which also frees it.

**That hand-off is not guaranteed to happen, and this state survives a
finalize.** `pmix_mca_base_var_cache_files()` returns on the first file
that fails to parse, *before* it reaches the store; and
`pmix_finalize_util()` clears `pmix_globals.util_initialized`, so
`pmix_init_util()` — and therefore `pmix_util_keyval_parse_init()` — runs
again in the same process. An `env_str` left standing is therefore not
just a leak: the next run is handed the previous run's variables.
`pmix_util_keyval_parse_finalize()` has to release it.
`test_finalize_drops_pending_envars` in
[`test/unit/util/util_keyval.c`](../../test/unit/util/util_keyval.c) pins
it.

**A stream is someone else's file.** `pmix_util_keyval_parse_stream()`
is how `pmdl/ompi` reads a job's Open MPI parameter file on the job's
behalf, so it differs from a parse by name in two ways: it reads at most
the `maxbytes` its caller gives (a line longer than what is left ends the
parse, so the line buffer cannot outgrow the budget either; and what
follows a NUL on a line is dropped but still counted), and it
passes over `-x` directives rather than adding them to `env_str`, which
is this process's own list. `env_str` keeps its length in `envlen`, so an
append costs the length of what is appended, not of everything before it.
`test_stream_limits` in `util_keyval.c` covers both.

**A malformed line is a warning; running out of memory is a return
code.** The caller acts on what `pmix_util_keyval_parse()` answers —
`pmix_mca_base_var_cache_files()` treats anything but `PMIX_SUCCESS` or
`PMIX_ERR_NOT_FOUND` as fatal — and the parse loop used to discard the
per-line return codes entirely, so a file it could not read reported
success. Only `PMIX_ERR_OUT_OF_RESOURCE` is propagated, and it stops the
parse. Syntax errors are deliberately *not* propagated: `parse_error()`
already reports them on stderr, the rest of the file is still read, and
turning a typo in an optional parameter file into an init failure is a
policy change, not a bug fix. If you want that behavior, decide it
deliberately.

Two more things the shape of this file invites:

- **`PMIX_ERR_NOT_FOUND` is the answer for "could not open", not for
  "does not exist".** The caller reads it as the latter and carries on,
  which is right for the default parameter files, most of which are
  absent — but it means an unreadable file discards every parameter in it
  and looks identical to no file at all. The code is kept (failing
  startup over an unreadable optional dotfile would be worse) and a
  non-`ENOENT` `errno` is now reported instead.
- **The callback runs with `keyval_mutex` held.** It is not recursive, so
  a callback that re-enters anything in `pmix_keyval_parse.h` deadlocks
  against itself. `save_value()` in `src/mca/base` does not; keep it that
  way.

## Build wiring

- `Makefile.am` builds `noinst` `libpmix_util.la` from the `headers` +
  `sources` lists. Adding a source means adding it to `sources` (and `headers`
  if it ships a public internal header, which are installed into
  `$(pmixincludedir)/src/util`).
- `pmix_show_help_content.c` is generated by the `convert-help.py` rule,
  which runs on every `make` in a git clone (`PMIX_DEVEL_BUILD`; see
  [`pmix_show_help`](#pmix_show_help--help-text-is-compiled-into-the-library)).
  It is added to `CLEANFILES` only in a developer build and a
  `MAINTAINERCLEANFILES` entry always, so `make clean` never deletes the
  copy a tarball ships. It is in `.gitignore`; never commit it.
- Editing only `Makefile.am` needs just `make`; adding/removing a source
  file also only needs `make` (it regenerates the `Makefile`). You only
  need the full `autogen.pl && configure` if you touch `configure.ac` /
  `config/*.m4`.

## Testing

Unit tests live in [`test/unit/util`](../../test/unit/util) and are wired
into `make check`. Each is a standalone `main()` that links
`libpmix.la`, runs a set of `report(name, passed)` assertions, prints a
pass/fail tally, and returns non-zero on any failure. To add one:

1. Write `util_<thing>.c` following the existing pattern (copyright
   header, `report()` helper, `PMIX_HIDE_UNUSED_PARAMS(argc, argv)`).
2. Add it to `check_PROGRAMS`, `TESTS`, a `*_SOURCES/_LDFLAGS/_LDADD`
   block, and the `clean-local` list in `test/unit/util/Makefile.am`.
3. Add the binary name to `test/unit/util/.gitignore`.
4. `make check` from `test/unit/util`.

**Prefer testing the pure leaf functions** — they need no server. A few
helpers (`pmix_hash`) need `PMIx_server_init` because they copy values
through the `bfrops` MCA framework (`util_hash.c` shows the pattern).
Things that need real OS resources (pty, tty, shmem, `getid`, `few`) are
integration-style; only the arithmetic/parsing parts (`pad_to_page`,
`pmix_alfg` determinism) are unit-friendly. Where a helper's whole job is
to read something the platform supplies, consider giving it a way to be
handed that something instead — `pmix_vmem_find_hole_in_map()` is the
model, and it turned a test that skipped itself on macOS into one that
covers every arm of the scan on both platforms.

Current coverage includes: `argv`, `alfg`, `basename`, `cmd_line`,
`context_fns`, `environ`, `error`, `fd`, `few`, `hash` (incl. a mixed-qualifier
regression), `if` (the tuple parser), `name_fns` (incl. special-rank
compare), `net`, `os_dirpath`, `os_path`, `output`, `parse_options`
(incl. the bare-`-` crash regression), `path`, `printf`, `show_help`,
`string_copy`, `vmem` (the placement rules against maps the test writes,
plus the reserve/restore round trip where there is a `/proc` to scan),
`timings` (which runs its real cases only in an
`--enable-pmix-timing` build), `getcwd`, `getid`, `keyval`, `pty` (the
controlling-terminal regression), `tty` (the
raw/restore round trip, and the orphaned-process-group probe that makes
`tcsetattr` fail), `shmem` (the
symlink/stale-file halves of the create, and the reference-count
lifetime), `show_help` (the `#include` parser and the termination
flush).

## Fixed defects (July 2026 review)

A deep review of this directory fixed the following, each landed as its
own commit. Recorded so they are not re-introduced by a future edit.

- **`pmix_hash.c` qualifier array — wrong index.** When
  the info array mixes non-qualifier and qualifier entries, the store
  loop wrote `qarray[n].index` (loop var, indexing all infos) instead of
  `qarray[m].index` (compacted qualifier counter) — an out-of-bounds
  write past the `m`-element array, leaving the real slot's index
  uninitialized so qualified fetches silently failed to match. Also
  `calloc` the array so an error-path `erase_qualifiers()` never releases
  an uninitialized `value` pointer. Regression test: `util_hash.c`.
- **`pmix_if.c` tuple parsing.** `pmix_iftupletoaddr` swallowed a
  malformed dotted netmask (the error rc was overwritten by the network
  parse — now returns immediately); rejected valid `/0` and `/32`
  prefixes and did a shift-by-32 (UB) — now accepts `0..32` with a
  guarded shift; `parse_ipv4_dots` accepted octets that wrap a `uint32_t`
  — now range-checks before truncating; `isalpha()` was called on a
  possibly-negative `char` — now cast to `unsigned char`; `pmix_ifindextomask`
  did an unclamped `memcpy(length)` — now `MIN`-clamped like its siblings.
  Regression test: `util_if.c`.
- **`pmix_fd.c`.** `pmix_fd_get_peer_name` used a bare `struct sockaddr`
  (16 bytes) for an IPv6 peer → truncated address + out-of-bounds stack
  read; now uses `struct sockaddr_storage`. `pmix_close_open_file_descriptors`
  tested `__OSX__` (never defined) instead of `__APPLE__`, so macOS
  always took the slow O(fdmax) close path.
- **`pmix_path.c`.** `pmix_find_absolute_path` `free()`d the caller's
  `app_name` when `realpath` failed on an already-absolute input (the
  success path guards this; the failure path did not).
- **`pmix_name_fns.c`.** `pmix_util_compare_proc` returned
  `a->rank - b->rank` on `uint32_t` ranks — the mod-2³² result has the
  wrong sign when ranks differ by more than `INT_MAX`, mis-ordering sorts
  that mix normal ranks with the special top-of-range ranks
  (`PMIX_RANK_WILDCARD`, `…UNDEF`). Now an explicit three-way compare.
  Regression test: `util_name_fns.c`.
- **`pmix_environ.c`.** `pmix_home_directory` dereferenced a NULL
  `getpwuid()` result (reachable in a container whose passwd lacks the
  UID, with `HOME` unset); now NULL-checked. `pmix_util_harvest_envars`
  indexed `var[len-1]` without guarding an empty include/exclude var
  (`size_t` underflow → OOB read); both loops now guard `0 < len`.
- **`pmix_parse_options.c`.** `pmix_util_parse_range_options` dereferenced
  a NULL `r2[0]` on a bare `"-"` token (`PMIx_Argv_split("-", '-')`
  returns NULL); reachable from user port-range strings. Now guarded.
  Regression test: `util_parse_options.c`.
- **`pmix_show_help.c`.** `pmix_show_accumulated_duplicates` leaked the
  two `pmix_asprintf`'d `tmp` buffers on every duplicate-help flush
  (`local_delivery` copies the message, it does not take ownership).
- **`pmix_output.c`.** `make_string` indexed `[len-1]` on an empty
  formatted string (`SIZE_MAX` read); now guards `0 == len`.
  `pmix_output_init` returned `PMIX_ERR_NOMEM` (truthy) from a `bool`
  function on `asprintf` failure — reported success; now `false`.
- **`pmix_timings.c`.** Both output paths did
  `snprintf(buf, PMIX_TIMING_STR_LEN, "%s%s", buf, line)` — aliasing
  `buf` as both source and destination (UB) and capping the buffer at
  1024 rather than the size it was allocated for. Now appends at the
  current end with the real remaining capacity. (`--enable-pmix-timing`
  only.)
- **`pmix_pty.c`.** The `PMIX_ENABLE_PTY_SUPPORT == 0` stubs had a missing
  semicolon and signatures that disagreed with the header (`pmix_ptymopen`
  dropped `maxlen`; `pmix_forkpty` had extra/concrete params), and the
  hand-rolled `pmix_openpty` fallback called `pmix_ptymopen(line)` without
  `maxlen` and used `pmix_string_copy` without including its header —
  compile failures in those (CI-unexercised) build configs. Those stubs
  did **not** build afterwards either — see
  [`pmix_pty`](#pmix_pty--a-helper-that-must-not-take-a-terminal-for-itself)
  above; compile-check every arm rather than trusting this entry. The
  fallback and both helpers have since been removed.
- **`pmix_keyval_parse.c`.** `isspace()` on a possibly-negative `char`
  (project portability rule) → cast to `unsigned char`; `trim_name`'s
  suffix back-scan could step before the buffer on an all-whitespace
  value → now bounded at `buffer`. Both functions have since been
  replaced along with the flex scanner; see
  [`pmix_keyval_parse`](#pmix_keyval_parse--the-mca-parameter-file).
- **`pmix_shmem.c`.** `pmix_shmem_segment_create` sized the backing store
  as `pad_to_page(size + sizeof(header))`, but the data region starts a
  full page in (`data_addr_from_base` rounds the header up to a page), so
  for any non-page-multiple `size` the tail of the requested range fell
  past the end of the mapping. Now `pad_to_page(header) + pad_to_page(size)`.
  Masked today only because the sole caller pre-pads to a page multiple.

A second pass then cleared the remaining latent/robustness items:

- **`pmix_show_help.c` `get_content` `#include` parser.** The
  `project == NULL` first branch mis-parsed an `#include#FILE#TOPIC` line
  (`strrchr` re-found the same `#`, never NUL-terminated, so `file == topic`).
  Now strdups the line and parses each `#`-delimited field like the second
  (correct) branch, defaulting the project to `pmix`. Unreachable today (no
  `help-*.txt` uses `#include`) but now correct if one does.
- **`pmix_path.c`.** `pmix_path_df` checked the sign of `f_bavail` after
  truncating it to `int` (could report 0 free on a large filesystem) — now
  uses an `int64_t` sign test. `pmix_path_nfs` set `*fstype` on false
  returns (a leak, against its "valid only if true" contract) and never
  NULL-checked the pointer — now sets it only on the true path, guarded.
  `pmix_path_findv` leaked the partial `dirv` on a `strdup` OOM — now frees it.
- **`pmix_output.c`.** `open_file` assembled the filename with an unbounded
  `strcat` chain into a `PMIX_PATH_MAX` buffer — now a single bounded
  `snprintf`. `pmix_output_reopen_all` called `gethostname` without
  guaranteeing NUL termination — now matches the init path.
- **`pmix_environ.c`.** The include/exclude matcher treated a trailing `*`
  as a wildcard but matched every entry as a prefix regardless, so `"PATH"`
  also matched `"PATHFINDER"`. Now a bare name is an exact match (bounded at
  the `=`/NUL) and only a trailing `*` prefix-matches — matching the
  documented `"OMPI_*,OPAL_*"` convention. The exclusion loop also now skips
  non-`PMIX_ENVAR` kvals before reading `data.envar`.
- **OOM robustness / doc drift.** `pmix_os_path`, `pmix_os_dirpath_create`,
  `pmix_path_findv`, and the `pmix_name_fns` TSD allocator now NULL-check
  their allocations (the last unwinds partially-allocated buffers).
  `pmix_getcwd` also NULL-checks `pmix_basename` before copying; its header
  referenced a nonexistent `PMIX_ERR_TEMP_OUT_OF_RESOURCE` — the doc was
  corrected to the real `PMIX_ERR_OUT_OF_RESOURCE`. `pmix_os_dirpath_destroy`
  now returns `PMIX_ERR_NOT_FOUND` (not `PMIX_ERROR`) for a missing
  directory, per its header.
- **`pmix_printf.c`.** The `!HAVE_VASPRINTF` fallback `guess_strlen` read
  `double`/`long` varargs via `va_arg(ap, int)` — corrected to the real
  types. That function has since been replaced outright; see
  [`pmix_printf`](#pmix_printf--two-implementations-only-one-of-which-you-compile)
  above for what it now guarantees.
- **`pmix_tty.c`.** `pmix_settermios` verified a set via a full-struct
  `memcmp` of `struct termios` (padding / canonicalized fields → spurious
  failures) — now compares the individual POSIX fields (`c_iflag`,
  `c_oflag`, `c_cflag`, `c_lflag`, `c_cc`), with the driver-maintained
  status bits masked out of `c_lflag`; see
  [`pmix_tty`](#pmix_tty--verifying-a-set-that-the-driver-only-half-made)
  for why the field compare on its own was still not enough.

## Known issue left as-is (by design)

- **`pmix_alfg.c`.** `pmix_srand(buff, seed)` also copies the seeded state
  into the file-static `alfg_buffer` that `pmix_random()` reads. This looks
  like a footgun (two callers seeding their own buffers stomp the shared
  global), but it is the *only* way to seed `pmix_random`'s global — and
  `util_alfg.c` deliberately tests that `pmix_srand` + `pmix_random` is
  deterministic. It is left unchanged: `pmix_random` is unused in-tree and
  the two real `pmix_srand` callers (`pnet/tcp`, `pnet/opa`) use their own
  buffers and never call `pmix_random`, so the "last writer wins" hazard
  is not actually reachable. Do not "fix" it by dropping the global copy
  without also giving `pmix_random` another way to be seeded.

## When in doubt

- These are leaf utilities — match the surrounding function's style and
  keep them free of hidden global state and thread-shifts.
- Prefer a `make check`-able pure unit test over a manual check; the
  `test/unit/util` harness makes it cheap.
- A plain `make` regenerates `pmix_show_help_content.c` in a git clone;
  in a tarball, delete it and rebuild after touching any help text.
- Don't hand-edit generated files (`pmix_show_help_content.c`).
