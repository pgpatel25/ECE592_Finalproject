/* SPDX-License-Identifier: BSD-3-Clause */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <unistd.h>

#include "dlb.h"

#include <stdlib.h>
#include <time.h>

enum { PRODUCER, WORKER_1, WORKER_2, WORKER_K, CONSUMER, PORT_COUNT };
enum { DIR_CREDITS = 128, MAX_EVENTS = 2048, EXTRA_CREDITS = 256 };
enum { STALL_MS = 100, RECOVERY_MS = 2000, QUIET_MS = 20 };

static uint64_t micros(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static dlb_event_t result_event(int queue, unsigned id)
{
    dlb_event_t e = {0};
    e.send.queue_id = queue;
    e.send.sched_type = SCHED_ATOMIC;
    e.send.flow_id = 1;
    e.send.udata64 = id;
    return e;
}

enum mode { SCHED_DISABLED, BEFORE_RECV, BEFORE_RELEASE, PARTIAL, IMMEDIATE };
static const char *const modes[] = {
    "scheduling_disabled", "before_receive", "before_release", "partial", "immediate",
};
enum operation { SUBMIT, RECEIVE, FORWARD, SINK_RECEIVE, SINK_RELEASE };

struct counters {
    unsigned submitted, worker_received, forwarded, sink_received, sink_released;
};
struct trial {
    dlb_port_hdl_t ports[PORT_COUNT];
    int input, output, scheduling, head_held, k_held;
    unsigned count, next;
    enum operation pending;
    struct counters c;
    unsigned char seen[MAX_EVENTS];
    unsigned duplicates, out_of_order;
    const char *operation, *outcome;
};

static const char *const operations[] = {
    "submit", "worker_receive", "forward", "downstream_receive", "downstream_release",
};

/* No implicit downstream operations. Each probe controls exactly what can run. */
static int transfer(struct trial *t, enum operation op, dlb_port_hdl_t port,
                    dlb_event_t *event, unsigned timeout)
{
    uint64_t deadline = micros() + timeout * 1000;
    t->operation = operations[op];
    do {
        int rc;
        switch (op) {
        case SUBMIT:
            rc = dlb_send(port, 1, event);
            t->c.submitted += rc == 1;
            break;
        case RECEIVE:
            rc = dlb_recv(port, 1, false, event);
            t->c.worker_received += rc == 1;
            break;
        case FORWARD:
            rc = dlb_forward(port, 1, event);
            t->c.forwarded += rc == 1;
            break;
        case SINK_RECEIVE:
            rc = dlb_recv(port, 1, false, event);
            if (rc == 1) {
                uint64_t id = event->recv.udata64;
                ++t->c.sink_received;
                if (id < t->count)
                    t->duplicates += t->seen[id]++ != 0;
                if (event->recv.error || id >= t->count ||
                    id != t->c.sink_received - 1) {
                    ++t->out_of_order;
                    t->outcome = "invalid_event";
                    return -1;
                }
            }
            break;
        default:
            rc = dlb_release(port, 1);
            t->c.sink_released += rc == 1;
            break;
        }
        if (rc != 0) {
            t->outcome = rc == 1 ? "ok" : "api_error";
            if (rc < 0)
                perror(t->operation);
            return rc;
        }
        if (timeout)
            usleep(50);
    } while (micros() < deadline);
    t->outcome = "timeout";
    return 0;
}

static int forward(struct trial *t, unsigned port, unsigned id)
{
    dlb_event_t e = result_event(t->output, id);
    return transfer(t, FORWARD, t->ports[port], &e, RECOVERY_MS) == 1 ? 0 : -1;
}

/* A stalled receive leaves the already-submitted event pending for the next phase. */
static int advance(struct trial *t, unsigned port, int hold, unsigned timeout)
{
    dlb_event_t e = {0};
    if (t->pending == SUBMIT) {
        e.send.queue_id = t->input;
        e.send.sched_type = SCHED_ORDERED;
        e.send.udata64 = t->next;
        int rc = transfer(t, SUBMIT, t->ports[PRODUCER], &e, timeout);
        if (rc != 1)
            return rc;
        t->pending = RECEIVE;
    }
    if (t->pending == RECEIVE) {
        int rc = transfer(t, RECEIVE, t->ports[port], &e, timeout);
        if (rc != 1)
            return rc;
        if (e.recv.error || e.recv.udata64 != t->next) {
            t->outcome = "invalid_event";
            return -1;
        }
        t->pending = FORWARD;
    }
    if (!hold && forward(t, port, t->next) < 0)
        return -1;
    ++t->next;
    t->pending = SUBMIT;
    return 1;
}

static int consume(struct trial *t, enum operation op, unsigned timeout)
{
    dlb_event_t e;
    return transfer(t, op, t->ports[CONSUMER], &e, timeout);
}

static int drain_to(struct trial *t, unsigned target)
{
    while (t->c.sink_released < target) {
        if (t->c.sink_received == t->c.sink_released &&
            consume(t, SINK_RECEIVE, RECOVERY_MS) != 1)
            return -1;
        if (consume(t, SINK_RELEASE, RECOVERY_MS) != 1)
            return -1;
    }
    return 0;
}

struct sample {
    const char *phase, *operation, *outcome;
    struct counters c;
    int scheduling, head_held, k_held;
    unsigned newly;
};

static struct sample snapshot(const struct trial *t, const char *phase, unsigned prior)
{
    return (struct sample){
        phase, t->operation, t->outcome, t->c, t->scheduling, t->head_held,
        t->k_held, t->c.worker_received - prior,
    };
}

static int run_trial(FILE *csv, dlb_hdl_t device, unsigned group, unsigned sn,
                     unsigned count, unsigned repeat, unsigned credits, unsigned cq,
                     enum mode mode, unsigned k)
{
    dlb_domain_hdl_t domain = NULL;
    dlb_create_sched_domain_t config = {
        .num_ldb_queues = 2,
        .num_ldb_ports = PORT_COUNT,
        .num_ldb_event_state_entries = 2 * cq * PORT_COUNT,
        .num_ldb_credits = credits,
        .num_dir_credits = DIR_CREDITS,
        .num_ldb_credit_pools = 1,
        .num_dir_credit_pools = 1,
    };
    dlb_create_port_t port = {
        .cq_depth = cq, .num_ldb_event_state_entries = 2 * cq,
        .cos_id = DLB_PORT_COS_ID_ANY,
    };
    dlb_create_ldb_queue_t queue = {.num_sequence_numbers = sn};
    struct trial t = {.count = count, .scheduling = -1,
                      .operation = "none", .outcome = "ok"};
    struct sample samples[12];
    unsigned nsamples = 0, prior = 0;
    int id = -1, status = 1, ldb_pool, dir_pool, rc;
    const char *phase = "setup";

#define CHECK(call) do { if ((call) < 0) { perror(#call); goto cleanup; } } while (0)
#define SAMPLE() do { samples[nsamples++] = snapshot(&t, phase, prior);                       prior = t.c.worker_received; } while (0)

    /* Reserve an existing slot and link dedicated head, K, and later workers. */
    config.num_sn_slots[group] = 1;
    CHECK(id = dlb_create_sched_domain(device, &config));
    domain = dlb_attach_sched_domain(device, id);
    if (!domain) {
        perror("dlb_attach_sched_domain");
        goto cleanup;
    }
    CHECK(ldb_pool = dlb_create_ldb_credit_pool(domain, credits));
    CHECK(dir_pool = dlb_create_dir_credit_pool(domain, DIR_CREDITS));
    port.ldb_credit_pool_id = ldb_pool;
    port.dir_credit_pool_id = dir_pool;
    CHECK(t.input = dlb_create_ldb_queue(domain, &queue));
    queue.num_sequence_numbers = 0;
    CHECK(t.output = dlb_create_ldb_queue(domain, &queue));
    for (int i = 0; i < PORT_COUNT; ++i) {
        int pid;
        CHECK(pid = dlb_create_ldb_port(domain, &port));
        t.ports[i] = dlb_attach_ldb_port(domain, pid);
        if (!t.ports[i]) {
            perror("dlb_attach_ldb_port");
            goto cleanup;
        }
    }
    CHECK(dlb_link_queue(t.ports[WORKER_1], t.input, 0));
    CHECK(dlb_link_queue(t.ports[WORKER_2], t.input, 0));
    CHECK(dlb_link_queue(t.ports[WORKER_K], t.input, 0));
    CHECK(dlb_link_queue(t.ports[CONSUMER], t.output, 0));
    CHECK(dlb_launch_domain_alert_thread(domain, NULL, NULL));
    CHECK(dlb_start_sched_domain(domain));
    CHECK(dlb_disable_port_sched(t.ports[WORKER_2]));
    CHECK(dlb_disable_port_sched(t.ports[WORKER_K]));
    t.scheduling = 1;
    if (mode == SCHED_DISABLED) {
        CHECK(dlb_disable_port_sched(t.ports[CONSUMER]));
        t.scheduling = 0;
    }

    phase = "initial_window";
    if (advance(&t, WORKER_1, mode != IMMEDIATE, RECOVERY_MS) != 1)
        goto cleanup;
    t.head_held = mode != IMMEDIATE;
    CHECK(dlb_disable_port_sched(t.ports[WORKER_1]));
    CHECK(dlb_enable_port_sched(t.ports[WORKER_2]));

    if (mode != IMMEDIATE) {
        while (t.next < sn) {
            if (mode == PARTIAL && t.next == k) {
                CHECK(dlb_disable_port_sched(t.ports[WORKER_2]));
                CHECK(dlb_enable_port_sched(t.ports[WORKER_K]));
                if (advance(&t, WORKER_K, 1, RECOVERY_MS) != 1)
                    goto cleanup;
                t.k_held = 1;
                CHECK(dlb_disable_port_sched(t.ports[WORKER_K]));
                CHECK(dlb_enable_port_sched(t.ports[WORKER_2]));
            } else if (advance(&t, WORKER_2, 0, RECOVERY_MS) != 1) {
                goto cleanup;
            }
        }

        phase = "head_held_boundary";
        rc = advance(&t, WORKER_2, 0, STALL_MS);
        if (rc != 0 || t.pending != RECEIVE) {
            fprintf(stderr, "Expected a worker receive timeout at the filled window\n");
            goto cleanup;
        }
        SAMPLE();

        phase = "head_forwarded";
        CHECK(forward(&t, WORKER_1, 0));
        t.head_held = 0;
        SAMPLE();

        phase = "probe_without_consumer_calls";
        /* Partial mode keeps the sink untouched until the second plateau. */
        unsigned limit = mode == PARTIAL ? count : sn + 1;
        while (mode != BEFORE_RELEASE && t.next < limit) {
            rc = advance(&t, WORKER_2, 0, STALL_MS);
            if (rc < 0)
                goto cleanup;
            if (rc == 0)
                break;
        }
        if (mode != BEFORE_RELEASE)
            SAMPLE();

        if (mode == SCHED_DISABLED) {
            phase = "probe_after_enable_without_receive";
            CHECK(dlb_enable_port_sched(t.ports[CONSUMER]));
            t.scheduling = 1;
            if (t.next < count)
                CHECK(advance(&t, WORKER_2, 0, STALL_MS));
            SAMPLE();
        } else if (mode == BEFORE_RELEASE) {
            /* One reception leaves ample CQ and event-state headroom.
             * dlb_recv pops the CQ token but leaves event state outstanding.
             */
            phase = "probe_after_receive_without_release";
            if (consume(&t, SINK_RECEIVE, RECOVERY_MS) != 1)
                goto cleanup;
            if (t.next < count)
                CHECK(advance(&t, WORKER_2, 0, STALL_MS));
            SAMPLE();

            phase = "probe_after_consumer_release";
            if (consume(&t, SINK_RELEASE, RECOVERY_MS) != 1)
                goto cleanup;
            if (t.next < count)
                CHECK(advance(&t, WORKER_2, 0, STALL_MS));
            SAMPLE();
        } else if (mode == PARTIAL) {
            phase = "drain_completed_prefix";
            CHECK(drain_to(&t, k));
            /* Confirm the plateau persists even after removing sink pressure. */
            phase = "probe_after_prefix_drain_k_held";
            while (t.next < count) {
                rc = advance(&t, WORKER_2, 0, STALL_MS);
                if (rc < 0)
                    goto cleanup;
                if (rc == 0)
                    break;
            }
            SAMPLE();

            phase = "k_forwarded";
            CHECK(forward(&t, WORKER_K, k));
            t.k_held = 0;
            SAMPLE();
        }
    }

    phase = "recovery";
    CHECK(drain_to(&t, t.next));
    while (t.next < count) {
        if (advance(&t, WORKER_2, 0, RECOVERY_MS) != 1)
            goto cleanup;
        CHECK(drain_to(&t, t.next));
    }

    phase = "validate";
    uint64_t deadline = micros() + QUIET_MS * 1000;
    do {
        rc = consume(&t, SINK_RECEIVE, 0);
        if (rc != 0)
            goto cleanup;
        usleep(50);
    } while (micros() < deadline);
    if (t.c.submitted != count || t.c.worker_received != count ||
        t.c.forwarded != count || t.c.sink_received != count ||
        t.c.sink_released != count)
        goto cleanup;
    t.operation = "none";
    t.outcome = "ok";
    status = 0;
    phase = "complete";

cleanup:
    SAMPLE();
    for (int i = PORT_COUNT - 1; i >= 0; --i)
        if (t.ports[i] && dlb_detach_port(t.ports[i]) < 0) {
            perror("dlb_detach_port");
            status = 1;
        }
    if (domain && dlb_detach_sched_domain(domain) < 0) {
        perror("dlb_detach_sched_domain");
        status = 1;
    }
    if (id >= 0 && dlb_reset_sched_domain(device, id) < 0) {
        perror("dlb_reset_sched_domain");
        status = 1;
    }
    unsigned missing = 0;
    for (unsigned i = 0; i < t.c.submitted; ++i)
        missing += !t.seen[i];
    for (unsigned i = 0; i < nsamples; ++i) {
        struct sample *s = &samples[i];
        fprintf(csv, "%u,%s,%u,%u,%u,%u,%u,%u,%u,%s,%d,%d,%d,"
                "%u,%u,%u,%u,%u,%u,%s,%s,%s,%u,%u,%u\n",
                repeat, modes[mode], group, sn, count, credits, cq, 2 * cq, k,
                s->phase, s->scheduling, s->head_held ? 0 : -1,
                s->k_held ? (int)k : -1, s->c.submitted, s->c.worker_received,
                s->c.forwarded, s->c.sink_received, s->c.sink_released, s->newly,
                s->operation, s->outcome, status ? "FAIL" : "PASS",
                t.out_of_order, t.duplicates, missing);
    }
    if (fflush(csv) == EOF) {
        perror("CSV write");
        return 1;
    }
    if (status)
        fprintf(stderr, "%s failed at %s (%s: %s)\n", modes[mode], phase,
                t.operation, t.outcome);
    return status;
}

static unsigned argument(const char *s, unsigned min, unsigned max)
{
    char *end;
    unsigned long value = strtoul(s, &end, 10);
    return end == s || *end || value < min || value > max ? 0 : value;
}

int main(int argc, char **argv)
{
    unsigned repeats = argc > 1 ? argument(argv[1], 1, 10) : 3;
    unsigned count = argc > 2 ? argument(argv[2], 2, MAX_EVENTS) : 0;
    if (!repeats || argc > 3 || (argc > 2 && !count)) {
        fprintf(stderr, "Usage: %s [repetitions (1-10) [events (2-2048)]]\n", argv[0]);
        return 2;
    }

    /* Preserve stdout for CSV and send libdlb diagnostics to stderr. */
    int fd = dup(STDOUT_FILENO);
    FILE *csv = fd < 0 ? NULL : fdopen(fd, "w");
    if (!csv || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
        perror("CSV stream");
        if (csv)
            fclose(csv);
        else if (fd >= 0)
            close(fd);
        return 1;
    }
    fputs("trial,mode,group,sequence_numbers,events,ldb_credits,cq_depth,event_state_per_port,k,"
          "phase,downstream_scheduling_enabled,held_head_id,held_k_id,submitted,worker_received,"
          "forwarded,downstream_received,downstream_released,newly_schedulable_since_last_phase,"
          "operation,outcome,final_validation,final_order_errors,final_duplicates,final_missing_submissions\n", csv);

    dlb_hdl_t device = NULL;
    dlb_resources_t r;
    dlb_dev_cap_t caps;
    unsigned sn = 0, group = 0;
    int status = 1;
    if (dlb_open(1, &device) < 0 || dlb_get_dev_capabilities(device, &caps) < 0 ||
        dlb_get_num_resources(device, &r) < 0) {
        perror("DLB device 1 resources");
        goto cleanup;
    }
    if (caps.combined_credits || (!r.num_sn_slots[0] && !r.num_sn_slots[1])) {
        fprintf(stderr, "Need DLB 2.0 and a free sequence-number slot\n");
        goto cleanup;
    }
    group = r.num_sn_slots[0] ? 0 : 1;
    if (dlb_get_ldb_sequence_number_allocation(device, group, &sn) < 0) {
        perror("Sequence-number allocation");
        goto cleanup;
    }

    /* Use enough extra events to expose a second stall even for the largest K. */
    const unsigned offsets[] = {1, 8, 16, 32};
    unsigned max_k = 0;
    for (unsigned i = 0; i < sizeof(offsets) / sizeof(*offsets); ++i)
        if (offsets[i] < sn)
            max_k = offsets[i];
    if (!count)
        count = sn + max_k + 1;
    if (count < sn + max_k + 1 || count > MAX_EVENTS) {
        fprintf(stderr, "Workload must be at least %u and at most %d for this allocation\n",
                sn + max_k + 1, MAX_EVENTS);
        goto cleanup;
    }
    fprintf(stderr, "DLB1 group %u, %u sequence numbers, %u test events\n", group, sn, count);
    for (unsigned profile = 0; profile < 2; ++profile) {
        unsigned cq = profile ? 32 : 8;
        /* Cover both queue stages and 32-credit software caches on each port. */
        unsigned credits = 2 * count + EXTRA_CREDITS * (profile + 1);
        if (!r.num_sched_domains || r.num_ldb_queues < 2 || r.num_ldb_ports < PORT_COUNT ||
            r.max_contiguous_ldb_credits < credits || r.max_contiguous_dir_credits < DIR_CREDITS ||
            r.max_contiguous_ldb_event_state_entries < 2 * cq * PORT_COUNT) {
            fprintf(stderr, "Insufficient resources for %u LDB credits and CQ depth %u\n",
                    credits, cq);
            goto cleanup;
        }
        for (unsigned trial = 1; trial <= repeats; ++trial) {
            for (enum mode mode = SCHED_DISABLED; mode <= IMMEDIATE; ++mode) {
                if (mode != PARTIAL) {
                    if (run_trial(csv, device, group, sn, count, trial, credits, cq, mode, 0))
                        goto cleanup;
                } else {
                    for (unsigned i = 0; i < sizeof(offsets) / sizeof(*offsets); ++i)
                        if (offsets[i] < sn &&
                            run_trial(csv, device, group, sn, count, trial, credits, cq,
                                      mode, offsets[i]))
                            goto cleanup;
                }
            }
        }
    }
    status = 0;

cleanup:
    if (device && dlb_close(device) < 0) {
        perror("dlb_close");
        status = 1;
    }
    if (fclose(csv) == EOF) {
        perror("CSV close");
        status = 1;
    }
    return status;
}
