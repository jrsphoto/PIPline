/*
 * pipline-card - hands PIPLine the bytes off a CompactFlash card.
 *
 * This is the only part of PIPLine that ever runs as root, so it is kept small
 * enough to read in one sitting, and it is deliberately dull. card.c starts it
 * through pkexec, which is what makes the desktop ask for the password, and
 * then talks to it down a pipe for the rest of the session. One password, one
 * card, no further elevation anywhere in the program.
 *
 * What it can do:
 *
 *   - open ONE path, named on the command line, read only
 *   - refuse it unless it is a block device, because an image file needs no
 *     root at all and card.c reads those itself
 *   - answer "give me n bytes at offset" until the pipe closes
 *
 * What it cannot do: write anything, open a second path, run anything, or touch
 * the network. There is no code here for any of that. O_RDONLY is the whole of
 * the write protection and it cannot be reached round.
 *
 * It links against libc only. No GTK, no GLib: nothing is mapped into a root
 * process that does not have to be.
 *
 * The protocol, little endian, because both ends are the same machine:
 *
 *   on start, out:  "PIPCARD1" then u64, the size of the card in bytes
 *   in:             u64 offset, u32 length        length 0 means stop
 *   out:            u8 1 then the bytes, or u8 0 on its own if it could not
 */
#define _FILE_OFFSET_BITS 64

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* One megabyte an answer. A directory is 32 KB, so this is already generous. */
#define MAX_READ (1024u * 1024u)

static unsigned char buf[MAX_READ];

/* Pipes are allowed to hand over less than was asked for, so loop. */
static int write_all(const void *data, size_t n)
{
    const unsigned char *p = data;
    while (n) {
        ssize_t did = write(STDOUT_FILENO, p, n);
        if (did < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (did == 0)
            return -1;
        p += did;
        n -= (size_t)did;
    }
    return 0;
}

static int read_all(void *data, size_t n)
{
    unsigned char *p = data;
    while (n) {
        ssize_t did = read(STDIN_FILENO, p, n);
        if (did < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (did == 0)
            return 1;                   /* the other end has gone */
        p += did;
        n -= (size_t)did;
    }
    return 0;
}

static uint64_t get64(const unsigned char *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void put64(unsigned char *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (unsigned char)(v >> (8 * i));
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: pipline-card <device>\n");
        return 2;
    }
    int fd = open(argv[1], O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "pipline-card: cannot open %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    /*
     * A block device and nothing else. Anything PIPLine can already read as
     * itself, it reads as itself; this exists only for the card, so letting it
     * open a plain file as root would be surface for no gain.
     */
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISBLK(st.st_mode)) {
        fprintf(stderr, "pipline-card: %s is not a card or a drive.\n", argv[1]);
        close(fd);
        return 1;
    }
    off_t size = lseek(fd, 0, SEEK_END);
    if (size <= 0) {
        fprintf(stderr, "pipline-card: cannot measure %s: %s\n", argv[1], strerror(errno));
        close(fd);
        return 1;
    }

    unsigned char head[16];
    memcpy(head, "PIPCARD1", 8);
    put64(head + 8, (uint64_t)size);
    if (write_all(head, sizeof head) != 0) {
        close(fd);
        return 1;
    }

    for (;;) {
        unsigned char req[12];
        if (read_all(req, sizeof req) != 0)
            break;                      /* PIPLine closed the pipe, or went away */
        uint64_t off = get64(req);
        uint32_t len = 0;
        for (int i = 0; i < 4; i++)
            len |= (uint32_t)req[8 + i] << (8 * i);
        if (len == 0)
            break;                      /* asked to stop */

        unsigned char ok = 0;
        if (len <= MAX_READ && off <= (uint64_t)size && len <= (uint64_t)size - off) {
            size_t got = 0;
            ok = 1;
            while (got < len) {
                ssize_t did = pread(fd, buf + got, len - got, (off_t)(off + got));
                if (did < 0 && errno == EINTR)
                    continue;
                if (did <= 0) {
                    ok = 0;             /* a bad sector, or the card was pulled out */
                    break;
                }
                got += (size_t)did;
            }
        }
        if (write_all(&ok, 1) != 0)
            break;
        if (ok && write_all(buf, len) != 0)
            break;
    }
    close(fd);
    return 0;
}
