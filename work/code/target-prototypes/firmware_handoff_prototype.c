/*
 * Prototype near-zero-downtime firmware/application handoff.
 *
 * This program consumes the staged update created by sat-updater:
 *   /var/lib/sat-updater/staged/current/payload
 *   /var/lib/sat-updater/staged/current/manifest
 *
 * It treats payload as a compiled executable, validates SIZE and SHA256,
 * installs it into a versioned directory, starts it as a candidate, waits for
 * a readiness handshake, then atomically flips /opt/sat-firmware/current.
 *
 * Candidate readiness contract:
 *   candidate --health-fd <fd>
 *   candidate writes "READY\n" to that fd after initialization succeeds.
 *
 * Example build:
 *   gcc -std=c11 -Wall -Wextra -O2 -o firmware-handoff \
 *       work/code/target-prototypes/firmware_handoff_prototype.c
 *
 * Example:
 *   sudo ./firmware-handoff \
 *       --staged-dir /var/lib/sat-updater/staged/current \
 *       --install-root /opt/sat-firmware \
 *       --old-pid-file /run/sat-firmware.pid
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct config {
    const char *staged_dir;
    const char *install_root;
    const char *old_pid_file;
    const char *pid_file;
    const char *handoff_pending_file;
    const char *handoff_ready_file;
    int health_timeout_sec;
    int handoff_timeout_sec;
    bool force;
    bool dry_run;
};

struct manifest {
    char update_id[128];
    char version[128];
    char payload[128];
    char sha256[65];
    unsigned long long size;
    char target[128];
    unsigned long security_version;
};

static void usage(const char *argv0)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "\n"
            "Options:\n"
            "  --staged-dir PATH       Default /var/lib/sat-updater/staged/current\n"
            "  --install-root PATH     Default /opt/sat-firmware\n"
            "  --old-pid-file PATH     Optional old process PID file\n"
            "  --pid-file PATH         Optional active process PID file to update\n"
            "  --health-timeout SEC    Default 15\n"
            "  --handoff-pending-file PATH  Marker written for old payload\n"
            "  --handoff-ready-file PATH    Marker old payload writes when safe\n"
            "  --handoff-timeout SEC        Default 30\n"
            "  --force                 Skip old-payload handoff acknowledgement\n"
            "  --dry-run               Validate/copy but do not launch or switch current\n"
            "  --help                  Show this help\n",
            argv0);
}

static void die_errno(const char *what)
{
    fprintf(stderr, "%s: %s\n", what, strerror(errno));
    exit(EXIT_FAILURE);
}

static void die_msg(const char *what)
{
    fprintf(stderr, "%s\n", what);
    exit(EXIT_FAILURE);
}

static int join_path(char *out, size_t out_size, const char *a, const char *b)
{
    int n = snprintf(out, out_size, "%s/%s", a, b);
    if (n < 0 || (size_t)n >= out_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

static bool valid_id(const char *s)
{
    if (*s == '\0') {
        return false;
    }
    for (; *s; s++) {
        if (!isalnum((unsigned char)*s) && *s != '.' && *s != '_' && *s != '-') {
            return false;
        }
    }
    return true;
}

static bool valid_sha256(const char *s)
{
    if (strlen(s) != 64) {
        return false;
    }
    for (size_t i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

static void lowercase_hex(char *s)
{
    for (; *s; s++) {
        *s = (char)tolower((unsigned char)*s);
    }
}

static void trim_newline(char *s)
{
    s[strcspn(s, "\r\n")] = '\0';
}

static void copy_value(char *dst, size_t dst_size, const char *src)
{
    if (strlen(src) >= dst_size) {
        die_msg("manifest value too long");
    }
    strcpy(dst, src);
}

static void parse_manifest_line(struct manifest *m, char *line)
{
    char *eq = strchr(line, '=');
    char *key;
    char *value;
    char *end = NULL;

    if (eq == NULL || line[0] == '#') {
        return;
    }

    *eq = '\0';
    key = line;
    value = eq + 1;
    trim_newline(value);

    if (strcmp(key, "UPDATE_ID") == 0) {
        copy_value(m->update_id, sizeof(m->update_id), value);
    } else if (strcmp(key, "VERSION") == 0) {
        copy_value(m->version, sizeof(m->version), value);
    } else if (strcmp(key, "PAYLOAD") == 0) {
        copy_value(m->payload, sizeof(m->payload), value);
    } else if (strcmp(key, "SHA256") == 0) {
        copy_value(m->sha256, sizeof(m->sha256), value);
        lowercase_hex(m->sha256);
    } else if (strcmp(key, "SIZE") == 0) {
        errno = 0;
        m->size = strtoull(value, &end, 10);
        if (errno != 0 || end == value || *end != '\0') {
            die_msg("invalid SIZE in manifest");
        }
    } else if (strcmp(key, "TARGET") == 0) {
        copy_value(m->target, sizeof(m->target), value);
    } else if (strcmp(key, "SECURITY_VERSION") == 0) {
        errno = 0;
        m->security_version = strtoul(value, &end, 10);
        if (errno != 0 || end == value || *end != '\0') {
            die_msg("invalid SECURITY_VERSION in manifest");
        }
    }
}

static void read_manifest(const char *path, struct manifest *m)
{
    FILE *fp = fopen(path, "r");
    char line[512];

    if (fp == NULL) {
        die_errno("open manifest");
    }

    memset(m, 0, sizeof(*m));
    while (fgets(line, sizeof(line), fp) != NULL) {
        parse_manifest_line(m, line);
    }
    if (ferror(fp)) {
        fclose(fp);
        die_errno("read manifest");
    }
    fclose(fp);

    if (!valid_id(m->update_id)) {
        die_msg("manifest has missing/invalid UPDATE_ID");
    }
    if (m->version[0] == '\0') {
        die_msg("manifest missing VERSION");
    }
    if (!valid_id(m->payload)) {
        die_msg("manifest has missing/invalid PAYLOAD");
    }
    if (!valid_sha256(m->sha256)) {
        die_msg("manifest has missing/invalid SHA256");
    }
    if (m->size == 0) {
        die_msg("manifest has missing/invalid SIZE");
    }
    if (m->target[0] == '\0') {
        die_msg("manifest missing TARGET");
    }
}

static unsigned long long file_size(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0) {
        die_errno("stat payload");
    }
    if (!S_ISREG(st.st_mode)) {
        die_msg("payload is not a regular file");
    }
    if (st.st_size < 0) {
        die_msg("payload size is invalid");
    }
    return (unsigned long long)st.st_size;
}

static void sha256sum_file(const char *path, char out[65])
{
    int pipefd[2];
    pid_t pid;
    char buf[256];
    ssize_t used = 0;
    int status;

    if (pipe(pipefd) != 0) {
        die_errno("pipe");
    }

    pid = fork();
    if (pid < 0) {
        die_errno("fork");
    }
    if (pid == 0) {
        close(pipefd[0]);
        if (dup2(pipefd[1], STDOUT_FILENO) < 0) {
            _exit(127);
        }
        close(pipefd[1]);
        execlp("sha256sum", "sha256sum", path, (char *)NULL);
        _exit(127);
    }

    close(pipefd[1]);
    while (used < (ssize_t)sizeof(buf) - 1) {
        ssize_t n = read(pipefd[0], buf + used, sizeof(buf) - 1 - (size_t)used);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            die_errno("read sha256sum output");
        }
        if (n == 0) {
            break;
        }
        used += n;
    }
    close(pipefd[0]);
    buf[used] = '\0';

    if (waitpid(pid, &status, 0) < 0) {
        die_errno("wait sha256sum");
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        die_msg("sha256sum failed");
    }
    if (used < 64) {
        die_msg("sha256sum output too short");
    }

    memcpy(out, buf, 64);
    out[64] = '\0';
    lowercase_hex(out);
}

static void validate_payload(const char *payload_path, const struct manifest *m)
{
    char actual_sha[65];
    unsigned long long actual_size = file_size(payload_path);

    if (actual_size != m->size) {
        fprintf(stderr, "size mismatch: expected %llu got %llu\n", m->size, actual_size);
        exit(EXIT_FAILURE);
    }

    sha256sum_file(payload_path, actual_sha);
    if (strcmp(actual_sha, m->sha256) != 0) {
        fprintf(stderr, "sha256 mismatch: expected %s got %s\n", m->sha256, actual_sha);
        exit(EXIT_FAILURE);
    }
}

static void mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    size_t len;

    copy_value(tmp, sizeof(tmp), path);
    len = strlen(tmp);
    if (len == 0) {
        return;
    }
    if (tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
    }

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                die_errno("mkdir");
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        die_errno("mkdir");
    }
}

static void mkdir_parent(const char *path)
{
    char parent[PATH_MAX];
    char *slash;

    copy_value(parent, sizeof(parent), path);
    slash = strrchr(parent, '/');
    if (slash == NULL) {
        return;
    }
    if (slash == parent) {
        slash[1] = '\0';
    } else {
        *slash = '\0';
    }
    mkdir_p(parent);
}

static void fsync_path_parent(const char *path)
{
    char parent[PATH_MAX];
    char *slash;
    int fd;

    copy_value(parent, sizeof(parent), path);
    slash = strrchr(parent, '/');
    if (slash == NULL) {
        strcpy(parent, ".");
    } else if (slash == parent) {
        slash[1] = '\0';
    } else {
        *slash = '\0';
    }

    fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        (void)fsync(fd);
        close(fd);
    }
}

static bool path_exists(const char *path)
{
    return access(path, F_OK) == 0;
}

static void unlink_if_present(const char *path)
{
    if (path == NULL) {
        return;
    }
    if (unlink(path) != 0 && errno != ENOENT) {
        die_errno("unlink marker");
    }
}

static void write_text_atomic(const char *path, const char *text)
{
    char tmp[PATH_MAX];
    int fd;
    size_t len = strlen(text);

    mkdir_parent(path);
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid()) >=
        (int)sizeof(tmp)) {
        errno = ENAMETOOLONG;
        die_errno("marker temp path");
    }

    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        die_errno("open marker temp");
    }
    while (len > 0) {
        ssize_t n = write(fd, text, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            die_errno("write marker temp");
        }
        text += n;
        len -= (size_t)n;
    }
    if (fsync(fd) != 0) {
        die_errno("fsync marker temp");
    }
    close(fd);
    if (rename(tmp, path) != 0) {
        die_errno("rename marker");
    }
    fsync_path_parent(path);
}

static void request_handoff_ack(const struct config *cfg, const struct manifest *m)
{
    char marker[512];
    time_t deadline;

    if (cfg->handoff_pending_file == NULL && cfg->handoff_ready_file == NULL) {
        return;
    }
    if (cfg->force) {
        printf("force: skipping old-payload handoff acknowledgement\n");
        return;
    }
    if (cfg->handoff_pending_file == NULL || cfg->handoff_ready_file == NULL) {
        die_msg("handoff requires both pending and ready marker paths");
    }

    mkdir_parent(cfg->handoff_pending_file);
    mkdir_parent(cfg->handoff_ready_file);
    unlink_if_present(cfg->handoff_ready_file);

    snprintf(marker, sizeof(marker),
             "UPDATE_ID=%s\nVERSION=%s\nREQUESTED_AT=%ld\n",
             m->update_id, m->version, (long)time(NULL));
    write_text_atomic(cfg->handoff_pending_file, marker);
    printf("handoff pending marker written: %s\n", cfg->handoff_pending_file);

    deadline = time(NULL) + cfg->handoff_timeout_sec;
    while (time(NULL) <= deadline) {
        if (path_exists(cfg->handoff_ready_file)) {
            printf("old payload acknowledged safe handoff: %s\n",
                   cfg->handoff_ready_file);
            return;
        }
        sleep(1);
    }

    die_msg("old payload did not acknowledge safe handoff before timeout");
}

static void clear_handoff_markers(const struct config *cfg)
{
    unlink_if_present(cfg->handoff_pending_file);
    unlink_if_present(cfg->handoff_ready_file);
}

static void copy_file_atomic(const char *src, const char *dst, mode_t mode)
{
    char tmp[PATH_MAX];
    int in_fd;
    int out_fd;
    char buf[65536];

    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", dst, (long)getpid()) >= (int)sizeof(tmp)) {
        errno = ENAMETOOLONG;
        die_errno("temp path");
    }

    in_fd = open(src, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0) {
        die_errno("open source");
    }
    out_fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (out_fd < 0) {
        die_errno("open temp destination");
    }

    for (;;) {
        ssize_t n = read(in_fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            die_errno("read source");
        }
        if (n == 0) {
            break;
        }

        char *p = buf;
        while (n > 0) {
            ssize_t written = write(out_fd, p, (size_t)n);
            if (written < 0) {
                if (errno == EINTR) {
                    continue;
                }
                die_errno("write destination");
            }
            p += written;
            n -= written;
        }
    }

    if (fsync(out_fd) != 0) {
        die_errno("fsync destination");
    }
    close(out_fd);
    close(in_fd);

    if (rename(tmp, dst) != 0) {
        die_errno("rename destination");
    }
    fsync_path_parent(dst);
}

static void redirect_child_stdio(void)
{
    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);

    if (devnull < 0) {
        _exit(127);
    }
    if (dup2(devnull, STDIN_FILENO) < 0 ||
        dup2(devnull, STDOUT_FILENO) < 0 ||
        dup2(devnull, STDERR_FILENO) < 0) {
        _exit(127);
    }
    if (devnull > STDERR_FILENO) {
        close(devnull);
    }
}

static pid_t start_candidate(const char *exe, int timeout_sec)
{
    int pipefd[2];
    pid_t pid;
    char fd_arg[32];
    char ready[64];
    ssize_t total = 0;
    time_t deadline = time(NULL) + timeout_sec;

    if (pipe(pipefd) != 0) {
        die_errno("pipe readiness");
    }

    pid = fork();
    if (pid < 0) {
        die_errno("fork candidate");
    }
    if (pid == 0) {
        close(pipefd[0]);
        snprintf(fd_arg, sizeof(fd_arg), "%d", pipefd[1]);
        redirect_child_stdio();
        execl(exe, exe, "--health-fd", fd_arg, (char *)NULL);
        _exit(127);
    }

    close(pipefd[1]);
    while (time(NULL) <= deadline && total < (ssize_t)sizeof(ready) - 1) {
        struct timeval tv;
        fd_set rfds;
        int rc;

        FD_ZERO(&rfds);
        FD_SET(pipefd[0], &rfds);
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        rc = select(pipefd[0] + 1, &rfds, NULL, NULL, &tv);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            die_errno("select readiness");
        }
        if (rc == 0) {
            int status;
            pid_t done = waitpid(pid, &status, WNOHANG);
            if (done == pid) {
                close(pipefd[0]);
                die_msg("candidate exited before readiness");
            }
            continue;
        }

        ssize_t n = read(pipefd[0], ready + total, sizeof(ready) - 1 - (size_t)total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            die_errno("read readiness");
        }
        if (n == 0) {
            break;
        }
        total += n;
        ready[total] = '\0';
        if (strstr(ready, "READY\n") != NULL) {
            close(pipefd[0]);
            return pid;
        }
    }

    close(pipefd[0]);
    kill(pid, SIGTERM);
    sleep(1);
    kill(pid, SIGKILL);
    die_msg("candidate did not report READY before timeout");
    return -1;
}

static void switch_current_symlink(const char *install_root, const char *version_dir)
{
    char link_path[PATH_MAX];
    char tmp_link[PATH_MAX];

    if (join_path(link_path, sizeof(link_path), install_root, "current") != 0) {
        die_errno("current path");
    }
    if (snprintf(tmp_link, sizeof(tmp_link), "%s.tmp.%ld", link_path, (long)getpid()) >=
        (int)sizeof(tmp_link)) {
        errno = ENAMETOOLONG;
        die_errno("current temp link");
    }
    unlink(tmp_link);
    if (symlink(version_dir, tmp_link) != 0) {
        die_errno("symlink current");
    }
    if (rename(tmp_link, link_path) != 0) {
        die_errno("rename current");
    }
    fsync_path_parent(link_path);
}

static void write_activation(const char *version_dir, const struct manifest *m, pid_t pid)
{
    char path[PATH_MAX];
    FILE *fp;

    if (join_path(path, sizeof(path), version_dir, "activation") != 0) {
        die_errno("activation path");
    }
    fp = fopen(path, "w");
    if (fp == NULL) {
        die_errno("open activation");
    }
    fprintf(fp, "UPDATE_ID=%s\n", m->update_id);
    fprintf(fp, "VERSION=%s\n", m->version);
    fprintf(fp, "SECURITY_VERSION=%lu\n", m->security_version);
    fprintf(fp, "PID=%ld\n", (long)pid);
    fprintf(fp, "ACTIVATED_AT=%ld\n", (long)time(NULL));
    if (fclose(fp) != 0) {
        die_errno("close activation");
    }
}

static void terminate_old_process(const char *pid_file, pid_t new_pid)
{
    FILE *fp;
    long old_pid;

    if (pid_file == NULL) {
        return;
    }

    fp = fopen(pid_file, "r");
    if (fp == NULL) {
        if (errno == ENOENT) {
            return;
        }
        die_errno("open old pid file");
    }
    if (fscanf(fp, "%ld", &old_pid) != 1) {
        fclose(fp);
        die_msg("invalid old pid file");
    }
    fclose(fp);

    if (old_pid <= 1 || old_pid == (long)new_pid) {
        return;
    }

    if (kill((pid_t)old_pid, SIGTERM) != 0 && errno != ESRCH) {
        die_errno("terminate old process");
    }
}

static void write_pid_file(const char *pid_file, pid_t pid)
{
    char tmp[PATH_MAX];
    FILE *fp;

    if (pid_file == NULL) {
        return;
    }
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", pid_file, (long)getpid()) >=
        (int)sizeof(tmp)) {
        errno = ENAMETOOLONG;
        die_errno("pid temp path");
    }
    fsync_path_parent(pid_file);
    fp = fopen(tmp, "w");
    if (fp == NULL) {
        die_errno("open pid temp");
    }
    fprintf(fp, "%ld\n", (long)pid);
    if (fclose(fp) != 0) {
        die_errno("close pid temp");
    }
    if (rename(tmp, pid_file) != 0) {
        die_errno("rename pid file");
    }
    fsync_path_parent(pid_file);
}

static bool parse_args(int argc, char **argv, struct config *cfg)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--staged-dir") == 0 && i + 1 < argc) {
            cfg->staged_dir = argv[++i];
        } else if (strcmp(argv[i], "--install-root") == 0 && i + 1 < argc) {
            cfg->install_root = argv[++i];
        } else if (strcmp(argv[i], "--old-pid-file") == 0 && i + 1 < argc) {
            cfg->old_pid_file = argv[++i];
        } else if (strcmp(argv[i], "--pid-file") == 0 && i + 1 < argc) {
            cfg->pid_file = argv[++i];
        } else if (strcmp(argv[i], "--health-timeout") == 0 && i + 1 < argc) {
            cfg->health_timeout_sec = atoi(argv[++i]);
            if (cfg->health_timeout_sec <= 0) {
                return false;
            }
        } else if (strcmp(argv[i], "--handoff-pending-file") == 0 && i + 1 < argc) {
            cfg->handoff_pending_file = argv[++i];
        } else if (strcmp(argv[i], "--handoff-ready-file") == 0 && i + 1 < argc) {
            cfg->handoff_ready_file = argv[++i];
        } else if (strcmp(argv[i], "--handoff-timeout") == 0 && i + 1 < argc) {
            cfg->handoff_timeout_sec = atoi(argv[++i]);
            if (cfg->handoff_timeout_sec <= 0) {
                return false;
            }
        } else if (strcmp(argv[i], "--force") == 0) {
            cfg->force = true;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            cfg->dry_run = true;
        } else if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            exit(EXIT_SUCCESS);
        } else {
            return false;
        }
    }
    return true;
}

int main(int argc, char **argv)
{
    struct config cfg = {
        .staged_dir = "/var/lib/sat-updater/staged/current",
        .install_root = "/opt/sat-firmware",
        .old_pid_file = NULL,
        .pid_file = NULL,
        .handoff_pending_file = NULL,
        .handoff_ready_file = NULL,
        .health_timeout_sec = 15,
        .handoff_timeout_sec = 30,
        .force = false,
        .dry_run = false,
    };
    struct manifest m;
    char manifest_path[PATH_MAX];
    char payload_path[PATH_MAX];
    char versions_dir[PATH_MAX];
    char version_dir[PATH_MAX];
    char installed_exe[PATH_MAX];
    char installed_manifest[PATH_MAX];
    pid_t candidate_pid = -1;

    if (!parse_args(argc, argv, &cfg)) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (join_path(manifest_path, sizeof(manifest_path), cfg.staged_dir, "manifest") != 0 ||
        join_path(payload_path, sizeof(payload_path), cfg.staged_dir, "payload") != 0 ||
        join_path(versions_dir, sizeof(versions_dir), cfg.install_root, "versions") != 0) {
        die_errno("construct paths");
    }

    read_manifest(manifest_path, &m);
    validate_payload(payload_path, &m);
    request_handoff_ack(&cfg, &m);

    if (join_path(version_dir, sizeof(version_dir), versions_dir, m.update_id) != 0 ||
        join_path(installed_exe, sizeof(installed_exe), version_dir, "firmware") != 0 ||
        join_path(installed_manifest, sizeof(installed_manifest), version_dir, "manifest") != 0) {
        die_errno("construct install paths");
    }

    mkdir_p(version_dir);
    copy_file_atomic(payload_path, installed_exe, 0755);
    copy_file_atomic(manifest_path, installed_manifest, 0644);

    printf("installed candidate %s version %s at %s\n", m.update_id, m.version, version_dir);

    if (cfg.dry_run) {
        printf("dry-run: not launching candidate or switching current\n");
        return EXIT_SUCCESS;
    }

    candidate_pid = start_candidate(installed_exe, cfg.health_timeout_sec);
    printf("candidate ready, pid=%ld\n", (long)candidate_pid);

    switch_current_symlink(cfg.install_root, version_dir);
    write_activation(version_dir, &m, candidate_pid);
    terminate_old_process(cfg.old_pid_file, candidate_pid);
    write_pid_file(cfg.pid_file, candidate_pid);
    clear_handoff_markers(&cfg);

    printf("activated %s; current -> %s\n", m.update_id, version_dir);
    return EXIT_SUCCESS;
}
