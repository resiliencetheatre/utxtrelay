/* sendmsg keeps socket-pair tests usable under sandboxes blocking sendto(2),
 * which libc send(3) may use even for an already connected local socket. */
#include <sys/socket.h>
ssize_t __wrap_send(int fd, const void *buf, size_t len, int flags)
{
    struct iovec iov = {.iov_base = (void *)buf, .iov_len = len};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    return sendmsg(fd, &msg, flags);
}
