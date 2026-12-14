/*
 * VM-side UDP update receiver.
 *
 * Receives packets from host_sat_update_send.py and invokes sat-updater:
 *   sat-updater receive-chunk <id> <index> <total> <sha256> <chunk-file>
 *   sat-updater finalize <manifest-file>
 * STATUS requests re-hash persistent incoming chunks and return a compact
 * bitmap so a later sender session can skip verified data.
 *
 * Build:
 *   gcc -std=c11 -Wall -Wextra -O2 -o sat-net-update-receiver \
 *       work/code/compat/sat_net_update_receiver.c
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
#define MAX_MANIFEST_BYTES 65536
#define MAX_MANIFEST_SIGNATURE_BYTES 4096
#define MAX_AUTHORIZED_CHUNKS 65535UL
#define MAX_AUTHORIZED_PAYLOAD_BYTES (1024ULL * 1024ULL * 1024ULL)
#define MAX_STATUS_WINDOW_CHUNKS 128UL
#define DEFAULT_PORT 40500
#define DEFAULT_ROOT "/tmp/sat-net-update"
#define DEFAULT_INCOMING_DIR "/var/spool/sat-updater/incoming"

struct packet {
    char kind[16];
    char update_id[128];
    unsigned long index;
    unsigned long total;
    char sha256[65];
    unsigned long size;
    char *b64;
};

struct authorization {
    char update_id[128];
    unsigned long chunks;
    unsigned long long size;
    char sha256[65];
};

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

static int run_sat_updater(char *const argv[])
{
    pid_t pid = fork();
    int status;

    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        execvp("sat-updater", argv);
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

static int parse_ulong_value(const char *s, unsigned long *out)
{
    char *end = NULL;

    if (!valid_uint_text(s)) {
        errno = EINVAL;
        return -1;
    }
    errno = 0;
    *out = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        errno = EINVAL;
        return -1;
    }
    return 0;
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
    int found = 0;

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
        found = 1;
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

static bool manifest_authorization_from_file(const char *manifest, const char *update_id,
                                             struct authorization *auth,
                                             char *msg, size_t msg_size)
{
    char value[128];

    memset(auth, 0, sizeof(*auth));

    if (read_kv_value(manifest, "UPDATE_ID", auth->update_id, sizeof(auth->update_id)) != 0) {
        snprintf(msg, msg_size, "manifest missing UPDATE_ID");
        return false;
    }
    if (strcmp(auth->update_id, update_id) != 0) {
        snprintf(msg, msg_size, "manifest UPDATE_ID mismatch expected=%s actual=%s",
                 update_id, auth->update_id);
        return false;
    }
    if (read_kv_value(manifest, "CHUNKS", value, sizeof(value)) != 0 ||
        parse_ulong_value(value, &auth->chunks) != 0 ||
        auth->chunks == 0 || auth->chunks > MAX_AUTHORIZED_CHUNKS) {
        snprintf(msg, msg_size, "manifest has invalid CHUNKS");
        return false;
    }
    if (read_kv_value(manifest, "SIZE", value, sizeof(value)) != 0 ||
        parse_ull_value(value, &auth->size) != 0 ||
        auth->size > MAX_AUTHORIZED_PAYLOAD_BYTES) {
        snprintf(msg, msg_size, "manifest has invalid SIZE");
        return false;
    }
    if (read_kv_value(manifest, "SHA256", auth->sha256, sizeof(auth->sha256)) != 0 ||
        !valid_sha256(auth->sha256)) {
        snprintf(msg, msg_size, "manifest has invalid SHA256");
        return false;
    }
    lower_hex(auth->sha256);
    return true;
}

static int write_authorization(const char *update_dir, const struct authorization *auth)
{
    char path[PATH_MAX];
    char tmp[PATH_MAX];
    char stamp[32];
    char buf[512];
    int tmp_n;
    int n;

    if (join_path(path, sizeof(path), update_dir, "authorized") != 0) {
        return -1;
    }
    tmp_n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (tmp_n < 0 || (size_t)tmp_n >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    now_utc(stamp, sizeof(stamp));
    n = snprintf(buf, sizeof(buf),
                 "UPDATE_ID=%s\nCHUNKS=%lu\nSIZE=%llu\nSHA256=%s\nAUTHORIZED_AT=%s\n",
                 auth->update_id, auth->chunks, auth->size, auth->sha256, stamp);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        errno = EOVERFLOW;
        return -1;
    }
    if (write_file(tmp, (const unsigned char *)buf, (size_t)n) != 0) {
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static bool load_authorization(const char *update_dir, const char *update_id,
                               struct authorization *auth, char *msg, size_t msg_size)
{
    char path[PATH_MAX];

    if (join_path(path, sizeof(path), update_dir, "authorized") != 0) {
        snprintf(msg, msg_size, "authorization path failed");
        return false;
    }
    if (!manifest_authorization_from_file(path, update_id, auth, msg, msg_size)) {
        if (errno == ENOENT) {
            snprintf(msg, msg_size, "signed manifest authorization required before %s", update_id);
        }
        return false;
    }
    return true;
}

static const char *incoming_dir(void)
{
    const char *value = getenv("SAT_UPDATER_INCOMING_DIR");
    return value != NULL && value[0] != '\0' ? value : DEFAULT_INCOMING_DIR;
}

static int incoming_chunk_path(char *out, size_t out_size, const char *update_id,
                               unsigned long index)
{
    char chunks[PATH_MAX];
    char update_chunks[PATH_MAX];
    char part_name[64];

    snprintf(part_name, sizeof(part_name), "%06lu.part", index);
    if (join_path(chunks, sizeof(chunks), incoming_dir(), "chunks") != 0 ||
        join_path(update_chunks, sizeof(update_chunks), chunks, update_id) != 0 ||
        join_path(out, out_size, update_chunks, part_name) != 0) {
        return -1;
    }
    return 0;
}

static bool report_chunk_status(const struct packet *p, const struct authorization *auth,
                                const unsigned char *data, size_t data_len,
                                char *msg, size_t msg_size)
{
    char part[PATH_MAX];

    if (p->total == 0) {
        unsigned long stored = 0;
        if (p->index != 0 || data_len != 0) {
            snprintf(msg, msg_size, "invalid STATUS count request");
            return false;
        }
        for (unsigned long i = 0; i < auth->chunks; i++) {
            if (incoming_chunk_path(part, sizeof(part), p->update_id, i) == 0 &&
                access(part, R_OK) == 0) {
                stored++;
            }
        }
        snprintf(msg, msg_size, "stored=%lu total=%lu", stored, auth->chunks);
        return true;
    }

    if (p->total > MAX_STATUS_WINDOW_CHUNKS || p->index >= auth->chunks ||
        p->total > auth->chunks - p->index || data_len != p->total * 65UL) {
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
        if (incoming_chunk_path(part, sizeof(part), p->update_id,
                                p->index + offset) == 0 &&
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
    if (tok == NULL || strcmp(tok, "SATUPD/1") != 0) {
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
    int n = snprintf(ack, sizeof(ack), "ACK %s %s %lu %s %s",
                     p->kind[0] ? p->kind : "UNKNOWN",
                     p->update_id[0] ? p->update_id : "-",
                     p->index,
                     ok ? "OK" : "ERR",
                     msg);
    if (n > 0) {
        sendto(sock, ack, (size_t)n, 0, (const struct sockaddr *)peer, peer_len);
    }
}

static bool process_packet(const char *root, const struct packet *p,
                           const unsigned char *data, size_t data_len,
                           char *msg, size_t msg_size)
{
    char update_dir[PATH_MAX];
    char path[PATH_MAX];
    char actual_sha[65];
    char index_s[32];
    char total_s[32];
    char stamp[32];
    struct authorization auth;

    if (join_path(update_dir, sizeof(update_dir), root, p->update_id) != 0) {
        snprintf(msg, msg_size, "update path failed: %s", strerror(errno));
        return false;
    }

    if (data_len != p->size) {
        snprintf(msg, msg_size, "size mismatch expected=%lu actual=%zu", p->size, data_len);
        return false;
    }

    if (strcmp(p->kind, "MANIFEST") == 0) {
        char sig_path[PATH_MAX];
        char auth_path[PATH_MAX];

        if (mkdir_p(update_dir) != 0) {
            snprintf(msg, msg_size, "mkdir failed: %s", strerror(errno));
            return false;
        }
        if (data_len > MAX_MANIFEST_BYTES) {
            snprintf(msg, msg_size, "manifest too large bytes=%zu limit=%d",
                     data_len, MAX_MANIFEST_BYTES);
            return false;
        }
        if (join_path(path, sizeof(path), update_dir, "manifest") != 0 ||
            write_file(path, data, data_len) != 0 ||
            sha256_file(path, actual_sha) != 0) {
            snprintf(msg, msg_size, "manifest write/hash failed: %s", strerror(errno));
            return false;
        }
        if (strcmp(actual_sha, p->sha256) != 0) {
            snprintf(msg, msg_size, "manifest sha mismatch expected=%s actual=%s", p->sha256, actual_sha);
            return false;
        }
        if (join_path(sig_path, sizeof(sig_path), update_dir, "manifest.sig") == 0) {
            unlink(sig_path);
        }
        if (join_path(auth_path, sizeof(auth_path), update_dir, "authorized") == 0) {
            unlink(auth_path);
        }
        snprintf(msg, msg_size, "manifest bytes=%zu sha256=%s", data_len, actual_sha);
        return true;
    }

    if (strcmp(p->kind, "MANIFEST_SIG") == 0) {
        char manifest_path[PATH_MAX];

        if (data_len > MAX_MANIFEST_SIGNATURE_BYTES) {
            snprintf(msg, msg_size, "manifest signature too large bytes=%zu limit=%d",
                     data_len, MAX_MANIFEST_SIGNATURE_BYTES);
            return false;
        }
        if (join_path(manifest_path, sizeof(manifest_path), update_dir, "manifest") != 0 ||
            access(manifest_path, R_OK) != 0) {
            snprintf(msg, msg_size, "manifest must arrive before manifest signature");
            return false;
        }
        if (join_path(path, sizeof(path), update_dir, "manifest.sig") != 0 ||
            write_file(path, data, data_len) != 0 ||
            sha256_file(path, actual_sha) != 0) {
            snprintf(msg, msg_size, "manifest signature write/hash failed: %s",
                     strerror(errno));
            return false;
        }
        if (strcmp(actual_sha, p->sha256) != 0) {
            snprintf(msg, msg_size,
                     "manifest signature sha mismatch expected=%s actual=%s",
                     p->sha256, actual_sha);
            return false;
        }
        if (run_manifest_verify(manifest_path, path) != 0) {
            char auth_path[PATH_MAX];

            if (join_path(auth_path, sizeof(auth_path), update_dir, "authorized") == 0) {
                unlink(auth_path);
            }
            snprintf(msg, msg_size, "manifest signature verification failed");
            return false;
        }
        if (!manifest_authorization_from_file(manifest_path, p->update_id, &auth, msg, msg_size)) {
            return false;
        }
        if (write_authorization(update_dir, &auth) != 0) {
            snprintf(msg, msg_size, "manifest authorization failed: %s", strerror(errno));
            return false;
        }
        snprintf(msg, msg_size,
                 "manifest signature ok bytes=%zu chunks=%lu size=%llu sha256=%s",
                 data_len, auth.chunks, auth.size, auth.sha256);
        return true;
    }

    if (strcmp(p->kind, "STATUS") == 0) {
        if (!load_authorization(update_dir, p->update_id, &auth, msg, msg_size)) {
            return false;
        }
        return report_chunk_status(p, &auth, data, data_len, msg, msg_size);
    }

    if (strcmp(p->kind, "CHUNK") == 0) {
        char chunk_name[64];
        if (!load_authorization(update_dir, p->update_id, &auth, msg, msg_size)) {
            return false;
        }
        if (p->total != auth.chunks || p->index >= auth.chunks) {
            snprintf(msg, msg_size, "unauthorized chunk index=%lu total=%lu authorized_chunks=%lu",
                     p->index, p->total, auth.chunks);
            return false;
        }
        if ((unsigned long long)data_len > auth.size && auth.size > 0) {
            snprintf(msg, msg_size, "chunk larger than signed payload size chunk=%zu payload=%llu",
                     data_len, auth.size);
            return false;
        }
        snprintf(chunk_name, sizeof(chunk_name), "%06lu.chunk", p->index);
        if (join_path(path, sizeof(path), update_dir, chunk_name) != 0 ||
            write_file(path, data, data_len) != 0 ||
            sha256_file(path, actual_sha) != 0) {
            snprintf(msg, msg_size, "chunk write/hash failed: %s", strerror(errno));
            return false;
        }
        if (strcmp(actual_sha, p->sha256) != 0) {
            snprintf(msg, msg_size, "chunk sha mismatch expected=%s actual=%s", p->sha256, actual_sha);
            return false;
        }

        snprintf(index_s, sizeof(index_s), "%lu", p->index);
        snprintf(total_s, sizeof(total_s), "%lu", p->total);
        char *argv[] = {
            "sat-updater",
            "receive-chunk",
            (char *)p->update_id,
            index_s,
            total_s,
            (char *)p->sha256,
            path,
            NULL,
        };
        int rc = run_sat_updater(argv);
        if (rc != 0) {
            snprintf(msg, msg_size, "sat-updater receive-chunk exited %d", rc);
            return false;
        }
        now_utc(stamp, sizeof(stamp));
        snprintf(msg, msg_size, "chunk index=%lu total=%lu bytes=%zu sha256=%s received_at=%s",
                 p->index, p->total, data_len, actual_sha, stamp);
        return true;
    }

    if (strcmp(p->kind, "FINALIZE") == 0) {
        if (!load_authorization(update_dir, p->update_id, &auth, msg, msg_size)) {
            return false;
        }
        if (p->total != auth.chunks) {
            snprintf(msg, msg_size, "finalize total=%lu does not match signed chunks=%lu",
                     p->total, auth.chunks);
            return false;
        }
        if (join_path(path, sizeof(path), update_dir, "manifest") != 0) {
            snprintf(msg, msg_size, "manifest path failed");
            return false;
        }
        char *argv[] = {"sat-updater", "finalize", path, NULL};
        int rc = run_sat_updater(argv);
        if (rc != 0) {
            snprintf(msg, msg_size, "sat-updater finalize exited %d", rc);
            return false;
        }
        snprintf(msg, msg_size, "finalized update_id=%s", p->update_id);
        return true;
    }

    snprintf(msg, msg_size, "unknown packet kind=%s", p->kind);
    return false;
}

int main(int argc, char **argv)
{
    int port = DEFAULT_PORT;
    const char *root = DEFAULT_ROOT;
    int sock;
    struct sockaddr_in addr;
    unsigned char *decoded = NULL;
    char *packet_buf = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else {
            fprintf(stderr, "usage: %s [--port 40500] [--root /tmp/sat-net-update]\n", argv[0]);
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
        return 1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        return 1;
    }

    printf("sat-net-update-receiver listening udp/0.0.0.0:%d root=%s\n", port, root);
    fflush(stdout);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        ssize_t n = recvfrom(sock, packet_buf, MAX_PACKET, 0,
                             (struct sockaddr *)&peer, &peer_len);
        struct packet p;
        char msg[384];
        bool ok = false;
        size_t decoded_len = 0;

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
            ok = process_packet(root, &p, decoded, decoded_len, msg, sizeof(msg));
            free(decoded);
            decoded = NULL;
        }

        printf("%s update_id=%s index=%lu peer=%s:%u result=%s detail=%s\n",
               p.kind[0] ? p.kind : "UNKNOWN",
               p.update_id[0] ? p.update_id : "-",
               p.index,
               inet_ntoa(peer.sin_addr),
               ntohs(peer.sin_port),
               ok ? "OK" : "ERR",
               msg);
        fflush(stdout);
        send_ack(sock, &peer, peer_len, &p, ok, msg);
    }

    free(packet_buf);
    close(sock);
    return 0;
}
