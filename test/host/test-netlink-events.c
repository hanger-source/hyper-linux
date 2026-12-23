/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Exercise the production translator with a real, read-only Darwin IF list.
 * clang -O2 -Isrc -I_build -Wl,-dead_strip test/host/test-netlink-events.c \
 *       -o _build/test-netlink-events-host
 * Unused guest dispatch entrypoints are removed by the native linker. */
#include "../../src/netlink.c"
#include <sys/sysctl.h>
#include <assert.h>

void hl_trace(uint32_t category, const char *format, ...) {
    (void)category; (void)format;
}
int64_t linux_errno(void) { return -LINUX_EIO; }

int main(void) {
    int mib[] = {CTL_NET, PF_ROUTE, 0, AF_UNSPEC, NET_RT_IFLIST, 0};
    size_t size = 0;
    assert(sysctl(mib, 6, NULL, &size, NULL, 0) == 0);
    unsigned char *snapshot = malloc(size);
    assert(snapshot && sysctl(mib, 6, snapshot, &size, NULL, 0) == 0);
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
    nl_control_t control = {.groups = NL_GROUPS};
    nl_state_t state = {.peer = pair[1], .control = &control};
    unsigned int links = 0, addresses = 0;
    for (size_t offset = 0; offset < size;) {
        uint16_t length;
        assert(size - offset >= sizeof(length));
        memcpy(&length, snapshot + offset, sizeof(length));
        assert(length >= 4 && length <= size - offset);
        unsigned char type = snapshot[offset + 3];
        assert(route_event(&state, snapshot + offset, length) == 0);
        if (type == RTM_IFINFO || type == RTM_NEWADDR) {
            unsigned char packet[2048]; uint32_t group = 0;
            ssize_t bytes = receive_packet(&state, pair[0], packet, MSG_DONTWAIT, &group);
            assert(bytes >= (ssize_t)sizeof(nl_header_t));
            nl_header_t header;
            memcpy(&header, packet, sizeof(header));
            assert(header.length == (uint32_t)bytes && !header.flags &&
                   !header.sequence && !header.pid);
            unsigned int index;
            memcpy(&index, packet + sizeof(header) + 4, sizeof(index));
            assert(index > 0);
            if (type == RTM_IFINFO) {
                assert(header.type == 16 && group == 1); links++;
            } else {
                assert(header.type == 20 && (group == 0x10 || group == 0x100));
                /* The same native address frame is also valid for removal. */
                snapshot[offset + 3] = RTM_DELADDR;
                assert(route_event(&state, snapshot + offset, length) == 0);
                assert(receive_packet(&state, pair[0], packet, MSG_DONTWAIT,
                                      &group) == bytes);
                memcpy(&header, packet, sizeof(header));
                assert(header.type == 21 && !header.flags && !header.sequence);
                addresses++;
            }
            atomic_store(&control.groups, 0);
            assert(route_event(&state, snapshot + offset, length) == 0);
            assert(recv(pair[0], packet, sizeof(packet), MSG_DONTWAIT) == -1 &&
                   errno == EAGAIN);
            atomic_store(&control.groups, NL_GROUPS);
        }
        offset += length;
    }
    assert(links && addresses);
    unsigned char malformed[] = {4, 0, RTM_VERSION, RTM_IFINFO};
    /* Short/unknown messages must never manufacture a notification. */
    assert(route_event(&state, malformed, sizeof(malformed)) == 0);
    free(snapshot); close(pair[0]); close(pair[1]);
    printf("Native IF-list translation passed: %u links, %u addresses; "
           "deletion and subscription filtering checked\n", links, addresses);
    return 0;
}
