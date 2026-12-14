#define _POSIX_C_SOURCE 200809L

#include "sat_container_common.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_STAGED_DIR "/var/lib/sat-container-updater/staged"
#define DEFAULT_STATE_DIR "/var/lib/sat-container-activator"
#define DEFAULT_ACTIVE_NAME "sat-payload-active"

struct activator_opts {
    const char *staged_dir;
    const char *state_dir;
    const char *podman_bin;
    const char *active_name;
    bool allow_downgrade;
};

static void usage(FILE *out)
{
    fprintf(out,
            "Usage:\n"
            "  sat-container-activator activate <current|update-id> [options]\n"
            "  sat-container-activator rollback [options]\n"
            "  sat-container-activator status [--state-dir DIR]\n\n"
            "Options:\n"
            "  --staged-dir DIR       Default /var/lib/sat-container-updater/staged\n"
            "  --state-dir DIR        Default /var/lib/sat-container-activator\n"
            "  --podman-bin PATH      Default PODMAN_BIN or podman\n"
            "  --active-name NAME     Default sat-payload-active\n"
            "  --allow-downgrade      Permit lower SECURITY_VERSION than active\n");
}

static void parse_opts(int argc, char **argv, int start, struct activator_opts *opts)
{
    const char *env_podman = getenv("PODMAN_BIN");

    opts->staged_dir = DEFAULT_STAGED_DIR;
    opts->state_dir = DEFAULT_STATE_DIR;
    opts->podman_bin = env_podman != NULL && env_podman[0] != '\0' ? env_podman : "podman";
    opts->active_name = DEFAULT_ACTIVE_NAME;
    opts->allow_downgrade = false;

    for (int i = start; i < argc; i++) {
        if (strcmp(argv[i], "--staged-dir") == 0 && i + 1 < argc) {
            opts->staged_dir = argv[++i];
        } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            opts->state_dir = argv[++i];
        } else if (strcmp(argv[i], "--podman-bin") == 0 && i + 1 < argc) {
            opts->podman_bin = argv[++i];
        } else if (strcmp(argv[i], "--active-name") == 0 && i + 1 < argc) {
            opts->active_name = argv[++i];
        } else if (strcmp(argv[i], "--allow-downgrade") == 0) {
            opts->allow_downgrade = true;
        } else {
            usage(stderr);
            exit(2);
        }
    }
}

static int run_argv(char *const argv[])
{
    pid_t pid;
    int status;

    sc_log("exec %s %s", argv[0], argv[1] != NULL ? argv[1] : "");
    pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        execvp(argv[0], argv);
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

static int podman_rm_force(const struct activator_opts *opts, const char *name)
{
    char *const argv[] = {
        (char *)opts->podman_bin,
        "rm",
        "-f",
        (char *)name,
        NULL,
    };

    return run_argv(argv);
}

static int podman_load(const struct activator_opts *opts, const char *image_path)
{
    char *const argv[] = {
        (char *)opts->podman_bin,
        "load",
        "-i",
        (char *)image_path,
        NULL,
    };

    return run_argv(argv);
}

static int podman_run_candidate(const struct activator_opts *opts, const char *name,
                                const char *image_ref, const char *network_mode)
{
    char *const argv[] = {
        (char *)opts->podman_bin,
        "run",
        "-d",
        "--network",
        (char *)network_mode,
        "--name",
        (char *)name,
        (char *)image_ref,
        NULL,
    };

    return run_argv(argv);
}

static int podman_exec_health(const struct activator_opts *opts, const char *name,
                              const char *health_cmd)
{
    char *const argv[] = {
        (char *)opts->podman_bin,
        "exec",
        (char *)name,
        "sh",
        "-c",
        (char *)health_cmd,
        NULL,
    };

    return run_argv(argv);
}

static int podman_inspect(const struct activator_opts *opts, const char *name)
{
    char *const argv[] = {
        (char *)opts->podman_bin,
        "inspect",
        (char *)name,
        NULL,
    };

    return run_argv(argv);
}

static int podman_rename(const struct activator_opts *opts, const char *old_name,
                         const char *new_name)
{
    char *const argv[] = {
        (char *)opts->podman_bin,
        "rename",
        (char *)old_name,
        (char *)new_name,
        NULL,
    };

    return run_argv(argv);
}

static void state_path(const char *state_dir, char *out, size_t out_size)
{
    if (sc_join_path(out, out_size, state_dir, "state") != 0) {
        sc_die("state path too long");
    }
}

static bool read_state_value(const char *state_dir, const char *key, char *out,
                             size_t out_size)
{
    char path[SC_PATH_MAX];

    state_path(state_dir, path, sizeof(path));
    if (sc_read_key_file(path, key, out, out_size) != 0) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static void write_activation_state(const struct activator_opts *opts, const char *state,
                                   const char *message, const char *update_id,
                                   const char *active_update_id,
                                   const char *active_image,
                                   const char *active_security_version,
                                   const char *previous_update_id,
                                   const char *previous_image,
                                   const char *previous_security_version)
{
    char path[SC_PATH_MAX];
    char tmp_path[SC_PATH_MAX];
    char stamp[32];
    FILE *f;

    if (sc_mkdir_p(opts->state_dir) != 0) {
        sc_die("could not create activator state dir: %s", strerror(errno));
    }
    state_path(opts->state_dir, path, sizeof(path));
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", path, (long)getpid()) >=
        (int)sizeof(tmp_path)) {
        sc_die("temporary state path too long");
    }

    sc_now_utc(stamp, sizeof(stamp));
    f = fopen(tmp_path, "w");
    if (f == NULL) {
        sc_die("could not open activator state: %s", strerror(errno));
    }

    fprintf(f, "STATE=%s\n", state);
    fprintf(f, "MESSAGE=%s\n", message != NULL ? message : "");
    fprintf(f, "UPDATE_ID=%s\n", update_id != NULL ? update_id : "");
    fprintf(f, "ACTIVE_UPDATE_ID=%s\n",
            active_update_id != NULL ? active_update_id : "");
    fprintf(f, "ACTIVE_IMAGE=%s\n", active_image != NULL ? active_image : "");
    fprintf(f, "ACTIVE_CONTAINER=%s\n", opts->active_name);
    fprintf(f, "ACTIVE_SECURITY_VERSION=%s\n",
            active_security_version != NULL ? active_security_version : "");
    fprintf(f, "PREVIOUS_UPDATE_ID=%s\n",
            previous_update_id != NULL ? previous_update_id : "");
    fprintf(f, "PREVIOUS_IMAGE=%s\n", previous_image != NULL ? previous_image : "");
    fprintf(f, "PREVIOUS_SECURITY_VERSION=%s\n",
            previous_security_version != NULL ? previous_security_version : "");
    fprintf(f, "UPDATED_AT=%s\n", stamp);

    if (fclose(f) != 0) {
        sc_die("could not close activator state: %s", strerror(errno));
    }
    if (rename(tmp_path, path) != 0) {
        sc_die("could not commit activator state: %s", strerror(errno));
    }
}

static void write_phase_state(const struct activator_opts *opts, const char *state,
                              const char *message, const struct sc_manifest *m)
{
    char active_update_id[SC_FIELD_MAX];
    char active_image[SC_FIELD_MAX * 2];
    char active_security[SC_FIELD_MAX];
    char previous_update_id[SC_FIELD_MAX];
    char previous_image[SC_FIELD_MAX * 2];
    char previous_security[SC_FIELD_MAX];

    read_state_value(opts->state_dir, "ACTIVE_UPDATE_ID", active_update_id,
                     sizeof(active_update_id));
    read_state_value(opts->state_dir, "ACTIVE_IMAGE", active_image, sizeof(active_image));
    read_state_value(opts->state_dir, "ACTIVE_SECURITY_VERSION", active_security,
                     sizeof(active_security));
    read_state_value(opts->state_dir, "PREVIOUS_UPDATE_ID", previous_update_id,
                     sizeof(previous_update_id));
    read_state_value(opts->state_dir, "PREVIOUS_IMAGE", previous_image,
                     sizeof(previous_image));
    read_state_value(opts->state_dir, "PREVIOUS_SECURITY_VERSION", previous_security,
                     sizeof(previous_security));

    write_activation_state(opts, state, message, m->update_id, active_update_id,
                           active_image, active_security, previous_update_id,
                           previous_image, previous_security);
}

static void staged_update_dir(const struct activator_opts *opts, const char *ref,
                              char *out, size_t out_size)
{
    if (strcmp(ref, "current") == 0) {
        if (sc_join_path(out, out_size, opts->staged_dir, "current") != 0) {
            sc_die("staged current path too long");
        }
    } else {
        if (!sc_valid_id(ref)) {
            sc_die("invalid update id: %s", ref);
        }
        if (sc_join_path(out, out_size, opts->staged_dir, ref) != 0) {
            sc_die("staged update path too long");
        }
    }
}

static void load_staged_manifest(const char *dir, struct sc_manifest *m)
{
    char path[SC_PATH_MAX];
    char err[512];

    if (sc_join_path(path, sizeof(path), dir, "manifest") != 0) {
        sc_die("manifest path too long");
    }
    if (sc_parse_manifest(path, m, err, sizeof(err)) != 0) {
        sc_die("%s", err);
    }
    if (sc_verify_manifest_signature(path, err, sizeof(err)) != 0) {
        sc_die("%s", err);
    }
}

static void validate_staged_image(const char *dir, const struct sc_manifest *m,
                                  char *image_path, size_t image_path_size)
{
    off_t actual_size;
    char actual_sha[SC_SHA256_HEX];

    if (sc_join_path(image_path, image_path_size, dir, m->image_tar) != 0) {
        sc_die("image path too long");
    }
    actual_size = sc_file_size(image_path);
    if (actual_size < 0) {
        sc_die("staged image missing: %s", image_path);
    }
    if ((unsigned long long)actual_size != strtoull(m->image_size, NULL, 10)) {
        sc_die("staged image size mismatch: expected %s got %llu", m->image_size,
               (unsigned long long)actual_size);
    }
    if (sc_sha256_file(image_path, actual_sha) != 0) {
        sc_die("could not hash staged image: %s", strerror(errno));
    }
    if (strcmp(actual_sha, m->image_sha256) != 0) {
        sc_die("staged image sha256 mismatch: expected %s got %s", m->image_sha256,
               actual_sha);
    }
}

static void enforce_security_version(const struct activator_opts *opts,
                                     const struct sc_manifest *m)
{
    char active_security[SC_FIELD_MAX];
    unsigned long long active_value;
    unsigned long long candidate_value;

    if (opts->allow_downgrade) {
        return;
    }
    if (!read_state_value(opts->state_dir, "ACTIVE_SECURITY_VERSION", active_security,
                          sizeof(active_security)) ||
        active_security[0] == '\0') {
        return;
    }
    if (!sc_valid_uint(active_security)) {
        sc_die("active state has invalid ACTIVE_SECURITY_VERSION");
    }

    active_value = strtoull(active_security, NULL, 10);
    candidate_value = strtoull(m->security_version, NULL, 10);
    if (candidate_value < active_value) {
        sc_die("refusing downgrade: candidate SECURITY_VERSION=%s active=%s",
               m->security_version, active_security);
    }
}

static int health_check_candidate(const struct activator_opts *opts, const char *candidate,
                                  const struct sc_manifest *m)
{
    time_t deadline = time(NULL) + m->health_timeout_sec;

    for (;;) {
        int rc;

        if (m->health_cmd[0] != '\0') {
            rc = podman_exec_health(opts, candidate, m->health_cmd);
        } else {
            rc = podman_inspect(opts, candidate);
        }
        if (rc == 0) {
            return 0;
        }
        if (time(NULL) >= deadline) {
            return -1;
        }
        sleep(1);
    }
}

static int cmd_activate(const char *ref, const struct activator_opts *opts)
{
    struct sc_manifest m;
    char staged_dir[SC_PATH_MAX];
    char image_path[SC_PATH_MAX];
    char image_ref[SC_FIELD_MAX * 2];
    char safe_id[SC_ID_MAX];
    char candidate[SC_ID_MAX + 32];
    char previous_update_id[SC_FIELD_MAX];
    char previous_image[SC_FIELD_MAX * 2];
    char previous_security[SC_FIELD_MAX];
    int rc;

    staged_update_dir(opts, ref, staged_dir, sizeof(staged_dir));
    load_staged_manifest(staged_dir, &m);
    validate_staged_image(staged_dir, &m, image_path, sizeof(image_path));
    enforce_security_version(opts, &m);

    sc_image_ref(&m, image_ref, sizeof(image_ref));
    sc_safe_name(m.update_id, safe_id, sizeof(safe_id));
    if (snprintf(candidate, sizeof(candidate), "sat-candidate-%s", safe_id) >=
        (int)sizeof(candidate)) {
        sc_die("candidate container name too long");
    }

    read_state_value(opts->state_dir, "ACTIVE_UPDATE_ID", previous_update_id,
                     sizeof(previous_update_id));
    read_state_value(opts->state_dir, "ACTIVE_IMAGE", previous_image,
                     sizeof(previous_image));
    read_state_value(opts->state_dir, "ACTIVE_SECURITY_VERSION", previous_security,
                     sizeof(previous_security));

    write_phase_state(opts, "importing", "importing staged container image", &m);
    rc = podman_load(opts, image_path);
    if (rc != 0) {
        write_phase_state(opts, "failed", "podman load failed", &m);
        sc_die("podman load failed with exit code %d", rc);
    }

    podman_rm_force(opts, candidate);
    write_phase_state(opts, "starting_candidate", "starting candidate container", &m);
    rc = podman_run_candidate(opts, candidate, image_ref, m.network_mode);
    if (rc != 0) {
        write_phase_state(opts, "failed", "candidate start failed", &m);
        sc_die("podman run failed with exit code %d", rc);
    }

    write_phase_state(opts, "candidate_ready_check", "waiting for candidate health", &m);
    if (health_check_candidate(opts, candidate, &m) != 0) {
        podman_rm_force(opts, candidate);
        write_phase_state(opts, "failed", "candidate health check timed out", &m);
        sc_die("candidate health check timed out after %d seconds",
               m.health_timeout_sec);
    }

    write_phase_state(opts, "committing", "candidate healthy, committing active container",
                      &m);
    podman_rm_force(opts, opts->active_name);
    rc = podman_rename(opts, candidate, opts->active_name);
    if (rc != 0) {
        podman_rm_force(opts, candidate);
        write_phase_state(opts, "failed", "candidate commit failed", &m);
        sc_die("podman rename failed with exit code %d", rc);
    }

    write_activation_state(opts, "active", "candidate committed", m.update_id,
                           m.update_id, image_ref, m.security_version,
                           previous_update_id, previous_image, previous_security);
    printf("activated container update %s as %s using %s\n", m.update_id,
           opts->active_name, image_ref);
    return 0;
}

static int cmd_rollback(const struct activator_opts *opts)
{
    char active_update_id[SC_FIELD_MAX];
    char active_image[SC_FIELD_MAX * 2];
    char active_security[SC_FIELD_MAX];
    char previous_update_id[SC_FIELD_MAX];
    char previous_image[SC_FIELD_MAX * 2];
    char previous_security[SC_FIELD_MAX];
    char candidate[SC_ID_MAX + 32];
    char safe_id[SC_ID_MAX];
    int rc;

    read_state_value(opts->state_dir, "ACTIVE_UPDATE_ID", active_update_id,
                     sizeof(active_update_id));
    read_state_value(opts->state_dir, "ACTIVE_IMAGE", active_image, sizeof(active_image));
    read_state_value(opts->state_dir, "ACTIVE_SECURITY_VERSION", active_security,
                     sizeof(active_security));
    read_state_value(opts->state_dir, "PREVIOUS_UPDATE_ID", previous_update_id,
                     sizeof(previous_update_id));
    read_state_value(opts->state_dir, "PREVIOUS_IMAGE", previous_image,
                     sizeof(previous_image));
    read_state_value(opts->state_dir, "PREVIOUS_SECURITY_VERSION", previous_security,
                     sizeof(previous_security));

    if (previous_update_id[0] == '\0' || previous_image[0] == '\0') {
        sc_die("no previous container version recorded for rollback");
    }

    sc_safe_name(previous_update_id, safe_id, sizeof(safe_id));
    if (snprintf(candidate, sizeof(candidate), "sat-rollback-%s", safe_id) >=
        (int)sizeof(candidate)) {
        sc_die("rollback container name too long");
    }

    write_activation_state(opts, "rollback_starting", "starting previous container",
                           previous_update_id, active_update_id, active_image,
                           active_security, previous_update_id, previous_image,
                           previous_security);
    podman_rm_force(opts, candidate);
    rc = podman_run_candidate(opts, candidate, previous_image, "none");
    if (rc != 0) {
        write_activation_state(opts, "failed", "rollback start failed",
                               active_update_id, active_update_id, active_image,
                               active_security, previous_update_id, previous_image,
                               previous_security);
        sc_die("podman run for rollback failed with exit code %d", rc);
    }
    rc = podman_inspect(opts, candidate);
    if (rc != 0) {
        podman_rm_force(opts, candidate);
        write_activation_state(opts, "failed", "rollback health check failed",
                               active_update_id, active_update_id, active_image,
                               active_security, previous_update_id, previous_image,
                               previous_security);
        sc_die("rollback candidate inspect failed with exit code %d", rc);
    }

    podman_rm_force(opts, opts->active_name);
    rc = podman_rename(opts, candidate, opts->active_name);
    if (rc != 0) {
        podman_rm_force(opts, candidate);
        sc_die("rollback rename failed with exit code %d", rc);
    }

    write_activation_state(opts, "active", "rolled back to previous container",
                           previous_update_id, previous_update_id, previous_image,
                           previous_security, active_update_id, active_image,
                           active_security);
    printf("rolled back active container to %s using %s\n", previous_update_id,
           previous_image);
    return 0;
}

static int cmd_status(const struct activator_opts *opts)
{
    char path[SC_PATH_MAX];
    FILE *f;
    char line[4096];

    state_path(opts->state_dir, path, sizeof(path));
    f = fopen(path, "r");
    if (f == NULL) {
        puts("STATE=unknown");
        return 0;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        fputs(line, stdout);
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    const char *cmd;
    struct activator_opts opts;

    if (argc < 2) {
        usage(stderr);
        return 2;
    }

    cmd = argv[1];
    if (strcmp(cmd, "activate") == 0) {
        if (argc < 3) {
            usage(stderr);
            return 2;
        }
        parse_opts(argc, argv, 3, &opts);
        return cmd_activate(argv[2], &opts);
    }
    if (strcmp(cmd, "rollback") == 0) {
        parse_opts(argc, argv, 2, &opts);
        return cmd_rollback(&opts);
    }
    if (strcmp(cmd, "status") == 0) {
        parse_opts(argc, argv, 2, &opts);
        return cmd_status(&opts);
    }
    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 ||
        strcmp(cmd, "-h") == 0) {
        usage(stdout);
        return 0;
    }

    usage(stderr);
    return 2;
}
