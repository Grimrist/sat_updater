#ifndef SAT_CONTAINER_COMMON_H
#define SAT_CONTAINER_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define SC_ID_MAX 128
#define SC_FIELD_MAX 256
#define SC_PATH_MAX 4096
#define SC_SHA256_HEX 65

struct sc_manifest {
    char update_id[SC_ID_MAX];
    char version[SC_FIELD_MAX];
    char image_name[SC_FIELD_MAX];
    char image_tag[SC_FIELD_MAX];
    char image_tar[SC_FIELD_MAX];
    char image_sha256[SC_SHA256_HEX];
    char image_size[SC_FIELD_MAX];
    char image_digest[SC_FIELD_MAX];
    char target[SC_FIELD_MAX];
    char security_version[SC_FIELD_MAX];
    char key_id[SC_FIELD_MAX];
    char signature_alg[SC_FIELD_MAX];
    char network_mode[SC_FIELD_MAX];
    char health_cmd[SC_FIELD_MAX];
    int health_timeout_sec;
};

void sc_now_utc(char *out, size_t out_size);
void sc_die(const char *fmt, ...)
    __attribute__((format(printf, 1, 2), noreturn));
void sc_log(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

int sc_mkdir_p(const char *path);
int sc_join_path(char *out, size_t out_size, const char *a, const char *b);
int sc_copy_file(const char *src, const char *dst);
off_t sc_file_size(const char *path);
int sc_sha256_file(const char *path, char out[SC_SHA256_HEX]);
int sc_write_state(const char *state_dir, const char *state, const char *message,
                   const char *update_id);
int sc_read_key_file(const char *path, const char *key, char *out, size_t out_size);

bool sc_valid_id(const char *s);
bool sc_valid_uint(const char *s);
bool sc_valid_sha256(const char *s);
bool sc_valid_image_name(const char *s);
bool sc_valid_basename(const char *s);

int sc_parse_manifest(const char *path, struct sc_manifest *m, char *err, size_t err_size);
int sc_verify_manifest_signature(const char *manifest_path, char *err, size_t err_size);
void sc_print_manifest(const struct sc_manifest *m);
void sc_image_ref(const struct sc_manifest *m, char *out, size_t out_size);
void sc_safe_name(const char *in, char *out, size_t out_size);

#endif
