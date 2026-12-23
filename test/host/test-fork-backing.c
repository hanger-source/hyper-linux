/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Check APFS snapshots of live, unlinked MAP_SHARED guest backing. */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
    char source[] = "/tmp/hl-backing-test-XXXXXX";
    int fd = mkstemp(source);
    assert(fd >= 0);
    unlink(source);
    size_t size = 1024ULL * 1024 * 1024;
    assert(ftruncate(fd, size) == 0);
    volatile int *original = mmap(NULL, size, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, fd, 0);
    assert(original != MAP_FAILED);
    original[0] = 42;
    original[size / sizeof(int) - 1] = 84;
    char directory[] = "/tmp/hl-backing-clone-XXXXXX";
    assert(mkdtemp(directory));
    int dirfd = open(directory, O_RDONLY | O_DIRECTORY);
    assert(dirfd >= 0);
    assert(fclonefileat(fd, dirfd, "memory", 0) == 0);
    int clone = openat(dirfd, "memory", O_RDWR);
    assert(clone >= 0);
    unlinkat(dirfd, "memory", 0);
    close(dirfd);
    rmdir(directory);
    volatile int *snapshot = mmap(NULL, size, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, clone, 0);
    assert(snapshot != MAP_FAILED);
    assert(snapshot[0] == 42 && snapshot[size / sizeof(int) - 1] == 84);
    original[0] = 99;
    assert(snapshot[0] == 42);
    snapshot[size / sizeof(int) - 1] = 123;
    assert(original[size / sizeof(int) - 1] == 84);
    munmap((void *)original, size);
    munmap((void *)snapshot, size);
    close(fd);
    close(clone);
    puts("fork backing snapshot passed");
}
