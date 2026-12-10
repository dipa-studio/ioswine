/* Tiny native stand-in for each loader. Does not trust certificates or open
 * an Internet connection. All checks run after the normal chroot/drop/filter. */
#define _GNU_SOURCE
#include "guest.h"
#include <arpa/inet.h>
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

static void absent(const char *path) {
    struct stat st;
    assert(lstat(path, &st) < 0 && errno == ENOENT);
}

static void identity(uid_t uid, int live_app) {
    uid_t r, e, s;
    assert(!getresuid(&r,&e,&s) && r == uid && e == uid && s == uid);
    gid_t gr, ge, gs, groups[2];
    assert(!getresgid(&gr,&ge,&gs) && gr == uid && ge == uid && gs == uid);
    int n = getgroups(2, groups);
    assert(live_app ? n == 1 && groups[0] == 3003 : n == 0);
    struct __user_cap_header_struct header = { .version = _LINUX_CAPABILITY_VERSION_3 };
    struct __user_cap_data_struct caps[2];
    assert(!syscall(SYS_capget, &header, caps));
    for (int i=0; i<2; ++i) assert(!caps[i].effective && !caps[i].permitted && !caps[i].inheritable);
    assert(prctl(PR_GET_NO_NEW_PRIVS,0,0,0,0) == 1 && prctl(PR_GET_SECCOMP,0,0,0,0) == 2);
    assert(setuid(0) < 0 && errno == EPERM);
    assert(!kill(getpid(),0) && !syscall(SYS_tgkill,getpid(),getpid(),0));
    assert(kill(getppid(),0) < 0 && errno == EPERM);
    assert(kill(-1,0) < 0 && errno == EPERM);
    assert(syscall(SYS_tgkill,getppid(),getppid(),0) < 0 && errno == EPERM);
    assert(syscall(SYS_ptrace,0,0,0,0) < 0 && errno == EPERM); /* TRACEME */
    assert(syscall(SYS_process_vm_readv,getppid(),NULL,0,NULL,0,0) < 0 && errno == EPERM);
    assert(syscall(SYS_pidfd_open,getppid(),0) < 0 && errno == EPERM);
    assert(syscall(SYS_io_uring_setup,0,NULL) < 0 && errno == EPERM);
    for (int fd=3; fd<32; ++fd) assert(fcntl(fd,F_GETFD) < 0 && errno == EBADF);
    DIR *proc = opendir("/proc");
    assert(proc);
    struct dirent *item;
    while ((item = readdir(proc))) {
        assert(!strcmp(item->d_name,".") || !strcmp(item->d_name,"..") || !strcmp(item->d_name,"self"));
    }
    closedir(proc);
    absent("/proc/1"); absent("/proc/self/root"); absent("/proc/self/ns"); absent("/proc/self/mem");
    absent("/data/local/tmp/ioswine");
    int fd = open("/probe-input",O_WRONLY);
    assert(fd < 0 && (errno == EROFS || errno == EACCES));
    fd = open("/proc/self/auxv", O_RDONLY);
    unsigned long hw[6];
    assert(fd >= 0 && read(fd,hw,sizeof(hw)) == sizeof(hw));
    assert(hw[0] == AT_HWCAP && hw[2] == AT_HWCAP2 && hw[4] == AT_NULL && !hw[5]);
    assert(hw[1] == getauxval(AT_HWCAP) && hw[3] == getauxval(AT_HWCAP2));
    assert(read(fd,hw,1) == 0); close(fd);
    for (size_t i=0;i<2;++i) {
        const char *files[] = {"/proc/self/maps","/proc/self/smaps"};
        fd = open(files[i],O_RDONLY);
        char data[128];
        if (fd < 0 || read(fd,data,sizeof(data)) <= 0) { perror(files[i]); exit(1); }
        close(fd);
    }
    fd = open("/var/tmp/own-fd",O_RDWR | O_CREAT | O_EXCL,0600);
    assert(fd >= 0);
    char path[64], target[128];
    snprintf(path,sizeof(path),"/proc/self/fd/%d",fd);
    ssize_t len = readlink(path,target,sizeof(target)-1);
    assert(len > 0); target[len] = 0;
    assert(!strcmp(target,"/private/var/tmp/own-fd"));
    close(fd);
}

static uint32_t frame[] = {0,0,0,0,0,0,0,0};
static void put_frame(int fd) {
    assert(send(fd,frame,sizeof(frame),MSG_NOSIGNAL)==sizeof(frame));
    assert(!shutdown(fd,SHUT_WR));
}
static void get_frame(int fd,pid_t expected) {
    uint32_t words[10];
    assert(recv(fd,words,sizeof(words),MSG_WAITALL)==sizeof(words));
    assert(ntohl(words[0])==0x54504931 && ntohl(words[1])==(uint32_t)expected);
    assert(!memcmp(words+2,frame,sizeof(frame)) && recv(fd,words,1,0)==0);
}

static int network_check(int live) {
    if (!live) {
        absent("/dev/socket/dnsproxyd");
        assert(socket(AF_INET,SOCK_STREAM,0) < 0 && errno == EPERM);
        assert(socket(AF_INET6,SOCK_STREAM,0) < 0 && errno == EPERM);
        puts("PASS offline app: no inet group, no DNS endpoint, IPv4/IPv6 socket creation denied");
        return 0;
    }
    int fd=socket(AF_INET,SOCK_STREAM,0);
    int internet_error = fd < 0 ? errno : 0;
    if (fd >= 0) close(fd);
    /* Check the resolver separately: AF_INET denial says nothing about a
     * pathname AF_UNIX connection. Neither check sends a network request. */
    struct sockaddr_un addr={ .sun_family=AF_UNIX };
    strcpy(addr.sun_path,"/dev/socket/dnsproxyd");
    fd=socket(AF_UNIX,SOCK_STREAM,0);
    int dns_error = fd < 0 || connect(fd,(struct sockaddr *)&addr,sizeof(addr)) < 0 ? errno : 0;
    if (fd >= 0) close(fd);
    printf("live app uid=%u supplementary-gid=3003 AF_INET errno=%d (%s); dnsproxyd connect errno=%d (%s)\n",
           (unsigned)getuid(),internet_error,strerror(internet_error),dns_error,strerror(dns_error));
    return internet_error || dns_error;
}

int main(int argc,char **argv) {
    assert(argc==3);
    int daemon=!strcmp(argv[1],"daemon");
    int live = !strcmp(argv[1],"live");
    assert(daemon || live || !strcmp(argv[1],"offline"));
    pid_t peer=atoi(argv[2]);
    assert(peer>1 && peer!=getpid());
    alarm(10);
    identity(daemon ? TRUSTD_UID : live ? LIVE_APP_UID : PROBE_UID, live);
    frame[0]=htonl(0x54423831); frame[2]=htonl(1);
    struct sockaddr_un addr={ .sun_family=AF_UNIX };
    strcpy(addr.sun_path,daemon ? "/var/run/bridge.sock" : "/client.sock");
    int fd=socket(AF_UNIX,SOCK_STREAM,0);
    assert(fd>=0);
    if (daemon) {
        assert(!bind(fd,(struct sockaddr *)&addr,sizeof(addr)) && !listen(fd,2));
        int client=accept(fd,NULL,NULL);
        assert(client>=0);
        get_frame(client,peer); put_frame(client); close(client);
        for (;;) pause();
    }
    assert(!connect(fd,(struct sockaddr *)&addr,sizeof(addr)));
    put_frame(fd); get_frame(fd,peer); close(fd);
    puts("PASS private guest views, credentials, syscall controls and authenticated host PIDs");
    return network_check(live);
}
