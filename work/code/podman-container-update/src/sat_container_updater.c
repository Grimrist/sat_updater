#define _POSIX_C_SOURCE 200809L

#include "sat_container_common.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEFAULT_STAGED_DIR "/var/lib/sat-container-updater/staged"
#define DEFAULT_STATE_DIR "/var/lib/sat-container-updater"

struct updater_opts {
    const char *staged_dir;
    const char *state_dir;
};

static void usage(FILE *out)
{
    fprintf(out,
            "Usage:\n"
            "  sat-container-updater inspect <bundle-dir>\n"
            "  sat-container-updater stage <bundle-dir> [--staged-dir DIR] [--state-dir DIR]\n"
            "  sat-container-updater reset [--state-dir DIR]\n\n"
            "Bundle layout:\n"
            "  manifest\n"
            "  <IMAGE_TAR from manifest>\n");
}

static void parse_opts(int argc, char **argv, int start, struct updater_opts *opts)
{
    opts->staged_dir = DEFAULT_STAGED_DIR;
    opts->state_dir = DEFAULT_STATE_DIR;

    for (int i = start; i < argc; i++) {
        if (strcmp(argv[i], "--staged-dir") == 0 && i + 1 < argc) {
            opts->staged_dir = argv[++i];
        } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            opts->state_dir = argv[++i];
        } else {
            usage(stderr);
            exit(2);
        }
    }
}

static void manifest_path_for_bundle(const char *bundle_dir, char *out, size_t out_size)
{
    if (sc_join_path(out, out_size, bundle_dir, "manifest") != 0) {
        sc_die("bundle manifest path too long");
    }
}

static void load_manifest(const char *bundle_dir, struct sc_manifest *m)
{
    char manifest_path[SC_PATH_MAX];
    char err[512];

    manifest_path_for_bundle(bundle_dir, manifest_path, sizeof(manifest_path));
    if (sc_parse_manifest(manifest_path, m, err, sizeof(err)) != 0) {
        sc_die("%s", err);
    }
    if (sc_verify_manifest_signature(manifest_path, err, sizeof(err)) != 0) {
        sc_die("%s", err);
    }
}

static void validate_bundle_image(const char *bundle_dir, const struct sc_manifest *m,
                                  char *image_path, size_t image_path_size)
{
    char actual_sha[SC_SHA256_HEX];
    off_t actual_size;

    if (sc_join_path(image_path, image_path_size, bundle_dir, m->image_tar) != 0) {
        sc_die("bundle image path too long");
    }

    actual_size = sc_file_size(image_path);
    if (actual_size < 0) {
        sc_die("image file not found: %s", image_path);
    }
    if ((unsigned long long)actual_size != strtoull(m->image_size, NULL, 10)) {
        sc_die("image size mismatch: expected %s got %llu", m->image_size,
               (unsigned long long)actual_size);
    }
    if (sc_sha256_file(image_path, actual_sha) != 0) {
        sc_die("could not hash image %s: %s", image_path, strerror(errno));
    }
    if (strcmp(actual_sha, m->image_sha256) != 0) {
        sc_die("image sha256 mismatch: expected %s got %s", m->image_sha256, actual_sha);
    }
}

static void write_stage_metadata(const char *dir, const struct sc_manifest *m,
                                 const char *source_bundle)
{
    char path[SC_PATH_MAX];
    char stamp[32];
    FILE *f;

    if (sc_join_path(path, sizeof(path), dir, "metadata") != 0) {
        sc_die("metadata path too long");
    }
    sc_now_utc(stamp, sizeof(stamp));
    f = fopen(path, "w");
    if (f == NULL) {
        sc_die("could not write metadata: %s", strerror(errno));
    }

    fprintf(f, "STATE=staged\n");
    fprintf(f, "UPDATE_ID=%s\n", m->update_id);
    fprintf(f, "VERSION=%s\n", m->version);
    fprintf(f, "IMAGE_NAME=%s\n", m->image_name);
    fprintf(f, "IMAGE_TAG=%s\n", m->image_tag);
    fprintf(f, "IMAGE_TAR=%s\n", m->image_tar);
    fprintf(f, "IMAGE_SHA256=%s\n", m->image_sha256);
    fprintf(f, "IMAGE_SIZE=%s\n", m->image_size);
    fprintf(f, "TARGET=%s\n", m->target);
    fprintf(f, "SECURITY_VERSION=%s\n", m->security_version);
    fprintf(f, "KEY_ID=%s\n", m->key_id);
    fprintf(f, "SIGNATURE_ALG=%s\n", m->signature_alg);
    fprintf(f, "SOURCE_BUNDLE=%s\n", source_bundle);
    fprintf(f, "STAGED_AT=%s\n", stamp);

    if (fclose(f) != 0) {
        sc_die("could not close metadata: %s", strerror(errno));
    }
}

static void atomically_link_current(const char *staged_dir, const char *final_dir)
{
    char tmp_link[SC_PATH_MAX];
    char current_link[SC_PATH_MAX];

    if (sc_join_path(current_link, sizeof(current_link), staged_dir, "current") != 0 ||
        snprintf(tmp_link, sizeof(tmp_link), "%s.tmp.%ld", current_link, (long)getpid()) >=
            (int)sizeof(tmp_link)) {
        sc_die("current symlink path too long");
    }

    unlink(tmp_link);
    if (symlink(final_dir, tmp_link) != 0) {
        sc_die("could not create current symlink: %s", strerror(errno));
    }
    if (rename(tmp_link, current_link) != 0) {
        sc_die("could not update current symlink: %s", strerror(errno));
    }
}

static int cmd_inspect(const char *bundle_dir)
{
    struct sc_manifest m;
    char image_path[SC_PATH_MAX];

    load_manifest(bundle_dir, &m);
    validate_bundle_image(bundle_dir, &m, image_path, sizeof(image_path));
    sc_print_manifest(&m);
    printf("IMAGE_PATH=%s\n", image_path);
    printf("BUNDLE_STATUS=valid\n");
    return 0;
}

static int cmd_stage(const char *bundle_dir, const struct updater_opts *opts)
{
    struct sc_manifest m;
    char image_path[SC_PATH_MAX];
    char manifest_src[SC_PATH_MAX];
    char stage_tmp[SC_PATH_MAX];
    char final_dir[SC_PATH_MAX];
    char dst_manifest[SC_PATH_MAX];
    char manifest_sig_src[SC_PATH_MAX];
    char dst_manifest_sig[SC_PATH_MAX];
    char dst_image[SC_PATH_MAX];

    load_manifest(bundle_dir, &m);
    validate_bundle_image(bundle_dir, &m, image_path, sizeof(image_path));

    if (sc_mkdir_p(opts->staged_dir) != 0) {
        sc_die("could not create staged dir: %s", strerror(errno));
    }
    if (sc_join_path(final_dir, sizeof(final_dir), opts->staged_dir, m.update_id) != 0 ||
        snprintf(stage_tmp, sizeof(stage_tmp), "%s/.%s.tmp.%ld", opts->staged_dir,
                 m.update_id, (long)getpid()) >= (int)sizeof(stage_tmp)) {
        sc_die("stage path too long");
    }
    if (access(final_dir, F_OK) == 0) {
        sc_die("staged update already exists: %s", m.update_id);
    }
    if (sc_mkdir_p(stage_tmp) != 0) {
        sc_die("could not create temporary stage dir: %s", strerror(errno));
    }

    manifest_path_for_bundle(bundle_dir, manifest_src, sizeof(manifest_src));
    if (snprintf(manifest_sig_src, sizeof(manifest_sig_src), "%s.sig", manifest_src) >=
            (int)sizeof(manifest_sig_src) ||
        sc_join_path(dst_manifest, sizeof(dst_manifest), stage_tmp, "manifest") != 0 ||
        sc_join_path(dst_manifest_sig, sizeof(dst_manifest_sig), stage_tmp,
                     "manifest.sig") != 0 ||
        sc_join_path(dst_image, sizeof(dst_image), stage_tmp, m.image_tar) != 0) {
        sc_die("staged file path too long");
    }
    if (sc_copy_file(manifest_src, dst_manifest) != 0) {
        sc_die("could not copy manifest: %s", strerror(errno));
    }
    if (access(manifest_sig_src, R_OK) == 0 &&
        sc_copy_file(manifest_sig_src, dst_manifest_sig) != 0) {
        sc_die("could not copy manifest signature: %s", strerror(errno));
    }
    if (sc_copy_file(image_path, dst_image) != 0) {
        sc_die("could not copy image: %s", strerror(errno));
    }

    write_stage_metadata(stage_tmp, &m, bundle_dir);
    if (rename(stage_tmp, final_dir) != 0) {
        sc_die("could not commit staged update: %s", strerror(errno));
    }
    atomically_link_current(opts->staged_dir, final_dir);
    if (sc_write_state(opts->state_dir, "staged", "container bundle staged",
                       m.update_id) != 0) {
        sc_die("could not write updater state: %s", strerror(errno));
    }

    sc_log("staged update_id=%s final_dir=%s image=%s", m.update_id, final_dir,
           m.image_tar);
    printf("staged container update %s at %s\n", m.update_id, final_dir);
    return 0;
}

static int cmd_reset(const struct updater_opts *opts)
{
    if (sc_write_state(opts->state_dir, "idle", "manual reset", "") != 0) {
        sc_die("could not write updater state: %s", strerror(errno));
    }
    puts("sat-container-updater state reset to idle");
    return 0;
}

int main(int argc, char **argv)
{
    const char *cmd;
    struct updater_opts opts;

    if (argc < 2) {
        usage(stderr);
        return 2;
    }

    cmd = argv[1];
    if (strcmp(cmd, "inspect") == 0) {
        if (argc != 3) {
            usage(stderr);
            return 2;
        }
        return cmd_inspect(argv[2]);
    }
    if (strcmp(cmd, "stage") == 0) {
        if (argc < 3) {
            usage(stderr);
            return 2;
        }
        parse_opts(argc, argv, 3, &opts);
        return cmd_stage(argv[2], &opts);
    }
    if (strcmp(cmd, "reset") == 0) {
        parse_opts(argc, argv, 2, &opts);
        return cmd_reset(&opts);
    }
    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 ||
        strcmp(cmd, "-h") == 0) {
        usage(stdout);
        return 0;
    }

    usage(stderr);
    return 2;
}
