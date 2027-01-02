/* SPDX-FileCopyrightText: 2026 HI-REST and the HFIM contributors */
/* SPDX-License-Identifier: MIT */

/*
 * Tests of the stop witness, run against the plugin source itself.
 * usleep is replaced by a scheduler hook that plays the campaign: it
 * releases the hold (removes the trigger file) on a chosen poll, or never.
 * Build and run: make -C plugins test QEMU_BUILD_DIR=...
 * (QEMU's plugin API is stubbed below; the tests never reach it.)
 */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <sys/stat.h>

#include <unistd.h>
int test_sleep(useconds_t usec);
int test_access(const char *path, int mode);

#define usleep test_sleep
#define access test_access
#include "../icount_breakpoint.c"
#undef access
#undef usleep

/* The QEMU side of the plugin API. These tests never reach it. */
uint64_t qemu_plugin_insn_vaddr(const struct qemu_plugin_insn *insn)
{ (void)insn; abort(); }
int qemu_plugin_num_vcpus(void) { return 0; }  /* no scoreboard: count 0 */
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

/* The hold of another vCPU (see the counted-stop checks): on poll 2 the
 * campaign waits until that vCPU has taken its hit, and on poll 4, still
 * before the release, notes whether it has gone on. */
static bool probe_other = false;
static volatile bool other_returned = false;
static bool other_held_before_release = false;
static bool exit_hold_probe = false;
static volatile bool late_hits_done = false;

int test_sleep(useconds_t usec)
{
    (void)usec;
    ++sleeps;
    if (probe_other && sleeps == 2) {
        while (__atomic_load_n(&target_pc_count, __ATOMIC_SEQ_CST) < 4) {
            pause_briefly();
        }
        for (int i = 0; i < 200; i++) {
            pause_briefly();      /* 10 ms for it to run on, if it could */
        }
    }
    if (probe_other && sleeps == 4) {
        other_held_before_release = !other_returned;
    }
    if (exit_hold_probe && sleeps == 2) {
        /* While fim_exit's trigger holds its vCPU, another vCPU takes its
         * hits: give it 20 ms to count them, if it could. */
        for (int i = 0; i < 400 && !late_hits_done; i++) {
            pause_briefly();
        }
    }
    if (sleeps == release_on) {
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

static void pc_reset(void)
{
    triggered = false;
    overshoot_seen = false;
    fired_recorded = false;
    pc_overshoot_at = 0;
    approach_hits = 0;
    next_release = 0;
    target_pc_hits = 3;
    target_pc_count = 0;
    target_pc_last = 0;
    hold_over = false;
    target_pc = 0;
    fim_exit_addr = 0;
    fim_exit_seen = false;
}

/* Another vCPU takes two hits after fim_exit. */
static void *two_late_hits(void *arg)
{
    (void)arg;
    on_target_pc(1, NULL);
    on_target_pc(1, NULL);
    late_hits_done = true;
    return NULL;
}

/* fim_exit on one vCPU, held by its trigger. */
static void *exit_vcpu(void *arg)
{
    (void)arg;
    on_fim_exit_exec(0, NULL);
    return NULL;
}

/* Another vCPU: once the trigger has fired, it takes hit 4. */
static void *other_vcpu(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&fired_recorded, __ATOMIC_SEQ_CST)) {
        pause_briefly();
    }
    on_target_pc(1, NULL);
    other_returned = true;
    return NULL;
}

/* Hits 1 to 3 on vCPU 0 (the third fires, held, released on poll 5), then
 * later hits on vCPU `later` (-1: none, the pause landed on the hit). */
static char *pc_trial(const char *dir, int later)
{
    g_snprintf(trigger_file, sizeof(trigger_file), "%s/pc.trigger", dir);
    g_snprintf(witness_file, sizeof(witness_file), "%s/pc.witness", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    pc_reset();
    sleeps = 0;
    release_on = 5;
    on_target_pc(0, NULL);
    on_target_pc(0, NULL);
    on_target_pc(0, NULL);
    if (later >= 0) {
        for (int i = 0; i < 4; i++) {
            on_target_pc((unsigned int)later, NULL);
        }
    }
    close(witness_fd);
    witness_fd = -1;
    unlink(trigger_file);
    return read_all(witness_file);
}


/* RACE_VCPUS vCPUs enter fim_exit at once, then each takes one more hit of the
 * target, which lies after fim_exit and so outside the window. Returns how
 * many of n trials counted such a hit or recorded an overshoot. With
 * miss, the trigger has not fired (983 of 984 hits): fim_exit fires its
 * own trigger and the campaign releases it at once. Otherwise the trigger
 * fired on hit 984 and the count is at 1000 (target_pc_last). */
#define RACE_VCPUS 4
static atomic_uint race_epoch, race_ready[RACE_VCPUS], race_done[RACE_VCPUS];
static unsigned race_trials;
static void *race_vcpu(void *arg)
{
    unsigned h = (unsigned)(uintptr_t)arg;
    for (unsigned epoch = 1; epoch <= race_trials; epoch++) {
        atomic_store(&race_ready[h], epoch);
        while (atomic_load(&race_epoch) < epoch) {
        }
        on_fim_exit_exec(h, NULL);
        on_target_pc(h, NULL);
        atomic_store(&race_done[h], epoch);
    }
    return NULL;
}

static unsigned exit_race(const char *dir, unsigned n, bool miss)
{
    g_snprintf(witness_file, sizeof(witness_file), "%s/race.witness", dir);
    g_snprintf(trigger_file, sizeof(trigger_file), "%s/race.trigger", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    race_trials = n;
    atomic_store(&race_epoch, 0);
    for (int h = 0; h < RACE_VCPUS; h++) {
        atomic_store(&race_ready[h], 0);
        atomic_store(&race_done[h], 0);
    }
    pthread_t t[RACE_VCPUS];
    for (int h = 0; h < RACE_VCPUS; h++) {
        pthread_create(&t[h], NULL, race_vcpu, (void *)(uintptr_t)h);
    }
    unsigned bad = 0;
    uint64_t want = miss ? 983 : 1000;
    for (unsigned i = 1; i <= n; i++) {
        for (int h = 0; h < RACE_VCPUS; h++) {
            while (atomic_load(&race_ready[h]) < i) {
                sched_yield();
            }
        }
        pc_reset();
        target_pc = 0x80000050;
        fim_exit_addr = 0x80000058;
        target_pc_hits = 984;
        target_pc_last = 1000;
        target_pc_count = want;
        if (!miss) {
            hold_over = fired_recorded = triggered = true;
        }
        sleeps = 0;
        release_on = 1;
        atomic_store(&race_epoch, i);
        for (int h = 0; h < RACE_VCPUS; h++) {
            while (atomic_load(&race_done[h]) < i) {
                sched_yield();
            }
        }
        if (target_pc_count != (PC_WINDOW_CLOSED | want) || pc_overshoot_at
                || overshoot_seen) {
            bad++;
        }
    }
    for (int h = 0; h < RACE_VCPUS; h++) {
        pthread_join(t[h], NULL);
    }
    close(witness_fd);
    witness_fd = -1;
    unlink(trigger_file);
    pc_reset();
    return bad;
}

static atomic_uint early_returns;

static void *contender(void *arg)
{
    on_target_pc((unsigned)(uintptr_t)arg, NULL);
    if (!__atomic_load_n(&hold_over, __ATOMIC_SEQ_CST)) {
        atomic_fetch_add(&early_returns, 1);
    }
    return NULL;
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

    /* PC-hit stops. The hit count spans every vCPU, and so does the check
     * for a hit past the drawn one: the first such hit is recorded once,
     * whichever vCPU takes it. */
    g_autofree char *late = pc_trial(dir, 0);
    check(strcmp(late, "fired pc_hit 3\nreleased\novershot pc_hit 4\n") == 0,
          "the next hit after the drawn one is recorded, once");

    /* The vCPU that fired parks and never comes back; another vCPU takes
     * every later hit before the pause lands. */
    g_autofree char *handoff = pc_trial(dir, 1);
    check(strcmp(handoff, "fired pc_hit 3\nreleased\novershot pc_hit 4\n") == 0,
          "a later hit on another vCPU, after the firing vCPU parks, is recorded");

    /* The next hit is counted on another vCPU before the vCPU that fired
     * has written its record: it is written right after "fired". */
    g_snprintf(trigger_file, sizeof(trigger_file), "%s/pe.trigger", dir);
    g_snprintf(witness_file, sizeof(witness_file), "%s/pe.witness", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    pc_reset();
    target_pc_count = 3;          /* hit 3 counted, its vCPU not yet recording */
    on_target_pc(1, NULL);        /* hit 4 on another vCPU */
    sleeps = 0;
    release_on = 5;
    fire_trigger("pc_hit", 3);    /* the vCPU that took hit 3 */
    close(witness_fd);
    witness_fd = -1;
    unlink(trigger_file);
    g_autofree char *ahead = read_all(witness_file);
    check(strcmp(ahead, "fired pc_hit 3\novershot pc_hit 4\nreleased\n") == 0,
          "a later hit counted before the fired record is written after it");

    /* The window closes (fim_exit) after the trigger: recorded with the
     * count, and later hits, outside the window, are not counted. */
    g_snprintf(trigger_file, sizeof(trigger_file), "%s/pc-closed.trigger", dir);
    g_snprintf(witness_file, sizeof(witness_file), "%s/pc-closed.witness", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    pc_reset();
    target_pc = 0x80001000;
    fim_exit_addr = 0x80002000;
    target_pc_last = 6;
    sleeps = 0;
    release_on = 5;
    for (int i = 0; i < 4; i++) {
        on_target_pc(0, NULL);
    }
    on_fim_exit_exec(0, NULL);
    for (int i = 0; i < 4; i++) {
        on_target_pc(0, NULL);
    }
    close(witness_fd);
    witness_fd = -1;
    unlink(trigger_file);
    g_autofree char *closed = read_all(witness_file);
    check(strcmp(closed, "fired pc_hit 3\nreleased\nhit pc_hit 4\nclosed pc_hit 4\n") == 0
          && (target_pc_count & ~PC_WINDOW_CLOSED) == 4,
          "a window closed after the trigger is recorded and stops the count");
    pc_reset();

    /* fim_exit comes first (983 of 984 hits): the window is closed before
     * its trigger holds that vCPU, so another vCPU's two later hits are
     * not counted or recorded while the campaign answers. */
    g_snprintf(trigger_file, sizeof(trigger_file), "%s/pc-miss.trigger", dir);
    g_snprintf(witness_file, sizeof(witness_file), "%s/pc-miss.witness", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    pc_reset();
    target_pc = 0x80001000;
    fim_exit_addr = 0x80002000;
    target_pc_hits = 984;
    target_pc_last = 1000;
    target_pc_count = 983;
    sleeps = 0;
    release_on = 3;
    exit_hold_probe = true;
    late_hits_done = false;
    pthread_t exiting;
    pthread_create(&exiting, NULL, exit_vcpu, NULL);
    while (!__atomic_load_n(&fired_recorded, __ATOMIC_SEQ_CST)) {
        pause_briefly();
    }
    pthread_t late_vcpu;
    pthread_create(&late_vcpu, NULL, two_late_hits, NULL);
    pthread_join(exiting, NULL);
    pthread_join(late_vcpu, NULL);
    exit_hold_probe = false;
    close(witness_fd);
    witness_fd = -1;
    unlink(trigger_file);
    g_autofree char *miss = read_all(witness_file);
    check(strcmp(miss, "fired fim_exit 983\nreleased\n") == 0
          && (target_pc_count & ~PC_WINDOW_CLOSED) == 983,
          "no hit is counted after fim_exit fired on a miss, on any vCPU");
    pc_reset();

    /* A counted stop (target_pc_last=6): the trigger fires on hit 3 and
     * every later hit up to 6 is recorded, hit 7 is the overshoot, and
     * nothing after it. */
    g_snprintf(trigger_file, sizeof(trigger_file), "%s/pk.trigger", dir);
    g_snprintf(witness_file, sizeof(witness_file), "%s/pk.witness", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    pc_reset();
    target_pc_last = 6;
    sleeps = 0;
    release_on = 5;
    for (int i = 0; i < 3; i++) {
        on_target_pc(0, NULL);
    }
    for (int i = 0; i < 5; i++) {
        on_target_pc(1, NULL);
    }
    close(witness_fd);
    witness_fd = -1;
    unlink(trigger_file);
    g_autofree char *counted = read_all(witness_file);
    check(strcmp(counted, "fired pc_hit 3\nreleased\nhit pc_hit 4\nhit pc_hit 5\n"
                          "hit pc_hit 6\novershot pc_hit 7\n") == 0,
          "a counted stop records every hit up to K and the hit past it");

    /* While the trigger holds the vCPU that fired, another vCPU's later hit
     * is recorded and that vCPU waits until the hold ends. */
    g_snprintf(trigger_file, sizeof(trigger_file), "%s/ph.trigger", dir);
    g_snprintf(witness_file, sizeof(witness_file), "%s/ph.witness", dir);
    witness_fd = open(witness_file,
                      O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    pc_reset();
    target_pc_last = 6;
    target_pc_count = 2;
    sleeps = 0;
    release_on = 5;
    probe_other = true;
    other_returned = false;
    pthread_t other;
    pthread_create(&other, NULL, other_vcpu, NULL);
    on_target_pc(0, NULL);        /* hit 3: fires and holds */
    pthread_join(other, NULL);
    probe_other = false;
    close(witness_fd);
    witness_fd = -1;
    unlink(trigger_file);
    g_autofree char *held = read_all(witness_file);
    check(other_held_before_release &&
          strcmp(held, "fired pc_hit 3\nhit pc_hit 4\nreleased\n") == 0,
          "another vCPU's later hit during the hold waits for the hold to end");

    /* Three peers reach the same PC before the fourth fires. Keep the
     * progress timer out of this test so host scheduling cannot race it. */
    pc_reset();
    approach_hits = 8;
    target_pc_hits = 4;
    next_release = G_MAXINT64;
    sleeps = 0;
    release_on = 2;
    pthread_t peers[3];
    for (unsigned h = 0; h < 3; h++) {
        pthread_create(&peers[h], NULL, contender, (void *)(uintptr_t)h);
    }
    while (__atomic_load_n(&target_pc_count, __ATOMIC_SEQ_CST) < 3) {
        pause_briefly();
    }
    on_target_pc(3, NULL);
    for (unsigned h = 0; h < 3; h++) {
        pthread_join(peers[h], NULL);
    }
    check(!atomic_load(&early_returns) && target_pc_count == 4 && hold_over,
          "all four contenders park through release on hit four");

    pc_reset();
    approach_hits = 8;
    on_target_pc(0, NULL);
    on_target_pc(0, NULL);
    check(target_pc_count == 2 && !hold_over && next_release != 0,
          "a single active hart on an SMP guest can make progress alone");

    /* A stop on the drawn hit records nothing more. */
    g_autofree char *exact = pc_trial(dir, -1);
    check(strcmp(exact, "fired pc_hit 3\nreleased\n") == 0,
          "a stop on the drawn hit has no overshoot record");
    pc_reset();
    target_pc_hits = 0;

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

    /* fim_exit on several vCPUs at once: one closes the window and handles it,
     * the other returns, and neither one's later hit is counted. */
    unsigned fired_bad = exit_race(dir, 60000, false);
    check(fired_bad == 0,
          "vCPUs in fim_exit at once after the trigger count no later hit");
    if (fired_bad) {
        printf("  %u of 60000 trials\n", fired_bad);
    }
    unsigned miss_bad = exit_race(dir, 20000, true);
    check(miss_bad == 0,
          "vCPUs in fim_exit at once before the trigger count no later hit");
    if (miss_bad) {
        printf("  %u of 20000 trials\n", miss_bad);
    }

    /* A PC-hit trigger needs a hit to fire on, counted from 1. */
    target_pc = 0x80001000;
    target_pc_hits = 0;
    check(qemu_plugin_install(0, NULL, 0, NULL) == -1,
          "a PC-hit trigger without target_pc_hits refuses the install");
    pc_reset();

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
