#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define SHA256_HEX_LEN 65
#define DEFAULT_WORK_DIR "/var/spool/sat-delta-updater/work"
#define DEFAULT_SAT_UPDATER "sat-updater"
#define MAX_PATCH_OPERATIONS 1000000ULL
#define MAX_AUTHORIZED_BYTES (1024ULL * 1024ULL * 1024ULL)

struct manifest {
    char delta_format[32];
    char update_id[128];
    char version[128];
    char patch[128];
    char compression[32];
    char patch_sha256[SHA256_HEX_LEN];
    char patch_size[32];
    char patch_decoded_sha256[SHA256_HEX_LEN];
    char patch_decoded_size[32];
    char base_sha256[SHA256_HEX_LEN];
    char base_size[32];
    char result_sha256[SHA256_HEX_LEN];
    char result_size[32];
    char payload_manifest[128];
    char payload_manifest_sha256[SHA256_HEX_LEN];
    char payload_manifest_size[32];
};

struct payload_manifest {
    char update_id[128];
    char version[128];
    char sha256[SHA256_HEX_LEN];
    char size[32];
};

struct opts {
    const char *bundle_dir;
    const char *base_path;
    const char *work_dir;
    const char *sat_updater;
    bool keep_work;
};

static bool cleanup_enabled;
static char cleanup_decoded_patch[PATH_MAX];
static char cleanup_reconstructed[PATH_MAX];
static char cleanup_work_dir[PATH_MAX];

static uint64_t parse_u64(const char *s, const char *label);

static void cleanup_apply_work(void)
{
    if (!cleanup_enabled) {
        return;
    }
    if (cleanup_decoded_patch[0] != '\0') {
        unlink(cleanup_decoded_patch);
    }
    if (cleanup_reconstructed[0] != '\0') {
        unlink(cleanup_reconstructed);
    }
    if (cleanup_work_dir[0] != '\0') {
        rmdir(cleanup_work_dir);
    }
    cleanup_enabled = false;
}

static void usage(FILE *out)
{
    fprintf(out,
            "Usage:\n"
            "  sat-delta-updater inspect <bundle-dir> --base <base-file>\n"
            "  sat-delta-updater apply <bundle-dir> --base <base-file> [options]\n\n"
            "Options:\n"
            "  --work-dir DIR       Default " DEFAULT_WORK_DIR "\n"
            "  --sat-updater PATH   Default " DEFAULT_SAT_UPDATER "\n"
            "  --keep-work          Keep decompressed patch and reconstructed payload\n\n"
            "Bundle layout:\n"
            "  manifest             Delta manifest\n"
            "  payload.manifest     Final sat-updater payload manifest\n"
            "  <PATCH from manifest>\n\n"
            "Supported compression algorithms: none, gzip, xz\n");
}

static void die(const char *msg)
{
    fprintf(stderr, "sat-delta-updater: %s: %s\n", msg, strerror(errno));
    exit(1);
}

static void die_msg(const char *msg)
{
    fprintf(stderr, "sat-delta-updater: %s\n", msg);
    exit(1);
}

static void log_info(const char *msg)
{
    fprintf(stderr, "sat-delta-updater: %s\n", msg);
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

static int mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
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
    for (char *p = tmp + 1; *p; p++) {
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

static off_t file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return -1;
    }
    return st.st_size;
}

static int copy_stream(FILE *in, FILE *out, uint64_t len)
{
    unsigned char buf[8192];

    while (len > 0) {
        size_t want = len < sizeof(buf) ? (size_t)len : sizeof(buf);
        size_t got = fread(buf, 1, want, in);
        if (got != want) {
            errno = ferror(in) ? errno : EIO;
            return -1;
        }
        if (fwrite(buf, 1, got, out) != got) {
            return -1;
        }
        len -= got;
    }
    return 0;
}

static int copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    FILE *out;
    unsigned char buf[8192];
    int rc;

    if (in == NULL) {
        return -1;
    }
    out = fopen(dst, "wb");
    if (out == NULL) {
        fclose(in);
        return -1;
    }
    rc = 0;
    for (;;) {
        size_t got = fread(buf, 1, sizeof(buf), in);
        if (got > 0 && fwrite(buf, 1, got, out) != got) {
            rc = -1;
            break;
        }
        if (got < sizeof(buf)) {
            if (ferror(in)) {
                rc = -1;
            }
            break;
        }
    }
    if (fclose(in) != 0) {
        rc = -1;
    }
    if (fclose(out) != 0) {
        rc = -1;
    }
    return rc;
}

static int sha256_file(const char *path, char out[SHA256_HEX_LEN])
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
        if (out[i] >= 'A' && out[i] <= 'F') {
            out[i] = (char)(out[i] - 'A' + 'a');
        }
    }
    return 0;
}

static bool valid_name(const char *s)
{
    if (*s == '\0') {
        return false;
    }
    for (; *s; s++) {
        bool ok = (*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z') ||
                  (*s >= '0' && *s <= '9') || *s == '.' || *s == '_' ||
                  *s == '-';
        if (!ok) {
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
        bool ok = (s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') ||
                  (s[i] >= 'A' && s[i] <= 'F');
        if (!ok) {
            return false;
        }
    }
    return true;
}

static void lower_hex(char *s)
{
    for (; *s; s++) {
        if (*s >= 'A' && *s <= 'F') {
            *s = (char)(*s - 'A' + 'a');
        }
    }
}

static bool valid_uint_text(const char *s)
{
    if (*s == '\0') {
        return false;
    }
    for (; *s; s++) {
        if (*s < '0' || *s > '9') {
            return false;
        }
    }
    return true;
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
    char *eq;
    char *key;
    char *value;

    line[strcspn(line, "\r\n")] = '\0';
    if (line[0] == '\0' || line[0] == '#') {
        return;
    }
    eq = strchr(line, '=');
    if (eq == NULL) {
        die_msg("invalid manifest line");
    }
    *eq = '\0';
    key = line;
    value = eq + 1;

    if (strcmp(key, "DELTA_FORMAT") == 0) {
        copy_value(m->delta_format, sizeof(m->delta_format), value);
    } else if (strcmp(key, "UPDATE_ID") == 0) {
        copy_value(m->update_id, sizeof(m->update_id), value);
    } else if (strcmp(key, "VERSION") == 0) {
        copy_value(m->version, sizeof(m->version), value);
    } else if (strcmp(key, "PATCH") == 0) {
        copy_value(m->patch, sizeof(m->patch), value);
    } else if (strcmp(key, "COMPRESSION") == 0) {
        copy_value(m->compression, sizeof(m->compression), value);
    } else if (strcmp(key, "PATCH_SHA256") == 0) {
        copy_value(m->patch_sha256, sizeof(m->patch_sha256), value);
    } else if (strcmp(key, "PATCH_SIZE") == 0) {
        copy_value(m->patch_size, sizeof(m->patch_size), value);
    } else if (strcmp(key, "PATCH_DECODED_SHA256") == 0) {
        copy_value(m->patch_decoded_sha256, sizeof(m->patch_decoded_sha256), value);
    } else if (strcmp(key, "PATCH_DECODED_SIZE") == 0) {
        copy_value(m->patch_decoded_size, sizeof(m->patch_decoded_size), value);
    } else if (strcmp(key, "BASE_SHA256") == 0) {
        copy_value(m->base_sha256, sizeof(m->base_sha256), value);
    } else if (strcmp(key, "BASE_SIZE") == 0) {
        copy_value(m->base_size, sizeof(m->base_size), value);
    } else if (strcmp(key, "RESULT_SHA256") == 0) {
        copy_value(m->result_sha256, sizeof(m->result_sha256), value);
    } else if (strcmp(key, "RESULT_SIZE") == 0) {
        copy_value(m->result_size, sizeof(m->result_size), value);
    } else if (strcmp(key, "PAYLOAD_MANIFEST") == 0) {
        copy_value(m->payload_manifest, sizeof(m->payload_manifest), value);
    } else if (strcmp(key, "PAYLOAD_MANIFEST_SHA256") == 0) {
        copy_value(m->payload_manifest_sha256,
                   sizeof(m->payload_manifest_sha256), value);
    } else if (strcmp(key, "PAYLOAD_MANIFEST_SIZE") == 0) {
        copy_value(m->payload_manifest_size, sizeof(m->payload_manifest_size), value);
    }
}

static void read_manifest(const char *path, struct manifest *m)
{
    FILE *f;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;

    memset(m, 0, sizeof(*m));
    f = fopen(path, "r");
    if (f == NULL) {
        die("open manifest");
    }

    while ((n = getline(&line, &cap, f)) >= 0) {
        (void)n;
        parse_manifest_line(m, line);
    }
    free(line);
    if (ferror(f)) {
        fclose(f);
        die("read manifest");
    }
    fclose(f);

    if (strcmp(m->delta_format, "SATDELTA1") != 0) {
        die_msg("manifest has unsupported DELTA_FORMAT");
    }
    if (!valid_name(m->update_id)) {
        die_msg("manifest missing or invalid UPDATE_ID");
    }
    if (m->version[0] == '\0') {
        die_msg("manifest missing VERSION");
    }
    if (!valid_name(m->patch)) {
        die_msg("manifest missing or invalid PATCH");
    }
    if (strcmp(m->compression, "none") != 0 && strcmp(m->compression, "gzip") != 0 &&
        strcmp(m->compression, "xz") != 0) {
        die_msg("manifest has unsupported COMPRESSION");
    }
    if (!valid_sha256(m->patch_sha256) ||
        !valid_sha256(m->patch_decoded_sha256) ||
        !valid_sha256(m->base_sha256) || !valid_sha256(m->result_sha256) ||
        !valid_sha256(m->payload_manifest_sha256)) {
        die_msg("manifest has invalid sha256 value");
    }
    if (!valid_uint_text(m->patch_size) ||
        !valid_uint_text(m->patch_decoded_size) ||
        !valid_uint_text(m->base_size) || !valid_uint_text(m->result_size) ||
        !valid_uint_text(m->payload_manifest_size)) {
        die_msg("manifest has invalid size value");
    }
    if (!valid_name(m->payload_manifest)) {
        die_msg("manifest missing or invalid PAYLOAD_MANIFEST");
    }
    if (parse_u64(m->patch_size, "patch") > MAX_AUTHORIZED_BYTES ||
        parse_u64(m->patch_decoded_size, "decoded patch") > MAX_AUTHORIZED_BYTES ||
        parse_u64(m->base_size, "base") > MAX_AUTHORIZED_BYTES ||
        parse_u64(m->result_size, "result") > MAX_AUTHORIZED_BYTES ||
        parse_u64(m->payload_manifest_size, "payload manifest") > 65536ULL) {
        die_msg("manifest size exceeds updater policy");
    }
    lower_hex(m->patch_sha256);
    lower_hex(m->patch_decoded_sha256);
    lower_hex(m->base_sha256);
    lower_hex(m->result_sha256);
    lower_hex(m->payload_manifest_sha256);
}

static void parse_payload_manifest_line(struct payload_manifest *m, char *line)
{
    char *eq;
    char *key;
    char *value;

    line[strcspn(line, "\r\n")] = '\0';
    if (line[0] == '\0' || line[0] == '#') {
        return;
    }
    eq = strchr(line, '=');
    if (eq == NULL) {
        die_msg("invalid payload manifest line");
    }
    *eq = '\0';
    key = line;
    value = eq + 1;

    if (strcmp(key, "UPDATE_ID") == 0) {
        copy_value(m->update_id, sizeof(m->update_id), value);
    } else if (strcmp(key, "VERSION") == 0) {
        copy_value(m->version, sizeof(m->version), value);
    } else if (strcmp(key, "SHA256") == 0) {
        copy_value(m->sha256, sizeof(m->sha256), value);
    } else if (strcmp(key, "SIZE") == 0) {
        copy_value(m->size, sizeof(m->size), value);
    }
}

static void read_payload_manifest(const char *path, struct payload_manifest *m)
{
    FILE *f;
    char *line = NULL;
    size_t cap = 0;

    memset(m, 0, sizeof(*m));
    f = fopen(path, "r");
    if (f == NULL) {
        die("open payload manifest");
    }
    while (getline(&line, &cap, f) >= 0) {
        parse_payload_manifest_line(m, line);
    }
    free(line);
    if (ferror(f)) {
        fclose(f);
        die("read payload manifest");
    }
    fclose(f);

    if (!valid_name(m->update_id) || m->version[0] == '\0' ||
        !valid_sha256(m->sha256) || !valid_uint_text(m->size)) {
        die_msg("payload manifest missing required delta binding fields");
    }
    lower_hex(m->sha256);
}

static void validate_manifest_binding(const struct manifest *delta,
                                      const struct payload_manifest *payload)
{
    if (strcmp(delta->update_id, payload->update_id) != 0 ||
        strcmp(delta->version, payload->version) != 0 ||
        strcmp(delta->result_sha256, payload->sha256) != 0 ||
        strcmp(delta->result_size, payload->size) != 0) {
        die_msg("delta and payload manifests describe different results");
    }
}

static uint64_t parse_u64(const char *s, const char *label)
{
    char *end = NULL;
    unsigned long long v;

    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        fprintf(stderr, "sat-delta-updater: invalid integer for %s\n", label);
        exit(1);
    }
    return (uint64_t)v;
}

static void validate_file(const char *path, const char *expected_size_text,
                          const char *expected_sha, const char *label)
{
    off_t actual_size = file_size(path);
    uint64_t expected_size = parse_u64(expected_size_text, label);
    char actual_sha[SHA256_HEX_LEN];

    if (actual_size < 0) {
        die(label);
    }
    if ((uint64_t)actual_size != expected_size) {
        fprintf(stderr,
                "sat-delta-updater: %s size mismatch: expected %llu got %llu\n",
                label, (unsigned long long)expected_size,
                (unsigned long long)actual_size);
        exit(1);
    }
    if (sha256_file(path, actual_sha) != 0) {
        die("sha256");
    }
    if (strcmp(actual_sha, expected_sha) != 0) {
        fprintf(stderr,
                "sat-delta-updater: %s sha256 mismatch: expected %s got %s\n",
                label, expected_sha, actual_sha);
        exit(1);
    }
}

static int spawn_to_file(const char *program, char *const argv[], const char *out_path,
                         uint64_t max_output)
{
    pid_t pid;
    int fd;
    int status;

    fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        close(fd);
        return -1;
    }
    if (pid == 0) {
        struct rlimit limit;

        limit.rlim_cur = (rlim_t)max_output;
        limit.rlim_max = (rlim_t)max_output;
        if ((uint64_t)limit.rlim_cur != max_output ||
            setrlimit(RLIMIT_FSIZE, &limit) != 0) {
            _exit(127);
        }
        if (dup2(fd, STDOUT_FILENO) < 0) {
            _exit(127);
        }
        close(fd);
        execvp(program, argv);
        _exit(127);
    }
    close(fd);
    if (waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static void decompress_patch(const struct manifest *m, const char *src, const char *dst)
{
    uint64_t decoded_size = parse_u64(m->patch_decoded_size, "decoded patch");

    if (strcmp(m->compression, "none") == 0) {
        if (copy_file(src, dst) != 0) {
            die("copy uncompressed patch");
        }
        return;
    }
    if (strcmp(m->compression, "gzip") == 0) {
        char *argv[] = {"gzip", "-dc", (char *)src, NULL};
        if (spawn_to_file("gzip", argv, dst, decoded_size) != 0) {
            die_msg("gzip decompression failed");
        }
        return;
    }
    if (strcmp(m->compression, "xz") == 0) {
        char *argv[] = {"xz", "-dc", (char *)src, NULL};
        if (spawn_to_file("xz", argv, dst, decoded_size) != 0) {
            die_msg("xz decompression failed");
        }
        return;
    }
    die_msg("unsupported compression");
}

static void copy_range(FILE *base, FILE *out, uint64_t offset, uint64_t len)
{
    unsigned char buf[8192];

    if (fseeko(base, (off_t)offset, SEEK_SET) != 0) {
        die("seek base");
    }
    while (len > 0) {
        size_t want = len < sizeof(buf) ? (size_t)len : sizeof(buf);
        size_t got = fread(buf, 1, want, base);
        if (got != want) {
            die_msg("base read failed while applying COPY");
        }
        if (fwrite(buf, 1, got, out) != got) {
            die("write reconstructed payload");
        }
        len -= got;
    }
}

static bool only_line_space(const char *s)
{
    for (; *s; s++) {
        if (*s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') {
            return false;
        }
    }
    return true;
}

static void apply_patch_file(const char *base_path, const char *patch_path,
                             const char *out_path, uint64_t base_size,
                             uint64_t result_size)
{
    FILE *base = fopen(base_path, "rb");
    FILE *patch = fopen(patch_path, "rb");
    FILE *out = fopen(out_path, "wb");
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    bool saw_end = false;
    uint64_t output_size = 0;
    uint64_t operations = 0;

    if (base == NULL || patch == NULL || out == NULL) {
        die("open patch inputs");
    }

    n = getline(&line, &cap, patch);
    if (n < 0 || strcmp(line, "SATDELTA1\n") != 0) {
        die_msg("unsupported or invalid patch header");
    }

    while ((n = getline(&line, &cap, patch)) >= 0) {
        unsigned long long a = 0;
        unsigned long long b = 0;
        int consumed = 0;

        if (strcmp(line, "END\n") == 0 || strcmp(line, "END\r\n") == 0) {
            saw_end = true;
            break;
        }
        if (n > 256) {
            die_msg("patch operation line too long");
        }
        operations++;
        if (operations > MAX_PATCH_OPERATIONS) {
            die_msg("patch has too many operations");
        }
        if (sscanf(line, "COPY %llu %llu %n", &a, &b, &consumed) == 2 &&
            consumed > 0 && only_line_space(line + consumed)) {
            if (b == 0 || (uint64_t)a > base_size ||
                (uint64_t)b > base_size - (uint64_t)a) {
                die_msg("patch COPY exceeds signed base size");
            }
            if (output_size > result_size ||
                (uint64_t)b > result_size - output_size) {
                die_msg("patch COPY exceeds signed result size");
            }
            copy_range(base, out, (uint64_t)a, (uint64_t)b);
            output_size += (uint64_t)b;
            continue;
        }
        consumed = 0;
        if (sscanf(line, "DATA %llu %n", &a, &consumed) == 1 &&
            consumed > 0 && only_line_space(line + consumed)) {
            int next;
            if (a == 0 || output_size > result_size ||
                (uint64_t)a > result_size - output_size) {
                die_msg("patch DATA exceeds signed result size");
            }
            if (copy_stream(patch, out, (uint64_t)a) != 0) {
                die_msg("patch DATA read/write failed");
            }
            next = fgetc(patch);
            if (next != '\n') {
                die_msg("patch DATA block missing trailing newline");
            }
            output_size += (uint64_t)a;
            continue;
        }
        die_msg("invalid patch operation");
    }

    free(line);
    if (!saw_end) {
        die_msg("patch ended before END operation");
    }
    if (fgetc(patch) != EOF) {
        die_msg("patch contains trailing data after END");
    }
    if (output_size != result_size) {
        die_msg("patch output does not match signed result size");
    }
    if (ferror(patch) || fclose(base) != 0 || fclose(patch) != 0 || fclose(out) != 0) {
        die("close patch files");
    }
}

static int run_sat_updater(const char *sat_updater, const char *payload,
                           const char *manifest)
{
    pid_t pid;
    int status;

    pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        execlp(sat_updater, sat_updater, "receive", payload, manifest, (char *)NULL);
        _exit(127);
    }
    if (waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    if (!WIFEXITED(status)) {
        errno = ECHILD;
        return -1;
    }
    return WEXITSTATUS(status);
}

static void verify_manifest_signature(const char *manifest_path)
{
    const char *mode = getenv("SAT_SIGNATURE_MODE");
    const char *verify_bin = getenv("SAT_MANIFEST_VERIFY_BIN");
    char sig_path[PATH_MAX];
    pid_t pid;
    int status;

    if (mode == NULL || mode[0] == '\0') {
        mode = "required";
    }
    if (strcmp(mode, "disabled") == 0) {
        return;
    }
    if (strcmp(mode, "optional") != 0 && strcmp(mode, "required") != 0) {
        die_msg("invalid SAT_SIGNATURE_MODE");
    }
    if (verify_bin == NULL || verify_bin[0] == '\0') {
        verify_bin = "sat-manifest-verify";
    }
    if (snprintf(sig_path, sizeof(sig_path), "%s.sig", manifest_path) >=
        (int)sizeof(sig_path)) {
        die_msg("signature path too long");
    }
    if (access(sig_path, R_OK) != 0) {
        if (strcmp(mode, "optional") == 0) {
            return;
        }
        die_msg("manifest signature not found");
    }

    pid = fork();
    if (pid < 0) {
        die("fork verifier");
    }
    if (pid == 0) {
        execlp(verify_bin, verify_bin, manifest_path, sig_path, (char *)NULL);
        _exit(127);
    }
    if (waitpid(pid, &status, 0) < 0) {
        die("wait verifier");
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        die_msg("manifest signature verification failed");
    }
}

static void parse_opts(int argc, char **argv, int start, struct opts *opts)
{
    opts->base_path = NULL;
    opts->work_dir = DEFAULT_WORK_DIR;
    opts->sat_updater = getenv("SAT_UPDATER");
    opts->keep_work = false;
    if (opts->sat_updater == NULL || opts->sat_updater[0] == '\0') {
        opts->sat_updater = DEFAULT_SAT_UPDATER;
    }

    for (int i = start; i < argc; i++) {
        if (strcmp(argv[i], "--base") == 0 && i + 1 < argc) {
            opts->base_path = argv[++i];
        } else if (strcmp(argv[i], "--work-dir") == 0 && i + 1 < argc) {
            opts->work_dir = argv[++i];
        } else if (strcmp(argv[i], "--sat-updater") == 0 && i + 1 < argc) {
            opts->sat_updater = argv[++i];
        } else if (strcmp(argv[i], "--keep-work") == 0) {
            opts->keep_work = true;
        } else {
            usage(stderr);
            exit(2);
        }
    }
    if (opts->base_path == NULL) {
        usage(stderr);
        exit(2);
    }
}

static void load_bundle(const struct opts *opts, struct manifest *m, char *manifest_path,
                        char *patch_path, char *payload_manifest_path)
{
    struct payload_manifest payload;

    if (join_path(manifest_path, PATH_MAX, opts->bundle_dir, "manifest") != 0) {
        die("manifest path");
    }
    read_manifest(manifest_path, m);
    verify_manifest_signature(manifest_path);
    if (join_path(patch_path, PATH_MAX, opts->bundle_dir, m->patch) != 0 ||
        join_path(payload_manifest_path, PATH_MAX, opts->bundle_dir,
                  m->payload_manifest) != 0) {
        die("bundle path");
    }
    validate_file(patch_path, m->patch_size, m->patch_sha256, "patch");
    validate_file(payload_manifest_path, m->payload_manifest_size,
                  m->payload_manifest_sha256, "payload manifest");
    verify_manifest_signature(payload_manifest_path);
    read_payload_manifest(payload_manifest_path, &payload);
    validate_manifest_binding(m, &payload);
}

static int cmd_inspect(const struct opts *opts)
{
    struct manifest m;
    char manifest_path[PATH_MAX];
    char patch_path[PATH_MAX];
    char payload_manifest_path[PATH_MAX];
    char patch_sha[SHA256_HEX_LEN];
    off_t patch_size;

    load_bundle(opts, &m, manifest_path, patch_path, payload_manifest_path);
    validate_file(opts->base_path, m.base_size, m.base_sha256, "base");
    patch_size = file_size(patch_path);
    if (patch_size < 0 || sha256_file(patch_path, patch_sha) != 0) {
        die("patch");
    }

    printf("UPDATE_ID=%s\n", m.update_id);
    printf("VERSION=%s\n", m.version);
    printf("COMPRESSION=%s\n", m.compression);
    printf("BASE_SIZE=%s\n", m.base_size);
    printf("BASE_SHA256=%s\n", m.base_sha256);
    printf("RESULT_SIZE=%s\n", m.result_size);
    printf("RESULT_SHA256=%s\n", m.result_sha256);
    printf("PATCH=%s\n", patch_path);
    printf("PATCH_SIZE=%llu\n", (unsigned long long)patch_size);
    printf("PATCH_SHA256=%s\n", patch_sha);
    printf("PAYLOAD_MANIFEST=%s\n", payload_manifest_path);
    printf("BUNDLE_STATUS=authenticated\n");
    return 0;
}

static int cmd_apply(const struct opts *opts)
{
    struct manifest m;
    char manifest_path[PATH_MAX];
    char patch_path[PATH_MAX];
    char payload_manifest_path[PATH_MAX];
    char update_work_dir[PATH_MAX];
    char decoded_patch[PATH_MAX];
    char reconstructed[PATH_MAX];
    uint64_t base_size;
    uint64_t result_size;
    int rc;

    load_bundle(opts, &m, manifest_path, patch_path, payload_manifest_path);
    validate_file(opts->base_path, m.base_size, m.base_sha256, "base");
    base_size = parse_u64(m.base_size, "base");
    result_size = parse_u64(m.result_size, "result");

    if (mkdir_p(opts->work_dir) != 0) {
        die("work dir");
    }
    if (snprintf(update_work_dir, sizeof(update_work_dir), "%s/%s.%ld",
                 opts->work_dir, m.update_id, (long)getpid()) >=
            (int)sizeof(update_work_dir)) {
        die("work path");
    }
    if (!opts->keep_work) {
        copy_value(cleanup_work_dir, sizeof(cleanup_work_dir), update_work_dir);
        cleanup_enabled = true;
        if (atexit(cleanup_apply_work) != 0) {
            die_msg("could not register work cleanup");
        }
    }
    if (mkdir_p(update_work_dir) != 0 ||
        join_path(decoded_patch, sizeof(decoded_patch), update_work_dir,
                  "patch.sdelta") != 0 ||
        join_path(reconstructed, sizeof(reconstructed), update_work_dir,
                  "payload") != 0) {
        die("work path");
    }
    if (!opts->keep_work) {
        copy_value(cleanup_decoded_patch, sizeof(cleanup_decoded_patch), decoded_patch);
        copy_value(cleanup_reconstructed, sizeof(cleanup_reconstructed), reconstructed);
    }

    log_info("decompressing patch");
    decompress_patch(&m, patch_path, decoded_patch);
    validate_file(decoded_patch, m.patch_decoded_size,
                  m.patch_decoded_sha256, "decoded patch");
    log_info("applying delta patch");
    apply_patch_file(opts->base_path, decoded_patch, reconstructed,
                     base_size, result_size);
    validate_file(reconstructed, m.result_size, m.result_sha256, "reconstructed payload");

    log_info("delegating reconstructed payload to sat-updater");
    rc = run_sat_updater(opts->sat_updater, reconstructed, payload_manifest_path);
    if (rc != 0) {
        fprintf(stderr, "sat-delta-updater: sat-updater exited %d\n", rc);
        return rc;
    }

    if (!opts->keep_work) {
        cleanup_apply_work();
    } else {
        printf("kept work dir: %s\n", update_work_dir);
    }
    printf("applied delta update %s\n", m.update_id);
    return 0;
}

int main(int argc, char **argv)
{
    const char *cmd;
    struct opts opts;

    if (argc < 3) {
        usage(stderr);
        return 2;
    }

    cmd = argv[1];
    opts.bundle_dir = argv[2];
    parse_opts(argc, argv, 3, &opts);

    if (strcmp(cmd, "inspect") == 0) {
        return cmd_inspect(&opts);
    }
    if (strcmp(cmd, "apply") == 0) {
        return cmd_apply(&opts);
    }
    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 ||
        strcmp(cmd, "-h") == 0) {
        usage(stdout);
        return 0;
    }

    usage(stderr);
    return 2;
}
