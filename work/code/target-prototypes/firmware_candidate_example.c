/*
 * Tiny candidate program for testing firmware_handoff_prototype.c.
 *
 * Build:
 *   gcc -std=c11 -Wall -Wextra -O2 -o /tmp/candidate \
 *       work/code/target-prototypes/firmware_candidate_example.c
 *
 * The activator will run:
 *   /opt/sat-firmware/versions/<id>/firmware --health-fd <fd>
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t stop_requested;

static void handle_signal(int signo)
{
    (void)signo;
    stop_requested = 1;
}

int main(int argc, char **argv)
{
    int health_fd = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--health-fd") == 0 && i + 1 < argc) {
            health_fd = atoi(argv[++i]);
        }
    }

    signal(SIGTERM, handle_signal);
    signal(SIGINT, handle_signal);

    if (health_fd >= 0) {
        const char ready[] = "READY\n";
        if (write(health_fd, ready, sizeof(ready) - 1) < 0) {
            fprintf(stderr, "failed to write readiness: %s\n", strerror(errno));
            return 1;
        }
        close(health_fd);
    }

    while (!stop_requested) {
        sleep(1);
    }

    return 0;
}
