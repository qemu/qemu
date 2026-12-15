/*
 * setsockopt(SO_ATTACH_FILTER) must check the whole filter array.
 *
 * The array holds sock_fprog.len instructions.  When it ends before that,
 * at an unmapped page, the kernel fails with EFAULT.  Before looking at the
 * array, it also rejects an empty one, a NULL one and one longer than
 * BPF_MAXINSNS with EINVAL.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

/*
 * The kernel's <linux/filter.h> is not available to every cross toolchain,
 * so define what the test needs.
 */
#define BPF_RET        0x06
#define BPF_K          0x00
#define BPF_MAXINSNS   4096

struct sock_filter {
    uint16_t code;
    uint8_t jt;
    uint8_t jf;
    uint32_t k;
};

struct sock_fprog {
    unsigned short len;
    struct sock_filter *filter;
};

static int attach(int fd, struct sock_filter *insn, unsigned short len)
{
    struct sock_fprog prog = { .len = len, .filter = insn };

    return syscall(SYS_setsockopt, fd, SOL_SOCKET, SO_ATTACH_FILTER,
                   &prog, sizeof(prog));
}

int main(void)
{
    long pagesize = getauxval(AT_PAGESZ);
    char *map = mmap(NULL, 2 * pagesize, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct sock_filter *insn;
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);

    assert(map != MAP_FAILED);
    assert(fd >= 0);
    assert(mprotect(map + pagesize, pagesize, PROT_NONE) == 0);

    /* The array has room for a single instruction. */
    insn = (struct sock_filter *)(map + pagesize - sizeof(*insn));
    *insn = (struct sock_filter){ .code = BPF_RET | BPF_K, .k = 0xffff };

    errno = 0;
    assert(attach(fd, insn, 1) == 0);

    /* Claiming more instructions than the array holds fails. */
    errno = 0;
    assert(attach(fd, insn, 2) == -1 && errno == EFAULT);
    errno = 0;
    assert(attach(fd, insn, 64) == -1 && errno == EFAULT);

    /* EINVAL comes first, whatever the array looks like. */
    errno = 0;
    assert(attach(fd, insn, 0) == -1 && errno == EINVAL);
    errno = 0;
    assert(attach(fd, NULL, 1) == -1 && errno == EINVAL);
    errno = 0;
    assert(attach(fd, insn, BPF_MAXINSNS + 1) == -1 && errno == EINVAL);

    return EXIT_SUCCESS;
}
