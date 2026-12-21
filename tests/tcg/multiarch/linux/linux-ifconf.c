/*
 * SIOCGIFCONF must report EFAULT, not crash, when there is something to
 * write and the guest buffer is unusable.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <net/if.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void)
{
    struct ifconf ifc;
    struct ifreq req[64];
    void *bad;
    int s;

    s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        return EXIT_SUCCESS; /* no IPv4 sockets here */
    }

    /* A NULL buffer asks for the size needed. */
    memset(&ifc, 0, sizeof(ifc));
    assert(ioctl(s, SIOCGIFCONF, &ifc) == 0);
    if (ifc.ifc_len == 0) {
        return EXIT_SUCCESS; /* no IPv4 addresses, nothing to write */
    }

    /* A buffer that can hold the result works. */
    memset(&ifc, 0, sizeof(ifc));
    ifc.ifc_len = sizeof(req);
    ifc.ifc_req = req;
    assert(ioctl(s, SIOCGIFCONF, &ifc) == 0);
    assert(ifc.ifc_len > 0);

    /* An unusable buffer is reported, not followed. */
    bad = mmap(NULL, 65536, PROT_NONE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(bad != MAP_FAILED);
    memset(&ifc, 0, sizeof(ifc));
    ifc.ifc_len = sizeof(struct ifreq);
    ifc.ifc_buf = bad;
    errno = 0;
    assert(ioctl(s, SIOCGIFCONF, &ifc) == -1 && errno == EFAULT);

    ifc.ifc_len = sizeof(struct ifreq);
    ifc.ifc_buf = (char *)1;
    errno = 0;
    assert(ioctl(s, SIOCGIFCONF, &ifc) == -1 && errno == EFAULT);

    /* Nothing to write needs no buffer. */
    ifc.ifc_len = 0;
    ifc.ifc_buf = bad;
    assert(ioctl(s, SIOCGIFCONF, &ifc) == 0);

    return EXIT_SUCCESS;
}
