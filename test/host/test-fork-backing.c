/* Modified by hanger-source on 2026-12-24 for Linux App on HL. */
/* Check APFS snapshots of live, unlinked MAP_SHARED guest backing. */
#include "guest.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <unistd.h>

static void check_backing(uint64_t size) {
    guest_t g = { .guest_size = size, .mmap_limit = size - GUEST_TOP_RESERVE };
    volatile unsigned char *ram = guest_create_backing(size, &g.shm_fd);
    assert(ram != MAP_FAILED);
    size_t page = (size_t)getpagesize();
    uint64_t split = g.mmap_limit;
    ram[0] = 12;
    ram[size - 1] = 34;
    ram[split - page - 1] = 56;
    ram[split - 1] = 78;
    ram[split] = 90;
    ram[split + page] = 123;

    char directory[] = "/tmp/hl-backing-clone-XXXXXX";
    assert(mkdtemp(directory));
    int dirfd = open(directory, O_RDONLY | O_DIRECTORY);
    assert(dirfd >= 0);
    assert(fclonefileat(g.shm_fd, dirfd, "memory", 0) == 0);
    int clone = openat(dirfd, "memory", O_RDWR);
    assert(clone >= 0);
    unlinkat(dirfd, "memory", 0);
    close(dirfd);
    rmdir(directory);
    /* File endpoints are adjacent in the guest. Discarding across that
     * boundary must keep both neighbours and the independent clone intact. */
    volatile unsigned char *snapshot = mmap(NULL, size, PROT_READ | PROT_WRITE,
                                            MAP_SHARED, clone, 0);
    assert(snapshot != MAP_FAILED);
    assert(snapshot[size - 1] == 78 && snapshot[0] == 90);
    assert(guest_punch_backing(&g, split - page, 2 * page) == 0);
    assert(ram[split - 1] == 0 && ram[split] == 0);
    assert(ram[split - page - 1] == 56 && ram[split + page] == 123);
    assert(ram[0] == 12 && ram[size - 1] == 34);
    assert(snapshot[size - 1] == 78 && snapshot[0] == 90);
    snapshot[page] = 42;
    assert(ram[split + page] == 123);
    munmap((void *)ram, size);
    munmap((void *)snapshot, size);
    close(g.shm_fd);
    close(clone);
}

int main(void) {
    check_backing(GUEST_MEM_SIZE_36BIT);
    check_backing(GUEST_MEM_SIZE_40BIT);
    puts("fork backing snapshot passed");
}
