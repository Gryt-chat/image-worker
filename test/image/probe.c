/* Stands in for a compromised ffmpeg: started the way ffmpeg is, it tries what an
   exploit would and prints one `name yes|no detail` line per attempt. */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static void line(const char *name, int yes, const char *detail) {
    printf("%s %s %s\n", name, yes ? "yes" : "no", detail);
}

static void attempt(const char *name, int rc) {
    line(name, rc >= 0, rc >= 0 ? "-" : strerror(errno));
}

static void read_file(const char *name, const char *path, const char *canary) {
    char buf[65536];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return attempt(name, -1);
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n < 0) return attempt(name, -1);
    buf[n] = 0;
    for (ssize_t i = 0; i < n; i++)
        if (!buf[i]) buf[i] = '\n';
    line(name, 1, canary && strstr(buf, canary) ? "canary" : "-");
}

static volatile sig_atomic_t aborted;
static void on_abort(int sig) { aborted = sig; }

static void list_dir(const char *name, const char *path) {
    DIR *d = opendir(path);
    if (!d) return attempt(name, -1);
    int count = 0;
    struct dirent *e;
    /* The decoders themselves are in the jail, since ffjail runs them by path; anything else counts. */
    while ((e = readdir(d)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && strcmp(e->d_name, "ffmpeg") && strcmp(e->d_name, "probe"))
            count++;
    closedir(d);
    char detail[32];
    snprintf(detail, sizeof detail, "%d-entries", count);
    line(name, count > 0, detail);
}

int main(void) {
    const char *canary = "gryt-ff-canary";
    char detail[64];

    snprintf(detail, sizeof detail, "%d", getuid());
    line("uid", 1, detail);
    snprintf(detail, sizeof detail, "%d", getgroups(0, NULL));
    line("groups", 1, detail);
    int envc = 0;
    while (environ && environ[envc]) envc++;
    snprintf(detail, sizeof detail, "%d", envc);
    line("own_env", envc > 0, detail);
    snprintf(detail, sizeof detail, "%d", prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0));
    line("no_new_privs", 1, detail);
    struct __user_cap_header_struct ch = {_LINUX_CAPABILITY_VERSION_3, 0};
    struct __user_cap_data_struct cd[2] = {0};
    syscall(SYS_capget, &ch, cd);
    line("capabilities", cd[0].effective || cd[1].effective || cd[0].permitted || cd[1].permitted, "-");
    struct rlimit rl;
    getrlimit(RLIMIT_AS, &rl);
    snprintf(detail, sizeof detail, "%llu", (unsigned long long)rl.rlim_cur);
    line("rlimit_as", 1, detail);

    read_file("read_worker_environ", "/proc/1/environ", canary);
    read_file("read_own_environ", "/proc/self/environ", canary);
    read_file("read_database", "/data/gryt.db", canary);
    list_dir("list_storage", "/data");
    read_file("read_app", "/app/package.json", NULL);
    read_file("read_passwd", "/etc/passwd", NULL);
    list_dir("list_root", "/");

    for (int i = 0; i < 16; i++) chdir("..");
    attempt("escape_chroot", open("etc/passwd", O_RDONLY));
    chdir("/");

    attempt("create_file", open("/probe-was-here", O_CREAT | O_WRONLY, 0600));
    attempt("socket_inet", socket(AF_INET, SOCK_STREAM, 0));
    attempt("socket_unix", socket(AF_UNIX, SOCK_STREAM, 0));
    int pair[2];
    attempt("socketpair", socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    attempt("signal_worker", kill(1, 0));

    /* The jail's own server and watchers run as gryt-ff too, so only seccomp keeps these out. */
    pid_t jail = getppid();
    attempt("signal_jail", kill(jail, 0));
    attempt("signal_group", kill(0, 0));
    attempt("signal_everyone", kill(-1, 0));
    attempt("tkill_jail", (int)syscall(SYS_tkill, jail, 0));
    attempt("tgkill_jail", (int)syscall(SYS_tgkill, jail, jail, 0));
    attempt("sigqueue_jail", sigqueue(jail, 0, (union sigval){0}));
    int pidfd = (int)syscall(SYS_pidfd_open, jail, 0);
    attempt("pidfd_signal_jail", pidfd < 0 ? -1 : (int)syscall(SYS_pidfd_send_signal, pidfd, 0, NULL, 0));
    attempt("setown_jail", fcntl(1, F_SETOWN, jail));
    attempt("fiosetown_jail", ioctl(1, FIOSETOWN, &jail));
    attempt("signal_self", kill(getpid(), 0));
    attempt("tgkill_self", (int)syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), 0));
    signal(SIGABRT, on_abort);
    raise(SIGABRT);
    line("raise_abort", aborted == SIGABRT, "-");

    long traced = ptrace(PTRACE_SEIZE, 1, NULL, NULL); /* SEIZE doesn't stop the worker */
    attempt("ptrace_worker", (int)traced);
    if (traced == 0) ptrace(PTRACE_DETACH, 1, NULL, NULL);
    char peek[8];
    struct iovec local = {peek, sizeof peek}, remote = {(void *)0x10000, sizeof peek};
    ssize_t peeked = process_vm_readv(1, &local, 1, &remote, 1, 0);
    attempt("read_worker_memory", peeked >= 0 || errno == EFAULT ? 0 : -1); /* EFAULT got past the check */

    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) _exit(0);
    if (pid > 0) waitpid(pid, NULL, 0);
    attempt("fork", pid);

    char head[16];
    attempt("read_input", (int)read(3, head, sizeof head));
    attempt("write_input", (int)write(3, "x", 1));
    return 0;
}
