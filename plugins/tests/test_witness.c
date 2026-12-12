/* SPDX-FileCopyrightText: 2026 HI-REST and the HFIM contributors */
/* SPDX-License-Identifier: MIT */

/*
 * Tests of the stop witness, run against the plugin source itself.
 * usleep is replaced by a scheduler hook that plays the campaign: it
 * releases the hold (removes the trigger file) on a chosen poll, or never.
 * Build and run: make -C plugins test QEMU_BUILD_DIR=...
 * (QEMU's plugin API is stubbed below; the tests never reach it.)
 */
#include <sys/stat.h>

#define usleep test_sleep
#define access test_access
#include "../icount_breakpoint.c"
#undef access
#undef usleep

/* The QEMU side of the plugin API. These tests never reach it. */
uint64_t qemu_plugin_insn_vaddr(const struct qemu_plugin_insn *insn)
{ (void)insn; abort(); }
int qemu_plugin_num_vcpus(void) { abort(); }
void qemu_plugin_register_atexit_cb(qemu_plugin_id_t id,
                                    qemu_plugin_udata_cb_t cb, void *userdata)
{ (void)id; (void)cb; (void)userdata; abort(); }
void qemu_plugin_register_vcpu_insn_exec_cb(struct qemu_plugin_insn *insn,
                                            qemu_plugin_vcpu_udata_cb_t cb,
                                            enum qemu_plugin_cb_flags flags,
                                            void *userdata)
{ (void)insn; (void)cb; (void)flags; (void)userdata; abort(); }
void qemu_plugin_register_vcpu_insn_exec_inline_per_vcpu(
    struct qemu_plugin_insn *insn, enum qemu_plugin_op op,
    qemu_plugin_u64 entry, uint64_t imm)
{ (void)insn; (void)op; (void)entry; (void)imm; abort(); }
void qemu_plugin_register_vcpu_tb_trans_cb(qemu_plugin_id_t id,
                                           qemu_plugin_vcpu_tb_trans_cb_t cb)
{ (void)id; (void)cb; abort(); }
struct qemu_plugin_scoreboard *qemu_plugin_scoreboard_new(size_t element_size)
{ (void)element_size; abort(); }
struct qemu_plugin_insn *
qemu_plugin_tb_get_insn(const struct qemu_plugin_tb *tb, size_t idx)
{ (void)tb; (void)idx; abort(); }
size_t qemu_plugin_tb_n_insns(const struct qemu_plugin_tb *tb)
{ (void)tb; abort(); }
uint64_t qemu_plugin_u64_get(qemu_plugin_u64 entry, unsigned int vcpu_index)
{ (void)entry; (void)vcpu_index; abort(); }

static int sleeps;
static int release_on = -1;   /* poll on which the campaign releases */

int test_sleep(useconds_t usec)
{
    (void)usec;
    if (++sleeps == release_on) {
        unlink(trigger_file);
    }
    return 0;
}

/* How many trigger checks fail with EACCES (a directory whose search
 * permission is gone) before they see the file again; -1 = all of them. */
static int access_errors;

int test_access(const char *path, int mode)
{
    if (access_errors != 0) {
        if (access_errors > 0) {
            access_errors--;
        }
        errno = EACCES;
        return -1;
    }
    return access(path, mode);
}

void qemu_plugin_outs(const char *text) { fputs(text, stderr); }

static int failures;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) {
        failures++;
    }
}

static char *read_all(const char *path)
{
    gchar *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL)) {
        return g_strdup("<missing>");
    }
    return text;
}

/* One fire with a fresh trigger and witness; returns the witness text. */
static char *fire_once(const char *dir, int release)
{
    g_snprintf(trigger_file, sizeof(trigger_file), "%s/t.trigger", dir);
    g_snprintf(witness_file, sizeof(witness_file), "%s/t.witness", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    triggered = false;
    sleeps = 0;
    release_on = release;
    fire_trigger("instruction", 300);
    close(witness_fd);
    witness_fd = -1;
    unlink(trigger_file);
    return read_all(witness_file);
}

int main(void)
{
    char tmpl[] = "/tmp/witness-test-XXXXXX";
    const char *dir = mkdtemp(tmpl);
    if (dir == NULL) {
        return 2;
    }

    g_autofree char *early = fire_once(dir, 5);
    check(strcmp(early, "fired instruction 300\nreleased\n") == 0,
          "a release within the hold is recorded as released");

    g_autofree char *last = fire_once(dir, 2000);
    check(strcmp(last, "fired instruction 300\nreleased\n") == 0,
          "a release during the last poll's sleep is still released");

    g_autofree char *never = fire_once(dir, -1);
    check(strcmp(never, "fired instruction 300\nexpired\n") == 0,
          "a hold nobody released is recorded as expired");

    /* A trigger file that cannot be checked (EACCES) is not a release:
     * the hold goes on and ends expired when nobody releases it. */
    access_errors = 120;
    g_autofree char *denied = fire_once(dir, -1);
    check(strcmp(denied, "fired instruction 300\nexpired\n") == 0,
          "EACCES on the trigger directory is not recorded as released");

    /* ... and once it can be checked again, a real release counts. */
    access_errors = 120;
    g_autofree char *later = fire_once(dir, 300);
    check(strcmp(later, "fired instruction 300\nreleased\n") == 0,
          "a release after EACCES ends is recorded as released");

    /* Still unknown when the hold ends: unverified, never released. */
    access_errors = -1;
    g_autofree char *unknown = fire_once(dir, -1);
    access_errors = 0;
    check(g_str_has_prefix(unknown, "fired instruction 300\nunverified ")
          && strstr(unknown, "released") == NULL,
          "a trigger that still cannot be checked is recorded unverified");

    /* A PC-hit stop that came late: the vCPU that fired runs on and
     * reaches target_pc again before the pause lands. That repeat hit is
     * recorded (once), so the campaign refuses the stop whatever its
     * precision setting; a hit on another vCPU is not the fired one. */
    g_snprintf(trigger_file, sizeof(trigger_file), "%s/pc.trigger", dir);
    g_snprintf(witness_file, sizeof(witness_file), "%s/pc.witness", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    triggered = false;
    overshoot_seen = false;
    target_pc_hits = 3;
    target_pc_count = 0;
    sleeps = 0;
    release_on = 5;
    on_target_pc(0, NULL);
    on_target_pc(0, NULL);
    on_target_pc(0, NULL);       /* fires, held, released on poll 5 */
    on_target_pc(1, NULL);       /* another vCPU */
    on_target_pc(0, NULL);       /* the fired vCPU, past its hit */
    on_target_pc(0, NULL);
    close(witness_fd);
    witness_fd = -1;
    unlink(trigger_file);
    g_autofree char *pc = read_all(witness_file);
    check(strcmp(pc, "fired pc_hit 3\nreleased\novershot pc_hit 5\n") == 0,
          "a repeat hit of target_pc after the PC-hit fired is recorded");
    triggered = false;
    overshoot_seen = false;
    target_pc_hits = 0;
    target_pc_count = 0;

    /* The hang cutoff is recorded in this launch's witness, before the
     * marker and the log line (a -D log can be shared or renamed). */
    g_snprintf(witness_file, sizeof(witness_file), "%s/h.witness", dir);
    g_snprintf(hang_trigger_file, sizeof(hang_trigger_file), "%s/h.hang", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    hang_icount = 900;
    hang_cutoff(900);
    close(witness_fd);
    witness_fd = -1;
    hang_icount = 0;
    g_autofree char *hang = read_all(witness_file);
    g_autofree char *marker = read_all(hang_trigger_file);
    check(strcmp(hang, "hang 900\n") == 0 && strcmp(marker, "900\n") == 0,
          "the hang cutoff is recorded in the witness and the marker");

    /* The record survives a directory that turns read-only after the
     * witness was opened (the file is already open). */
    g_snprintf(trigger_file, sizeof(trigger_file), "%s/ro.trigger", dir);
    g_snprintf(witness_file, sizeof(witness_file), "%s/ro.witness", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    witness_record("fired instruction 300\n");
    chmod(dir, 0555);
    witness_record("expired\n");
    close(witness_fd);
    witness_fd = -1;
    chmod(dir, 0755);
    g_autofree char *ro = read_all(witness_file);
    check(strcmp(ro, "fired instruction 300\nexpired\n") == 0,
          "an open witness records into a directory made read-only");

    /* A witness that cannot be opened refuses the plugin install. */
    g_snprintf(witness_file, sizeof(witness_file), "%s/no/such/dir/w", dir);
    witness_fd = -1;
    target_icount = 0;
    check(qemu_plugin_install(0, NULL, 0, NULL) == -1,
          "an unopenable witness refuses the install");
    witness_file[0] = '\0';

    /* A witness path that does not fit is refused, not truncated. */
    GString *longarg = g_string_new("witness=");
    for (int i = 0; i < 300; i++) {
        g_string_append_c(longarg, 'w');
    }
    char *argv[] = { longarg->str };
    check(qemu_plugin_install(0, NULL, 1, argv) == -1,
          "a witness path that does not fit refuses the install");
    g_string_free(longarg, TRUE);

    g_autofree gchar *rm = g_strdup_printf("rm -rf %s", dir);
    if (system(rm) != 0) {
        return 2;
    }
    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
