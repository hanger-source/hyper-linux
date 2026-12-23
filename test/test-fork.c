/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* test-fork.c — Test fork()/waitpid() via clone syscall
 *
 * Copyright 2025 Moritz Angermann <moritz@zw3rk.com>, zw3rk pte. ltd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Tests fork inheritance, SIGCHLD and deferred child status consumption.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>

static volatile sig_atomic_t notified_pid, notified_status;

static void child_exited(int signo, siginfo_t *info, void *context) {
    (void)context;
    if (signo == SIGCHLD && info->si_code == CLD_EXITED) {
        notified_status = info->si_status;
        notified_pid = info->si_pid;
    }
}

static int check_child_notification(void) {
    struct sigaction action = {.sa_sigaction = child_exited, .sa_flags = SA_SIGINFO};
    struct sigaction prior;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGCHLD, &action, &prior)) return 1;
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (!pid) _exit(43);
    for (int i = 0; !notified_pid && i < 200; i++) usleep(10000);
    if (notified_pid != pid || notified_status != 43) return 1;
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 43) return 1;

    action.sa_handler = SIG_IGN;
    action.sa_flags = 0;
    if (sigaction(SIGCHLD, &action, NULL)) return 1;
    pid = fork();
    if (pid < 0) return 1;
    if (!pid) _exit(44);
    if (waitpid(pid, &status, 0) != -1 || errno != ECHILD) return 1;
    return sigaction(SIGCHLD, &prior, NULL) != 0;
}

static int check_deferred_waits(void) {
    /* Keep more statuses than the old 64-slot table could hold. Only
     * one child runs at a time, then the parent waits in reverse order. */
    pid_t pids[66];
    for (int i = 0; i < 66; ++i) {
        pids[i] = fork();
        if (pids[i] < 0) return 1;
        if (!pids[i]) _exit(i);
        siginfo_t info = {0};
        if (waitid(P_PID, pids[i], &info, WEXITED | WNOWAIT) ||
            info.si_pid != pids[i] || info.si_code != CLD_EXITED ||
            info.si_status != i) return 1;
    }
    for (int i = 65; i >= 0; --i) {
        int status;
        if (waitpid(pids[i], &status, 0) != pids[i] ||
            !WIFEXITED(status) || WEXITSTATUS(status) != i) return 1;
    }
    return 0;
}

/* More rights than Darwin accepts in one transfer. Each pipe carries a
 * distinct value so missing or reordered entries are observable. */
static int fork_with_many_fds(void) {
    enum { N = 160 };
    int pipes[N][2];
    for (int i = 0; i < N; i++) {
        if (pipe(pipes[i]) < 0 ||
            write(pipes[i][1], &i, sizeof(i)) != sizeof(i)) {
            perror("prepare fork pipes");
            return 1;
        }
    }
    pid_t child = fork();
    if (child < 0) {
        perror("fork with many fds");
        return 1;
    }
    if (child == 0) {
        for (int i = 0; i < N; i++) {
            int value;
            if (read(pipes[i][0], &value, sizeof(value)) != sizeof(value) ||
                value != i) _exit(2);
            value++;
            if (write(pipes[i][1], &value, sizeof(value)) != sizeof(value))
                _exit(3);
        }
        _exit(0);
    }
    for (int i = 0; i < N; i++) close(pipes[i][1]);
    int status;
    if (waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) return 1;
    for (int i = 0; i < N; i++) {
        int value;
        if (read(pipes[i][0], &value, sizeof(value)) != sizeof(value) ||
            value != i + 1) return 1;
        close(pipes[i][0]);
    }
    printf("test-fork: inherited %d pipe ends in order — PASS\n", 2 * N);
    return 0;
}

int main(void) {
    if (check_child_notification()) {
        fprintf(stderr, "test-fork: SIGCHLD or automatic reaping failed\n");
        return 1;
    }
    if (check_deferred_waits()) {
        fprintf(stderr, "test-fork: WNOWAIT consumed or evicted a status\n");
        return 1;
    }
    printf("test-fork: forking...\n");

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }

    if (pid == 0) {
        /* Child process */
        printf("test-fork: child (pid=%d, ppid=%d)\n", getpid(), getppid());
        _exit(42);
    }

    /* Parent process */
    printf("test-fork: parent (pid=%d), child=%d\n", getpid(), pid);

    int status;
    pid_t waited = waitpid(pid, &status, 0);
    if (waited < 0) {
        perror("waitpid");
        return 1;
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 42) {
        printf("test-fork: child exited with code 42 — PASS\n");
        return fork_with_many_fds();
    }

    printf("test-fork: unexpected status 0x%x — FAIL\n", status);
    return 1;
}
