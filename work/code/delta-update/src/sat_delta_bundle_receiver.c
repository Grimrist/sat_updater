/*
 * VM-side UDP differential bundle receiver.
 *
 * Receives packets from host_sat_delta_bundle_send.py, reconstructs a
 * sat-delta-updater bundle, then applies it against the configured base
 * payload.
 */

#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_PACKET 65535
#define MAX_INDEX_FILES 32
#define MAX_MANIFEST_BYTES 65536
#define MAX_MANIFEST_SIGNATURE_BYTES 4096
#define MAX_INDEX_BYTES 65536
#define MAX_AUTHORIZED_FILE_BYTES (1024ULL * 1024ULL * 1024ULL)
#define MAX_AUTHORIZED_CHUNKS 65535UL
#define MAX_STATUS_WINDOW_CHUNKS 128UL
#define DEFAULT_PORT 40501
#define DEFAULT_ROOT "/var/spool/sat-delta-updater/network"
#define DEFAULT_BASE "/var/lib/sat-updater/staged/current/payload"
#define DEFAULT_DELTA_UPDATER "sat-delta-updater"

struct packet {
    char kind[16];
    char update_id[128];
    char name[128];
    unsigned long index;
    unsigned long total;
    char sha256[65];
    unsigned long size;
    char *b64;
};

struct index_entry {
    char name[128];
    unsigned long size;
    char sha256[65];
    unsigned long chunks;
};

struct authorization {
    char update_id[128];
    char patch[128];
    unsigned long long patch_size;
    char patch_sha256[65];
    char payload_manifest[128];
    unsigned long long payload_manifest_size;
    char payload_manifest_sha256[65];
};

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s [--port 40501] [--root DIR] [--base FILE] "
            "[--delta-updater PATH] [--work-dir DIR]\n",
            prog);
}

static void now_utc(char *out, size_t out_size)
{
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, out_size, "%Y-%m-%dT%H:%M:%SZ", &tm);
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

static bool valid_name(const char *s)
{
    return strcmp(s, "-") == 0 || valid_id(s);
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

static void lower_hex(char *s)
{
    for (; *s; s++) {
        *s = (char)tolower((unsigned char)*s);
    }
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

static int join_path(char *out, size_t out_size, const char *a, const char *b)
{
    int n = snprintf(out, out_size, "%s/%s", a, b);
    if (n < 0 || (size_t)n >= out_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

static int write_file(const char *path, const unsigned char *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return -1;
    }
    while (len > 0) {
        ssize_t n = write(fd, data, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        data += n;
        len -= (size_t)n;
    }
    if (fsync(fd) != 0) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int copy_stream(int in_fd, int out_fd)
{
    unsigned char buf[8192];
    for (;;) {
        ssize_t n = read(in_fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return 0;
        }
        unsigned char *p = buf;
        while (n > 0) {
            ssize_t w = write(out_fd, p, (size_t)n);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return -1;
            }
            p += w;
            n -= w;
        }
    }
}

static int file_size(const char *path, unsigned long *out)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return -1;
    }
    if (st.st_size < 0) {
        errno = EINVAL;
        return -1;
    }
    *out = (unsigned long)st.st_size;
    return 0;
}

static int sha256_file(const char *path, char out[65])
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
    lower_hex(out);
    return 0;
}

static int run_manifest_verify(const char *manifest, const char *sig)
{
    const char *verify_bin = getenv("SAT_MANIFEST_VERIFY_BIN");
    pid_t pid;
    int status;

    if (verify_bin == NULL || verify_bin[0] == '\0') {
        verify_bin = "sat-manifest-verify";
    }
    pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        execlp(verify_bin, verify_bin, manifest, sig, (char *)NULL);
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

static bool valid_uint_text(const char *s)
{
    if (*s == '\0') {
        return false;
    }
    for (; *s; s++) {
        if (!isdigit((unsigned char)*s)) {
            return false;
        }
    }
    return true;
}

static int parse_ull_value(const char *s, unsigned long long *out)
{
    char *end = NULL;

    if (!valid_uint_text(s)) {
        errno = EINVAL;
        return -1;
    }
    errno = 0;
    *out = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int read_kv_value(const char *path, const char *key, char *out, size_t out_size)
{
    FILE *f;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    size_t key_len = strlen(key);
    bool found = false;

    f = fopen(path, "r");
    if (f == NULL) {
        return -1;
    }
    while ((n = getline(&line, &cap, f)) >= 0) {
        char *eq;
        char *value;

        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0 || line[0] == '#') {
            continue;
        }
        eq = strchr(line, '=');
        if (eq == NULL || (size_t)(eq - line) != key_len ||
            memcmp(line, key, key_len) != 0) {
            continue;
        }
        if (found) {
            free(line);
            fclose(f);
            errno = EINVAL;
            return -1;
        }
        value = eq + 1;
        if (strlen(value) >= out_size) {
            free(line);
            fclose(f);
            errno = EOVERFLOW;
            return -1;
        }
        strcpy(out, value);
        found = true;
    }
    free(line);
    if (ferror(f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    if (!found) {
        errno = ENOENT;
        return -1;
    }
    return 0;
}

static bool authorization_from_file(const char *manifest, const char *update_id,
                                    struct authorization *auth,
                                    char *msg, size_t msg_size)
{
    char value[128];

    memset(auth, 0, sizeof(*auth));
    if (read_kv_value(manifest, "UPDATE_ID", auth->update_id,
                      sizeof(auth->update_id)) != 0 ||
        strcmp(auth->update_id, update_id) != 0) {
        snprintf(msg, msg_size, "manifest UPDATE_ID mismatch");
        return false;
    }
    if (read_kv_value(manifest, "PATCH", auth->patch, sizeof(auth->patch)) != 0 ||
        !valid_name(auth->patch) || strcmp(auth->patch, "-") == 0) {
        snprintf(msg, msg_size, "manifest has invalid PATCH");
        return false;
    }
    if (read_kv_value(manifest, "PATCH_SIZE", value, sizeof(value)) != 0 ||
        parse_ull_value(value, &auth->patch_size) != 0 ||
        auth->patch_size > MAX_AUTHORIZED_FILE_BYTES) {
        snprintf(msg, msg_size, "manifest has invalid PATCH_SIZE");
        return false;
    }
    if (read_kv_value(manifest, "PATCH_SHA256", auth->patch_sha256,
                      sizeof(auth->patch_sha256)) != 0 ||
        !valid_sha256(auth->patch_sha256)) {
        snprintf(msg, msg_size, "manifest has invalid PATCH_SHA256");
        return false;
    }
    if (read_kv_value(manifest, "PAYLOAD_MANIFEST", auth->payload_manifest,
                      sizeof(auth->payload_manifest)) != 0 ||
        !valid_name(auth->payload_manifest) ||
        strcmp(auth->payload_manifest, "-") == 0) {
        snprintf(msg, msg_size, "manifest has invalid PAYLOAD_MANIFEST");
        return false;
    }
    if (read_kv_value(manifest, "PAYLOAD_MANIFEST_SIZE", value,
                      sizeof(value)) != 0 ||
        parse_ull_value(value, &auth->payload_manifest_size) != 0 ||
        auth->payload_manifest_size > MAX_MANIFEST_BYTES) {
        snprintf(msg, msg_size, "manifest has invalid PAYLOAD_MANIFEST_SIZE");
        return false;
    }
    if (read_kv_value(manifest, "PAYLOAD_MANIFEST_SHA256",
                      auth->payload_manifest_sha256,
                      sizeof(auth->payload_manifest_sha256)) != 0 ||
        !valid_sha256(auth->payload_manifest_sha256)) {
        snprintf(msg, msg_size, "manifest has invalid PAYLOAD_MANIFEST_SHA256");
        return false;
    }
    lower_hex(auth->patch_sha256);
    lower_hex(auth->payload_manifest_sha256);
    return true;
}

static int write_authorization(const char *update_dir,
                               const struct authorization *auth)
{
    char path[PATH_MAX];
    char tmp[PATH_MAX];
    char buf[1024];
    int n;

    if (join_path(path, sizeof(path), update_dir, "authorized") != 0) {
        return -1;
    }
    n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    n = snprintf(buf, sizeof(buf),
                 "UPDATE_ID=%s\nPATCH=%s\nPATCH_SIZE=%llu\nPATCH_SHA256=%s\n"
                 "PAYLOAD_MANIFEST=%s\nPAYLOAD_MANIFEST_SIZE=%llu\n"
                 "PAYLOAD_MANIFEST_SHA256=%s\n",
                 auth->update_id, auth->patch, auth->patch_size,
                 auth->patch_sha256, auth->payload_manifest,
                 auth->payload_manifest_size, auth->payload_manifest_sha256);
    if (n < 0 || (size_t)n >= sizeof(buf) ||
        write_file(tmp, (const unsigned char *)buf, (size_t)n) != 0) {
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static bool load_authorization(const char *update_dir, const char *update_id,
                               struct authorization *auth,
                               char *msg, size_t msg_size)
{
    char path[PATH_MAX];

    if (join_path(path, sizeof(path), update_dir, "authorized") != 0 ||
        !authorization_from_file(path, update_id, auth, msg, msg_size)) {
        if (errno == ENOENT) {
            snprintf(msg, msg_size,
                     "signed delta manifest required before bundle data");
        }
        return false;
    }
    return true;
}

static int run_delta_updater(const char *delta_updater, const char *bundle,
                             const char *base, const char *work_dir)
{
    pid_t pid = fork();
    int status;

    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        if (work_dir != NULL && work_dir[0] != '\0') {
            execlp(delta_updater, delta_updater, "apply", bundle, "--base", base,
                   "--work-dir", work_dir, (char *)NULL);
        } else {
            execlp(delta_updater, delta_updater, "apply", bundle, "--base", base,
                   (char *)NULL);
        }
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

static int b64_value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (int)(c - 'A');
    }
    if (c >= 'a' && c <= 'z') {
        return (int)(c - 'a') + 26;
    }
    if (c >= '0' && c <= '9') {
        return (int)(c - '0') + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

static int b64_decode(const char *in, unsigned char **out, size_t *out_len)
{
    size_t len = strlen(in);
    size_t cap = (len / 4 + 1) * 3;
    unsigned char *buf = malloc(cap > 0 ? cap : 1);
    unsigned int val = 0;
    int valb = -8;
    size_t pos = 0;

    if (buf == NULL) {
        return -1;
    }

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)in[i];
        int decoded;
        if (isspace(c)) {
            continue;
        }
        if (c == '=') {
            break;
        }
        decoded = b64_value(c);
        if (decoded < 0) {
            free(buf);
            errno = EINVAL;
            return -1;
        }
        val = (val << 6) | (unsigned int)decoded;
        valb += 6;
        if (valb >= 0) {
            if (pos >= cap) {
                free(buf);
                errno = EOVERFLOW;
                return -1;
            }
            buf[pos++] = (unsigned char)((val >> valb) & 0xFF);
            valb -= 8;
        }
    }

    *out = buf;
    *out_len = pos;
    return 0;
}

static int parse_packet(char *buf, struct packet *p)
{
    char *save = NULL;
    char *tok;
    char *end = NULL;

    memset(p, 0, sizeof(*p));

    tok = strtok_r(buf, " ", &save);
    if (tok == NULL || strcmp(tok, "SATBND/1") != 0) {
        errno = EPROTO;
        return -1;
    }

    tok = strtok_r(NULL, " ", &save);
    if (tok == NULL || strlen(tok) >= sizeof(p->kind)) {
        errno = EPROTO;
        return -1;
    }
    strcpy(p->kind, tok);

    tok = strtok_r(NULL, " ", &save);
    if (tok == NULL || strlen(tok) >= sizeof(p->update_id) || !valid_id(tok)) {
        errno = EPROTO;
        return -1;
    }
    strcpy(p->update_id, tok);

    tok = strtok_r(NULL, " ", &save);
    if (tok == NULL || strlen(tok) >= sizeof(p->name) || !valid_name(tok)) {
        errno = EPROTO;
        return -1;
    }
    strcpy(p->name, tok);

    tok = strtok_r(NULL, " ", &save);
    if (tok == NULL) {
        errno = EPROTO;
        return -1;
    }
    errno = 0;
    p->index = strtoul(tok, &end, 10);
    if (errno != 0 || end == tok || *end != '\0') {
        errno = EPROTO;
        return -1;
    }

    tok = strtok_r(NULL, " ", &save);
    if (tok == NULL) {
        errno = EPROTO;
        return -1;
    }
    errno = 0;
    p->total = strtoul(tok, &end, 10);
    if (errno != 0 || end == tok || *end != '\0') {
        errno = EPROTO;
        return -1;
    }

    tok = strtok_r(NULL, " ", &save);
    if (tok == NULL || strlen(tok) >= sizeof(p->sha256) || !valid_sha256(tok)) {
        errno = EPROTO;
        return -1;
    }
    strcpy(p->sha256, tok);
    lower_hex(p->sha256);

    tok = strtok_r(NULL, " ", &save);
    if (tok == NULL) {
        errno = EPROTO;
        return -1;
    }
    errno = 0;
    p->size = strtoul(tok, &end, 10);
    if (errno != 0 || end == tok || *end != '\0') {
        errno = EPROTO;
        return -1;
    }

    p->b64 = save;
    if (p->b64 == NULL) {
        errno = EPROTO;
        return -1;
    }
    while (*p->b64 == ' ') {
        p->b64++;
    }
    return 0;
}

static void send_ack(int sock, const struct sockaddr_in *peer, socklen_t peer_len,
                     const struct packet *p, bool ok, const char *msg)
{
    char ack[512];
    int n = snprintf(ack, sizeof(ack), "ACK %s %s %s %lu %s %s",
                     p->kind[0] ? p->kind : "UNKNOWN",
                     p->update_id[0] ? p->update_id : "-",
                     p->name[0] ? p->name : "-",
                     p->index,
                     ok ? "OK" : "ERR",
                     msg);
    if (n > 0) {
        sendto(sock, ack, (size_t)n, 0, (const struct sockaddr *)peer, peer_len);
    }
}

static int parse_index(const char *path, struct index_entry *entries,
                       size_t *entry_count)
{
    FILE *f = fopen(path, "r");
    char line[512];
    size_t count = 0;

    if (f == NULL) {
        return -1;
    }

    while (fgets(line, sizeof(line), f) != NULL) {
        char tag[16];
        struct index_entry e;

        if (line[0] == '\n' || line[0] == '#') {
            continue;
        }
        memset(&e, 0, sizeof(e));
        if (sscanf(line, "%15s %127s %lu %64s %lu", tag, e.name, &e.size,
                   e.sha256, &e.chunks) != 5 ||
            strcmp(tag, "FILE") != 0 ||
            !valid_name(e.name) || strcmp(e.name, "-") == 0 ||
            !valid_sha256(e.sha256) || e.chunks == 0 ||
            e.chunks > MAX_AUTHORIZED_CHUNKS ||
            (unsigned long long)e.size > MAX_AUTHORIZED_FILE_BYTES) {
            fclose(f);
            errno = EPROTO;
            return -1;
        }
        lower_hex(e.sha256);
        if (count >= MAX_INDEX_FILES) {
            fclose(f);
            errno = E2BIG;
            return -1;
        }
        for (size_t i = 0; i < count; i++) {
            if (strcmp(entries[i].name, e.name) == 0) {
                fclose(f);
                errno = EEXIST;
                return -1;
            }
        }
        entries[count++] = e;
    }

    if (ferror(f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    *entry_count = count;
    return 0;
}

static bool validate_index_authorization(const struct index_entry *entries,
                                         size_t entry_count,
                                         const struct authorization *auth,
                                         char *msg, size_t msg_size)
{
    char payload_sig[256];
    bool have_patch = false;
    bool have_payload = false;
    bool have_payload_sig = false;

    if (snprintf(payload_sig, sizeof(payload_sig), "%s.sig",
                 auth->payload_manifest) >= (int)sizeof(payload_sig)) {
        snprintf(msg, msg_size, "payload signature name too long");
        return false;
    }
    for (size_t i = 0; i < entry_count; i++) {
        const struct index_entry *e = &entries[i];

        if (strcmp(e->name, auth->patch) == 0) {
            if ((unsigned long long)e->size != auth->patch_size ||
                strcmp(e->sha256, auth->patch_sha256) != 0) {
                snprintf(msg, msg_size, "index patch metadata is not authorized");
                return false;
            }
            have_patch = true;
        } else if (strcmp(e->name, auth->payload_manifest) == 0) {
            if ((unsigned long long)e->size != auth->payload_manifest_size ||
                strcmp(e->sha256, auth->payload_manifest_sha256) != 0) {
                snprintf(msg, msg_size,
                         "index payload manifest metadata is not authorized");
                return false;
            }
            have_payload = true;
        } else if (strcmp(e->name, payload_sig) == 0) {
            if (e->size > MAX_MANIFEST_SIGNATURE_BYTES) {
                snprintf(msg, msg_size, "payload manifest signature too large");
                return false;
            }
            have_payload_sig = true;
        } else {
            snprintf(msg, msg_size, "index contains unauthorized file %.80s", e->name);
            return false;
        }
    }
    if (entry_count != 3 || !have_patch || !have_payload || !have_payload_sig) {
        snprintf(msg, msg_size, "index missing required authorized bundle files");
        return false;
    }
    return true;
}

static bool report_file_status(const char *update_dir, const struct packet *p,
                               const struct index_entry *entry,
                               const unsigned char *data, size_t data_len,
                               char *msg, size_t msg_size)
{
    char chunk_root[PATH_MAX];
    char chunk_dir[PATH_MAX];
    char part[PATH_MAX];
    char part_name[64];

    if (join_path(chunk_root, sizeof(chunk_root), update_dir, "chunks") != 0 ||
        join_path(chunk_dir, sizeof(chunk_dir), chunk_root, entry->name) != 0) {
        snprintf(msg, msg_size, "STATUS path too long");
        return false;
    }

    if (p->total == 0) {
        unsigned long stored = 0;
        if (p->index != 0 || data_len != 0) {
            snprintf(msg, msg_size, "invalid STATUS count request");
            return false;
        }
        for (unsigned long i = 0; i < entry->chunks; i++) {
            snprintf(part_name, sizeof(part_name), "%06lu.part", i);
            if (join_path(part, sizeof(part), chunk_dir, part_name) == 0 &&
                access(part, R_OK) == 0) {
                stored++;
            }
        }
        snprintf(msg, msg_size, "stored=%lu total=%lu", stored, entry->chunks);
        return true;
    }

    if (p->total > MAX_STATUS_WINDOW_CHUNKS || p->index >= entry->chunks ||
        p->total > entry->chunks - p->index || data_len != p->total * 65UL) {
        snprintf(msg, msg_size, "invalid STATUS window start=%lu count=%lu",
                 p->index, p->total);
        return false;
    }

    unsigned char bitmap[(MAX_STATUS_WINDOW_CHUNKS + 7) / 8] = {0};
    char expected_sha[65];
    char actual_sha[65];
    for (unsigned long offset = 0; offset < p->total; offset++) {
        const unsigned char *line = data + offset * 65UL;
        if (line[64] != '\n') {
            snprintf(msg, msg_size, "invalid STATUS hash list");
            return false;
        }
        memcpy(expected_sha, line, 64);
        expected_sha[64] = '\0';
        if (!valid_sha256(expected_sha)) {
            snprintf(msg, msg_size, "invalid STATUS chunk hash");
            return false;
        }
        lower_hex(expected_sha);
        snprintf(part_name, sizeof(part_name), "%06lu.part", p->index + offset);
        if (join_path(part, sizeof(part), chunk_dir, part_name) == 0 &&
            sha256_file(part, actual_sha) == 0 &&
            strcmp(actual_sha, expected_sha) == 0) {
            bitmap[offset / 8] |= (unsigned char)(1U << (offset % 8));
        }
    }

    size_t bitmap_bytes = (p->total + 7) / 8;
    char bitmap_hex[((MAX_STATUS_WINDOW_CHUNKS + 7) / 8) * 2 + 1];
    for (size_t i = 0; i < bitmap_bytes; i++) {
        snprintf(bitmap_hex + i * 2, sizeof(bitmap_hex) - i * 2, "%02x", bitmap[i]);
    }
    bitmap_hex[bitmap_bytes * 2] = '\0';
    snprintf(msg, msg_size, "bitmap=%s start=%lu count=%lu", bitmap_hex,
             p->index, p->total);
    return true;
}

static bool assemble_one_file(const char *update_dir, const char *bundle_dir,
                              const struct index_entry *e,
                              char *msg, size_t msg_size)
{
    char chunk_root[PATH_MAX];
    char chunk_dir[PATH_MAX];
    char out_path[PATH_MAX];
    char tmp_path[PATH_MAX];
    char actual_sha[65];
    unsigned long actual_size = 0;
    int out_fd;

    if (join_path(chunk_root, sizeof(chunk_root), update_dir, "chunks") != 0 ||
        join_path(chunk_dir, sizeof(chunk_dir), chunk_root, e->name) != 0 ||
        join_path(out_path, sizeof(out_path), bundle_dir, e->name) != 0 ||
        snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", out_path) >=
            (int)sizeof(tmp_path)) {
        snprintf(msg, msg_size, "path too long for %.80s", e->name);
        return false;
    }

    out_fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out_fd < 0) {
        snprintf(msg, msg_size, "open output failed for %.80s: %.160s", e->name,
                 strerror(errno));
        return false;
    }

    for (unsigned long i = 0; i < e->chunks; i++) {
        char part_path[PATH_MAX];
        char part_name[64];
        int in_fd;

        snprintf(part_name, sizeof(part_name), "%06lu.part", i);
        if (join_path(part_path, sizeof(part_path), chunk_dir, part_name) != 0) {
            close(out_fd);
            snprintf(msg, msg_size, "chunk path too long for %.80s", e->name);
            return false;
        }

        in_fd = open(part_path, O_RDONLY | O_CLOEXEC);
        if (in_fd < 0) {
            close(out_fd);
            snprintf(msg, msg_size, "missing chunk %lu for %.80s", i, e->name);
            return false;
        }
        if (copy_stream(in_fd, out_fd) != 0) {
            close(in_fd);
            close(out_fd);
            snprintf(msg, msg_size, "copy failed for %.80s: %.160s", e->name,
                     strerror(errno));
            return false;
        }
        close(in_fd);
    }

    if (fsync(out_fd) != 0) {
        close(out_fd);
        snprintf(msg, msg_size, "fsync failed for %.80s: %.160s", e->name,
                 strerror(errno));
        return false;
    }
    close(out_fd);

    if (rename(tmp_path, out_path) != 0 ||
        file_size(out_path, &actual_size) != 0 ||
        sha256_file(out_path, actual_sha) != 0) {
        snprintf(msg, msg_size, "validate assembled %.80s failed: %.160s", e->name,
                 strerror(errno));
        return false;
    }
    if (actual_size != e->size || strcmp(actual_sha, e->sha256) != 0) {
        snprintf(msg, msg_size,
                 "assembled %.80s mismatch size %lu/%lu sha %.64s/%.64s",
                 e->name, actual_size, e->size, actual_sha, e->sha256);
        return false;
    }
    return true;
}

static bool finalize_bundle(const char *root, const char *base,
                            const char *delta_updater, const char *work_dir,
                            const char *update_id, char *msg, size_t msg_size)
{
    char update_dir[PATH_MAX];
    char index_path[PATH_MAX];
    char bundle_dir[PATH_MAX];
    char applied_path[PATH_MAX];
    char manifest_path[PATH_MAX];
    char manifest_sig_path[PATH_MAX];
    char manifest_sha[65];
    char applied_manifest_sha[65];
    char applied_record[192];
    char stamp[32];
    struct index_entry entries[MAX_INDEX_FILES];
    struct authorization auth;
    size_t entry_count = 0;

    if (join_path(update_dir, sizeof(update_dir), root, update_id) != 0 ||
        join_path(index_path, sizeof(index_path), update_dir, "index") != 0 ||
        join_path(bundle_dir, sizeof(bundle_dir), update_dir, "bundle") != 0 ||
        join_path(applied_path, sizeof(applied_path), update_dir, "applied") != 0 ||
        join_path(manifest_path, sizeof(manifest_path), bundle_dir, "manifest") != 0 ||
        join_path(manifest_sig_path, sizeof(manifest_sig_path), bundle_dir,
                  "manifest.sig") != 0) {
        snprintf(msg, msg_size, "path too long");
        return false;
    }

    if (sha256_file(manifest_path, manifest_sha) != 0) {
        snprintf(msg, msg_size, "manifest hash failed: %s", strerror(errno));
        return false;
    }
    if (access(applied_path, F_OK) == 0) {
        if (read_kv_value(applied_path, "MANIFEST_SHA256", applied_manifest_sha,
                          sizeof(applied_manifest_sha)) == 0 &&
            strcmp(applied_manifest_sha, manifest_sha) == 0) {
            snprintf(msg, msg_size, "bundle already applied update_id=%s", update_id);
            return true;
        }
        unlink(applied_path);
    }

    if (!load_authorization(update_dir, update_id, &auth, msg, msg_size)) {
        return false;
    }
    if (mkdir_p(bundle_dir) != 0 ||
        parse_index(index_path, entries, &entry_count) != 0) {
        snprintf(msg, msg_size, "index read failed: %s", strerror(errno));
        return false;
    }

    if (entry_count == 0) {
        snprintf(msg, msg_size, "empty bundle index");
        return false;
    }
    if (!validate_index_authorization(entries, entry_count, &auth, msg, msg_size)) {
        return false;
    }
    if (access(manifest_path, R_OK) != 0 || access(manifest_sig_path, R_OK) != 0) {
        snprintf(msg, msg_size, "authorized delta manifest files are missing");
        return false;
    }

    for (size_t i = 0; i < entry_count; i++) {
        if (!assemble_one_file(update_dir, bundle_dir, &entries[i], msg, msg_size)) {
            return false;
        }
    }
    if (access(base, R_OK) != 0) {
        snprintf(msg, msg_size, "base payload not readable: %s", base);
        return false;
    }

    int rc = run_delta_updater(delta_updater, bundle_dir, base, work_dir);
    if (rc != 0) {
        snprintf(msg, msg_size, "sat-delta-updater exited %d", rc);
        return false;
    }

    now_utc(stamp, sizeof(stamp));
    int applied_len = snprintf(applied_record, sizeof(applied_record),
                               "MANIFEST_SHA256=%s\nAPPLIED_AT=%s\n",
                               manifest_sha, stamp);
    if (applied_len < 0 || (size_t)applied_len >= sizeof(applied_record) ||
        write_file(applied_path, (const unsigned char *)applied_record,
                   (size_t)applied_len) != 0) {
        snprintf(msg, msg_size, "applied marker write failed: %s", strerror(errno));
        return false;
    }
    snprintf(msg, msg_size, "applied bundle update_id=%s files=%zu", update_id,
             entry_count);
    return true;
}

static bool process_packet(const char *root, const char *base,
                           const char *delta_updater, const char *work_dir,
                           const struct packet *p, const unsigned char *data,
                           size_t data_len, char *msg, size_t msg_size)
{
    char update_dir[PATH_MAX];
    char path[PATH_MAX];
    char actual_sha[65];
    struct authorization auth;

    if (join_path(update_dir, sizeof(update_dir), root, p->update_id) != 0) {
        snprintf(msg, msg_size, "update path failed: %s", strerror(errno));
        return false;
    }

    if (data_len != p->size) {
        snprintf(msg, msg_size, "size mismatch expected=%lu actual=%zu", p->size,
                 data_len);
        return false;
    }

    if (strcmp(p->kind, "MANIFEST") == 0) {
        char bundle_dir[PATH_MAX];
        char sig_path[PATH_MAX];
        char auth_path[PATH_MAX];
        char index_path[PATH_MAX];

        if (strcmp(p->name, "manifest") != 0 || p->index != 0 || p->total != 0) {
            snprintf(msg, msg_size, "invalid MANIFEST packet metadata");
            return false;
        }
        if (data_len > MAX_MANIFEST_BYTES) {
            snprintf(msg, msg_size, "manifest too large bytes=%zu limit=%d",
                     data_len, MAX_MANIFEST_BYTES);
            return false;
        }
        if (join_path(bundle_dir, sizeof(bundle_dir), update_dir, "bundle") != 0 ||
            mkdir_p(bundle_dir) != 0 ||
            join_path(path, sizeof(path), bundle_dir, "manifest") != 0 ||
            write_file(path, data, data_len) != 0 ||
            sha256_file(path, actual_sha) != 0) {
            snprintf(msg, msg_size, "manifest write/hash failed: %s", strerror(errno));
            return false;
        }
        if (strcmp(actual_sha, p->sha256) != 0) {
            unlink(path);
            snprintf(msg, msg_size, "manifest sha mismatch expected=%s actual=%s",
                     p->sha256, actual_sha);
            return false;
        }
        if (join_path(sig_path, sizeof(sig_path), bundle_dir, "manifest.sig") == 0) {
            unlink(sig_path);
        }
        if (join_path(auth_path, sizeof(auth_path), update_dir, "authorized") == 0) {
            unlink(auth_path);
        }
        if (join_path(index_path, sizeof(index_path), update_dir, "index") == 0) {
            unlink(index_path);
        }
        snprintf(msg, msg_size, "manifest bytes=%zu sha256=%s", data_len, actual_sha);
        return true;
    }

    if (strcmp(p->kind, "MANIFEST_SIG") == 0) {
        char bundle_dir[PATH_MAX];
        char manifest_path[PATH_MAX];

        if (strcmp(p->name, "manifest.sig") != 0 || p->index != 0 || p->total != 0) {
            snprintf(msg, msg_size, "invalid MANIFEST_SIG packet metadata");
            return false;
        }
        if (data_len > MAX_MANIFEST_SIGNATURE_BYTES) {
            snprintf(msg, msg_size, "manifest signature too large bytes=%zu limit=%d",
                     data_len, MAX_MANIFEST_SIGNATURE_BYTES);
            return false;
        }
        if (join_path(bundle_dir, sizeof(bundle_dir), update_dir, "bundle") != 0 ||
            join_path(manifest_path, sizeof(manifest_path), bundle_dir,
                      "manifest") != 0 ||
            access(manifest_path, R_OK) != 0) {
            snprintf(msg, msg_size, "manifest must arrive before manifest signature");
            return false;
        }
        if (join_path(path, sizeof(path), bundle_dir, "manifest.sig") != 0 ||
            write_file(path, data, data_len) != 0 ||
            sha256_file(path, actual_sha) != 0) {
            snprintf(msg, msg_size, "manifest signature write/hash failed: %s",
                     strerror(errno));
            return false;
        }
        if (strcmp(actual_sha, p->sha256) != 0) {
            unlink(path);
            snprintf(msg, msg_size,
                     "manifest signature sha mismatch expected=%s actual=%s",
                     p->sha256, actual_sha);
            return false;
        }
        if (run_manifest_verify(manifest_path, path) != 0) {
            snprintf(msg, msg_size, "manifest signature verification failed");
            return false;
        }
        if (!authorization_from_file(manifest_path, p->update_id, &auth,
                                     msg, msg_size)) {
            return false;
        }
        if (write_authorization(update_dir, &auth) != 0) {
            snprintf(msg, msg_size, "manifest authorization failed: %s",
                     strerror(errno));
            return false;
        }
        snprintf(msg, msg_size,
                 "manifest signature ok patch=%s bytes=%llu payload_manifest=%s",
                 auth.patch, auth.patch_size, auth.payload_manifest);
        return true;
    }

    if (strcmp(p->kind, "INDEX") == 0) {
        struct index_entry entries[MAX_INDEX_FILES];
        size_t entry_count = 0;

        if (!load_authorization(update_dir, p->update_id, &auth, msg, msg_size)) {
            return false;
        }
        if (strcmp(p->name, "index") != 0 || p->index != 0 || p->total != 3) {
            snprintf(msg, msg_size, "invalid INDEX packet metadata");
            return false;
        }
        if (data_len > MAX_INDEX_BYTES) {
            snprintf(msg, msg_size, "index too large bytes=%zu limit=%d",
                     data_len, MAX_INDEX_BYTES);
            return false;
        }
        if (join_path(path, sizeof(path), update_dir, "index") != 0 ||
            write_file(path, data, data_len) != 0 ||
            sha256_file(path, actual_sha) != 0) {
            snprintf(msg, msg_size, "index write/hash failed: %s", strerror(errno));
            return false;
        }
        if (strcmp(actual_sha, p->sha256) != 0) {
            unlink(path);
            snprintf(msg, msg_size, "index sha mismatch expected=%s actual=%s",
                     p->sha256, actual_sha);
            return false;
        }
        if (parse_index(path, entries, &entry_count) != 0 ||
            !validate_index_authorization(entries, entry_count, &auth,
                                          msg, msg_size)) {
            unlink(path);
            if (msg[0] == '\0') {
                snprintf(msg, msg_size, "invalid bundle index: %s", strerror(errno));
            }
            return false;
        }
        snprintf(msg, msg_size, "authorized index files=%zu bytes=%zu sha256=%s",
                 entry_count, data_len, actual_sha);
        return true;
    }

    if (strcmp(p->kind, "STATUS") == 0) {
        char index_path[PATH_MAX];
        struct index_entry entries[MAX_INDEX_FILES];
        const struct index_entry *entry = NULL;
        size_t entry_count = 0;

        if (!load_authorization(update_dir, p->update_id, &auth, msg, msg_size)) {
            return false;
        }
        if (join_path(index_path, sizeof(index_path), update_dir, "index") != 0 ||
            parse_index(index_path, entries, &entry_count) != 0 ||
            !validate_index_authorization(entries, entry_count, &auth,
                                          msg, msg_size)) {
            if (msg[0] == '\0') {
                snprintf(msg, msg_size, "authorized index required before STATUS");
            }
            return false;
        }
        for (size_t i = 0; i < entry_count; i++) {
            if (strcmp(entries[i].name, p->name) == 0) {
                entry = &entries[i];
                break;
            }
        }
        if (entry == NULL) {
            snprintf(msg, msg_size, "unknown STATUS file %.80s", p->name);
            return false;
        }
        return report_file_status(update_dir, p, entry, data, data_len,
                                  msg, msg_size);
    }

    if (strcmp(p->kind, "FILE") == 0) {
        char chunk_root[PATH_MAX];
        char chunk_dir[PATH_MAX];
        char part_name[64];
        char index_path[PATH_MAX];
        struct index_entry entries[MAX_INDEX_FILES];
        const struct index_entry *entry = NULL;
        size_t entry_count = 0;

        if (!load_authorization(update_dir, p->update_id, &auth, msg, msg_size)) {
            return false;
        }
        if (join_path(index_path, sizeof(index_path), update_dir, "index") != 0 ||
            parse_index(index_path, entries, &entry_count) != 0 ||
            !validate_index_authorization(entries, entry_count, &auth,
                                          msg, msg_size)) {
            if (msg[0] == '\0') {
                snprintf(msg, msg_size, "authorized index required before file chunks");
            }
            return false;
        }
        for (size_t i = 0; i < entry_count; i++) {
            if (strcmp(entries[i].name, p->name) == 0) {
                entry = &entries[i];
                break;
            }
        }
        if (entry == NULL || p->total != entry->chunks ||
            p->index >= entry->chunks || data_len > entry->size) {
            snprintf(msg, msg_size, "invalid file chunk name=%s index=%lu total=%lu",
                     p->name, p->index, p->total);
            return false;
        }

        snprintf(part_name, sizeof(part_name), "%06lu.part", p->index);
        if (join_path(chunk_root, sizeof(chunk_root), update_dir, "chunks") != 0 ||
            join_path(chunk_dir, sizeof(chunk_dir), chunk_root, p->name) != 0 ||
            mkdir_p(chunk_dir) != 0 ||
            join_path(path, sizeof(path), chunk_dir, part_name) != 0 ||
            write_file(path, data, data_len) != 0 ||
            sha256_file(path, actual_sha) != 0) {
            snprintf(msg, msg_size, "chunk write/hash failed: %s", strerror(errno));
            return false;
        }
        if (strcmp(actual_sha, p->sha256) != 0) {
            snprintf(msg, msg_size, "chunk sha mismatch expected=%s actual=%s",
                     p->sha256, actual_sha);
            return false;
        }
        snprintf(msg, msg_size, "file=%s chunk=%lu/%lu bytes=%zu sha256=%s",
                 p->name, p->index, p->total, data_len, actual_sha);
        return true;
    }

    if (strcmp(p->kind, "FINALIZE") == 0) {
        if (strcmp(p->name, "-") != 0 || p->index != 0 || p->total != 0 ||
            data_len != 0) {
            snprintf(msg, msg_size, "invalid FINALIZE packet metadata");
            return false;
        }
        return finalize_bundle(root, base, delta_updater, work_dir, p->update_id, msg,
                               msg_size);
    }

    snprintf(msg, msg_size, "unknown packet kind=%s", p->kind);
    return false;
}

int main(int argc, char **argv)
{
    int port = DEFAULT_PORT;
    const char *root = DEFAULT_ROOT;
    const char *base = DEFAULT_BASE;
    const char *delta_updater = DEFAULT_DELTA_UPDATER;
    const char *work_dir = NULL;
    int sock;
    struct sockaddr_in addr;
    unsigned char *decoded = NULL;
    char *packet_buf = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else if (strcmp(argv[i], "--base") == 0 && i + 1 < argc) {
            base = argv[++i];
        } else if (strcmp(argv[i], "--delta-updater") == 0 && i + 1 < argc) {
            delta_updater = argv[++i];
        } else if (strcmp(argv[i], "--work-dir") == 0 && i + 1 < argc) {
            work_dir = argv[++i];
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (mkdir_p(root) != 0) {
        perror("mkdir root");
        return 1;
    }

    packet_buf = malloc(MAX_PACKET + 1);
    if (packet_buf == NULL) {
        perror("malloc");
        return 1;
    }

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        perror("socket");
        free(packet_buf);
        return 1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        close(sock);
        free(packet_buf);
        return 1;
    }

    printf("sat-delta-bundle-receiver listening udp/0.0.0.0:%d root=%s base=%s\n",
           port, root, base);
    fflush(stdout);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        ssize_t n;
        struct packet p;
        char msg[384];
        bool ok = false;
        size_t decoded_len = 0;

        memset(&peer, 0, sizeof(peer));
        n = recvfrom(sock, packet_buf, MAX_PACKET, 0,
                     (struct sockaddr *)&peer, &peer_len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("recvfrom");
            break;
        }
        packet_buf[n] = '\0';
        memset(msg, 0, sizeof(msg));

        if (parse_packet(packet_buf, &p) != 0) {
            snprintf(msg, sizeof(msg), "parse failed: %s", strerror(errno));
            memset(&p, 0, sizeof(p));
        } else if (b64_decode(p.b64, &decoded, &decoded_len) != 0) {
            snprintf(msg, sizeof(msg), "base64 decode failed: %s", strerror(errno));
        } else {
            ok = process_packet(root, base, delta_updater, work_dir, &p, decoded,
                                decoded_len, msg, sizeof(msg));
            free(decoded);
            decoded = NULL;
        }

        printf("%s update_id=%s name=%s index=%lu peer=%s:%u result=%s detail=%s\n",
               p.kind[0] ? p.kind : "UNKNOWN",
               p.update_id[0] ? p.update_id : "-",
               p.name[0] ? p.name : "-",
               p.index,
               inet_ntoa(peer.sin_addr),
               ntohs(peer.sin_port),
               ok ? "OK" : "ERR",
               msg);
        fflush(stdout);
        send_ack(sock, &peer, peer_len, &p, ok, msg);
    }

    free(decoded);
    free(packet_buf);
    close(sock);
    return 0;
}
