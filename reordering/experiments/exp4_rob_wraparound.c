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
enum { DIR_CREDITS = 128, MAX_EVENTS = 110000, EXTRA_CREDITS = 256 };
enum { STALL_MS = 10, RECOVERY_MS = 2000, QUIET_MS = 20 };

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

enum operation { SUBMIT, RECEIVE, FORWARD, SINK_RECEIVE, SINK_RELEASE };

struct counters {
    unsigned submitted, worker_received, forwarded, sink_received, sink_released;
};
struct trial {
    dlb_port_hdl_t ports[PORT_COUNT];
    int input, output;
    unsigned active_worker;
    unsigned count, next;
    enum operation pending;
    struct counters c;
    unsigned char *seen;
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

enum mode { FULL, SLIDING, BOUNDARY, LONG_RUN, IMMEDIATE };
static const char *const modes[] = {
    "full_reuse", "sliding_reuse", "logical_boundary", "long_run", "immediate",
};

struct run {
    FILE *csv;
    enum mode mode;
    unsigned repeat, w, group, credits, cq, held_state, stride, cycles_requested;
    unsigned cycle, confirmed;
};

static int record(struct run *r, const struct trial *t, const char *phase,
                  int oldest, unsigned advance_by, unsigned window, unsigned newly,
                  const char *stall, const char *probe, const char *validation,
                  unsigned missing)
{
    return fprintf(r->csv,
                   "%u,%s,%u,%u,%u,%u,%u,%u,%u,%u,%s,%u,%u,%u,%u,%u,%u,"
                   "%d,%u,%u,%u,%s,%s,%u,%u,%u,%u,%s\n",
                   r->repeat, modes[r->mode], r->group, r->w, t->count,
                   r->credits, r->cq, r->held_state, r->stride, r->cycles_requested,
                   phase, r->cycle, t->c.submitted, t->c.worker_received,
                   t->c.forwarded, t->c.sink_received, t->c.sink_released,
                   oldest, advance_by, window, newly, stall, probe, t->c.worker_received / r->w,
                   t->out_of_order, t->duplicates, missing, validation) < 0 ? -1 : 0;
}

/* Routing changes only while no input event is awaiting worker reception. */
static int route(struct trial *t, unsigned worker)
{
    if (worker == t->active_worker)
        return 0;
    if (t->pending != SUBMIT)
        return -1;
    if (dlb_disable_port_sched(t->ports[t->active_worker]) < 0 ||
        dlb_enable_port_sched(t->ports[worker]) < 0) {
        perror("worker scheduling");
        t->operation = "route";
        t->outcome = "api_error";
        return -1;
    }
    t->active_worker = worker;
    return 0;
}

static int step(struct trial *t, unsigned worker, int hold, unsigned timeout)
{
    if (route(t, worker) < 0)
        return -1;
    return advance(t, worker, hold, timeout);
}

static int probe_timeout(const struct trial *t, int rc)
{
    return rc == 0 && t->pending == RECEIVE;
}

static int full_reuse(struct run *r, struct trial *t, unsigned end)
{
    while (t->next < end) {
        unsigned oldest = t->next;
        unsigned available = end - oldest;
        unsigned width = available < r->w ? available : r->w;
        ++r->cycle;
        if (step(t, WORKER_1, 1, RECOVERY_MS) != 1)
            return -1;
        while (t->next < oldest + width)
            if (step(t, WORKER_2, 0, RECOVERY_MS) != 1)
                return -1;

        if (available > r->w) {
            int rc = step(t, WORKER_2, 0, STALL_MS);
            if (!probe_timeout(t, rc)) {
                record(r, t, "held_boundary", oldest, 0, t->next - oldest, 0,
                       t->operation, rc < 0 ? t->outcome : "unexpected_progress_or_stall",
                       "PENDING", 0);
                return -1;
            }
            ++r->confirmed;
            if (record(r, t, "held_boundary", oldest, 0, width, 0,
                       "worker_receive", "expected_timeout", "PENDING", 0) < 0)
                return -1;
        } else if (record(r, t, "held_boundary", oldest, 0, width, 0,
                          "none", "inconclusive_no_extra_event", "PENDING", 0) < 0) {
            return -1;
        }

        if (forward(t, WORKER_1, oldest) < 0)
            return -1;
        unsigned prior = t->next;
        if (available > r->w && step(t, WORKER_2, 0, RECOVERY_MS) != 1)
            return -1;
        if (drain_to(t, t->next) < 0 ||
            record(r, t, "recovered", -1, width, width, t->next - prior,
                   "none", available > r->w ? "pending_event_recovered" : "drained",
                   "PENDING", 0) < 0)
            return -1;
    }
    return 0;
}

/* Stage a chain of anchors spaced by stride. For small strides the next
 * anchor already lies inside the initial window. Alternate completion ports
 * and forward each port's anchors strictly in receive order.
 */
static unsigned anchor_port(unsigned id, unsigned stride)
{
    return (id / stride) % 2 ? WORKER_K : WORKER_1;
}

static int sliding_step(struct trial *t, unsigned stride, unsigned timeout)
{
    int hold = t->next % stride == 0;
    return step(t, hold ? anchor_port(t->next, stride) : WORKER_2, hold, timeout);
}

static int sliding_reuse(struct run *r, struct trial *t)
{
    unsigned stride = r->stride;
    for (unsigned i = 0; i < r->w; ++i)
        if (sliding_step(t, stride, RECOVERY_MS) != 1)
            return -1;
    int rc = sliding_step(t, stride, STALL_MS);
    if (!probe_timeout(t, rc))
        return -1;
    if (record(r, t, "initial_boundary", 0, 0, r->w, 0, "worker_receive",
               "expected_timeout", "PENDING", 0) < 0)
        return -1;

    unsigned oldest = 0;
    for (r->cycle = 1; r->cycle <= r->cycles_requested; ++r->cycle) {
        if (forward(t, anchor_port(oldest, stride), oldest) < 0)
            return -1;
        oldest += stride;
        if (drain_to(t, oldest) < 0)
            return -1;
        unsigned prior = t->next;

        for (unsigned i = 0; i < stride; ++i) {
            rc = sliding_step(t, stride, STALL_MS);
            if (rc != 1) {
                record(r, t, "sliding_advance", oldest, stride, t->next - oldest,
                       t->next - prior, t->operation,
                       rc == 0 ? "early_timeout" : t->outcome, "PENDING", 0);
                return -1;
            }
        }

        rc = sliding_step(t, stride, STALL_MS);
        if (!probe_timeout(t, rc)) {
            record(r, t, "sliding_advance", oldest, stride, t->next - oldest,
                   t->next - prior, t->operation,
                   rc < 0 ? t->outcome : "unexpected_progress_or_stall", "PENDING", 0);
            return -1;
        }
        ++r->confirmed;
        if (record(r, t, "sliding_advance", oldest, stride, t->next - oldest,
                   t->next - prior, "worker_receive", "expected_timeout", "PENDING", 0) < 0)
            return -1;
    }
    --r->cycle;

    /* Retire the remaining anchors in order and recover the one pending event. */
    for (; oldest < t->next; oldest += stride) {
        if (forward(t, anchor_port(oldest, stride), oldest) < 0)
            return -1;
        unsigned end = oldest + stride;
        if (drain_to(t, end < t->next ? end : t->next) < 0)
            return -1;
    }
    if (step(t, t->active_worker, 0, RECOVERY_MS) != 1)
        return -1;
    return drain_to(t, t->count);
}

static int run_trial(struct run *r, dlb_hdl_t device, unsigned count)
{
    dlb_domain_hdl_t domain = NULL;
    unsigned cq = r->cq, credits = r->credits, group = r->group;
    unsigned normal_state = 2 * cq;
    dlb_create_sched_domain_t config = {
        .num_ldb_queues = 2,
        .num_ldb_ports = PORT_COUNT,
        .num_ldb_event_state_entries = 3 * normal_state + 2 * r->held_state,
        .num_ldb_credits = credits,
        .num_dir_credits = DIR_CREDITS,
        .num_ldb_credit_pools = 1,
        .num_dir_credit_pools = 1,
    };
    dlb_create_port_t port = {.cq_depth = cq, .cos_id = DLB_PORT_COS_ID_ANY};
    dlb_create_ldb_queue_t queue = {.num_sequence_numbers = r->w};
    struct trial t = {.count = count, .active_worker = WORKER_1,
                      .operation = "none", .outcome = "ok"};
    int id = -1, status = 1, ldb_pool, dir_pool;
    const char *phase = "setup";
    r->cycle = r->confirmed = 0;
#define CHECK(call) do { if ((call) < 0) { perror(#call); goto cleanup; } } while (0)
    t.seen = calloc(count, sizeof(*t.seen));
    if (!t.seen) {
        perror("event validation allocation");
        goto cleanup;
    }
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
        port.num_ldb_event_state_entries = i == WORKER_1 || i == WORKER_K ?
                                           r->held_state : normal_state;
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

    phase = "datapath";
    if (r->mode == IMMEDIATE) {
        while (t.next < count) {
            if (step(&t, WORKER_1, 0, RECOVERY_MS) != 1 || drain_to(&t, t.next) < 0)
                goto cleanup;
        }
    } else if (r->mode == SLIDING) {
        if (sliding_reuse(r, &t) < 0)
            goto cleanup;
    } else if (r->mode == BOUNDARY) {
        unsigned checkpoint = count - r->w - 1;
        if (full_reuse(r, &t, checkpoint) < 0 ||
            record(r, &t, "logical_boundary_checkpoint", -1, 0, 0, 0,
                   "none", "checkpoint", "PENDING", 0) < 0 ||
            full_reuse(r, &t, count) < 0)
            goto cleanup;
    } else if (full_reuse(r, &t, count) < 0) {
        goto cleanup;
    }

    phase = "validate";
    uint64_t deadline = micros() + QUIET_MS * 1000;
    do {
        if (consume(&t, SINK_RECEIVE, 0) != 0)
            goto cleanup;
        usleep(50);
    } while (micros() < deadline);

    if (t.c.submitted != count || t.c.worker_received != count ||
        t.c.forwarded != count || t.c.sink_received != count ||
        t.c.sink_released != count ||
        ((r->mode == FULL || r->mode == SLIDING) && r->confirmed != r->cycles_requested))
        goto cleanup;
    status = 0;
    phase = "complete";

cleanup:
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
    for (unsigned i = 0; i < count; ++i)
        missing += !t.seen || !t.seen[i];
    free(t.seen);
    if (record(r, &t, phase, -1, 0, 0, 0, status ? t.operation : "none",
               status ? t.outcome : "complete", status ? "FAIL" : "PASS", missing) < 0 ||
        fflush(r->csv) == EOF) {
        perror("CSV write");
        status = 1;
    }
    if (status)
        fprintf(stderr, "%s failed at cycle %u, phase %s (%s: %s)\n",
                modes[r->mode], r->cycle, phase, t.operation, t.outcome);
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
    unsigned long_events = argc > 2 ? argument(argv[2], 10000, MAX_EVENTS) : 10000;
    unsigned advances = argc > 3 ? argument(argv[3], 1, 1000) : 100;
    if (!repeats || !long_events || !advances || argc > 4) {
        fprintf(stderr, "Usage: %s [repeats [long_run_events [sliding_advances]]]\n", argv[0]);
        return 2;
    }

    /* Keep libdlb stdout diagnostics out of the CSV. */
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
    fputs("trial,mode,group,sequence_numbers,workload,ldb_credits,cq_depth,held_worker_event_state,"
          "stride,requested_cycles,phase,cycle,submitted,worker_received,forwarded,"
          "downstream_received,downstream_released,oldest_outstanding_id,logical_advance,"
          "effective_window_or_lower_bound,newly_schedulable,stall_operation,probe_result,"
          "logical_boundaries_crossed,order_errors,duplicates,missing,final_validation\n", csv);

    dlb_hdl_t device = NULL;
    dlb_dev_cap_t caps;
    dlb_resources_t resources;
    struct run r = {.csv = csv};
    int status = 1;
    if (dlb_open(1, &device) < 0 || dlb_get_dev_capabilities(device, &caps) < 0 ||
        dlb_get_num_resources(device, &resources) < 0) {
        perror("DLB device 1 resources");
        goto cleanup;
    }
    if (caps.combined_credits || (!resources.num_sn_slots[0] && !resources.num_sn_slots[1])) {
        fprintf(stderr, "Need DLB 2.0 and a free sequence-number slot\n");
        goto cleanup;
    }
    r.group = resources.num_sn_slots[0] ? 0 : 1;
    if (dlb_get_ldb_sequence_number_allocation(device, r.group, &r.w) < 0) {
        perror("Sequence-number allocation");
        goto cleanup;
    }
    if (r.w < 2 || r.w > 1024) {
        fprintf(stderr, "Unsupported sequence-number allocation: %u\n", r.w);
        goto cleanup;
    }
    fprintf(stderr, "DLB1 group %u, W=%u, %u repetitions, %u sliding advances\n",
            r.group, r.w, repeats, advances);

    unsigned w = r.w;
    const unsigned cycles[] = {1, 10, 100};
    const unsigned strides[] = {1, 8, 16, 32};
    const unsigned checkpoints[] = {
        w - 1, w, w + 1, 2 * w - 1, 2 * w, 2 * w + 1, 4 * w, 16 * w, 100 * w,
    };
    for (unsigned profile = 0; profile < 2; ++profile) {
        r.cq = profile ? 32 : 8;
        r.credits = 2 * (w + 1) + EXTRA_CREDITS * (profile + 1);
        unsigned normal_state = 2 * r.cq;
        unsigned max_held_state = (w + 1) / 2 + normal_state;
        if (!resources.num_sched_domains || resources.num_ldb_queues < 2 ||
            resources.num_ldb_ports < PORT_COUNT ||
            resources.max_contiguous_ldb_credits < r.credits ||
            resources.max_contiguous_dir_credits < DIR_CREDITS ||
            resources.max_contiguous_ldb_event_state_entries < 3 * normal_state + 2 * max_held_state) {
            fprintf(stderr, "Insufficient resources for profile %u\n", profile + 1);
            goto cleanup;
        }
        for (r.repeat = 1; r.repeat <= repeats; ++r.repeat) {
            r.held_state = normal_state;
            r.stride = 0;
            r.mode = FULL;
            for (unsigned i = 0; i < sizeof(cycles) / sizeof(*cycles); ++i) {
                r.cycles_requested = cycles[i];
                if (run_trial(&r, device, cycles[i] * (w + 1)))
                    goto cleanup;
            }

            r.mode = SLIDING;
            r.cycles_requested = advances;
            for (unsigned i = 0; i < sizeof(strides) / sizeof(*strides); ++i) {
                r.stride = strides[i];
                if (r.stride >= w)
                    continue;
                unsigned anchors = (w + r.stride - 1) / r.stride;
                r.held_state = (anchors + 1) / 2 + normal_state;
                if (run_trial(&r, device, w + advances * r.stride + 1))
                    goto cleanup;
            }

            r.held_state = normal_state;
            r.stride = r.cycles_requested = 0;
            r.mode = BOUNDARY;
            for (unsigned i = 0; i < sizeof(checkpoints) / sizeof(*checkpoints); ++i)
                if (run_trial(&r, device, checkpoints[i] + w + 1))
                    goto cleanup;
            r.mode = LONG_RUN;
            if (run_trial(&r, device, long_events))
                goto cleanup;
            r.mode = IMMEDIATE;
            if (run_trial(&r, device, long_events))
                goto cleanup;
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
