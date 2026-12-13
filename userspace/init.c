/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <errno.h>
#include <unistd.h>
#include <stdio.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <sys/reboot.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <string.h>
#include <signal.h>
#include <time.h>

#define TIOCSPGRP 0x5410

/* switch_root: if the auto-mounted disk at /mnt carries a full rootfs and we
 * have not pivoted yet, make the disk the real root (pivot_root) and re-exec
 * init from it. The kernel mounts /dev /proc /sys on the old (ramfs) root, so
 * re-mount the ones the system needs onto the new root after pivoting.
 * Guard: after pivot the old root is at /oldroot, so /oldroot/bin/init exists —
 * that stops the re-exec'd init from pivoting again. */
static void maybe_switch_root(void)
{
	if (access("/oldroot/bin/init", F_OK) == 0) return;   /* already pivoted */
	if (access("/mnt/bin/init", F_OK) != 0)     return;   /* no disk rootfs */

	if (syscall(SYS_pivot_root, "/mnt", "/mnt/oldroot") != 0) return;
	chdir("/");
	mount("none", "/dev",  "devtmpfs", 0, NULL);
	mount("none", "/proc", "proc",     0, NULL);

	char *av[] = { "/bin/init", NULL };
	char *ev[] = { "PATH=/bin", "HOME=/root", "PWD=/", "TERM=vt100", NULL };
	execve("/bin/init", av, ev);
	/* exec failed: we are already on the disk root — fall through and run it */
}

/* Mount everything in /etc/fstab, as a Linux init/rc would. busybox mount -a
 * parses fstab and skips noauto / already-mounted entries. */
/* pid 1 inherits every orphan, so this waits for anything, not only for pid */
static void wait_for(pid_t pid)
{
	int st;
	pid_t r;
	do r = waitpid(-1, &st, 0); while (r != pid && (r > 0 || errno == EINTR));
}

static void mount_all(void)
{
	if (access("/etc/fstab", F_OK) != 0) return;
	pid_t pid = fork();
	if (pid == 0) {
		char *av[] = { "/bin/mount", "-a", NULL };
		char *ev[] = { "PATH=/bin", NULL };
		execve("/bin/mount", av, ev);
		_exit(127);
	}
	if (pid > 0) wait_for(pid);
}

static void do_poweroff(void)
{
    sync();
    /* An unattended machine must come back, not switch itself off. */
    if (access("/reboot-on-exit", F_OK) == 0) { reboot(RB_AUTOBOOT); _exit(0); }
    reboot(RB_POWER_OFF);
    _exit(0);
}

/* Shut down as BusyBox's init does when its halt, poweroff and reboot ask
 * (without -f they only signal pid 1: SIGUSR1 halt, SIGUSR2 poweroff, SIGTERM
 * reboot; SIGINT is Ctrl-Alt-Del). Ranix's init had no handler, so "poweroff"
 * at the try ISO's shell did nothing and testers held the power button.
 * Everything else gets SIGTERM, a moment to finish, then SIGKILL; the disks are
 * synced before and after. Only system calls: this runs in a signal handler. */
static void shut_down(int cmd, const char *what)
{
    static const char m1[] = "\ninit: ";
    if (write(2, m1, sizeof m1 - 1) < 0) { }
    if (write(2, what, strlen(what)) < 0) { }
    if (write(2, "\n", 1) < 0) { }
    sync();
    kill(-1, SIGTERM);
    struct timespec ts = { 1, 0 };
    nanosleep(&ts, NULL);
    kill(-1, SIGKILL);
    sync();
    reboot(cmd);
    _exit(0);
}

static void on_shutdown_signal(int sig)
{
    if (sig == SIGUSR2) shut_down(RB_POWER_OFF, "poweroff");
    else if (sig == SIGUSR1) shut_down(RB_HALT_SYSTEM, "halt");
    else shut_down(RB_AUTOBOOT, "reboot");   /* SIGTERM, SIGINT (Ctrl-Alt-Del) */
}

/* The power button (the kernel sends SIGPWR): a test machine says so and goes
 * on (tests/acpievents.py looks for the line); a person's machine (no /test.sh)
 * powers off, as a desktop's does. Without a handler pid 1 would die. */
static void on_sigpwr(int sig)
{
    (void)sig;
    static const char m[] = "init: SIGPWR (power button)\n";
    if (write(2, m, sizeof m - 1) < 0) { }
    if (access("/test.sh", F_OK) != 0) shut_down(RB_POWER_OFF, "power button: poweroff");
}

int main(void)
{
    maybe_switch_root();   /* may not return (re-execs from the disk root) */
    /* the machine's name, as a distribution's init sets it (the kernel says
     * "(none)", as Linux): the try image is ranix-try, the test image ranix */
    {
        const char *hn = access("/test.sh", F_OK) == 0 ? "ranix" : "ranix-try";
        syscall(SYS_sethostname, hn, strlen(hn));
    }
    signal(SIGPWR, on_sigpwr);
    signal(SIGUSR1, on_shutdown_signal);
    signal(SIGUSR2, on_shutdown_signal);
    signal(SIGTERM, on_shutdown_signal);
    signal(SIGINT, on_shutdown_signal);

    close(0); close(1); close(2);
    int tfd = open("/dev/console", O_RDWR);
    if (tfd != 0) { dup2(tfd, 0); close(tfd); }
    dup2(0, 1);
    dup2(0, 2);

    mount_all();   /* process /etc/fstab */

    char *envp[] = { "PATH=/bin:/mnt/usr/bin:/mnt/bin", "HOME=/root", "PWD=/", "TERM=vt100", NULL };

    /* if /test.sh exists, run it once and poweroff */
    {
        int fd = open("/test.sh", O_RDONLY);
        if (fd >= 0) {
            close(fd);
            /* the suite's network tests talk to echo_server: only for them, not
             * for a person trying Ranix at its shell */
            pid_t spid = fork();
            if (spid == 0) {
                setsid();
                char *argv[] = { "/bin/echo_server", NULL };
                char *senv[] = { NULL };
                execve("/bin/echo_server", argv, senv);
                _exit(1);
            }
            pid_t pid = fork();
            if (pid == 0) {
                setsid();
                int t = open("/dev/console", O_RDWR);
                if (t >= 0) { dup2(t, 0); dup2(t, 1); dup2(t, 2); if (t > 2) close(t); }
                char *argv[] = { "/bin/bash", "--norc", "--noprofile", "/test.sh", NULL };
                execve("/bin/bash", argv, envp);
                _exit(127);
            }
            if (pid > 0) wait_for(pid);
            do_poweroff();
        }
    }

    /* A person at the shell: the whole PATH (pacman, python and the Debian tools
     * live under /usr), and a word on what to try. The suite's PATH above stays
     * as it was: which of two programs of one name a test runs must not change. */
    char *shell_envp[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/mnt/usr/bin:/mnt/bin",
                           "HOME=/root", "PWD=/", "TERM=vt100",
                           /* the image's CPython keeps its library in one zip (as the suite runs it) */
                           "PYTHONHOME=/usr", "PYTHONPATH=/usr/lib/python312.zip", NULL };
    {
        /* only what this image has: a demo built without the Arch tree has no pacman */
        char hello[640];
        int n = snprintf(hello, sizeof hello,
            "\nRanix: a shell on the kernel itself, no Linux underneath.\n"
            "  Try: uname -a | cat /proc/cpuinfo | python3 | strace ls | apk.static --version%s%s\n"
            "%s%s%s"
            "  Leave: poweroff (or reboot)\n\n",
            access("/usr/bin/apt-get", X_OK) == 0 ? " | apt-get update" : "",
            access("/opt/arch", F_OK) == 0 ? " | pacman -Sy" : "",
            access("/srv/repo", F_OK) == 0
                ? "  apt-get sees a small local demo repository only; packages from the network: apk.static\n" : "",
            access("/bin/loadkeys", X_OK) == 0
                ? "  Turkce Q klavye / Turkish keyboard: loadkeys tr\n"
                : access("/sys/kernel/keymap", W_OK) == 0
                ? "  Turkce Q klavye / Turkish keyboard: echo tr > /sys/kernel/keymap\n" : "",
            access("/bin/doom", X_OK) == 0
                ? "  Play: doom (Freedoom; arrows move, Ctrl fires, Space opens, Esc menu)\n" : "");
        int c = open("/dev/console", O_WRONLY);
        if (c >= 0 && n > 0) { write(c, hello, (size_t)n); close(c); }
    }

    while (1) {
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            int t = open("/dev/console", O_RDWR);
            if (t >= 0) {
                dup2(t, 0); dup2(t, 1); dup2(t, 2);
                if (t > 2) close(t);
            }
            pid_t mypid = getpid();
            ioctl(0, TIOCSPGRP, &mypid);

            char *bash_argv[] = { "/bin/bash", "--norc", "--noprofile", NULL };
            execve("/bin/bash", bash_argv, shell_envp);
            char *sh_argv[] = { "/bin/sh", NULL };
            execve("/bin/sh", sh_argv, shell_envp);
            _exit(127);
        }
        if (pid < 0) { sleep(1); continue; }
        wait_for(pid);
    }
}
