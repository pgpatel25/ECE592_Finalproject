/* SPDX-License-Identifier: BSD-3-Clause */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <unistd.h>

#include "dlb.h"

#include <stdlib.h>
#include <time.h>
#include <sched.h>

enum { PRODUCER, WORKER_1, WORKER_2, WORKER_K, CONSUMER, PORT_COUNT };
enum { DIR_CREDITS = 128, MAX_WINDOW = 1024, WARMUPS = 3 };
#define TIMEOUT_NS UINT64_C(100000000)
#define STALL_NS UINT64_C(100000)

static uint64_t ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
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

enum mode { ORDERED_HELD, RECOVERY, UNORDERED, IMMEDIATE, DIRECT };
static const char *const modes[] = {
    "ordered_held", "scheduling_recovery", "unordered", "ordered_immediate", "direct",
};

struct config {
    unsigned w, group, cq, credits, state, batch, prefix;
    enum mode mode;
};
struct ports {
    dlb_port_hdl_t p[PORT_COUNT];
    int input, output;
};
struct observation {
    uint64_t start, end, recovery;
    unsigned calls, count, zero_receives, order_errors, duplicates, missing;
    uint64_t times[MAX_WINDOW + 1];
    unsigned sizes[MAX_WINDOW + 1];
    dlb_event_t events[MAX_WINDOW + 1];
    const char *status;
};

static int receive_one(dlb_port_hdl_t port, dlb_event_t *event, uint64_t limit)
{
    uint64_t start = ns();
    do {
        int rc = dlb_recv(port, 1, false, event);
        if (rc != 0)
            return rc;
    } while (ns() - start < limit);
    return 0;
}

static int send_to(const struct ports *p, int queue, int sched, unsigned id)
{
    dlb_event_t event = {0};
    event.send.queue_id = queue;
    event.send.sched_type = sched;
    event.send.udata64 = id;
    return dlb_send(p->p[PRODUCER], 1, &event) == 1 ? 0 : -1;
}

static int stage(const struct ports *p, unsigned worker, int sched, unsigned id)
{
    dlb_event_t event;
    if (send_to(p, p->input, sched, id) < 0 ||
        receive_one(p->p[worker], &event, TIMEOUT_NS) != 1 ||
        event.recv.error || event.recv.udata64 != id)
        return -1;
    return 0;
}

static int forward_one(const struct ports *p, unsigned worker, unsigned id)
{
    dlb_event_t event = result_event(p->output, id);
    return dlb_forward(p->p[worker], 1, &event) == 1 ? 0 : -1;
}

/* Timestamp completion of each successful receive call. Validate and release
 * only after the timing interval; event-state allocation covers the full burst.
 */
static int observe(const struct ports *p, unsigned count, unsigned batch,
                   struct observation *o)
{
    do {
        unsigned remaining = count - o->count;
        unsigned request = batch < remaining ? batch : remaining;
        int rc = dlb_recv(p->p[CONSUMER], request, false, &o->events[o->count]);
        if (rc < 0) {
            o->status = "receive_api_error";
            return -1;
        }
        uint64_t now = ns();
        if (rc) {
            o->sizes[o->calls] = rc;
            o->times[o->calls++] = now;
            o->count += rc;
        } else {
            ++o->zero_receives;
        }
        if (o->count == count)
            return 0;
        if (now - o->end >= TIMEOUT_NS) {
            o->status = "downstream_timeout";
            return -1;
        }
    } while (1);
}

static int validate(const struct ports *p, unsigned count, struct observation *o)
{
    unsigned char seen[MAX_WINDOW + 1] = {0};
    for (unsigned i = 0; i < o->count; ++i) {
        uint64_t id = o->events[i].recv.udata64;
        if (id < count)
            o->duplicates += seen[id]++ != 0;
        o->order_errors += id != i || o->events[i].recv.error;
    }
    for (unsigned i = 0; i < count; ++i)
        o->missing += !seen[i];
    if (o->count && dlb_release(p->p[CONSUMER], o->count) != (int)o->count) {
        o->status = "release_error";
        return -1;
    }
    dlb_event_t extra;
    int rc = receive_one(p->p[CONSUMER], &extra, STALL_NS);
    if (rc == 1) {
        o->duplicates += extra.recv.udata64 < count && seen[extra.recv.udata64];
        ++o->order_errors;
        dlb_release(p->p[CONSUMER], 1);
    }
    if (rc != 0 || o->missing || o->duplicates || o->order_errors) {
        o->status = "validation_failed";
        return -1;
    }
    return 0;
}

static int switch_worker(const struct ports *p, unsigned from, unsigned to)
{
    return dlb_disable_port_sched(p->p[from]) < 0 ||
           dlb_enable_port_sched(p->p[to]) < 0 ? -1 : 0;
}

/* Stage the full window for the recovery probe. A second held event bounds
 * the completed prefix. The sink is disabled until recovery is observed.
 */
static int held_trial(const struct ports *p, const struct config *c,
                      struct observation *o)
{
    int recovery = c->mode == RECOVERY;
    unsigned n = recovery ? c->w : c->prefix;
    unsigned k = recovery ? c->prefix : n;
    dlb_event_t event, head = result_event(p->output, 0);
    o->status = "staging_failed";
    if (recovery && dlb_disable_port_sched(p->p[CONSUMER]) < 0)
        return -1;
    if (stage(p, WORKER_1, SCHED_ORDERED, 0) < 0 ||
        switch_worker(p, WORKER_1, WORKER_2) < 0)
        return -1;
    for (unsigned i = 1; i < n; ++i) {
        if (i == k) {
            if (switch_worker(p, WORKER_2, WORKER_K) < 0 ||
                stage(p, WORKER_K, SCHED_ORDERED, i) < 0 ||
                switch_worker(p, WORKER_K, WORKER_2) < 0)
                return -1;
        } else if (stage(p, WORKER_2, SCHED_ORDERED, i) < 0 ||
                   forward_one(p, WORKER_2, i) < 0) {
            return -1;
        }
    }
    if (recovery) {
        if (send_to(p, p->input, SCHED_ORDERED, n) < 0)
            return -1;
        int rc = receive_one(p->p[WORKER_2], &event, STALL_NS);
        if (rc != 0) {
            o->status = rc < 0 ? "worker_api_error" : "expected_worker_stall_absent";
            return -1;
        }
    } else {
        int rc = receive_one(p->p[CONSUMER], &event, STALL_NS);
        if (rc != 0) {
            o->status = rc < 0 ? "downstream_api_error" : "early_delivery";
            return -1;
        }
    }

    o->start = ns();
    int rc = dlb_forward(p->p[WORKER_1], 1, &head);
    o->end = ns();
    if (rc != 1) {
        o->status = rc < 0 ? "trigger_api_error" : "trigger_no_progress";
        return -1;
    }
    if (recovery) {
        uint64_t now;
        do {
            rc = dlb_recv(p->p[WORKER_2], 1, false, &event);
            now = ns();
        } while (rc == 0 && now - o->end < TIMEOUT_NS);
        if (rc != 1 || event.recv.error || event.recv.udata64 != n) {
            o->status = rc < 0 ? "worker_api_error" :
                        rc == 0 ? "worker_timeout" : "invalid_worker_event";
            return -1;
        }
        o->recovery = now;
        o->status = "recovery_cleanup_failed";
        if (forward_one(p, WORKER_2, n) < 0 ||
            (k < n && forward_one(p, WORKER_K, k) < 0) ||
            dlb_enable_port_sched(p->p[CONSUMER]) < 0 ||
            observe(p, n + 1, c->batch, o) < 0)
            return -1;
    } else if (observe(p, n, c->batch, o) < 0) {
        return -1;
    }
    o->status = "worker_restore_failed";
    return switch_worker(p, WORKER_2, WORKER_1);
}

/* Immediate control completes each input as soon as the worker receives
 * it. Later observations include the intervening input/forward work.
 */
static int immediate_trial(const struct ports *p, const struct config *c,
                           struct observation *o)
{
    for (unsigned i = 0; i < c->prefix; ++i) {
        o->status = "immediate_staging_failed";
        if (stage(p, WORKER_1, SCHED_ORDERED, i) < 0)
            return -1;
        if (!i) {
            dlb_event_t event = result_event(p->output, 0);
            o->start = ns();
            int rc = dlb_forward(p->p[WORKER_1], 1, &event);
            o->end = ns();
            if (rc != 1)
                return -1;
        } else if (forward_one(p, WORKER_1, i) < 0) {
            return -1;
        }
        if (observe(p, i + 1, 1, o) < 0)
            return -1;
    }
    return 0;
}

/* Batch-forward in receive order for the unordered control. The direct control
 * submits the same result batch straight to the output queue.
 */
static int control_trial(const struct ports *p, const struct config *c,
                         struct observation *o)
{
    dlb_event_t events[MAX_WINDOW];
    unsigned count = c->prefix;
    int direct = c->mode == DIRECT;
    o->status = "control_staging_failed";
    for (unsigned i = 0; i < count; ++i) {
        if (!direct && stage(p, WORKER_1, SCHED_UNORDERED, i) < 0)
            return -1;
        events[i] = result_event(p->output, i);
    }

    o->start = ns();
    int rc = direct ? dlb_send(p->p[PRODUCER], count, events) :
                      dlb_forward(p->p[WORKER_1], count, events);
    o->end = ns();
    if (rc != (int)count) {
        o->status = rc < 0 ? "trigger_api_error" : "trigger_short";
        return -1;
    }
    return observe(p, count, c->batch, o);
}

struct output {
    FILE *trials, *details;
    unsigned id, overhead;
    int cpu;
};

static uint64_t elapsed(uint64_t end, uint64_t start)
{
    return end >= start ? end - start : 0;
}

static int write_trial(struct output *out, const struct config *c, unsigned trial,
                       const struct observation *o)
{
    int recovery = c->mode == RECOVERY;
    uint64_t first = o->calls && !recovery ? o->times[0] : 0;
    uint64_t last = first ? o->times[o->calls - 1] : 0;
    uint64_t interval = elapsed(last, first);
    double rate = interval ? (o->count - o->sizes[0]) * 1000.0 / interval : 0;
    unsigned id = ++out->id;
    if (fprintf(out->trials,
        "%u,%u,%s,%u,%u,%u,%u,%u,%u,%u,%d,CLOCK_MONOTONIC_RAW,ns,%u,"
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%.6f,%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%u,%u,%u,%s\n",
        id, trial, modes[c->mode], c->group, c->w, c->prefix, c->cq, c->credits,
        c->state, c->batch, out->cpu, out->overhead, elapsed(o->end, o->start),
        elapsed(first, o->start), elapsed(first, o->end), elapsed(last, o->start),
        elapsed(last, o->end), interval, rate, elapsed(o->recovery, o->start),
        elapsed(o->recovery, o->end), o->calls, o->zero_receives, o->count,
        o->order_errors, o->duplicates, o->missing, o->status) < 0)
        return -1;

    if (!recovery) {
        unsigned total = 0;
        for (unsigned i = 0; i < o->calls; ++i) {
            total += o->sizes[i];
            if (fprintf(out->details, "%u,%u,%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
                id, i + 1, o->sizes[i], total, o->times[i],
                elapsed(o->times[i], o->end),
                i ? elapsed(o->times[i], o->times[i - 1]) : 0) < 0)
                return -1;
        }
    }
    return 0;
}

static int run_configuration(dlb_hdl_t device, const struct config *c,
                             unsigned repeats, struct output *out)
{
    dlb_domain_hdl_t domain = NULL;
    struct ports p = {0};
    dlb_create_sched_domain_t config = {
        .num_ldb_queues = 2, .num_ldb_ports = PORT_COUNT,
        .num_ldb_event_state_entries = c->state * PORT_COUNT,
        .num_ldb_credits = c->credits, .num_dir_credits = DIR_CREDITS,
        .num_ldb_credit_pools = 1, .num_dir_credit_pools = 1,
    };
    dlb_create_port_t port = {
        .cq_depth = c->cq, .num_ldb_event_state_entries = c->state,
        .cos_id = DLB_PORT_COS_ID_ANY,
    };
    dlb_create_ldb_queue_t queue = {0};
    int id = -1, status = 1, ldb_pool, dir_pool;
#define CHECK(call) do { if ((call) < 0) { perror(#call); goto cleanup; } } while (0)

    /* Reuse one domain and its ports across warmups and measured repetitions. */
    if (c->mode != UNORDERED && c->mode != DIRECT) {
        config.num_sn_slots[c->group] = 1;
        queue.num_sequence_numbers = c->w;
    }
    CHECK(id = dlb_create_sched_domain(device, &config));
    domain = dlb_attach_sched_domain(device, id);
    if (!domain) {
        perror("dlb_attach_sched_domain");
        goto cleanup;
    }
    CHECK(ldb_pool = dlb_create_ldb_credit_pool(domain, c->credits));
    CHECK(dir_pool = dlb_create_dir_credit_pool(domain, DIR_CREDITS));
    port.ldb_credit_pool_id = ldb_pool;
    port.dir_credit_pool_id = dir_pool;
    CHECK(p.input = dlb_create_ldb_queue(domain, &queue));
    queue.num_sequence_numbers = 0;
    CHECK(p.output = dlb_create_ldb_queue(domain, &queue));
    for (unsigned i = 0; i < PORT_COUNT; ++i) {
        int pid;
        CHECK(pid = dlb_create_ldb_port(domain, &port));
        p.p[i] = dlb_attach_ldb_port(domain, pid);
        if (!p.p[i]) {
            perror("dlb_attach_ldb_port");
            goto cleanup;
        }
    }
    CHECK(dlb_link_queue(p.p[WORKER_1], p.input, 0));
    CHECK(dlb_link_queue(p.p[WORKER_2], p.input, 0));
    CHECK(dlb_link_queue(p.p[WORKER_K], p.input, 0));
    CHECK(dlb_link_queue(p.p[CONSUMER], p.output, 0));
    CHECK(dlb_launch_domain_alert_thread(domain, NULL, NULL));
    CHECK(dlb_start_sched_domain(domain));
    CHECK(dlb_disable_port_sched(p.p[WORKER_2]));
    CHECK(dlb_disable_port_sched(p.p[WORKER_K]));

    for (unsigned i = 0; i < WARMUPS + repeats; ++i) {
        struct observation o = {0};
        int rc;
        if (c->mode == ORDERED_HELD || c->mode == RECOVERY)
            rc = held_trial(&p, c, &o);
        else if (c->mode == IMMEDIATE)
            rc = immediate_trial(&p, c, &o);
        else
            rc = control_trial(&p, c, &o);
        unsigned expected = c->mode == RECOVERY ? c->w + 1 : c->prefix;
        if (rc == 0)
            rc = validate(&p, expected, &o);
        else
            o.missing = expected - o.count;
        if (rc == 0)
            o.status = "PASS";
        if (i >= WARMUPS || rc < 0)
            CHECK(write_trial(out, c, i >= WARMUPS ? i - WARMUPS + 1 : 0, &o));
        if (rc < 0) {
            fprintf(stderr, "%s prefix=%u CQ=%u batch=%u: %s\n",
                    modes[c->mode], c->prefix, c->cq, c->batch, o.status);
            goto cleanup;
        }
    }
    status = 0;

cleanup:
    for (int i = PORT_COUNT - 1; i >= 0; --i)
        if (p.p[i] && dlb_detach_port(p.p[i]) < 0) {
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
    return status;
}

static int select_cpu(void)
{
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) < 0)
        return -1;
    int cpu = sched_getcpu();
    if (cpu < 0 || cpu >= CPU_SETSIZE || !CPU_ISSET(cpu, &allowed))
        return -1;
    cpu_set_t chosen;
    CPU_ZERO(&chosen);
    CPU_SET(cpu, &chosen);
    return sched_setaffinity(0, sizeof(chosen), &chosen) < 0 ? -1 : cpu;
}

static unsigned clock_overhead(void)
{
    /* Minimum steady-state cost of two adjacent clock observations. */
    uint64_t minimum = UINT64_MAX;
    for (unsigned i = 0; i < 10000; ++i) {
        uint64_t start = ns();
        uint64_t delta = ns() - start;
        if (delta < minimum)
            minimum = delta;
    }
    return (unsigned)minimum;
}

int main(int argc, char **argv)
{
    unsigned long repeats = 30;
    if (argc == 4) {
        char *end;
        repeats = strtoul(argv[1], &end, 10);
        if (end == argv[1] || *end || !repeats || repeats > 1000)
            argc = 0;
    }
    if (argc != 4) {
        fprintf(stderr, "Usage: %s repetitions trial.csv timestamps.csv\n", argv[0]);
        return 2;
    }

    int status = 1;
    dlb_hdl_t device = NULL;
    dlb_dev_cap_t caps;
    dlb_resources_t resources;
    struct config c = {0};
    struct output out = {.cpu = select_cpu(), .overhead = clock_overhead()};
    if (out.cpu < 0)
        fprintf(stderr, "CPU affinity unavailable; timing proceeds without pinning\n");
    out.trials = fopen(argv[2], "w");
    if (!out.trials) {
        perror(argv[2]);
        goto cleanup;
    }
    out.details = fopen(argv[3], "w");
    if (!out.details) {
        perror(argv[3]);
        goto cleanup;
    }
    fputs("id,trial,mode,group,sequence_numbers,prefix,cq_depth,ldb_credits,event_state_per_port,"
          "receive_batch_limit,cpu,timing,units,min_clock_pair_ns,trigger_call_ns,"
          "first_from_start_ns,first_from_end_ns,last_from_start_ns,last_from_end_ns,"
          "first_to_last_ns,drain_events_per_us,recovery_from_start_ns,recovery_from_end_ns,"
          "successful_receive_calls,empty_receive_calls,received,order_errors,duplicates,missing,status\n",
          out.trials);
    fputs("id,receive_call,returned,cumulative,monotonic_raw_ns,from_trigger_end_ns,"
          "since_previous_receive_ns\n", out.details);
    if (dlb_open(1, &device) < 0 || dlb_get_dev_capabilities(device, &caps) < 0 ||
        dlb_get_num_resources(device, &resources) < 0) {
        perror("DLB device 1 resources");
        goto cleanup;
    }
    if (caps.combined_credits || (!resources.num_sn_slots[0] && !resources.num_sn_slots[1])) {
        fprintf(stderr, "Need DLB 2.0 and a free sequence-number slot\n");
        goto cleanup;
    }
    c.group = resources.num_sn_slots[0] ? 0 : 1;
    if (dlb_get_ldb_sequence_number_allocation(device, c.group, &c.w) < 0 ||
        !c.w || c.w > MAX_WINDOW) {
        fprintf(stderr, "Unsupported sequence-number allocation\n");
        goto cleanup;
    }

    fprintf(stderr, "DLB1 W=%u, CPU=%d, min clock pair=%u ns, %lu measured repetitions\n",
            c.w, out.cpu, out.overhead, repeats);
    const unsigned lengths[] = {1, 2, 4, 8, 16, 32, c.w};
    for (unsigned profile = 0; profile < 2; ++profile) {
        c.cq = profile ? 32 : 8;
        c.state = c.w + 1 + (profile ? 64 : 16);
        c.credits = 2 * (c.w + 1) + (profile ? 512 : 256);
        if (!resources.num_sched_domains || resources.num_ldb_queues < 2 ||
            resources.num_ldb_ports < PORT_COUNT ||
            resources.max_contiguous_ldb_credits < c.credits ||
            resources.max_contiguous_dir_credits < DIR_CREDITS ||
            resources.max_contiguous_ldb_event_state_entries < PORT_COUNT * c.state) {
            fprintf(stderr, "Insufficient DLB resources for profile %u\n", profile + 1);
            goto cleanup;
        }
        for (unsigned i = 0; i < sizeof(lengths) / sizeof(*lengths); ++i) {
            c.prefix = lengths[i];
            if (c.prefix > c.w || (i == 6 && c.w <= 32 && !(c.w & (c.w - 1))))
                continue;
            for (c.mode = ORDERED_HELD; c.mode <= DIRECT; ++c.mode) {
                c.batch = 1;
                if (run_configuration(device, &c, repeats, &out))
                    goto cleanup;
                if (c.mode != RECOVERY && c.mode != IMMEDIATE) {
                    c.batch = 8;
                    if (run_configuration(device, &c, repeats, &out))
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
    if (out.details && fclose(out.details) == EOF)
        status = 1;
    if (out.trials && fclose(out.trials) == EOF)
        status = 1;
    return status;
}
