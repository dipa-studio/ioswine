/* This test's hostpresent is a child of the shell that execs the selected
 * Yattee guest. Check kernel credentials BEFORE receiving any HELLO or memfd.
 * A reconnect, even from the same PID, is a different session. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

static pid_t owner;
static int attached;

static int accept_owner(int listener, struct sockaddr *addr, socklen_t *len) {
    int fd = accept(listener, addr, len);
    if (fd < 0) return -1;
    struct ucred peer;
    socklen_t size = sizeof(peer);
    if (!attached && !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) && size == sizeof(peer)
            && peer.pid == owner && peer.uid == geteuid() && owner == getppid()) {
        attached = 1;
        fprintf(stderr, "[classic-scroll] accepted single guest pid=%ld\n", (long)owner);
        return fd;
    }
    close(fd);
    errno = EAGAIN;
    return -1;
}

#define accept accept_owner
#define main hostpresent_main
#include "../../../tools/hostpresent/hostpresent.c"
#undef main
#undef accept

int main(int argc, char **argv) {
    owner = getppid();
    if (owner <= 1 || prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != owner) return 2;
    return hostpresent_main(argc, argv);
}
