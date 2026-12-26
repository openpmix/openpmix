/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * A tool and the output files of the jobs it is sent the output of.
 *
 * The files a tool names for a job it spawns are written by the tool, and
 * their names go no further than the tool. What this checks is what the
 * tool then writes, and where:
 *
 *   - processes given one name (PMIX_IOF_FILE_PATTERN, with nothing in the
 *     name that tells them apart) share the file: every line of every one
 *     is in it, and what one of them wrote is not lost when another opens
 *     it after the first has closed it;
 *   - a job that names no files, spawned by one that has them, is written
 *     to the same names with its own job in them - and to the same file
 *     when the name is used as it is given - in place of the terminal;
 *   - a job that names its own files has only those;
 *   - a channel whose forwarding was turned off goes to the files and
 *     never to the terminal, even where a copy was asked for;
 *   - %h is the host the process runs on, which for a job the tool did not
 *     spawn is what its server said with the first of the process's output;
 *   - output that arrives before the spawn reply reaches the files however
 *     much of it there is, and whatever else is spawned meanwhile;
 *   - a last line with no newline is written when the job ends, or when the
 *     tool finalizes;
 *   - there can be more files than the tool may have open.
 *
 * Like test/unit/iof_jobdirs_tool.c, which this follows, it comes up as a
 * tool and drives pmix_iof_write_output() on the progress thread, reading
 * what reaches a pipe standing in for stdout.
 */

#include "src/include/pmix_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "include/pmix.h"
#include "include/pmix_tool.h"

#include "src/common/pmix_iof.h"
#include "src/common/pmix_iof_writer.h"
#include "src/include/pmix_globals.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_os_dirpath.h"

#include "user_work.h"

#define BUFSIZE 8192

static FILE *out = NULL; /* the real stdout, saved before we take it */
static int rfd = -1;     /* read end of the pipe standing in for stdout */
static int failures = 0;
static char dir[256];

static void report(const char *what, bool pass)
{
    fprintf(out, "%-70s : %s\n", what, pass ? "PASS" : "FAIL");
    fflush(out);
    if (!pass) {
        ++failures;
    }
}

/* Everything below runs on the progress thread, which owns the namespace
 * list */
typedef enum {
    OP_WRITE,
    OP_TOLD,
    OP_REPLY,
    OP_BEGIN,
    OP_END,
    OP_LIMIT,
    OP_ENDED,
    OP_NOP
} op_t;

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    op_t op;
    const char *nspace;
    pmix_rank_t rank;
    pmix_iof_channel_t channel;
    const char *data;
    pmix_info_t *info;
    size_t ninfo;
    pmix_iof_flags_t flags;
} req_t;

static void do_op(int sd, short args, void *cbdata)
{
    req_t *r = (req_t *) cbdata;
    pmix_byte_object_t bo;
    pmix_namespace_t *nptr = NULL, *ns;
    pmix_proc_t src;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    switch (r->op) {
    case OP_WRITE:
        PMIX_LOAD_PROCID(&src, r->nspace, r->rank);
        bo.bytes = (char *) r->data;
        bo.size = (NULL == r->data) ? 0 : strlen(r->data);
        (void) pmix_iof_write_output(&src, r->channel, &bo);
        break;
    case OP_TOLD:
        /* what the tool's receive handler does with each chunk */
        PMIX_LOAD_PROCID(&src, r->nspace, r->rank);
        pmix_iof_record_job_directives(&src, r->info, r->ninfo);
        pmix_iof_record_forwarded_files(&src, r->info, r->ninfo);
        pmix_iof_record_source_host(&src, r->info, r->ninfo);
        break;
    case OP_REPLY:
        /* what the reply to a spawn of ours does */
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            if (0 == strcmp(ns->nspace, r->nspace)) {
                nptr = ns;
                break;
            }
        }
        if (NULL == nptr) {
            nptr = PMIX_NEW(pmix_namespace_t);
            nptr->nspace = strdup(r->nspace);
            pmix_list_append(&pmix_globals.nspaces, &nptr->super);
        }
        memcpy(&nptr->iof_flags, &r->flags, sizeof(pmix_iof_flags_t));
        pmix_iof_release_pending(r->nspace);
        break;
    case OP_BEGIN:
        /* what issuing one does */
        memcpy(&pmix_globals.spawn_iof_flags, &r->flags, sizeof(pmix_iof_flags_t));
        pmix_globals.spawn_iof_flags.file = NULL;
        pmix_globals.spawn_iof_flags.directory = NULL;
        pmix_iof_spawn_begin(r->flags.files_kept);
        break;
    case OP_END:
        pmix_iof_spawn_end(r->flags.files_kept);
        break;
    case OP_LIMIT:
        pmix_globals.iof_pending_limit = 8;
        break;
    case OP_ENDED:
        pmix_iof_job_ended(r->nspace);
        break;
    case OP_NOP:
        break;
    }
    PMIX_WAKEUP_THREAD(&r->lock);
}

static void run_op(req_t *r)
{
    PMIX_CONSTRUCT_LOCK(&r->lock);
    PMIX_THREADSHIFT(r, do_op);
    PMIX_WAIT_THREAD(&r->lock);
    PMIX_DESTRUCT_LOCK(&r->lock);
}

static void simple_op(op_t op)
{
    req_t r;

    memset(&r, 0, sizeof(r));
    r.op = op;
    run_op(&r);
}

static void emit(const char *nspace, pmix_rank_t rank, pmix_iof_channel_t channel,
                 const char *data)
{
    req_t r;

    memset(&r, 0, sizeof(r));
    r.op = OP_WRITE;
    r.nspace = nspace;
    r.rank = rank;
    r.channel = channel;
    r.data = data;
    run_op(&r);
}

static void emit_out(const char *nspace, pmix_rank_t rank, const char *data)
{
    emit(nspace, rank, PMIX_FWD_STDOUT_CHANNEL, data);
}

/* The flags of a spawn of ours that named a file under our directory */
static void file_flags(pmix_iof_flags_t *flags, const char *name, bool pattern)
{
    char path[512];

    pmix_iof_init_flags(flags);
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    flags->file = strdup(path);
    flags->pattern = pattern;
    flags->set = true;
    flags->local_output = true;
    flags->local_output_given = true;
    flags->files_kept = true;
}

static void reply(const char *nspace, pmix_iof_flags_t *flags)
{
    req_t r;

    memset(&r, 0, sizeof(r));
    r.op = OP_REPLY;
    r.nspace = nspace;
    memcpy(&r.flags, flags, sizeof(pmix_iof_flags_t));
    run_op(&r);
}

static void told(const char *nspace, pmix_rank_t rank, pmix_info_t *info, size_t ninfo)
{
    req_t r;

    memset(&r, 0, sizeof(r));
    r.op = OP_TOLD;
    r.nspace = nspace;
    r.rank = rank;
    r.info = info;
    r.ninfo = ninfo;
    run_op(&r);
}

/* our server says that "nspace", a job of "size" processes, was spawned by a
 * process of "parent" */
static void told_parent_size(const char *nspace, const char *parent, uint32_t size)
{
    pmix_info_t msg, *arr = PMIx_Info_create(2);
    pmix_data_array_t darray;
    pmix_proc_t pproc;

    PMIX_LOAD_PROCID(&pproc, parent, 0);
    PMIX_INFO_LOAD(&arr[0], PMIX_PARENT_ID, &pproc, PMIX_PROC);
    PMIX_INFO_LOAD(&arr[1], PMIX_JOB_SIZE, &size, PMIX_UINT32);
    darray.type = PMIX_INFO;
    darray.size = 2;
    darray.array = arr;
    PMIX_INFO_LOAD(&msg, PMIX_IOF_JOB_DIRECTIVES, &darray, PMIX_DATA_ARRAY);
    PMIx_Info_free(arr, 2);
    told(nspace, 0, &msg, 1);
    PMIX_INFO_DESTRUCT(&msg);
}

static void told_parent(const char *nspace, const char *parent)
{
    told_parent_size(nspace, parent, 1);
}

/* All that has been given to the files is in them */
static void settle(void)
{
    simple_op(OP_NOP);
    pmix_test_user_work_wait();
    simple_op(OP_NOP);
}

static size_t contents(const char *name, char *buf)
{
    char path[512];
    ssize_t n;
    int fd;

    buf[0] = '\0';
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    fd = open(path, O_RDONLY);
    if (0 > fd) {
        return 0;
    }
    n = read(fd, buf, BUFSIZE - 1);
    close(fd);
    if (0 > n) {
        n = 0;
    }
    buf[n] = '\0';
    return (size_t) n;
}

static bool file_is(const char *name, const char *want)
{
    char buf[BUFSIZE];

    contents(name, buf);
    if (0 != strcmp(buf, want)) {
        fprintf(out, "    %s has \"%s\"\n", name, buf);
        return false;
    }
    return true;
}

static bool exists(const char *name)
{
    char path[512];
    struct stat st;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return 0 == stat(path, &st);
}

/* What has reached the terminal since the last time */
static bool terminal_is(const char *want)
{
    char buf[BUFSIZE];
    size_t got = 0;
    ssize_t n;
    int i, quiet = 0;

    /* as long as it takes when something is to come; briefly otherwise */
    for (i = 0; i < 250 && quiet < 10; i++) {
        n = read(rfd, &buf[got], BUFSIZE - 1 - got);
        if (0 < n) {
            got += (size_t) n;
            continue;
        }
        if (got >= strlen(want)) {
            ++quiet;
        }
        usleep(10000);
    }
    buf[got] = '\0';
    if (0 != strcmp(buf, want)) {
        fprintf(out, "    the terminal has \"%s\"\n", buf);
        return false;
    }
    return true;
}

static void test_shared(void)
{
    char buf[BUFSIZE], line[64];
    pmix_iof_flags_t flags;
    pmix_rank_t r;
    int n, missing = 0;

    file_flags(&flags, "one", true);
    reply("if-shared", &flags);
    for (n = 0; n < 5; n++) {
        for (r = 0; r < 4; r++) {
            snprintf(line, sizeof(line), "rank %u line %d\n", (unsigned) r, n);
            emit_out("if-shared", r, line);
        }
    }
    settle();
    contents("one.out", buf);
    for (n = 0; n < 5; n++) {
        for (r = 0; r < 4; r++) {
            snprintf(line, sizeof(line), "rank %u line %d\n", (unsigned) r, n);
            if (NULL == strstr(buf, line)) {
                ++missing;
            }
        }
    }
    report("processes given one file name share the file, and lose nothing", 0 == missing);

    /* each stream of each process ends; one that starts after that adds to
     * the file */
    for (r = 0; r < 4; r++) {
        emit_out("if-shared", r, NULL);
    }
    settle();
    n = (int) contents("one.out", buf);
    emit_out("if-shared", 4, "late\n");
    settle();
    report("and one that starts when the rest have ended adds to it",
           n + 5 == (int) contents("one.out", buf) && NULL != strstr(buf, "late\n") &&
               NULL != strstr(buf, "rank 0 line 0\n"));

    /* a job of its own, given the same name, starts it afresh as ever */
    file_flags(&flags, "one", true);
    reply("if-again", &flags);
    emit_out("if-again", 0, "fresh\n");
    settle();
    report("an unrelated job given the name starts the file again", file_is("one.out", "fresh\n"));
    (void) terminal_is("");
}

static void test_inherited(void)
{
    pmix_iof_flags_t flags;
    pmix_info_t info[2];

    /* a file for each process */
    file_flags(&flags, "foo", false);
    reply("if-p", &flags);
    emit_out("if-p", 0, "parent\n");
    told_parent("if-c", "if-p");
    emit_out("if-c", 0, "child\n");
    emit("if-c", 0, PMIX_FWD_STDERR_CHANNEL, "child-err\n");
    settle();
    report("the parent's file has only the parent's output", file_is("foo.if-p.0.out", "parent\n"));
    report("a child that names no file has its own, with its job in the name",
           file_is("foo.if-c.0.out", "child\n") && file_is("foo.if-c.0.err", "child-err\n"));
    report("and none of it reaches the terminal", terminal_is(""));

    /* ...and its own child */
    told_parent("if-g", "if-c");
    emit_out("if-g", 1, "grand\n");
    settle();
    report("so has a child of that one", file_is("foo.if-g.1.out", "grand\n") && terminal_is(""));

    /* one that says nothing itself is no obstacle */
    told_parent("if-silent", "if-p");
    told_parent("if-g2", "if-silent");
    emit_out("if-g2", 0, "through\n");
    settle();
    report("also through a parent that has written nothing", file_is("foo.if-g2.0.out", "through\n"));

    /* the width of the rank in a name is that of the job's largest */
    told_parent_size("if-wide", "if-p", 12);
    emit_out("if-wide", 3, "three\n");
    settle();
    report("the rank in a child's file names is padded for the child's size",
           file_is("foo.if-wide.03.out", "three\n"));

    /* a directory */
    pmix_iof_init_flags(&flags);
    flags.directory = strdup(dir);
    flags.set = true;
    flags.local_output = true;
    flags.local_output_given = true;
    reply("if-dp", &flags);
    told_parent("if-dc", "if-dp");
    emit_out("if-dc", 0, "in-dir\n");
    settle();
    report("a directory is shared out the same way", file_is("if-dc/rank.0/stdout", "in-dir\n"));

    /* one file for all */
    file_flags(&flags, "all", true);
    reply("if-ap", &flags);
    emit_out("if-ap", 0, "first\n");
    told_parent("if-ac", "if-ap");
    emit_out("if-ac", 0, "second\n");
    emit_out("if-ap", 0, "third\n");
    settle();
    report("a child joins a file whose name is used as it is given",
           file_is("all.out", "first\nsecond\nthird\n") && terminal_is(""));

    /* a copy on the terminal goes for both */
    file_flags(&flags, "copy", false);
    flags.nocopy = false;
    reply("if-cp", &flags);
    told_parent("if-cc", "if-cp");
    emit_out("if-cc", 0, "seen\n");
    settle();
    report("a child is copied to the terminal if its parent is",
           file_is("copy.if-cc.0.out", "seen\n") && terminal_is("seen\n"));

    /* no files at all: the terminal */
    pmix_iof_init_flags(&flags);
    flags.set = true;
    flags.local_output = true;
    reply("if-np", &flags);
    told_parent("if-nc", "if-np");
    emit_out("if-nc", 0, "screen\n");
    report("a child of a job with no files is written to the terminal", terminal_is("screen\n"));

    /* files of its own, which come from the server */
    told_parent("if-own", "if-p");
    {
        char path[512];

        snprintf(path, sizeof(path), "%s/mine", dir);
        PMIX_INFO_LOAD(&info[0], PMIX_IOF_FILE_WRITER, &pmix_globals.myid, PMIX_PROC);
        PMIX_INFO_LOAD(&info[1], PMIX_IOF_OUTPUT_TO_FILE, path, PMIX_STRING);
    }
    told("if-own", 0, info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    emit_out("if-own", 0, "own\n");
    settle();
    report("a child that names files has those and not its parent's",
           file_is("mine.if-own.0.out", "own\n") && !exists("foo.if-own.0.out"));
}

static void test_quiet(void)
{
    pmix_iof_flags_t flags;
    pmix_info_t info[6];
    char path[512];
    bool yes = true, no = false;
    size_t n;

    file_flags(&flags, "quiet", false);
    flags.nocopy = false;
    flags.quiet = PMIX_FWD_STDOUT_CHANNEL;
    reply("if-q", &flags);
    emit_out("if-q", 0, "to the file\n");
    settle();
    report("a channel that is not forwarded goes to the file and not the terminal",
           file_is("quiet.if-q.0.out", "to the file\n") && terminal_is(""));

    snprintf(path, sizeof(path), "%s/told", dir);
    PMIX_INFO_LOAD(&info[0], PMIX_IOF_FILE_WRITER, &pmix_globals.myid, PMIX_PROC);
    PMIX_INFO_LOAD(&info[1], PMIX_IOF_OUTPUT_TO_FILE, path, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_IOF_FILE_ONLY, &no, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[3], PMIX_FWD_STDOUT, &yes, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[4], PMIX_FWD_STDERR, &no, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[5], PMIX_FWD_STDDIAG, &no, PMIX_BOOL);
    told("if-qt", 0, info, 6);
    for (n = 0; n < 6; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    emit("if-qt", 0, PMIX_FWD_STDERR_CHANNEL, "err\n");
    settle();
    report("nor does one the server says is for the files alone",
           file_is("told.if-qt.0.err", "err\n") && terminal_is(""));
    emit_out("if-qt", 0, "both\n");
    settle();
    report("while the other is copied as asked",
           file_is("told.if-qt.0.out", "both\n") && terminal_is("both\n"));
}

/* A child that names files of its own, and asks for a copy, has no copy of a
 * channel its parent has for the files alone */
static void test_quiet_child(void)
{
    pmix_iof_flags_t flags;
    pmix_info_t info[3];
    char path[512];
    bool no = false;
    size_t n;

    file_flags(&flags, "qp", false);
    flags.quiet = PMIX_FWD_STDOUT_CHANNEL;
    reply("if-qp", &flags);
    told_parent("if-qc", "if-qp");
    snprintf(path, sizeof(path), "%s/qc", dir);
    PMIX_INFO_LOAD(&info[0], PMIX_IOF_FILE_WRITER, &pmix_globals.myid, PMIX_PROC);
    PMIX_INFO_LOAD(&info[1], PMIX_IOF_OUTPUT_TO_FILE, path, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_IOF_FILE_ONLY, &no, PMIX_BOOL);
    told("if-qc", 0, info, 3);
    for (n = 0; n < 3; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    emit_out("if-qc", 0, "hush\n");
    settle();
    report("a channel that is off for a job is off for one it spawns",
           file_is("qc.if-qc.0.out", "hush\n") && terminal_is(""));
}

static void test_last_line(void)
{
    pmix_iof_flags_t flags;
    req_t r;

    file_flags(&flags, "tail", false);
    reply("if-t", &flags);
    emit_out("if-t", 0, "whole\nno newline");
    memset(&r, 0, sizeof(r));
    r.op = OP_ENDED;
    r.nspace = "if-t";
    run_op(&r);
    settle();
    {
        char buf[BUFSIZE];

        contents("tail.if-t.0.out", buf);
        report("a last line with no newline is written when the job ends",
               0 == strncmp(buf, "whole\nno newline", 16));
    }
    /* checked after the finalize */
    emit_out("if-t", 1, "never ended");
}

/* Far fewer descriptors than files, each written in turn */
static void test_many(void)
{
    char name[64], want[128], line[64];
    pmix_iof_flags_t flags;
    pmix_rank_t r;
    int n, bad = 0;

    pmix_iof_writer_max_open = 3;
    file_flags(&flags, "many", false);
    reply("if-m", &flags);
    for (n = 0; n < 4; n++) {
        for (r = 0; r < 20; r++) {
            snprintf(line, sizeof(line), "%u-%d\n", (unsigned) r, n);
            emit_out("if-m", r, line);
        }
        settle();
    }
    for (r = 0; r < 20; r++) {
        snprintf(name, sizeof(name), "many.if-m.%u.out", (unsigned) r);
        snprintf(want, sizeof(want), "%u-0\n%u-1\n%u-2\n%u-3\n", (unsigned) r, (unsigned) r,
                 (unsigned) r, (unsigned) r);
        if (!file_is(name, want)) {
            ++bad;
        }
    }
    report("more files than may be open are all written, in full", 0 == bad);
    pmix_iof_writer_max_open = 0;
}

/* The rest of the process has all but a few descriptors */
static void test_starved(void)
{
    char name[64], want[64], line[64];
    struct rlimit was, low;
    pmix_iof_flags_t flags;
    pmix_rank_t r;
    int n, bad = 0, nheld = 0, held[256];

    if (0 != getrlimit(RLIMIT_NOFILE, &was)) {
        return;
    }
    low = was;
    low.rlim_cur = 256;
    file_flags(&flags, "few", false);
    reply("if-f", &flags);
    settle();
    if (0 != setrlimit(RLIMIT_NOFILE, &low)) {
        return;
    }
    while (nheld < 256 && 0 <= (held[nheld] = open("/dev/null", O_RDONLY))) {
        ++nheld;
    }
    /* enough for a few files, and to open one by its directories */
    for (n = 0; n < 12 && 0 < nheld; n++) {
        close(held[--nheld]);
    }
    for (n = 0; n < 2; n++) {
        for (r = 0; r < 30; r++) {
            snprintf(line, sizeof(line), "%u-%d\n", (unsigned) r, n);
            emit_out("if-f", r, line);
        }
        settle();
    }
    while (0 < nheld) {
        close(held[--nheld]);
    }
    setrlimit(RLIMIT_NOFILE, &was);
    for (r = 0; r < 30; r++) {
        snprintf(name, sizeof(name), "few.if-f.%u.out", (unsigned) r);
        snprintf(want, sizeof(want), "%u-0\n%u-1\n", (unsigned) r, (unsigned) r);
        if (!file_is(name, want)) {
            ++bad;
        }
    }
    report("...also when the rest of the process has most of the descriptors", 0 == bad);
}

static void test_hostname(void)
{
    pmix_iof_flags_t flags;
    pmix_info_t info;

    file_flags(&flags, "%h-%n-%r", true);
    reply("if-h", &flags);
    PMIX_INFO_LOAD(&info, PMIX_HOSTNAME, "nodeX", PMIX_STRING);
    told_parent("if-hc", "if-h");
    told("if-hc", 0, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    PMIX_INFO_LOAD(&info, PMIX_HOSTNAME, "nodeY", PMIX_STRING);
    told("if-hc", 1, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    emit_out("if-hc", 0, "on X\n");
    emit_out("if-hc", 1, "on Y\n");
    settle();
    report("%h is the host each process runs on",
           file_is("nodeX-if-hc-0.out", "on X\n") && file_is("nodeY-if-hc-1.out", "on Y\n"));
}

static void test_early(void)
{
    pmix_iof_flags_t flags;
    req_t r;

    simple_op(OP_LIMIT);
    file_flags(&flags, "early", false);
    memset(&r, 0, sizeof(r));
    r.op = OP_BEGIN;
    memcpy(&r.flags, &flags, sizeof(flags));
    run_op(&r);
    /* another spawn, that names no files */
    pmix_iof_init_flags(&r.flags);
    r.flags.set = true;
    r.flags.tag = true;
    run_op(&r);
    emit_out("if-e", 0, "more than the limit allows\n");
    emit_out("if-e", 0, "and more\n");
    reply("if-e", &flags);
    r.op = OP_END;
    run_op(&r);
    r.flags.files_kept = true;
    run_op(&r);
    settle();
    report("output that comes before the spawn reply reaches the files",
           file_is("early.if-e.0.out", "more than the limit allows\nand more\n") &&
               terminal_is(""));
}

static int capture(int fd)
{
    int pipefd[2];

    if (0 != pipe(pipefd) || 0 > dup2(pipefd[1], fd)) {
        fprintf(out, "capture failed: %s\n", strerror(errno));
        return -1;
    }
    close(pipefd[1]);
    if (0 > fcntl(pipefd[0], F_SETFL, O_NONBLOCK)) {
        return -1;
    }
    return pipefd[0];
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_info_t tinfo;
    pmix_proc_t myproc;
    const char *tmp = getenv("TMPDIR");
    int savedout;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fflush(stdout);
    savedout = dup(fileno(stdout));
    if (0 > savedout || NULL == (out = fdopen(savedout, "w"))) {
        fprintf(stderr, "could not keep stdout: %s\n", strerror(errno));
        return 1;
    }
    fprintf(out, "\n=== PMIx output files (tool) unit test ===\n\n");
    fflush(out);
    snprintf(dir, sizeof(dir), "%s/iof_files.XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
    if (NULL == mkdtemp(dir)) {
        fprintf(out, "mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    /* the shared sinks are built on fd 1 and fd 2 during init */
    rfd = capture(fileno(stdout));
    if (0 > rfd) {
        return 1;
    }
    PMIX_INFO_LOAD(&tinfo, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    rc = PMIx_tool_init(&myproc, &tinfo, 1);
    PMIX_INFO_DESTRUCT(&tinfo);
    if (PMIX_SUCCESS != rc) {
        fprintf(out, "PMIx_tool_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    test_shared();
    test_inherited();
    test_quiet();
    test_quiet_child();
    test_hostname();
    test_many();
    test_starved();
    test_early();
    test_last_line();

    PMIx_tool_finalize();
    {
        char buf[BUFSIZE];

        contents("tail.if-t.1.out", buf);
        report("...or when the tool finalizes", 0 == strncmp(buf, "never ended", 11));
    }
    (void) pmix_os_dirpath_destroy(dir, true, NULL);

    fprintf(out, "\n%s\n\n", (0 == failures) ? "All tests passed" : "FAILURES");
    fclose(out);
    return (0 == failures) ? 0 : 1;
}
