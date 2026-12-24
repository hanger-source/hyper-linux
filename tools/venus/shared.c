// Shared storage for the Venus command rings and host-visible Vulkan allocations.
// tmpfile supplies an anonymous regular file that hl can share over SCM_RIGHTS.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include "vtest_shm.h"

int hl_shared_fd(uint64_t size);

int hl_shared_fd(uint64_t size)
{
    if (!size || size > INT64_MAX)
        return -EINVAL;
    FILE *file = tmpfile();
    if (!file)
        return -errno;
    int fd = fcntl(fileno(file), F_DUPFD_CLOEXEC, 3);
    int error = errno;
    fclose(file);
    if (fd < 0)
        return -error;
    if (ftruncate(fd, (off_t)size)) {
        error = errno;
        close(fd);
        return -error;
    }
    return fd;
}

int vtest_new_shm(uint32_t handle, size_t size)
{
    (void)handle;
    return hl_shared_fd(size);
}

int vtest_shm_check(void)
{
    int fd = hl_shared_fd(1);
    if (fd < 0)
        return 0;
    close(fd);
    return 1;
}
