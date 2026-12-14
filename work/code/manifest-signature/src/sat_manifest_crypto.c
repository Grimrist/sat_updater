#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_FIELDS 128
#define DEFAULT_KEY_DIR "/etc/sat-updater/trusted.d"

struct field {
    char *key;
    char *value;
};

struct manifest {
    struct field fields[MAX_FIELDS];
    size_t count;
};

static void die(const char *msg)
{
    fprintf(stderr, "sat-manifest: %s\n", msg);
    exit(1);
}

static void die_errno(const char *msg)
{
    fprintf(stderr, "sat-manifest: %s: %s\n", msg, strerror(errno));
    exit(1);
}

static bool valid_id(const char *s)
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

static bool valid_key(const char *s)
{
    if (s == NULL || *s == '\0') {
        return false;
    }
    for (; *s != '\0'; s++) {
        if (!isupper((unsigned char)*s) && !isdigit((unsigned char)*s) && *s != '_') {
            return false;
        }
    }
    return true;
}

static char *xstrdup(const char *s)
{
    char *copy = strdup(s);
    if (copy == NULL) {
        die_errno("strdup");
    }
    return copy;
}

static int compare_fields(const void *a, const void *b)
{
    const struct field *fa = a;
    const struct field *fb = b;
    return strcmp(fa->key, fb->key);
}

static void free_manifest(struct manifest *m)
{
    for (size_t i = 0; i < m->count; i++) {
        free(m->fields[i].key);
        free(m->fields[i].value);
    }
    memset(m, 0, sizeof(*m));
}

static void add_field(struct manifest *m, const char *key, const char *value)
{
    if (!valid_key(key)) {
        die("manifest contains invalid key");
    }
    for (size_t i = 0; i < m->count; i++) {
        if (strcmp(m->fields[i].key, key) == 0) {
            die("manifest contains duplicate key");
        }
    }
    if (m->count == MAX_FIELDS) {
        die("manifest has too many fields");
    }
    m->fields[m->count].key = xstrdup(key);
    m->fields[m->count].value = xstrdup(value);
    m->count++;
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
        die_errno("open manifest");
    }

    while ((n = getline(&line, &cap, f)) >= 0) {
        char *eq;
        size_t len = (size_t)n;

        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        eq = strchr(line, '=');
        if (eq == NULL || eq == line) {
            die("manifest contains invalid line");
        }
        *eq = '\0';
        add_field(m, line, eq + 1);
    }
    free(line);
    if (ferror(f)) {
        fclose(f);
        die_errno("read manifest");
    }
    fclose(f);
}

static const char *manifest_get(const struct manifest *m, const char *key)
{
    for (size_t i = 0; i < m->count; i++) {
        if (strcmp(m->fields[i].key, key) == 0) {
            return m->fields[i].value;
        }
    }
    return NULL;
}

static unsigned char *canonical_manifest(const char *path, size_t *out_len,
                                         char **out_key_id)
{
    struct manifest m;
    const char *key_id;
    const char *alg;
    size_t len = 0;
    size_t pos = 0;
    unsigned char *buf;

    read_manifest(path, &m);
    key_id = manifest_get(&m, "KEY_ID");
    alg = manifest_get(&m, "SIGNATURE_ALG");
    if (!valid_id(key_id)) {
        free_manifest(&m);
        die("manifest missing or invalid KEY_ID");
    }
    if (alg == NULL || strcmp(alg, "ed25519") != 0) {
        free_manifest(&m);
        die("manifest missing supported SIGNATURE_ALG=ed25519");
    }

    qsort(m.fields, m.count, sizeof(m.fields[0]), compare_fields);
    for (size_t i = 0; i < m.count; i++) {
        len += strlen(m.fields[i].key) + 1 + strlen(m.fields[i].value) + 1;
    }
    buf = malloc(len + 1);
    if (buf == NULL) {
        free_manifest(&m);
        die_errno("malloc");
    }
    for (size_t i = 0; i < m.count; i++) {
        int n = snprintf((char *)buf + pos, len - pos + 1, "%s=%s\n",
                         m.fields[i].key, m.fields[i].value);
        if (n < 0 || (size_t)n > len - pos) {
            free(buf);
            free_manifest(&m);
            die("canonical manifest length error");
        }
        pos += (size_t)n;
    }
    *out_key_id = xstrdup(key_id);
    *out_len = len;
    free_manifest(&m);
    return buf;
}

static EVP_PKEY *read_private_key(const char *path)
{
    FILE *f = fopen(path, "r");
    EVP_PKEY *key;
    if (f == NULL) {
        die_errno("open private key");
    }
    key = PEM_read_PrivateKey(f, NULL, NULL, NULL);
    fclose(f);
    if (key == NULL) {
        die("could not read private key");
    }
    return key;
}

static EVP_PKEY *read_public_key(const char *path)
{
    FILE *f = fopen(path, "r");
    EVP_PKEY *key;
    if (f == NULL) {
        die_errno("open public key");
    }
    key = PEM_read_PUBKEY(f, NULL, NULL, NULL);
    fclose(f);
    if (key == NULL) {
        die("could not read public key");
    }
    return key;
}

static char *base64_encode(const unsigned char *data, size_t len)
{
    size_t out_len = 4 * ((len + 2) / 3);
    char *out = malloc(out_len + 2);
    if (out == NULL) {
        die_errno("malloc");
    }
    EVP_EncodeBlock((unsigned char *)out, data, (int)len);
    out[out_len] = '\n';
    out[out_len + 1] = '\0';
    return out;
}

static unsigned char *read_base64_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "r");
    char *text = NULL;
    size_t cap = 0;
    size_t len = 0;
    int ch;
    unsigned char *decoded;
    int decoded_len;
    int padding = 0;

    if (f == NULL) {
        die_errno("open signature");
    }
    while ((ch = fgetc(f)) != EOF) {
        if (isspace(ch)) {
            continue;
        }
        if (len + 1 >= cap) {
            cap = cap == 0 ? 256 : cap * 2;
            text = realloc(text, cap);
            if (text == NULL) {
                fclose(f);
                die_errno("realloc");
            }
        }
        text[len++] = (char)ch;
    }
    if (ferror(f)) {
        fclose(f);
        free(text);
        die_errno("read signature");
    }
    fclose(f);
    if (len == 0 || len % 4 != 0) {
        free(text);
        die("invalid base64 signature");
    }
    text[len] = '\0';
    if (len >= 1 && text[len - 1] == '=') {
        padding++;
    }
    if (len >= 2 && text[len - 2] == '=') {
        padding++;
    }
    decoded = malloc((len / 4) * 3);
    if (decoded == NULL) {
        free(text);
        die_errno("malloc");
    }
    decoded_len = EVP_DecodeBlock(decoded, (unsigned char *)text, (int)len);
    free(text);
    if (decoded_len < 0 || decoded_len < padding) {
        free(decoded);
        die("invalid base64 signature");
    }
    *out_len = (size_t)decoded_len - (size_t)padding;
    return decoded;
}

static void write_text_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (f == NULL) {
        die_errno("open output");
    }
    if (fputs(text, f) == EOF || fclose(f) != 0) {
        die_errno("write output");
    }
}

static void key_path_for_id(const char *key_dir, const char *key_id, char *out,
                            size_t out_size)
{
    int n;
    if (!valid_id(key_id)) {
        die("invalid KEY_ID");
    }
    n = snprintf(out, out_size, "%s/%s.pub", key_dir, key_id);
    if (n < 0 || (size_t)n >= out_size) {
        die("public key path too long");
    }
}

static void __attribute__((unused))
sign_manifest(const char *private_key_path, const char *manifest_path,
              const char *sig_path)
{
    EVP_PKEY *key = read_private_key(private_key_path);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    unsigned char *canonical;
    unsigned char *sig = NULL;
    char *key_id = NULL;
    char *b64;
    size_t canonical_len;
    size_t sig_len = 0;

    if (ctx == NULL) {
        EVP_PKEY_free(key);
        die("could not allocate signature context");
    }
    canonical = canonical_manifest(manifest_path, &canonical_len, &key_id);
    if (EVP_DigestSignInit(ctx, NULL, NULL, NULL, key) != 1 ||
        EVP_DigestSign(ctx, NULL, &sig_len, canonical, canonical_len) != 1) {
        die("signature size calculation failed");
    }
    sig = malloc(sig_len);
    if (sig == NULL) {
        die_errno("malloc");
    }
    if (EVP_DigestSign(ctx, sig, &sig_len, canonical, canonical_len) != 1) {
        die("signature creation failed");
    }
    b64 = base64_encode(sig, sig_len);
    write_text_file(sig_path, b64);
    printf("signed manifest=%s key_id=%s signature=%s\n", manifest_path, key_id,
           sig_path);

    free(b64);
    free(sig);
    free(canonical);
    free(key_id);
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
}

static void __attribute__((unused))
verify_manifest(const char *key_dir, const char *manifest_path,
                const char *sig_path)
{
    char pub_path[4096];
    char *key_id = NULL;
    unsigned char *canonical;
    unsigned char *sig;
    size_t canonical_len;
    size_t sig_len;
    EVP_PKEY *key;
    EVP_MD_CTX *ctx;
    int ok;

    canonical = canonical_manifest(manifest_path, &canonical_len, &key_id);
    key_path_for_id(key_dir, key_id, pub_path, sizeof(pub_path));
    sig = read_base64_file(sig_path, &sig_len);
    key = read_public_key(pub_path);
    ctx = EVP_MD_CTX_new();
    if (ctx == NULL) {
        die("could not allocate verify context");
    }

    ok = EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, key);
    if (ok == 1) {
        ok = EVP_DigestVerify(ctx, sig, sig_len, canonical, canonical_len);
    }
    if (ok != 1) {
        die("manifest signature verification failed");
    }

    printf("verified manifest=%s key_id=%s signature=%s\n", manifest_path, key_id,
           sig_path);
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    free(sig);
    free(canonical);
    free(key_id);
}

static void __attribute__((unused))
generate_keypair(const char *private_path, const char *public_path)
{
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, NULL);
    EVP_PKEY *key = NULL;
    FILE *f;

    if (ctx == NULL ||
        EVP_PKEY_keygen_init(ctx) != 1 ||
        EVP_PKEY_keygen(ctx, &key) != 1 ||
        key == NULL) {
        die("Ed25519 key generation failed");
    }

    f = fopen(private_path, "w");
    if (f == NULL) {
        die_errno("open private key output");
    }
    if (PEM_write_PrivateKey(f, key, NULL, NULL, 0, NULL, NULL) != 1 ||
        fclose(f) != 0) {
        die("write private key failed");
    }
    chmod(private_path, 0600);

    f = fopen(public_path, "w");
    if (f == NULL) {
        die_errno("open public key output");
    }
    if (PEM_write_PUBKEY(f, key) != 1 || fclose(f) != 0) {
        die("write public key failed");
    }

    printf("generated private=%s public=%s\n", private_path, public_path);
    EVP_PKEY_free(key);
    EVP_PKEY_CTX_free(ctx);
}

#if defined(SAT_MANIFEST_TOOL_SIGN)
int main(int argc, char **argv)
{
    const char *private_key = NULL;
    int arg = 1;

    if (argc > 2 && strcmp(argv[arg], "--private-key") == 0) {
        private_key = argv[arg + 1];
        arg += 2;
    }
    if (private_key == NULL || argc - arg != 2) {
        fprintf(stderr,
                "usage: sat-manifest-sign --private-key KEY manifest manifest.sig\n");
        return 2;
    }
    sign_manifest(private_key, argv[arg], argv[arg + 1]);
    return 0;
}
#elif defined(SAT_MANIFEST_TOOL_KEYGEN)
int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: sat-manifest-keygen private.pem public.pem\n");
        return 2;
    }
    generate_keypair(argv[1], argv[2]);
    return 0;
}
#else
int main(int argc, char **argv)
{
    const char *key_dir = getenv("SAT_TRUSTED_KEY_DIR");
    int arg = 1;
    char sig_path[4096];
    int n;

    if (key_dir == NULL || *key_dir == '\0') {
        key_dir = DEFAULT_KEY_DIR;
    }
    if (argc > 2 && strcmp(argv[arg], "--key-dir") == 0) {
        key_dir = argv[arg + 1];
        arg += 2;
    }
    if (argc - arg != 1 && argc - arg != 2) {
        fprintf(stderr,
                "usage: sat-manifest-verify [--key-dir DIR] manifest [manifest.sig]\n");
        return 2;
    }
    if (argc - arg == 2) {
        verify_manifest(key_dir, argv[arg], argv[arg + 1]);
        return 0;
    }
    n = snprintf(sig_path, sizeof(sig_path), "%s.sig", argv[arg]);
    if (n < 0 || (size_t)n >= sizeof(sig_path)) {
        die("signature path too long");
    }
    verify_manifest(key_dir, argv[arg], sig_path);
    return 0;
}
#endif
