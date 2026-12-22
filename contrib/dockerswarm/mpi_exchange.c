/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* Every rank exchanges a message with every other rank and checks what it
 * received.  Driven by run-mpi-tests.sh.
 *
 * The exchange is explicit point to point rather than MPI_Alltoall, which may
 * reach only about log2(N) partners.  Open MPI resolves a peer the first time
 * it communicates with it, so this is what makes every rank retrieve the
 * endpoint information of every other rank through PMIx.
 */

#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COUNT 1024

static int expected(int from, int to, int k)
{
    return from * 1000003 + to * 1009 + k;
}

int main(int argc, char **argv)
{
    int rank, size, len, n = 0, bad = 0, total = 0, nodes = 0;
    int *sbuf, *rbuf;
    char name[MPI_MAX_PROCESSOR_NAME] = {0};
    char *names;
    MPI_Request *req;

    MPI_Init(&argc, &argv);
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &size);
    MPI_Get_processor_name(name, &len);

    sbuf = malloc((size_t) size * COUNT * sizeof(int));
    rbuf = malloc((size_t) size * COUNT * sizeof(int));
    req = malloc(2 * (size_t) size * sizeof(MPI_Request));
    names = malloc((size_t) size * MPI_MAX_PROCESSOR_NAME);
    if (NULL == sbuf || NULL == rbuf || NULL == req || NULL == names) {
        fprintf(stderr, "rank %d: out of memory\n", rank);
        MPI_Abort(MPI_COMM_WORLD, 1);
    }

    for (int i = 0; i < size; i++) {
        for (int k = 0; k < COUNT; k++) {
            sbuf[i * COUNT + k] = expected(rank, i, k);
            rbuf[i * COUNT + k] = -1;
        }
    }
    for (int i = 0; i < size; i++) {
        if (i == rank) {
            continue;
        }
        MPI_Irecv(&rbuf[i * COUNT], COUNT, MPI_INT, i, 10, MPI_COMM_WORLD, &req[n++]);
        MPI_Isend(&sbuf[i * COUNT], COUNT, MPI_INT, i, 10, MPI_COMM_WORLD, &req[n++]);
    }
    MPI_Waitall(n, req, MPI_STATUSES_IGNORE);

    for (int i = 0; i < size; i++) {
        if (i == rank) {
            continue;
        }
        for (int k = 0; k < COUNT; k++) {
            if (expected(i, rank, k) != rbuf[i * COUNT + k]) {
                fprintf(stderr, "rank %d: wrong data from rank %d at %d\n", rank, i, k);
                ++bad;
                break;
            }
        }
    }

    MPI_Allreduce(&bad, &total, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
    MPI_Gather(name, MPI_MAX_PROCESSOR_NAME, MPI_CHAR, names, MPI_MAX_PROCESSOR_NAME,
               MPI_CHAR, 0, MPI_COMM_WORLD);
    if (0 == rank) {
        for (int i = 0; i < size; i++) {
            int seen = 0;
            for (int j = 0; j < i && !seen; j++) {
                seen = (0 == strcmp(&names[i * MPI_MAX_PROCESSOR_NAME],
                                    &names[j * MPI_MAX_PROCESSOR_NAME]));
            }
            nodes += !seen;
        }
        printf("EXCHANGE %s ranks=%d nodes=%d errors=%d\n", 0 == total ? "OK" : "BAD",
               size, nodes, total);
        fflush(stdout);
    }

    free(sbuf);
    free(rbuf);
    free(req);
    free(names);
    MPI_Finalize();
    return 0 == total ? 0 : 1;
}
