/* Searching a file with several threads must find what one thread finds, and
 * only blocks that are really there. */

#include "zsglobal.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rcksum.h"

#define BLOCK 2048
/* Several of the pieces the threads take, so that matches cross their edges. */
#define BLOCKS 8192

static void fill(unsigned char *p, size_t n, uint64_t x) {
    size_t i;
    for (i = 0; i < n; i++) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        p[i] = (unsigned char) (x >> 56);
    }
}

/* Returns the number of blocks still missing, or -1 if a block said to be
 * known does not hold what the target holds there. */
static int search(const unsigned char *target, FILE *old, int threads) {
    struct rcksum_state *z = rcksum_init(BLOCKS, BLOCK, 4, 16, 2, NULL);
    unsigned char data[BLOCK];
    int count = 0, next = 0, r, i, todo;
    zs_blockid *needed;

    for (i = 0; i < BLOCKS; i++) {
        unsigned char sum[CHECKSUM_SIZE];
        rcksum_calc_checksum(sum, target + (size_t) i * BLOCK, BLOCK);
        rcksum_add_target_block(z, i,
                rcksum_calc_rsum_block(target + (size_t) i * BLOCK, BLOCK), sum);
    }
    rcksum_set_threads(z, threads);
    rewind(old);
    rcksum_submit_source_file(z, old, 0);
    todo = rcksum_blocks_todo(z);

    needed = rcksum_needed_block_ranges(z, &count, 0, BLOCKS);
    for (r = 0; r <= count && todo >= 0; r++) {
        int end = r < count ? needed[2 * r] : BLOCKS;
        for (i = next; i < end; i++) {
            if (rcksum_read_known_data(z, data, (off_t) i * BLOCK, BLOCK) != BLOCK
                || memcmp(data, target + (size_t) i * BLOCK, BLOCK) != 0) {
                todo = -1;
                break;
            }
        }
        next = r < count ? needed[2 * r + 1] : BLOCKS;
    }
    free(needed);
    rcksum_end(z);
    return todo;
}

int main(void) {
    size_t size = (size_t) BLOCKS * BLOCK;
    unsigned char *target = malloc(size);
    unsigned char junk[123457];
    FILE *old = tmpfile();
    int alone, together;

    fill(target, size, 1);
    /* Runs of equal blocks, as images have them. */
    memset(target + 100 * BLOCK, 0, 50 * BLOCK);
    memset(target + 5000 * BLOCK, 0, 50 * BLOCK);

    /* The old file: the halves swapped, everything moved off the block grid,
     * and a stretch only the old version has. */
    fill(junk, sizeof(junk), 2);
    fwrite(junk, 1, 77, old);
    fwrite(target + size / 2, 1, size / 2, old);
    fwrite(junk, 1, sizeof(junk), old);
    fwrite(target, 1, size / 2, old);
    fflush(old);

    alone = search(target, old, 1);
    together = search(target, old, 8);
    printf("missing blocks: %d with one thread, %d with eight\n", alone, together);
    fclose(old);
    free(target);
    return alone >= 0 && alone < 32 && together >= 0 && together <= alone + 8
           ? 0 : 1;
}
