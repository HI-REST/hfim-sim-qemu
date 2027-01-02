/* SPDX-FileCopyrightText: 2026 HI-REST and the HFIM contributors */
/* SPDX-License-Identifier: MIT */

/*
 * QEMU Plugin: icount_breakpoint
 *
 * Counts instructions for a golden run (with a per-PC histogram over the
 * fim_init..fim_exit window) and, in an injection run, fires a trigger on
 * an instruction count or on the K-th execution of one PC. See README.md
 * for every argument.
 *
 * Usage:
 *   Golden run:
 *     -plugin icount_breakpoint.so,output=/tmp/icount.json,fim_init_addr=0x80000608,fim_exit_addr=0x80000700
 *
 *   Injection, icount mode:
 *     -plugin icount_breakpoint.so,target_icount=2500000,trigger=/tmp/fim_trigger
 *
 *   Injection, breakpoint mode, large hit instance:
 *     -plugin icount_breakpoint.so,target_pc=0x80000330,target_pc_hits=409919,trigger=/tmp/fim_trigger
 *
 * Build:
 *   make -C plugins QEMU_BUILD_DIR=/path/to/qemu/build
 *
 * Author: FIM Framework
 * License: MIT
 */

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

/* Plugin configuration */
static uint64_t fim_init_addr = 0;          /* Address of fim_init function */
static uint64_t fim_exit_addr = 0;          /* Address of fim_exit function */
static char output_file[256] = {0};         /* Output file path (COUNT mode) */
static bool fim_init_seen = false;          /* Whether fim_init was executed */
static bool fim_exit_seen = false;          /* Whether fim_exit was executed */
static uint64_t fim_init_icount = 0;        /* Instruction count when fim_init executed */
static uint64_t fim_exit_icount = 0;        /* Instruction count when fim_exit executed */

/* Per-PC hit histogram for the [fim_init, fim_exit) window (W4).
 *
 * The injection window can contain loops, so a single global "window hit
 * count" over-counts outer-loop PCs and under-counts inner-loop PCs. To draw a
 * loop-iteration hit-instance K uniformly over a SPECIFIC PC's executions, the
 * campaign needs the per-PC trip count. We accumulate one counter per distinct
 * PC that executes while the window is active (between fim_init and fim_exit),
 * keyed by virtual address. window_active is set in on_fim_init_exec and
 * cleared in on_fim_exit_exec; window_hist is only touched while it is true.
 * Disabled (window_hist == NULL) unless both fim_init_addr and fim_exit_addr
 * are supplied, so non-window runs pay nothing. */
static bool window_active = false;          /* True between fim_init and fim_exit */
static GHashTable *window_hist = NULL;      /* uint64_t pc -> uint64_t hit count */
/* Under MTTCG every vCPU is its own host thread, so on an SMP guest
 * several of them update window_hist at once. GHashTable is not
 * thread-safe; this lock serialises the updates. */
static GMutex window_lock;
/* Code the per-PC callback is attached to, [instrument_lo, instrument_hi):
 * the program's own executable code. It does not change what the
 * histogram holds (code outside the program never runs inside the
 * window), only what measuring costs: a firmware that runs before the
 * program (e.g. the PolarFire HSS) would otherwise pay a callback on
 * every instruction, which slowed it enough to break its timed boot.
 * 0/0 = attach everywhere. */
static uint64_t instrument_lo = 0;
static uint64_t instrument_hi = 0;

/* Trigger mode configuration */
static uint64_t target_icount = 0;          /* Target instruction count (0 = disabled) */
static char trigger_file[256] = {0};        /* Trigger file path */
static bool triggered = false;              /* Whether trigger has fired */

/* Stop witness (argument witness=<path>, opt-in: a host that does not ask
 * for it gets no witness at all). The trigger holds the vCPU so the
 * campaign can pause the machine on the instruction that fired, but only
 * for 2 s, and the pause is a request the vCPU honours where it next
 * checks for one. The witness says what really happened, so the campaign
 * can refuse a stop that did not land where it asked. One record a line:
 *   fired <what> <count>  the trigger fired (written before the trigger
 *                         file, so it is there whenever the trigger is)
 *   released              the campaign removed the trigger file within
 *                         the hold
 *   expired               the hold ran out with the trigger file still
 *                         there (nobody released it; the vCPU ran on)
 *   overshot <count>      an instruction after the one that fired started
 *                         executing. Before the campaign resumes the
 *                         machine, that means the pause landed past the
 *                         target (at the end of a translation block, or
 *                         after an expired hold).
 *   hit pc_hit <n>        with target_pc_last=K: target_pc was hit again
 *                         after the trigger, hit n <= K (counted across
 *                         vCPUs like the trigger's), so the campaign knows
 *                         the exact count wherever the machine stops
 *   overshot pc_hit <n>   target_pc was hit past the last wanted hit (the
 *                         drawn one, or K with target_pc_last=K), on any
 *                         vCPU (n is that hit, counted across vCPUs like
 *                         the drawn one): read before the campaign resumes
 *                         or injects, the stop is past the wanted hit
 *   closed pc_hit <n>     after the trigger, the window closed (fim_exit)
 *                         with n hits counted; hits after it are not
 *                         counted, as in the golden's window, and a stop
 *                         after it is outside the window
 *   unverified <errno>    the hold ended and the trigger file could not be
 *                         checked (an error other than "no such file", such
 *                         as EACCES on its directory): no release is
 *                         claimed, so the campaign refuses the stop
 *   hang <count>          the hang cutoff ended the run at this count
 *                         (written before the process exits; this file is
 *                         named per launch, unlike a shared -D log)
 * The file is opened (created, truncated) when the plugin is installed
 * and stays open, so a record cannot fail on the directory or the name
 * later on: a witness that cannot be opened stops QEMU from starting.
 * The campaign accepts a stop only on fired + released with neither of
 * the other two, so a missing record is never read as a good stop. A
 * record that still fails to write (a full disk) prints a WITNESS line on
 * the plugin log. The overshoot check stays on every instruction until it
 * fires once, so it also covers code first translated after the trigger.
 * It works the same with and without -icount. */
static char witness_file[256] = {0};        /* Witness path (empty = none) */
static int witness_fd = -1;                 /* Open for the whole run */
static bool witness_too_long = false;       /* witness= did not fit */
static uint64_t fired_count = 0;            /* Count the trigger fired at */
static bool overshoot_seen = false;         /* Whether overshot was recorded */

/* PC-hit trigger: fire the same trigger (file + held vCPU) on the
 * target_pc_hits-th execution of target_pc, counted over every vCPU. This
 * is the breakpoint-mode hit instance K counted inside QEMU: a gdb ignore
 * count stops the machine on every hit before the K-th, which for a hot
 * loop PC (hundreds of thousands of hits) does not fit in any timeout.
 * Only the instruction at target_pc carries a callback. */
static uint64_t target_pc = 0;              /* PC to count (0 = disabled) */
static uint64_t target_pc_hits = 0;         /* Fire on this execution (1-based) */
static uint64_t target_pc_count = 0;        /* Executions so far, all vCPUs */
/* Set in target_pc_count when fim_exit closes the window: a hit admitted
 * after it is refused by the same atomic step that would count it, so the
 * count fim_exit reads is final on every vCPU. */
#define PC_WINDOW_CLOSED (UINT64_C(1) << 63)
static uint64_t pc_overshoot_at = 0;        /* Hit target_pc_last + 1, once taken */
static bool fired_recorded = false;          /* "fired" is in the witness */
/* Counted PC-hit stop (argument target_pc_last=<K>, opt-in). The trigger
 * fires a little before the hit the campaign wants (target_pc_hits = K - m)
 * and the campaign counts the last hits itself, one machine stop each. For
 * that it has to know the exact count where the machine paused and where
 * it stopped, so every hit after the trigger, up to K, is recorded as
 * "hit pc_hit <n>", and hit K+1 as "overshot pc_hit <K+1>". While the
 * trigger holds the vCPU that fired, a vCPU that takes a later hit waits
 * for the hold to end: under MTTCG the other vCPUs run on during the hold,
 * and without the wait one of them could run thousands of hits past K
 * before the pause lands. 0 = off: the overshoot record is the hit after
 * target_pc_hits and later hits do not wait. */
static uint64_t target_pc_last = 0;
static bool hold_over = false;               /* The trigger's hold has ended */

/* Hang-cutoff configuration (parity with SOFIA's Hang outcome).
 * A SECOND icount target, relative to the same checkpoint as target_icount.
 * When the post-injection run reaches hang_icount it means the benchmark ran
 * past factor x golden_icount without finishing -- the icount-deterministic
 * equivalent of SOFIA's Hang (FIM_HANG_THRESHOLD=0.5 -> 1.5x golden_icount).
 * The plugin only signals (writes hang_trigger_file and exits the process);
 * the campaign classifies the run as a hang/icount-timeout. 0 = disabled, so
 * a run without this arg is bounded only by wall-clock as before. */
static uint64_t hang_icount = 0;            /* Hang cutoff instr count (0 = disabled) */
static char hang_trigger_file[256] = {0};   /* Hang trigger file path */
static bool hang_fired = false;             /* Whether hang cutoff has fired */

/* Pre-arm configuration.
 * one-insn-per-tb makes a stop land on the instruction that was asked for
 * rather than at the end of its translation block, but it costs roughly a
 * quarter of the run time because nothing gets grouped. The mode can be
 * turned on partway through a run (the counter here is per instruction, so
 * regrouping blocks does not move it), which means a campaign only has to
 * pay for it near the target instead of from the start.
 *
 * This is the earlier count that says "the target is close now". Unlike the
 * hang cutoff it does not end the process: it writes its file and execution
 * carries on, leaving the campaign to switch the mode and continue.
 * 0 = disabled, and then nothing here costs anything. */
static uint64_t prearm_icount = 0;          /* Pre-arm instr count (0 = disabled) */
static char prearm_file[256] = {0};         /* Pre-arm signal file path */
static bool prearm_fired = false;           /* Whether pre-arm has fired */

/* Per-vCPU instruction counter (using scoreboard for performance) */
static struct qemu_plugin_scoreboard *scoreboard;
/* False when nothing needs the instruction count (only the PC-hit trigger
 * is armed): then no instruction carries the inline counter. */
static bool count_insns = true;
static qemu_plugin_u64 insn_count;

/* Get total instruction count across all vCPUs */
static uint64_t get_total_insn_count(void)
{
    uint64_t total = 0;
    for (unsigned int i = 0; i < qemu_plugin_num_vcpus(); i++) {
        total += qemu_plugin_u64_get(insn_count, i);
    }
    return total;
}

/* Callback when fim_init address is executed */
static void on_fim_init_exec(unsigned int vcpu_index, void *userdata)
{
    (void)vcpu_index;
    (void)userdata;
    if (!fim_init_seen) {
        fim_init_seen = true;
        fim_init_icount = get_total_insn_count();
        if (window_hist != NULL) {
            window_active = true;
        }
        g_autofree gchar *out = g_strdup_printf(
            "[icount] fim_init at instruction %" PRIu64 "\n", fim_init_icount);
        qemu_plugin_outs(out);
    }
}

static void fire_trigger(const char *what, uint64_t count);
static void record_pc_overshoot(void);
static void hang_cutoff(uint64_t count);
static void witness_record(const char *record);
static void pause_briefly(void);

/* Callback when fim_exit address is executed */
static void on_fim_exit_exec(unsigned int vcpu_index, void *userdata)
{
    (void)vcpu_index;
    (void)userdata;
    /* Close the window first and read the final count in the same step:
     * another vCPU's hit is counted before this or refused after it, also
     * while this vCPU waits below on the campaign. The step also elects the
     * one vCPU that handles fim_exit: the one that set the closed bit. A
     * vCPU that reaches fim_exit after it returns at once and runs on,
     * also while the first is held below; the window is already closed,
     * so none of its hits is counted. fim_exit_seen is published only
     * after the close. */
    uint64_t old = __atomic_fetch_or(&target_pc_count, PC_WINDOW_CLOSED,
                                     __ATOMIC_SEQ_CST);
    if (old & PC_WINDOW_CLOSED) {
        return;
    }
    __atomic_store_n(&fim_exit_seen, true, __ATOMIC_SEQ_CST);
    uint64_t hits = old;
    /* The program finished before the armed PC-hit came: say so through
     * the trigger file, so the campaign draws another point instead of
     * waiting out its timeout on a machine that never exits. A count
     * that reached the trigger fired (or is firing) on that hit. */
    if (target_pc != 0 && hits < target_pc_hits && !triggered) {
        fire_trigger("fim_exit", hits);
    } else if (target_pc != 0 && witness_fd >= 0) {
        /* After the trigger the window can still close before the
         * campaign's stop (a guest whose timing the hold changed): say
         * so, with the count, so that stop is not taken as in it. */
        while (!__atomic_load_n(&fired_recorded, __ATOMIC_SEQ_CST)) {
            pause_briefly();
        }
        g_autofree gchar *rec = g_strdup_printf(
            "closed pc_hit %" PRIu64 "\n", hits);
        witness_record(rec);
    }
    fim_exit_icount = get_total_insn_count();
    window_active = false;
    g_autofree gchar *out = g_strdup_printf(
        "[icount] fim_exit at instruction %" PRIu64 "\n", fim_exit_icount);
    qemu_plugin_outs(out);
}

/* Callback to record a per-PC hit while the injection window is active (W4).
 * userdata carries the instruction's virtual address (boxed as a pointer-sized
 * integer at translation time). Only counts when window_active is true, so
 * instructions before fim_init / after fim_exit are excluded. */
static void on_window_pc_exec(unsigned int vcpu_index, void *userdata)
{
    (void)vcpu_index;
    if (!window_active || window_hist == NULL) {
        return;
    }
    uint64_t pc = (uint64_t)(uintptr_t)userdata;
    gpointer key = GUINT_TO_POINTER(pc);
    g_mutex_lock(&window_lock);
    uint64_t prev = (uint64_t)(uintptr_t)g_hash_table_lookup(window_hist, key);
    g_hash_table_insert(window_hist, key, (gpointer)(uintptr_t)(prev + 1));
    g_mutex_unlock(&window_lock);
}

/* Fires once when the count reaches prearm_icount, ahead of target_icount.
 * Only signals: the run continues, and the campaign switches QEMU into
 * one-insn-per-tb before the target arrives. */
static void on_prearm_check(unsigned int vcpu_index, void *userdata)
{
    (void)userdata;
    if (prearm_fired) {
        return;
    }

    uint64_t count = qemu_plugin_u64_get(insn_count, vcpu_index);
    if (count >= prearm_icount) {
        prearm_fired = true;

        int fd = open(prearm_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            char buf[64];
            int len = snprintf(buf, sizeof(buf), "%" PRIu64 "\n", count);
            if (len > 0) {
                ssize_t w = write(fd, buf, len);
                (void)w;
            }
            close(fd);
        }

        /*
         * Hold the vCPU here, the same way the target trigger does, and for
         * a reason specific to this signal: one-insn-per-tb governs how the
         * next block is translated, not how the blocks already running are
         * executed. A hot loop whose blocks are chained to each other never
         * returns to the execution loop that would notice the new setting,
         * so flipping it while that loop runs changes nothing.
         *
         * Blocking inside the callback stops the vCPU on this instruction,
         * which breaks out of the chain. The campaign flips the flag while
         * we are held here and removes the file; execution then resumes
         * through the loop, reads the new setting, and translates what
         * follows one instruction at a time.
         */
        for (int i = 0; i < 2000; i++) {
            if (access(prearm_file, F_OK) != 0) {
                break;  /* campaign acknowledged */
            }
            usleep(1000);  /* 1ms */
        }
    }
}

/* Append one record to the witness. A write that fails is said on the
 * plugin log: the campaign reads that line as a stop it cannot verify. */
static void witness_record(const char *record)
{
    if (witness_fd < 0) {
        return;
    }
    size_t len = strlen(record);
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(witness_fd, record + done, len - done);
        if (w <= 0) {
            g_autofree gchar *msg = g_strdup_printf(
                "[icount] WITNESS write failed: %s", record);
            qemu_plugin_outs(msg);
            /* Also on this launch's stderr: a campaign's -D moves the
             * plugin log to a file the host does not read. */
            fputs(msg, stderr);
            return;
        }
        done += (size_t)w;
    }
}

/* Whether the campaign removed a trigger file: 1 when it is gone (ENOENT
 * only), 0 while it is there, -1 when it cannot be told (any other error,
 * such as EACCES on its directory; errno says which). An error is never
 * taken as a release. */
static int trigger_gone(const char *path)
{
    if (access(path, F_OK) == 0) {
        return 0;
    }
    return errno == ENOENT ? 1 : -1;
}

/* Callback to check if target instruction count is reached */
/* Write the trigger file and hold this vCPU until the campaign removes it
 * (or 2 s pass). Shared by the icount and the PC-hit trigger. */
static void fire_trigger(const char *what, uint64_t count)
{
    triggered = true;

    /* The witness first: whenever the campaign sees the trigger file,
     * the record that it fired is already there. */
    g_autofree gchar *fired_rec = g_strdup_printf(
        "fired %s %" PRIu64 "\n", what, count);
    witness_record(fired_rec);
    __atomic_store_n(&fired_recorded, true, __ATOMIC_SEQ_CST);
    record_pc_overshoot();

    /* Create trigger file to signal the campaign code */
    int fd = open(trigger_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        /* What fired, and the count: "pc_hit 3940", "fim_exit 218" */
        char buf[96];
        int len = snprintf(buf, sizeof(buf), "%s %" PRIu64 "\n", what, count);
        if (len > 0) {
            ssize_t w = write(fd, buf, len);
            (void)w;
        }
        close(fd);
    }

    /*
     * Block the vCPU thread to prevent further instruction execution.
     * The campaign code will detect the trigger file and pause the VM
     * via QMP 'stop'. Without this sleep, the benchmark completes all
     * remaining instructions before Python can react (~1ms latency).
     */
    g_autofree gchar *msg = g_strdup_printf(
        "[icount] TRIGGER %s %" PRIu64 ", blocking vCPU\n", what, count);
    qemu_plugin_outs(msg);

    /*
     * Wait for Python to acknowledge by removing the trigger file,
     * or time out after 2 seconds. Python needs ~5ms to detect the
     * file and send QMP stop, so this loop typically exits quickly.
     */
    for (int i = 0; i < 2000; i++) {
        if (trigger_gone(trigger_file) == 1) {
            witness_record("released\n");
            __atomic_store_n(&hold_over, true, __ATOMIC_SEQ_CST);
            return;  /* Trigger file removed = Python acknowledged */
        }
        usleep(1000);  /* 1ms */
    }
    /* A release that came during the last sleep is still a release. */
    int gone = trigger_gone(trigger_file);
    if (gone == 1) {
        witness_record("released\n");
        __atomic_store_n(&hold_over, true, __ATOMIC_SEQ_CST);
        return;
    }
    if (gone < 0) {
        /* Whether the campaign released the hold cannot be told: claim
         * no release, so the stop is refused instead of certified. */
        int err = errno;
        g_autofree gchar *rec = g_strdup_printf(
            "unverified %s\n", g_strerror(err));
        witness_record(rec);
        g_autofree gchar *note = g_strdup_printf(
            "[icount] TRIGGER %s %" PRIu64 " release unverified: %s\n",
            what, count, g_strerror(err));
        qemu_plugin_outs(note);
        __atomic_store_n(&hold_over, true, __ATOMIC_SEQ_CST);
        return;
    }

    /* Nobody released the hold: the vCPU runs on from here, and wherever
     * a later pause lands is not the instruction that fired. Say so. */
    witness_record("expired\n");
    __atomic_store_n(&hold_over, true, __ATOMIC_SEQ_CST);
    g_autofree gchar *note = g_strdup_printf(
        "[icount] TRIGGER %s %" PRIu64 " hold expired\n", what, count);
    qemu_plugin_outs(note);
}

static void on_target_check(unsigned int vcpu_index, void *userdata)
{
    (void)userdata;
    if (overshoot_seen) {
        return;
    }

    uint64_t count = qemu_plugin_u64_get(insn_count, vcpu_index);
    if (triggered) {
        if (witness_fd < 0) {
            return;
        }
        /* A later instruction is starting: the stop did not land on the
         * one that fired (or the campaign has resumed; it reads the
         * witness before it does). */
        if (count > fired_count) {
            overshoot_seen = true;
            g_autofree gchar *rec = g_strdup_printf(
                "overshot %" PRIu64 "\n", count);
            witness_record(rec);
        }
        return;
    }
    if (count >= target_icount) {
        fired_count = count;
        fire_trigger("instruction", count);
    }
}

/* Callback on target_pc only: count its executions across vCPUs and fire
 * on the target_pc_hits-th. The add is atomic since vCPUs are threads.
 * With fim_init_addr given, only executions after fim_init count, the same
 * window the golden's histogram (where K is drawn from) counts over. */
/* Write "overshot pc_hit <n>" once, after "fired": a hit past the drawn one
 * can be counted on another vCPU before the vCPU that fired has written its
 * record. Whichever of the two comes second writes it (sequentially
 * consistent, so at least one of them sees the other's store). */
static void record_pc_overshoot(void)
{
    uint64_t n = __atomic_load_n(&pc_overshoot_at, __ATOMIC_SEQ_CST);
    if (n == 0 || !__atomic_load_n(&fired_recorded, __ATOMIC_SEQ_CST) ||
            __atomic_exchange_n(&overshoot_seen, true, __ATOMIC_SEQ_CST)) {
        return;
    }
    g_autofree gchar *rec = g_strdup_printf("overshot pc_hit %" PRIu64 "\n", n);
    witness_record(rec);
}

/* Wait about 50 us (not usleep: the tests replace that with the campaign's
 * scheduler). */
static void pause_briefly(void)
{
    struct timespec ts = { 0, 50000 };
    nanosleep(&ts, NULL);
}

/* A plugin callback cannot cancel its instruction. Parking a peer on
 * hit K+1 would already be too late: QMP lets the current block finish.
 * Instead let contenders gather on already counted hits just before K.
 * Only the last 2 * smp_vcpus hits before K use this path. If nobody reaches K,
 * let one contender proceed every millisecond, even if a hart is idle,
 * needs a lock held by a parked peer, or runs on the same host thread.
 * Any late arrival still goes through the normal overshoot check. */
static uint64_t approach_hits;
static gint64 next_release;

static void wait_for_pc_trigger(void)
{
    gint64 now = g_get_monotonic_time();
    const gint64 interval_us = 1000;
    const gint64 deadline = now + 2 * G_USEC_PER_SEC;
    gint64 expected = 0;
    __atomic_compare_exchange_n(&next_release, &expected, now + interval_us,
                                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    while (now < deadline && !__atomic_load_n(&hold_over, __ATOMIC_SEQ_CST)) {
        uint64_t count = __atomic_load_n(&target_pc_count, __ATOMIC_SEQ_CST);
        if (count & PC_WINDOW_CLOSED) {
            return;
        }
        if (count < target_pc_hits) {
            expected = __atomic_load_n(&next_release, __ATOMIC_SEQ_CST);
            if (now >= expected &&
                __atomic_compare_exchange_n(&next_release, &expected,
                                            now + interval_us, false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                return;
            }
        }
        pause_briefly();
        now = g_get_monotonic_time();
    }
}

static void on_target_pc(unsigned int vcpu_index, void *userdata)
{
    (void)vcpu_index;
    (void)userdata;
    /* Only hits inside [fim_init, fim_exit) count, as in the golden's
     * histogram: the markers' callbacks run first on a shared address,
     * and a hit on another vCPU after fim_exit is refused atomically. */
    if (fim_init_addr != 0 && !fim_init_seen) {
        return;
    }
    uint64_t c = __atomic_load_n(&target_pc_count, __ATOMIC_SEQ_CST);
    do {
        if (c & PC_WINDOW_CLOSED) {
            return;
        }
    } while (!__atomic_compare_exchange_n(&target_pc_count, &c, c + 1, false,
                                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    uint64_t n = c + 1;
    if (n < target_pc_hits && target_pc_hits - n <= approach_hits) {
        wait_for_pc_trigger();
        return;
    }
    if (n == target_pc_hits && !triggered) {
        fire_trigger("pc_hit", n);
        return;
    }
    if (n <= target_pc_hits || witness_fd < 0) {
        return;
    }
    uint64_t last = target_pc_last ? target_pc_last : target_pc_hits;
    if (target_pc_last != 0 && n <= last) {
        /* After "fired", which the vCPU that fired is about to write. */
        while (!__atomic_load_n(&fired_recorded, __ATOMIC_SEQ_CST)) {
            pause_briefly();
        }
        g_autofree gchar *rec = g_strdup_printf("hit pc_hit %" PRIu64 "\n", n);
        witness_record(rec);
    }
    /* The next hit after the last one wanted, counted like it on any vCPU:
     * the vCPU that fired can park while another takes the later hits.
     * Before the campaign resumes the machine (it reads the witness
     * first), the pause did not land where it was asked. */
    if (n == last + 1) {
        __atomic_store_n(&pc_overshoot_at, n, __ATOMIC_SEQ_CST);
        record_pc_overshoot();
    }
    /* A counted stop: this vCPU goes no further until the hold ends. */
    if (target_pc_last != 0) {
        while (!__atomic_load_n(&hold_over, __ATOMIC_SEQ_CST)) {
            pause_briefly();
        }
    }
}

/* Callback to check the hang cutoff.
 *
 * Fires once when the per-vCPU instruction count reaches hang_icount. Writes
 * the hang_trigger file (so the campaign can distinguish an icount-hang from a
 * wall-clock timeout) and terminates the process. Termination is deliberate
 * and terminal: a run that reaches factor x golden_icount post-injection has,
 * by definition, failed to finish, so there is nothing left to observe. Using
 * _exit() (not exit()) skips atexit handlers -- in particular plugin_exit's
 * COUNT-mode JSON write, which must never run on a hang (it would clobber the
 * golden icount file with a partial count). */
static void on_hang_check(unsigned int vcpu_index, void *userdata)
{
    (void)userdata;
    if (hang_fired) {
        return;
    }

    uint64_t count = qemu_plugin_u64_get(insn_count, vcpu_index);
    if (count >= hang_icount) {
        hang_cutoff(count);
        _exit(0);
    }
}

/* What the hang cutoff leaves behind before the process exits: the record
 * in this launch's witness (when one was asked for), the marker file and
 * the plugin log line. */
static void hang_cutoff(uint64_t count)
{
    hang_fired = true;

    g_autofree gchar *rec = g_strdup_printf("hang %" PRIu64 "\n", count);
    witness_record(rec);

    int fd = open(hang_trigger_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        char buf[64];
        int len = snprintf(buf, sizeof(buf), "%" PRIu64 "\n", count);
        if (len > 0) {
            ssize_t w = write(fd, buf, len);
            (void)w;
        }
        close(fd);
    }

    g_autofree gchar *msg = g_strdup_printf(
        "[icount] HANG cutoff at instruction %" PRIu64
        " (limit %" PRIu64 "), terminating\n",
        count, hang_icount);
    qemu_plugin_outs(msg);
    /* Also on this launch's own stderr: a -D log can be shared by other
     * launches, renamed (%d) or private to a container. */
    fputs(msg, stderr);
}

/* Translation callback: instrument each instruction in the TB */
static void vcpu_tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    (void)id;
    size_t n_insns = qemu_plugin_tb_n_insns(tb);

    for (size_t i = 0; i < n_insns; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);

        /* Fast inline counter increment using scoreboard. A run that only
         * arms the PC-hit trigger needs no instruction count at all. */
        if (count_insns) {
            qemu_plugin_register_vcpu_insn_exec_inline_per_vcpu(
                insn, QEMU_PLUGIN_INLINE_ADD_U64, insn_count, 1);
        }

        /* Detect fim_init execution */
        if (fim_init_addr != 0 && !fim_init_seen) {
            uint64_t insn_addr = qemu_plugin_insn_vaddr(insn);
            if (insn_addr == fim_init_addr) {
                qemu_plugin_register_vcpu_insn_exec_cb(
                    insn, on_fim_init_exec, QEMU_PLUGIN_CB_NO_REGS, NULL);
            }
        }

        /* Detect fim_exit execution */
        if (fim_exit_addr != 0 && !fim_exit_seen) {
            uint64_t insn_addr = qemu_plugin_insn_vaddr(insn);
            if (insn_addr == fim_exit_addr) {
                qemu_plugin_register_vcpu_insn_exec_cb(
                    insn, on_fim_exit_exec, QEMU_PLUGIN_CB_NO_REGS, NULL);
            }
        }

        /* PC-hit trigger: a callback on target_pc only; after the trigger
         * it is the repeat-hit check, until that has fired. Registered after
         * the fim_init and fim_exit callbacks, which run first on a target
         * at either address, as they do before the golden's window count. */
        if (target_pc != 0 && (!triggered ||
                (witness_fd >= 0 && !overshoot_seen)) &&
                qemu_plugin_insn_vaddr(insn) == target_pc) {
            qemu_plugin_register_vcpu_insn_exec_cb(
                insn, on_target_pc, QEMU_PLUGIN_CB_NO_REGS, NULL);
        }

        /* Register per-PC window hit counter (W4). Gated at runtime by
         * window_active, so a callback fires on every instruction but only
         * tallies between fim_init and fim_exit. The PC is boxed into userdata
         * at translation time. */
        if (window_hist != NULL) {
            uint64_t insn_addr = qemu_plugin_insn_vaddr(insn);
            bool in_range = instrument_hi == 0 ||
                (insn_addr >= instrument_lo && insn_addr < instrument_hi);
            if (in_range) {
                qemu_plugin_register_vcpu_insn_exec_cb(
                    insn, on_window_pc_exec, QEMU_PLUGIN_CB_NO_REGS,
                    (void *)(uintptr_t)insn_addr);
            }
        }

        /* Register target check callback (trigger mode); after the trigger
         * it is the overshoot check, until that has fired */
        if (target_icount > 0 && (!triggered ||
                (witness_fd >= 0 && !overshoot_seen))) {
            qemu_plugin_register_vcpu_insn_exec_cb(
                insn, on_target_check, QEMU_PLUGIN_CB_NO_REGS, NULL);
        }

        /* Register pre-arm callback */
        if (prearm_icount > 0 && !prearm_fired) {
            qemu_plugin_register_vcpu_insn_exec_cb(
                insn, on_prearm_check, QEMU_PLUGIN_CB_NO_REGS, NULL);
        }

        /* Register hang-cutoff callback */
        if (hang_icount > 0 && !hang_fired) {
            qemu_plugin_register_vcpu_insn_exec_cb(
                insn, on_hang_check, QEMU_PLUGIN_CB_NO_REGS, NULL);
        }
    }
}

/* Write results to JSON file on exit */
static void plugin_exit(qemu_plugin_id_t id, void *p)
{
    (void)id;
    (void)p;

    if (output_file[0] == '\0') {
        return;
    }

    uint64_t total_raw = get_total_insn_count();
    /* Use fim_exit_icount as the effective total when available,
     * because instructions after fim_exit (WFI loop during shutdown)
     * are not part of the benchmark computation. */
    uint64_t total = (fim_exit_seen && fim_exit_icount > 0)
                     ? fim_exit_icount : total_raw;

    FILE *fp = fopen(output_file, "w");
    if (fp == NULL) {
        fprintf(stderr, "[icount] ERROR: Failed to open output file: %s\n",
                output_file);
        return;
    }

    fprintf(fp, "{\n");
    fprintf(fp, "  \"total_instructions\": %" PRIu64 ",\n", total);
    fprintf(fp, "  \"fim_init_icount\": %" PRIu64 ",\n", fim_init_icount);
    fprintf(fp, "  \"fim_exit_icount\": %" PRIu64 ",\n", fim_exit_icount);
    fprintf(fp, "  \"total_instructions_raw\": %" PRIu64 ",\n", total_raw);
    /* The counts above sum every vCPU, while a target ordinal is compared
     * with one vCPU's own count: the two are one domain only on a one-hart
     * machine. The campaign refuses an icount target when this is above 1,
     * whatever the configuration said about the hart count. */
    fprintf(fp, "  \"num_vcpus\": %d,\n", qemu_plugin_num_vcpus());

    /* Per-PC window histogram (W4): {"0x80000034": 4096, ...}. Empty object
     * when window counting was disabled or the window never executed -- the
     * campaign degrades K to 0 (first-hit) in that case. */
    fprintf(fp, "  \"window_hits\": {");
    if (window_hist != NULL) {
        GHashTableIter iter;
        gpointer key, value;
        g_hash_table_iter_init(&iter, window_hist);
        bool first = true;
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            uint64_t pc = (uint64_t)(uintptr_t)key;
            uint64_t hits = (uint64_t)(uintptr_t)value;
            fprintf(fp, "%s\n    \"0x%" PRIx64 "\": %" PRIu64,
                    first ? "" : ",", pc, hits);
            first = false;
        }
        if (!first) {
            fprintf(fp, "\n  ");
        }
    }
    fprintf(fp, "}\n");
    fprintf(fp, "}\n");

    fclose(fp);

    g_autofree gchar *summary = g_strdup_printf(
        "[icount] Total: %" PRIu64 " (raw: %" PRIu64 "), fim_init: %" PRIu64
        ", fim_exit: %" PRIu64 "\n",
        total, total_raw, fim_init_icount, fim_exit_icount);
    qemu_plugin_outs(summary);
}

/* Parse plugin arguments */
static void parse_args(int argc, char **argv)
{
    for (int i = 0; i < argc; i++) {
        char *arg = argv[i];

        if (g_str_has_prefix(arg, "output=")) {
            char *value = strchr(arg, '=') + 1;
            strncpy(output_file, value, sizeof(output_file) - 1);
            output_file[sizeof(output_file) - 1] = '\0';
        } else if (g_str_has_prefix(arg, "fim_init_addr=")) {
            char *value = strchr(arg, '=') + 1;
            fim_init_addr = strtoull(value, NULL, 16);  /* Parse as hex */
        } else if (g_str_has_prefix(arg, "fim_exit_addr=")) {
            char *value = strchr(arg, '=') + 1;
            fim_exit_addr = strtoull(value, NULL, 16);  /* Parse as hex */
        } else if (g_str_has_prefix(arg, "instrument_lo=")) {
            char *value = strchr(arg, '=') + 1;
            instrument_lo = strtoull(value, NULL, 16);  /* Parse as hex */
        } else if (g_str_has_prefix(arg, "instrument_hi=")) {
            char *value = strchr(arg, '=') + 1;
            instrument_hi = strtoull(value, NULL, 16);  /* Parse as hex */
        } else if (g_str_has_prefix(arg, "target_icount=")) {
            char *value = strchr(arg, '=') + 1;
            target_icount = strtoull(value, NULL, 10);  /* Parse as decimal */
        } else if (g_str_has_prefix(arg, "target_pc=")) {
            char *value = strchr(arg, '=') + 1;
            target_pc = strtoull(value, NULL, 16);      /* Parse as hex */
        } else if (g_str_has_prefix(arg, "target_pc_hits=")) {
            char *value = strchr(arg, '=') + 1;
            target_pc_hits = strtoull(value, NULL, 10); /* Parse as decimal */
        } else if (g_str_has_prefix(arg, "target_pc_last=")) {
            char *value = strchr(arg, '=') + 1;
            target_pc_last = strtoull(value, NULL, 10); /* Parse as decimal */
        } else if (g_str_has_prefix(arg, "trigger=")) {
            char *value = strchr(arg, '=') + 1;
            strncpy(trigger_file, value, sizeof(trigger_file) - 1);
            trigger_file[sizeof(trigger_file) - 1] = '\0';
        } else if (g_str_has_prefix(arg, "witness=")) {
            char *value = strchr(arg, '=') + 1;
            if (strlen(value) >= sizeof(witness_file)) {
                witness_too_long = true;  /* refused at install */
            } else {
                strcpy(witness_file, value);
            }
        } else if (g_str_has_prefix(arg, "prearm_icount=")) {
            char *value = strchr(arg, '=') + 1;
            prearm_icount = strtoull(value, NULL, 10);  /* Parse as decimal */
        } else if (g_str_has_prefix(arg, "prearm_file=")) {
            char *value = strchr(arg, '=') + 1;
            strncpy(prearm_file, value, sizeof(prearm_file) - 1);
            prearm_file[sizeof(prearm_file) - 1] = '\0';
        } else if (g_str_has_prefix(arg, "hang_icount=")) {
            char *value = strchr(arg, '=') + 1;
            hang_icount = strtoull(value, NULL, 10);  /* Parse as decimal */
        } else if (g_str_has_prefix(arg, "hang_trigger=")) {
            char *value = strchr(arg, '=') + 1;
            strncpy(hang_trigger_file, value, sizeof(hang_trigger_file) - 1);
            hang_trigger_file[sizeof(hang_trigger_file) - 1] = '\0';
        } else if (g_str_has_prefix(arg, "mode=") || g_str_has_prefix(arg, "target=")) {
            /* Legacy arguments - ignored */
        }
    }
}

/* Plugin entry point */
QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id,
                                           const qemu_info_t *info,
                                           int argc, char **argv)
{
    /* Parse command-line arguments */
    parse_args(argc, argv);

    if (target_icount > 0) {
        g_autofree gchar *msg = g_strdup_printf(
            "[icount] Mode: TRIGGER (target=%" PRIu64 ", trigger=%s)\n",
            target_icount, trigger_file);
        qemu_plugin_outs(msg);
    } else {
        qemu_plugin_outs("[icount] Mode: COUNT\n");
    }

    if (witness_too_long) {
        fprintf(stderr, "[icount] ERROR: witness path too long\n");
        return -1;
    }
    if (target_pc != 0 && target_pc_hits == 0) {
        /* Hits count from 1: a trigger on hit 0 would never fire, and with
         * a witness fim_exit would wait for its record forever. */
        fprintf(stderr, "[icount] ERROR: target_pc needs target_pc_hits >= 1\n");
        return -1;
    }
    if (witness_file[0] != '\0') {
        witness_fd = open(witness_file,
                          O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC,
                          0644);
        if (witness_fd < 0) {
            /* A stop nobody can witness must not run: refuse to start. */
            fprintf(stderr, "[icount] ERROR: cannot open witness %s\n",
                    witness_file);
            return -1;
        }
    }

    if (hang_icount > 0) {
        g_autofree gchar *msg = g_strdup_printf(
            "[icount] Hang cutoff: %" PRIu64 " (hang_trigger=%s)\n",
            hang_icount, hang_trigger_file);
        qemu_plugin_outs(msg);
    }

    if (output_file[0] != '\0') {
        qemu_plugin_outs("[icount] Output: ");
        qemu_plugin_outs(output_file);
        qemu_plugin_outs("\n");
    }

    if (fim_init_addr != 0) {
        g_autofree gchar *msg = g_strdup_printf(
            "[icount] fim_init: 0x%" PRIx64 "\n", fim_init_addr);
        qemu_plugin_outs(msg);
    }

    /* Enable per-PC window histogram (W4) only when both window bounds are
     * known. Without fim_exit_addr the window never closes, so a histogram
     * would be meaningless; without fim_init_addr it never opens. */
    if (fim_init_addr != 0 && fim_exit_addr != 0) {
        window_hist = g_hash_table_new(g_direct_hash, g_direct_equal);
        qemu_plugin_outs("[icount] Window PC histogram: enabled\n");
    }

    if (target_pc != 0) {
        g_autofree gchar *msg = g_strdup_printf(
            "[icount] PC-hit trigger: 0x%" PRIx64 " on hit %" PRIu64 " (trigger=%s)\n",
            target_pc, target_pc_hits, trigger_file);
        qemu_plugin_outs(msg);
    }

    if (target_pc && info && info->system_emulation && info->system.smp_vcpus > 1) {
        approach_hits = 2ULL * info->system.smp_vcpus;
    }

    /* Only the PC-hit trigger armed: nothing reads the instruction count,
     * so skip the per-instruction counter and leave the run at full speed
     * everywhere but target_pc. */
    count_insns = !(target_pc != 0 && target_icount == 0 && hang_icount == 0
                    && prearm_icount == 0 && output_file[0] == '\0');

    /* Create scoreboard for per-vCPU instruction counting */
    scoreboard = qemu_plugin_scoreboard_new(sizeof(uint64_t));
    insn_count = qemu_plugin_scoreboard_u64(scoreboard);

    /* Register translation callback */
    qemu_plugin_register_vcpu_tb_trans_cb(id, vcpu_tb_trans);

    /* Register exit callback */
    qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);

    return 0;
}
