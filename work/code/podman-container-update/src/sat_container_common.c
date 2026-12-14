#define _POSIX_C_SOURCE 200809L

#include "sat_container_common.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void sc_now_utc(char *out, size_t out_size)
{
    time_t t = time(NULL);
    struct tm tm;

    gmtime_r(&t, &tm);
    strftime(out, out_size, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

void sc_die(const char *fmt, ...)
{
    va_list ap;

    fputs("sat-container: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

void sc_log(const char *fmt, ...)
{
    char stamp[32];
    va_list ap;

    sc_now_utc(stamp, sizeof(stamp));
    printf("[%s] sat-container: ", stamp);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

int sc_mkdir_p(const char *path)
{
    char tmp[SC_PATH_MAX];
    size_t len;

    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    len = strlen(tmp);
    if (len == 0) {
        return 0;
    }
    if (tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
    }

    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }

    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

int sc_join_path(char *out, size_t out_size, const char *a, const char *b)
{
    int n = snprintf(out, out_size, "%s/%s", a, b);

    if (n < 0 || (size_t)n >= out_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int sc_copy_file(const char *src, const char *dst)
{
    int in_fd;
    int out_fd;
    char buf[16384];

    in_fd = open(src, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0) {
        return -1;
    }

    out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out_fd < 0) {
        close(in_fd);
        return -1;
    }

    for (;;) {
        ssize_t n = read(in_fd, buf, sizeof(buf));
        char *p = buf;

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(in_fd);
            close(out_fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        while (n > 0) {
            ssize_t written = write(out_fd, p, (size_t)n);

            if (written < 0) {
                if (errno == EINTR) {
                    continue;
                }
                close(in_fd);
                close(out_fd);
                return -1;
            }
            p += written;
            n -= written;
        }
    }

    if (fsync(out_fd) != 0) {
        close(in_fd);
        close(out_fd);
        return -1;
    }

    close(in_fd);
    close(out_fd);
    return 0;
}

off_t sc_file_size(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0) {
        return -1;
    }
    return st.st_size;
}

int sc_sha256_file(const char *path, char out[SC_SHA256_HEX])
{
    int pipefd[2];
    pid_t pid;
    int status;
    size_t pos = 0;

    if (pipe(pipefd) != 0) {
        return -1;
    }

    pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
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
    while (pos < 64) {
        ssize_t n = read(pipefd[0], out + pos, 64 - pos);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(pipefd[0]);
            waitpid(pid, &status, 0);
            return -1;
        }
        if (n == 0) {
            break;
        }
        pos += (size_t)n;
    }
    close(pipefd[0]);

    if (waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    if (pos != 64 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        errno = EIO;
        return -1;
    }

    out[64] = '\0';
    for (size_t i = 0; i < 64; i++) {
        out[i] = (char)tolower((unsigned char)out[i]);
    }
    return 0;
}

int sc_write_state(const char *state_dir, const char *state, const char *message,
                   const char *update_id)
{
    char tmp_path[SC_PATH_MAX];
    char path[SC_PATH_MAX];
    char stamp[32];
    FILE *f;

    if (sc_mkdir_p(state_dir) != 0 ||
        sc_join_path(path, sizeof(path), state_dir, "state") != 0 ||
        snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", path, (long)getpid()) >=
            (int)sizeof(tmp_path)) {
        return -1;
    }

    sc_now_utc(stamp, sizeof(stamp));
    f = fopen(tmp_path, "w");
    if (f == NULL) {
        return -1;
    }
    fprintf(f, "STATE=%s\n", state);
    fprintf(f, "MESSAGE=%s\n", message != NULL ? message : "");
    fprintf(f, "UPDATE_ID=%s\n", update_id != NULL ? update_id : "");
    fprintf(f, "UPDATED_AT=%s\n", stamp);
    if (fclose(f) != 0) {
        return -1;
    }

    return rename(tmp_path, path);
}

int sc_read_key_file(const char *path, const char *key, char *out, size_t out_size)
{
    FILE *f = fopen(path, "r");
    char line[4096];
    size_t key_len = strlen(key);

    if (f == NULL) {
        return -1;
    }

    while (fgets(line, sizeof(line), f) != NULL) {
        char *value;
        size_t len;

        if (strncmp(line, key, key_len) != 0 || line[key_len] != '=') {
            continue;
        }
        value = line + key_len + 1;
        len = strcspn(value, "\r\n");
        value[len] = '\0';
        if (snprintf(out, out_size, "%s", value) >= (int)out_size) {
            fclose(f);
            errno = ENAMETOOLONG;
            return -1;
        }
        fclose(f);
        return 0;
    }

    fclose(f);
    errno = ENOENT;
    return -1;
}

bool sc_valid_id(const char *s)
{
    if (s == NULL || *s == '\0') {
        return false;
    }
    for (; *s != '\0'; s++) {
        if (!isalnum((unsigned char)*s) && *s != '.' && *s != '_' && *s != '-') {
            return false;
        }
    }
    return true;
}

bool sc_valid_uint(const char *s)
{
    if (s == NULL || *s == '\0') {
        return false;
    }
    for (; *s != '\0'; s++) {
        if (!isdigit((unsigned char)*s)) {
            return false;
        }
    }
    return true;
}

bool sc_valid_sha256(const char *s)
{
    if (s == NULL || strlen(s) != 64) {
        return false;
    }
    for (size_t i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

bool sc_valid_image_name(const char *s)
{
    if (s == NULL || *s == '\0' || *s == '/' || strstr(s, "..") != NULL) {
        return false;
    }
    for (; *s != '\0'; s++) {
        if (!isalnum((unsigned char)*s) && *s != '.' && *s != '_' &&
            *s != '-' && *s != '/') {
            return false;
        }
    }
    return true;
}

bool sc_valid_basename(const char *s)
{
    if (s == NULL || *s == '\0' || strchr(s, '/') != NULL || strstr(s, "..") != NULL) {
        return false;
    }
    for (; *s != '\0'; s++) {
        if (!isalnum((unsigned char)*s) && *s != '.' && *s != '_' && *s != '-') {
            return false;
        }
    }
    return true;
}

static bool valid_network_mode(const char *s)
{
    if (s == NULL || *s == '\0') {
        return false;
    }
    for (; *s != '\0'; s++) {
        if (!isalnum((unsigned char)*s) && *s != '.' && *s != '_' && *s != '-' &&
            *s != ':' && *s != '/') {
            return false;
        }
    }
    return true;
}

static void manifest_set(struct sc_manifest *m, const char *key, const char *value)
{
    if (strcmp(key, "UPDATE_ID") == 0) {
        snprintf(m->update_id, sizeof(m->update_id), "%s", value);
    } else if (strcmp(key, "VERSION") == 0) {
        snprintf(m->version, sizeof(m->version), "%s", value);
    } else if (strcmp(key, "IMAGE_NAME") == 0) {
        snprintf(m->image_name, sizeof(m->image_name), "%s", value);
    } else if (strcmp(key, "IMAGE_TAG") == 0) {
        snprintf(m->image_tag, sizeof(m->image_tag), "%s", value);
    } else if (strcmp(key, "IMAGE_TAR") == 0) {
        snprintf(m->image_tar, sizeof(m->image_tar), "%s", value);
    } else if (strcmp(key, "IMAGE_SHA256") == 0) {
        snprintf(m->image_sha256, sizeof(m->image_sha256), "%s", value);
    } else if (strcmp(key, "IMAGE_SIZE") == 0) {
        snprintf(m->image_size, sizeof(m->image_size), "%s", value);
    } else if (strcmp(key, "IMAGE_DIGEST") == 0) {
        snprintf(m->image_digest, sizeof(m->image_digest), "%s", value);
    } else if (strcmp(key, "TARGET") == 0) {
        snprintf(m->target, sizeof(m->target), "%s", value);
    } else if (strcmp(key, "SECURITY_VERSION") == 0) {
        snprintf(m->security_version, sizeof(m->security_version), "%s", value);
    } else if (strcmp(key, "KEY_ID") == 0) {
        snprintf(m->key_id, sizeof(m->key_id), "%s", value);
    } else if (strcmp(key, "SIGNATURE_ALG") == 0) {
        snprintf(m->signature_alg, sizeof(m->signature_alg), "%s", value);
    } else if (strcmp(key, "NETWORK_MODE") == 0) {
        snprintf(m->network_mode, sizeof(m->network_mode), "%s", value);
    } else if (strcmp(key, "HEALTH_CMD") == 0) {
        snprintf(m->health_cmd, sizeof(m->health_cmd), "%s", value);
    } else if (strcmp(key, "HEALTH_TIMEOUT_SEC") == 0) {
        m->health_timeout_sec = atoi(value);
    }
}

int sc_parse_manifest(const char *path, struct sc_manifest *m, char *err, size_t err_size)
{
    FILE *f;
    char line[4096];
    unsigned long line_no = 0;

    memset(m, 0, sizeof(*m));
    snprintf(m->network_mode, sizeof(m->network_mode), "none");
    m->health_timeout_sec = 60;

    f = fopen(path, "r");
    if (f == NULL) {
        snprintf(err, err_size, "manifest open failed: %s", strerror(errno));
        return -1;
    }

    while (fgets(line, sizeof(line), f) != NULL) {
        char *eq;
        char *key;
        char *value;
        size_t len;

        line_no++;
        len = strcspn(line, "\r\n");
        line[len] = '\0';
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        eq = strchr(line, '=');
        if (eq == NULL) {
            snprintf(err, err_size, "line %lu missing '='", line_no);
            fclose(f);
            return -1;
        }
        *eq = '\0';
        key = line;
        value = eq + 1;
        manifest_set(m, key, value);
    }
    fclose(f);

    if (!sc_valid_id(m->update_id)) {
        snprintf(err, err_size, "invalid or missing UPDATE_ID");
        return -1;
    }
    if (m->version[0] == '\0') {
        snprintf(err, err_size, "missing VERSION");
        return -1;
    }
    if (!sc_valid_image_name(m->image_name)) {
        snprintf(err, err_size, "invalid or missing IMAGE_NAME");
        return -1;
    }
    if (!sc_valid_id(m->image_tag)) {
        snprintf(err, err_size, "invalid or missing IMAGE_TAG");
        return -1;
    }
    if (!sc_valid_basename(m->image_tar)) {
        snprintf(err, err_size, "invalid or missing IMAGE_TAR");
        return -1;
    }
    if (!sc_valid_sha256(m->image_sha256)) {
        snprintf(err, err_size, "invalid or missing IMAGE_SHA256");
        return -1;
    }
    if (!sc_valid_uint(m->image_size)) {
        snprintf(err, err_size, "invalid or missing IMAGE_SIZE");
        return -1;
    }
    if (m->target[0] == '\0') {
        snprintf(err, err_size, "missing TARGET");
        return -1;
    }
    if (!sc_valid_uint(m->security_version)) {
        snprintf(err, err_size, "invalid or missing SECURITY_VERSION");
        return -1;
    }
    if (!sc_valid_id(m->key_id)) {
        snprintf(err, err_size, "invalid or missing KEY_ID");
        return -1;
    }
    if (strcmp(m->signature_alg, "ed25519") != 0) {
        snprintf(err, err_size, "invalid or unsupported SIGNATURE_ALG");
        return -1;
    }
    if (!valid_network_mode(m->network_mode)) {
        snprintf(err, err_size, "invalid NETWORK_MODE");
        return -1;
    }
    if (m->health_timeout_sec < 1 || m->health_timeout_sec > 3600) {
        snprintf(err, err_size, "invalid HEALTH_TIMEOUT_SEC");
        return -1;
    }
    return 0;
}

int sc_verify_manifest_signature(const char *manifest_path, char *err, size_t err_size)
{
    const char *mode = getenv("SAT_SIGNATURE_MODE");
    const char *verify_bin = getenv("SAT_MANIFEST_VERIFY_BIN");
    char sig_path[SC_PATH_MAX];
    pid_t pid;
    int status;

    if (mode == NULL || mode[0] == '\0') {
        mode = "required";
    }
    if (strcmp(mode, "disabled") == 0) {
        return 0;
    }
    if (strcmp(mode, "optional") != 0 && strcmp(mode, "required") != 0) {
        snprintf(err, err_size, "invalid SAT_SIGNATURE_MODE");
        return -1;
    }
    if (verify_bin == NULL || verify_bin[0] == '\0') {
        verify_bin = "sat-manifest-verify";
    }
    if (snprintf(sig_path, sizeof(sig_path), "%s.sig", manifest_path) >=
        (int)sizeof(sig_path)) {
        snprintf(err, err_size, "signature path too long");
        return -1;
    }
    if (access(sig_path, R_OK) != 0) {
        if (strcmp(mode, "optional") == 0) {
            return 0;
        }
        snprintf(err, err_size, "manifest signature not found: %s", sig_path);
        return -1;
    }

    pid = fork();
    if (pid < 0) {
        snprintf(err, err_size, "verifier fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        execlp(verify_bin, verify_bin, manifest_path, sig_path, (char *)NULL);
        _exit(127);
    }
    if (waitpid(pid, &status, 0) < 0) {
        snprintf(err, err_size, "verifier wait failed: %s", strerror(errno));
        return -1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        snprintf(err, err_size, "manifest signature verification failed");
        return -1;
    }
    return 0;
}

void sc_print_manifest(const struct sc_manifest *m)
{
    char ref[SC_FIELD_MAX * 2];

    sc_image_ref(m, ref, sizeof(ref));
    printf("UPDATE_ID=%s\n", m->update_id);
    printf("VERSION=%s\n", m->version);
    printf("IMAGE_REF=%s\n", ref);
    printf("IMAGE_TAR=%s\n", m->image_tar);
    printf("IMAGE_SIZE=%s\n", m->image_size);
    printf("IMAGE_SHA256=%s\n", m->image_sha256);
    printf("IMAGE_DIGEST=%s\n", m->image_digest[0] != '\0' ? m->image_digest : "unset");
    printf("TARGET=%s\n", m->target);
    printf("SECURITY_VERSION=%s\n", m->security_version);
    printf("KEY_ID=%s\n", m->key_id);
    printf("SIGNATURE_ALG=%s\n", m->signature_alg);
    printf("NETWORK_MODE=%s\n", m->network_mode);
    printf("HEALTH_TIMEOUT_SEC=%d\n", m->health_timeout_sec);
}

void sc_image_ref(const struct sc_manifest *m, char *out, size_t out_size)
{
    int n = snprintf(out, out_size, "%s:%s", m->image_name, m->image_tag);

    if (n < 0 || (size_t)n >= out_size) {
        sc_die("image reference too long");
    }
}

void sc_safe_name(const char *in, char *out, size_t out_size)
{
    size_t pos = 0;

    if (out_size == 0) {
        return;
    }
    for (; *in != '\0' && pos + 1 < out_size; in++) {
        unsigned char c = (unsigned char)*in;

        if (isalnum(c) || c == '.' || c == '_' || c == '-') {
            out[pos++] = (char)c;
        } else {
            out[pos++] = '-';
        }
    }
    out[pos] = '\0';
}
